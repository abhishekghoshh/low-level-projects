# Memory & Performance Diagnostics (builds, profilers, leak checks)

[← Back to README](../README.md)

> **Golden rule (adapted for Rust): never profile a sanitizer- or debug-instrumented binary, and never run Valgrind/perf-style tools on it.** Instrumentation changes both speed and memory behaviour, so the profile measures the instrumentation, not your code. Build **separate binaries**, each tuned for one job:

| Binary | How to build it | Purpose | Overhead | Pass criteria |
| ------ | --------------- | ------- | -------- | ------------- |
| `huffzip` (debug) | `cargo build` (dev profile) | Development, test debugging, backtraces | ~10–30× slower | `cargo test` green; panics show backtraces with `RUST_BACKTRACE=1` |
| `huffzip` (release) | `cargo build --release` (`lto = true`) | Production compression; the shipping artifact | ~1× | Byte-identical to debug output (`cmp` silent); `cargo test --release` green |
| `huffzip` (perf) | `RUSTFLAGS="-C debuginfo=2" cargo build --release` | Accurate CPU counters, FlameGraphs, line-level hotspots | ~1× | Clean profile showing the real cost split: SHA-256 vs. bit loops |
| nightly ASan (optional) | `cargo +nightly build -Zsanitizer=address --target x86_64-unknown-linux-gnu` | Memory-safety fuzzing on nightly only | ~2× | No ASan reports; clean rejections still exit 1 |

> **Platform notes:** `perf` is Linux-native. On macOS use `sample` / Instruments Time Profiler on the **perf** (release+debuginfo) binary. Rust has **no AddressSanitizer in stable by default** — see §2; the substitute on stable is careful ownership (RAII) plus the corruption test suite, which is why the malformed-input tests matter so much.

## 1. Compile the diagnostic binaries

There is one codebase and three cargo invocations (the flags live in *your* shell/`RUSTFLAGS`, never in `Cargo.toml`, so they cannot leak into the shipping release binary):

```sh
cargo build                                   # target/debug/huffzip  (development)
cargo build --release                         # target/release/huffzip (== `make`)
RUSTFLAGS="-C debuginfo=2" cargo build --release   # perf binary (symbols, optimized)
```

- Release enables `lto = true` from `Cargo.toml`'s `[profile.release]` (already set), matching the C port's `-O2`. Keep the debuginfo build separate if you want both a stripped shipping binary and a profileable one: `cp target/release/huffzip huffzip-ship` before rebuilding with debuginfo, or build the perf variant into its own `CARGO_TARGET_DIR`.
- `-C debuginfo=2` ensures reliable symbolization across `perf`, `sample`, and backtraces (every frame is walkable, not just leaf frames).

## 2. Memory safety: what replaces the C sanitizer harness

Rust's ownership model removes the C bug classes (use-after-free, double-free, leaks on error paths) *by construction*: dropping the tree root frees the tree, dropping a `BufWriter` flushes/closes the file, and every error path unwinds through the same destructors. There is no stable ASan build to run —

```sh
# nightly-only and optional (do NOT use for perf/Valgrind runs):
rustup toolchain install nightly
cargo +nightly build -Zsanitizer=address --target x86_64-unknown-linux-gnu
./target/x86_64-unknown-linux-gnu/debug/huffzip compress in.bin in.huf
```

— so the practical equivalent of the C stress harness is:

1. **The corruption suite** (`cargo test`): every `read_header` guard, padding/trailing-byte rejections, truncated archives, and the tampered-fixture oracle — all must fail cleanly with `Err`, never panic. Run with `RUST_BACKTRACE=1` to confirm no `panicked at` lines appear on malformed input.
2. **Fuzz-style spot checks** (manual, cheap): flip bytes at every offset of a small archive, truncate at every length, and append garbage; each run must exit 0 (valid) or 1 (clean rejection) — never a panic (exit 101) or signal. A `for` loop over offsets of the worked-example fixture in `tests/oracle.rs` is a good starting point.
3. **Release-profile run** of the whole suite (`cargo test --release`) to catch any debug/release divergence (overflow checks are off in release — the header/bitstream guards are written overflow-safe for exactly this reason).

Exit-code discipline: binary exits `0` (success) or `1` (any failure, including usage); `101` means a Rust panic (bug), and a signal means a crash. If a malformed archive ever produces `101`, that is a release blocker — the input reached an `unwrap`/`expect`/index that user data can influence. (The one intentional `expect` — "non-empty archive has a tree" in `decompress_inner` — is guarded by header validation: `original_size > 0` implies `symbol_count > 0` implies a non-empty tree.)

**Valgrind (Linux, clean release binary only):** still useful as an FD audit on the *non-sanitizer* binary:

```bash
mkdir -p /tmp/huff_vg
python3 -c "open('/tmp/huff_vg/in.bin','wb').write(b'hello huffman!\n'*50000)"
valgrind --tool=memcheck --leak-check=full --track-fds=yes \
  --error-exitcode=1 \
  ./target/release/huffzip compress /tmp/huff_vg/in.bin /tmp/huff_vg/in.huf
# then decompress a truncated archive and confirm no partial output remains:
head -c 60 /tmp/huff_vg/in.huf > /tmp/huff_vg/trunc.huf
valgrind --tool=memcheck --track-fds=yes --error-exitcode=1 \
  ./target/release/huffzip decompress /tmp/huff_vg/trunc.huf /tmp/huff_vg/bad.out || true
ls /tmp/huff_vg/bad.out   # must not exist
```

Expect `definitely lost: 0 bytes` / `ERROR SUMMARY: 0 errors` and only FDs 0/1/2 open at exit. On macOS, `leaks --atExit -- ./target/release/huffzip …` is the equivalent audit (0 leaks expected).

