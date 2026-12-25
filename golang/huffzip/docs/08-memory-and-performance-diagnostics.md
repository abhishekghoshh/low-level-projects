# Memory & Performance Diagnostics (Race Detector, pprof, Valgrind/perf)

[← Back to README](../README.md)

> **Golden rule: never profile a race-detector build.** The race detector instruments every memory access (10–20× slower, different allocation profile), so CPU/memory profiles taken from `go test -race` describe the detector, not the code. Keep the two workflows separate: `-race` for correctness under concurrency, plain release builds for profiling.

Go differs fundamentally from the C version here: there is no manual memory management to audit (the garbage collector owns the tree and buffers), so the "sanitizer" role is played by `go vet` + the race detector, leak checking is unnecessary, and `pprof` replaces `perf` + FlameGraphs as the primary profiling tool (with `perf` still usable on the plain release binary if you want hardware counters).

| Build | Key flags | Purpose | Overhead | Pass criteria |
| ----- | --------- | ------- | -------- | ------------- |
| `huffzip` (release) | `go build ./cmd/huffzip` | Profiling target (CPU/memory heap profiles via `pprof`) | ~1× | Profile shows the real cost split: SHA-256 vs. bit loops |
| `huffzip` (race) | `go test -race ./...` | Data-race detection across the test suite | ~5–20× | Zero `WARNING: DATA RACE` reports |
| `huffzip` (vet) | `go vet ./...` | Suspicious-construct detection (the static-analysis analogue of a sanitizer pass) | — | Clean output |

> **Platform notes:** the race detector works on linux/amd64, linux/arm64, darwin/arm64, darwin/amd64, and windows/amd64. On architectures without race support, `go test -race` fails at build time — run it on a supported host. `perf` hardware counters remain Linux-only; use the Go CPU profiler everywhere else.

## 1. The three diagnostic workflows

```sh
make            # release binary for profiling: build/huffzip
make test-race  # race-detector test run
go vet ./...    # static checks (printf verbs, unkeyed fields, lock copies…)
```

Everything else in this page is built on those three.

## 2. Race detector (`go test -race`)

The race detector instruments every shared-memory access and reports concurrent unsynchronized access. huffzip is single-threaded in production code, but the detector still proves the test suite's goroutine-free guarantee and catches accidental sharing (e.g. the `ops.Stdout` package variable reassigned by the menu test):

```bash
make test-race
# go test -race ./...
# ok  huffzip/cmd/huffzip
# ok  huffzip/internal/bitstream
# ... (all packages ok, no WARNING: DATA RACE)
```

A `WARNING: DATA RACE` report means two goroutines touched shared state without synchronization — fix it before submitting; never silence it by disabling the detector.

**Corruption robustness** (the analogue of the C ASan stress harness): malformed headers are covered exhaustively by `header_test.go`'s rejection matrix (bad magic/version/padding, truncation, unsorted/ duplicate symbols, zero frequency, overflow sum, sum mismatch, `count > 256`), and the ops tests corrupt archives mid-payload and assert clean rejection with no partial output. Go's bounds-checked slicing makes the classic C out-of-bounds bug class impossible; the remaining risk is logic errors, which the rejection matrix pins.

## 3. Allocation & leak checking

There is no `malloc`/`free` pair to audit and no leak detector to run: the garbage collector reclaims the tree and buffers, and every file is closed on every path (`defer` in `ops`/`digest`). `go vet` plus careful `Close` discipline replaces the C version's ASan/LSan + Valgrind audit. If you want empirical evidence, the heap profile (§4) after a full compress+decompress cycle should settle back to baseline — there are no code paths that retain the tree or buffers past the operation.

For FD hygiene the equivalent check is trivial and greppable: every `os.Open`/`os.Create` in `internal/ops` and `internal/digest` has a matching `Close` (deferred or at the finalize point).

## 4. pprof CPU & memory profiles

Build the release binary (optionally stripped symbols are fine — `runtime/pprof` uses its own symbol tables), then profile with a deliberately large input so both passes run for seconds:

```bash
python3 -c "
chunk = (
    b'2026-12-24T22:10:01Z INFO  svc=edge req=a1b2c3d4 ms=3 status=200 bytes=412\n'
    b'2026-12-24T22:10:02Z WARN  svc=auth req=9e8f7a6b ms=47 status=429 bytes=89\n'
    b'2026-12-24T22:10:03Z ERROR svc=db   req=3f2e1d0c ms=312 status=503 bytes=128\n'
)
with open('/tmp/big_100m.log', 'wb') as f:
    for _ in range(460_000):
        f.write(chunk)
"
make   # build/huffzip
```

