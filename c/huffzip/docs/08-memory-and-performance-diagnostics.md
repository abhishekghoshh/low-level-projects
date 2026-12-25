# Memory & Performance Diagnostics (ASan/UBSan, Valgrind, perf)

[← Back to README](../README.md)

> **Golden rule: never run Valgrind or `perf` on a sanitizer-instrumented binary.** ASan replaces the allocator and slows hot loops ~2× (so a perf profile measures the sanitizer, not your code), and Valgrind collides with ASan's shadow memory outright — the run is garbage before it starts. Build **three separate binaries**, each tuned for one job:

| Binary | Key compiler flags | Purpose | Overhead | Pass criteria |
| ------ | ------------------ | ------- | -------- | ------------- |
| `huffzip_san` | `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all` | Memory safety, UB, OOB reads, leaks (Linux LSan), fuzzing | ~2× | Exit code never `42` (ASan/LSan), `43` (UBSan), or a negative signal |
| `huffzip_vg` | `-O1 -g -fno-omit-frame-pointer` (**no sanitizers**) | Deep heap / uninitialized-read audit + open `FILE*` FD leaks | ~20–50× | `0` definitely/indirectly/possibly lost, `0` errors, no leaked FDs |
| `huffzip_perf` | `-O2 -g -fno-omit-frame-pointer` | Accurate CPU counters, FlameGraphs, line-level hotspots | ~1× | Clean profile showing the real cost split: SHA-256 vs. bit loops |

> **Platform notes:** `perf` and LeakSanitizer-inside-ASan are Linux-native. On macOS, ASan/UBSan work but `detect_leaks=1` does not (ASan aborts on that option — see `tests/stress_san.sh` for the platform-conditional handling) — use `leaks --atExit -- ./build/huffzip_vg ...` for leak auditing and Xcode Instruments / `sample` instead of `perf`.

## 1. Compile the three binaries

Via the Makefile (each variant gets its own object dir — `build/san/`, `build/vg/`, `build/perf/` — so sanitizer flags can never leak into the Valgrind/perf objects):

```sh
make san        # build/huffzip_san   (ASan + UBSan)
make vg         # build/huffzip_vg    (clean Valgrind target)
make perf-bin   # build/huffzip_perf  (release-speed profiling target)
```

Equivalent manual compiles (note the `src/*.c` list and `-Iinclude`):

```bash
# 1. ASan + UBSan (safety, UB, and fast Linux leak detection)
gcc -std=c23 -O1 -g -fno-omit-frame-pointer \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip_san -lcrypto

# 2. Clean Valgrind target (NO sanitizer flags)
gcc -std=c23 -O1 -g -fno-omit-frame-pointer \
  -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip_vg -lcrypto

# 3. Release profiling target for perf / FlameGraphs
gcc -std=c23 -O2 -g -fno-omit-frame-pointer \
  -Wall -Wextra -Wpedantic -Iinclude \
  src/main.c src/compress.c src/header.c src/bitstream.c \
  src/huffman.c src/sha256.c src/util.c \
  -o build/huffzip_perf -lcrypto
```

- `-fno-omit-frame-pointer` ensures reliable stack unwinding across ASan, Valgrind, and perf (every frame is walkable, not just leaf frames).
- `-fno-sanitize-recover=all` turns every UBSan hit into an immediate abort instead of silently continuing past corrupted state.

## 2. ASan + UBSan stress & corruption harness

By default ASan exits with status `1` — the exact same code `huffzip` returns when cleanly rejecting a corrupted archive. Setting distinct exit codes (`42` for ASan/LSan, `43` for UBSan) lets the harness separate clean error handling from real bugs automatically. The harness lives in [`tests/stress_san.sh`](../tests/stress_san.sh):

```sh
make stress-san          # builds build/huffzip_san, then runs the harness
# …or, if already built:
./tests/stress_san.sh
HUFFZIP_SAN=/path/to/binary ./tests/stress_san.sh   # test a different binary
```

What it covers:

- **Corpus:** empty, 1-byte, single-symbol (100k), padding-bearing (`aab` → `padding_bits = 5`), all-256-bytes, ~10 MB skewed log, 1 MB random — plus 13 crafted malformed headers targeting every `read_header()` guard (bad magic/version/padding, truncated header/table, `symbol_count = 257`, count/size asymmetry, empty-file padding, duplicate/unsorted symbols, zero frequency, overflow sum, sum mismatch).
- **Happy paths:** compress → decompress → verify → `cmp` for every payload (`huffzip_san` runs under ASan throughout).
- **Error paths:** missing input, same-path compress/decompress, unwritable output dir, and non-seekable stdin (must fail cleanly with exit `1` because Pass 2 needs `fseek()`) — each must exit exactly `1`, never `42`/`43`. On Linux this also exercises LSan on every early-return cleanup block (`goto cleanup` in `compress_file`/`decompress_file`).
- **Mutations:** truncated payload, trailing byte, dirty padding bit (LSB flip on a `padding_bits = 5` archive), and 300 deterministic byte-flip fuzz runs — exit `0` (rare valid collision) or `1` (clean rejection) only; `42`/`43`/signal = bug.

Verified on macOS (LeakSanitizer auto-disabled there): all round-trips, all 13 malformed headers, and all 300 fuzz cases pass with clean exit codes. On Linux the same script additionally leak-checks every path via LSan.

## 3. Valgrind Memcheck & file-descriptor audit (Linux)

Valgrind checks things ASan does not — especially uninitialized byte reads, exact open-`FILE*` leaks (`--track-fds=yes`), and behavior with zero compiler instrumentation. Keep inputs small (100 KB–2 MB); Memcheck slows execution ~20–50×.

```bash
mkdir -p /tmp/huff_vg
python3 -c "open('/tmp/huff_vg/in.bin','wb').write(b'hello huffman!\n'*50000)"

# Compress + check memory & leaked file descriptors
valgrind --tool=memcheck \
  --leak-check=full \
  --show-leak-kinds=all \
  --track-origins=yes \
  --track-fds=yes \
  --error-exitcode=1 \
  ./build/huffzip_vg compress /tmp/huff_vg/in.bin /tmp/huff_vg/in.huf

# Decompress + verify cleanup on normal exit
valgrind --tool=memcheck \
  --leak-check=full \
  --show-leak-kinds=all \
  --track-origins=yes \
  --track-fds=yes \
  --error-exitcode=1 \
  ./build/huffzip_vg decompress /tmp/huff_vg/in.huf /tmp/huff_vg/out.bin

# Corrupted archive (checks error-path free/fclose)
head -c 60 /tmp/huff_vg/in.huf > /tmp/huff_vg/trunc.huf
valgrind --tool=memcheck \
  --leak-check=full \
  --track-fds=yes \
  --error-exitcode=1 \
  ./build/huffzip_vg decompress /tmp/huff_vg/trunc.huf /tmp/huff_vg/bad.out || true
# …then confirm /tmp/huff_vg/bad.out was deleted by remove(output_path).
```

**Reading Valgrind output with OpenSSL (`-lcrypto`):** expect `definitely lost: 0 bytes, indirectly lost: 0 bytes, possibly lost: 0 bytes`, and `ERROR SUMMARY: 0 errors`. Any non-zero value here is a real leak in our code. Don't panic over small `still reachable` blocks from `libcrypto`: OpenSSL 3.x lazily initializes global provider/algorithm registries on the first `EVP_sha256()` call and leaves them reachable for the process lifetime — confirm the stack frames belong to `libcrypto.so`, not to `create_node`/`malloc` in our sources.

**FD check (`--track-fds=yes`):** on exit, the only open descriptors should be `0` (stdin), `1` (stdout), and `2` (stderr). Any descriptor `3+` pointing at a file means a missing `fclose()` on an early return.

**macOS equivalent:** `leaks --atExit -- ./build/huffzip_vg compress …` (0 leaks expected; verified on this repo).

## 4. perf hardware counters & FlameGraphs (Linux)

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
make perf-bin   # build/huffzip_perf
```

If perf complains about permissions, inspect `/proc/sys/kernel/perf_event_paranoid` and temporarily lower it with `sudo sysctl -w kernel.perf_event_paranoid=1`, or prefix perf commands with `sudo`.

**A. Capture hardware counters first (`perf stat`)** — before drawing any graph, measure cycles, instructions-per-cycle (IPC), branch misses, and L1 cache misses separately for compression and decompression:

```bash
perf stat -e cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses \
  ./build/huffzip_perf compress /tmp/big_100m.log /tmp/big_100m.huf

perf stat -e cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses \
  ./build/huffzip_perf decompress /tmp/big_100m.huf /tmp/big_100m.out