## 3. perf hardware counters & FlameGraphs (Linux)

Use a 100 MB structured file so both passes run for several seconds — `perf record -F 999` then collects thousands of samples instead of noise:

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
RUSTFLAGS="-C debuginfo=2" cargo build --release   # perf binary
```

If perf complains about permissions, inspect `/proc/sys/kernel/perf_event_paranoid` and temporarily lower it with `sudo sysctl -w kernel.perf_event_paranoid=1`, or prefix perf commands with `sudo`.

**A. Capture hardware counters first (`perf stat`)** — before drawing any graph, measure cycles, instructions-per-cycle (IPC), branch misses, and L1 cache misses separately for compression and decompression:

```bash
perf stat -e cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses \
  ./target/release/huffzip compress /tmp/big_100m.log /tmp/big_100m.huf

perf stat -e cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses \
  ./target/release/huffzip decompress /tmp/big_100m.huf /tmp/big_100m.out
```

- *Compression* typically stalls on instruction count per byte (executing the inner loop once per emitted bit).
- *Decompression* typically spikes on branch misses: Huffman bit decisions (0 = left / 1 = right) are nearly 50/50 coin flips, defeating the branch predictor on every single bit.

**B. Record profiles & watch the inlining trap** — record both passes separately using DWARF unwinding:

```bash
perf record -F 999 -g --call-graph dwarf,16384 -o /tmp/comp.data \
  -- ./target/release/huffzip compress /tmp/big_100m.log /tmp/big_100m.huf

perf record -F 999 -g --call-graph dwarf,16384 -o /tmp/decomp.data \
  -- ./target/release/huffzip decompress /tmp/big_100m.huf /tmp/big_100m.out

# Fast CLI triage (no browser needed):
perf report --stdio --no-children -i /tmp/decomp.data | head -n 35

# Line-by-line attribution inside the hot loops (mangled names demangle
# with `rustfilt` if installed):
perf annotate --stdio --source -i /tmp/comp.data compress_inner
perf annotate --stdio --source -i /tmp/decomp.data decompress_inner
```

> **Inlining gotcha:** at release+LTO, LLVM inlines the small helpers (`write_bit`, `read_bit`) straight into `compress_inner`/ `decompress_inner`. The FlameGraph then shows one wide block for the verb rather than a separate `write_bit` tower — that is normal. Use `perf annotate --source` to map hot instructions to exact Rust lines, or build a throwaway diagnostic binary with `RUSTFLAGS="-C debuginfo=2 -C inline-threshold=0"` to visualize call-stack proportions (never trust its wall-clock numbers).

**C. Generate interactive SVG FlameGraphs:**

```bash
git clone --depth=1 https://github.com/brendangregg/FlameGraph.git /tmp/FlameGraph

perf script -i /tmp/comp.data \
  | /tmp/FlameGraph/stackcollapse-perf.pl \
  | /tmp/FlameGraph/flamegraph.pl --title="huffzip compress (100 MB, release+LTO)" \
  > /tmp/compress.svg

perf script -i /tmp/decomp.data \
  | /tmp/FlameGraph/stackcollapse-perf.pl \
  | /tmp/FlameGraph/flamegraph.pl --title="huffzip decompress (100 MB, release+LTO)" \
  > /tmp/decompress.svg
```

Open the SVGs in any browser; click any frame to zoom and search for `Sha256::update`, `compress_inner`, and `decompress_inner`.

On macOS, substitute `sample <pid>` / Instruments Time Profiler for `perf` (same release+debuginfo binary); the three hotspots below are where they will point.

## 4. What your profile will immediately expose

Comparing the FlameGraph width of `sha2`'s `update` (hardware- accelerated/vectorized SHA-256 where the CPU supports it) against our own encode/decode loops, three structural bottlenecks stand out — the same ones the C profile exposed, because the algorithm is identical:

1. **Per-bit loop in compression (`BitWriter::write_bit`)** — the v1 engine keeps the C baseline loop verbatim; **v2/v3 fix this** with packed `FastCode`s feeding a 64-bit MSB-aligned accumulator (`BitWriter64`, 8-byte BE word flushes, register-local hot loop in `encode_with_fast_codes`). Output bytes are identical to v1's.
2. **Branch-mispredicted pointer chasing in decompression (`BitReader::read_bit`)** — v1 keeps the pointer tree walk; **v2 fixes this** with a 64-bit reader + 12-bit flat LUT + contiguous flat-tree fallback, and **v3 goes further**: treeless canonical decode (LUT + `first_code` range compares, zero tree allocation).
3. **Pass-1 overhead (`analyze_input`) vs. double-read I/O** — the baseline single `freq[256]` table is fast on L1-cached data but can stall on repeated same-byte runs (store-to-load forwarding); **v2/v3 use four interleaved histograms** summed at the end (`analyze_input_v2`), removing that dependency chain.

Note the Rust-specific advantage: `HuffmanNode`s are `Box`ed on the heap just like the C `malloc` nodes, so hotspot (2) survives in v1 — but v2/v3's flat/LUT/canonical paths avoid it entirely, with no ownership hazards either way.

## 5. Release smoke checklist

- [ ] `cargo build --release` (and `make`) warning-free
- [ ] `cargo test --release` green (56 tests, incl. oracle)
- [ ] `cargo clippy --all-targets -- -D warnings` clean, `cargo fmt --check` clean
- [ ] Cross-implementation `cmp` oracle silent (archives both directions)
- [ ] Malformed-input spot checks exit 1 (never 101/signal) — see §2
- [ ] Perf binary (`-C debuginfo=2`) profiled separately; never profiled the ASan/debug binaries

[← Back to README](../README.md)