The cleanest way to profile is a throwaway benchmark harness (never ship it in the binary): add a temporary `BenchmarkCompress` / `BenchmarkDecompress` test calling `ops.CompressFile` / `ops.DecompressFile` on the big file, then:

```bash
go test ./internal/ops/ -run '^$' -bench 'Compress|Decompress' \
  -benchtime=3x -cpuprofile=/tmp/comp.cpu -memprofile=/tmp/comp.mem

go tool pprof -top /tmp/comp.cpu             # hottest functions first
go tool pprof -list 'CompressFile' /tmp/comp.cpu   # line-level attribution
go tool pprof -http=:8080 /tmp/comp.cpu       # interactive FlameGraph-style view
```

Expected picture (same structural hotspots as the C profile — see §6): SHA-256 (`crypto/sha256`) by width in Pass 1, `bitstream.Writer.WriteBit` (bit-at-a-time packing) in Pass 2, and the tree walk in decode. The `-memprofile` output should show only transient 64 KiB buffers plus the ≤511-node tree — no input-sized allocations.

> **Never profile a race build:** `go test -race` profiles measure the detector's shadow-memory bookkeeping, not huffzip. Always collect profiles from the plain release build above.

## 5. Benchmarks (`go test -bench`)

Benchmarks double as regression guards (run them before/after any hot-path change; the numbers must not regress materially):

```bash
go test ./internal/ops/ -bench . -benchmem
go test ./internal/bitstream/ -bench . -benchmem
```

(`-benchmem` reports allocations/op — for this streaming design the interesting invariant is that `B/op` stays flat as input size grows: memory must be O(64 KiB + tree), never O(file size).)

## 6. What your profile will immediately expose

Comparing the pprof width of `crypto/sha256` (hardware-accelerated where the CPU supports it) against our own encode/decode loops, three structural bottlenecks stand out — the same ones the C `perf` profile exposed:

1. **Per-bit loop in compression (`bitstream.Writer.WriteBit`):** because `huffman.Code.Bits` stores one bit per `byte`, emitting a 10-bit code executes 10 loop iterations, 10 buffer-branch checks, and 10 byte shifts. Replacing this with a `uint64` bit accumulator (packing full codes with one shift + OR, flushing 8 bytes when full) typically cuts compression CPU time dramatically. *(Any such change must stay byte-identical — see Contributing's determinism oracle.)*
2. **Branch-rich pointer chasing in decompression (`bitstream.Reader.ReadBit`):** the `while !curr.IsLeaf` walk checks EOF/buffer refill per bit and follows `curr.Left` / `curr.Right` pointers one edge at a time — versus a canonical Huffman lookup table (peeking 8–12 bits at once to decode a whole symbol in one array lookup, zero tree walk for common codes).
3. **Pass-1 overhead (`digest.Analyze`) vs. double-read I/O:** the `freq[b]++` loop is fast on L1-cached data, though a single global `freq[256]` can stall slightly on repeated same-byte runs (store-to-load forwarding); 4 interleaved histograms summed at the end remove that dependency chain if Pass 1 shows up warm on the profile.

On any platform, `go tool pprof` (CPU + heap) is the primary tool; Linux `perf stat`/`perf record` on the plain release binary remain valid for hardware-counter questions (authoritative counters, instruction-level detail), with the same "never on a race build" rule.

## 7. Valgrind / perf notes (adapted)

Valgrind has no useful role against a pure-Go binary (it does not understand Go's runtime well and the GC makes heap-error reports meaningless); skip it — `go vet` + the race detector cover its C jobs. Linux `perf` still works on the release binary for cycle/IPC/branch questions:

```bash
perf stat -e cycles,instructions,branches,branch-misses \
  ./build/huffzip compress /tmp/big_100m.log /tmp/big_100m.huf
perf record -F 999 -g --call-graph dwarf,16384 -o /tmp/comp.data \
  -- ./build/huffzip compress /tmp/big_100m.log /tmp/big_100m.huf
perf report --stdio --no-children -i /tmp/comp.data | head -n 35
```

Expect the same story as pprof: compression stalls on instructions per emitted bit; decompression on branch misses in the tree walk.

## Template checklist (keep in sync with `docs/07`)

- [ ] `make test-race` reports zero data races
- [ ] `go vet ./...` clean
- [ ] Malformed-header rejection matrix green (`header_test.go`), corrupt-archive ops tests green
- [ ] Profiles taken only from plain release builds — never from `-race`

[← Back to README](../README.md)