```

- *Compression* typically stalls on instruction count per byte (executing the inner loop once per emitted bit).
- *Decompression* typically spikes on branch misses: Huffman bit decisions (0 = left / 1 = right) are nearly 50/50 coin flips, defeating the branch predictor on every single bit.

**B. Record profiles & watch the inlining trap** — record both passes separately using DWARF unwinding (handles system `libcrypto.so` builds that omit frame pointers):

```bash
perf record -F 999 -g --call-graph dwarf,16384 -o /tmp/comp.data \
  -- ./build/huffzip_perf compress /tmp/big_100m.log /tmp/big_100m.huf

perf record -F 999 -g --call-graph dwarf,16384 -o /tmp/decomp.data \
  -- ./build/huffzip_perf decompress /tmp/big_100m.huf /tmp/big_100m.out

# Fast CLI triage (no browser needed):
perf report --stdio --no-children -i /tmp/decomp.data | head -n 35

# Line-by-line assembly + C source attribution inside the hot loop:
perf annotate --stdio --source -i /tmp/comp.data compress_file
perf annotate --stdio --source -i /tmp/decomp.data decompress_file
```

> **Inlining gotcha:** at `-O2`, GCC/Clang inline the `static` helpers `bitwriter_write_bit()` and `bitreader_read_bit()` straight into `compress_file()`/`decompress_file()`. The FlameGraph then shows one wide block for `compress_file` rather than a separate `bitwriter_write_bit` tower — that is normal. Use `perf annotate --source` to map hot instructions to exact C lines, or build a throwaway diagnostic binary with `-fno-inline` to visualize call-stack proportions (never trust `-fno-inline` wall-clock numbers).

**C. Generate interactive SVG FlameGraphs:**

```bash
git clone --depth=1 https://github.com/brendangregg/FlameGraph.git /tmp/FlameGraph

perf script -i /tmp/comp.data \
  | /tmp/FlameGraph/stackcollapse-perf.pl \
  | /tmp/FlameGraph/flamegraph.pl --title="huffzip compress (100 MB, -O2)" \
  > /tmp/compress.svg

perf script -i /tmp/decomp.data \
  | /tmp/FlameGraph/stackcollapse-perf.pl \
  | /tmp/FlameGraph/flamegraph.pl --title="huffzip decompress (100 MB, -O2)" \
  > /tmp/decompress.svg
```

Open the SVGs in any browser; click any frame to zoom and search for `EVP_DigestUpdate`, `sha256`, `compress_file`, and `decompress_file`.

## 5. What your profile will immediately expose

Comparing the FlameGraph width of OpenSSL's `EVP_DigestUpdate` (hardware-accelerated/vectorized SHA-256) against our own encode/decode loops, three structural bottlenecks stand out:

1. **Per-bit loop in compression (`bitwriter_write_bit`):** because `HuffmanCode.bits[256]` stores one bit per `uint8_t`, emitting a 10-bit code executes 10 loop iterations, 10 branches (`if (bw->bit_count == 8U)`), and 10 byte shifts. Replacing this with a `uint64_t` bit accumulator (packing full codes with one shift + OR, flushing 8 bytes when full) typically cuts compression CPU time dramatically. *(Any such change must stay byte-identical — see Contributing's determinism oracle.)*
2. **Branch-mispredicted pointer chasing in decompression (`bitreader_read_bit`):** the `while (!curr->is_leaf)` walk checks EOF/buffer refill per bit and follows heap-allocated `curr->left` / `curr->right` pointers one edge at a time — severe branch mispredicts plus memory indirection versus a canonical Huffman lookup table (peeking 8–12 bits at once to decode a whole symbol in one array lookup, zero tree walk for common codes).
3. **Pass-1 overhead (`analyze_input_file`) vs. double-read I/O:** the `freq[buf[i]]++` loop is fast on L1-cached data, though a single global `freq[256]` can stall slightly on repeated same-byte runs (store-to-load forwarding); 4 interleaved histograms summed at the end remove that dependency chain if Pass 1 shows up warm on the profile.

On macOS, substitute `sample <pid>` / Instruments Time Profiler for `perf` (same `-O2 -g` binary); the three hotspots above are where they will point.

## Template checklist (keep in sync with `docs/07`)

- [ ] `make san` / `make vg` / `make perf-bin` build warning-free
- [ ] `make stress-san` reports `ALL ASAN/UBSAN STRESS TESTS PASSED!`
- [ ] Exit discipline holds: clean rejections exit `1`; `42`/`43`/signal = fail
- [ ] Leak detection gated by OS (`detect_leaks` is Linux-only; macOS uses `leaks --atExit`)

[← Back to README](../README.md)
