# Memory & Performance Diagnostics (ASan/UBSan, Valgrind, perf)

[← Back to README](../README.md)

Three diagnostic binaries, three distinct jobs — never mixed (workspace section 9.4). Running Valgrind or perf on the sanitizer binary produces meaningless results; running sanitizers on the perf binary hides the errors it exists to expose.

| Binary | Build | Tool | Answers |
|---|---|---|---|
| `build/test_raft_san` | `-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all` | ASan/UBSan (+LSan on Linux) | Memory errors, leaks, UB — run via `make stress-san` |
| `build/test_raft_vg` | `-O1 -g`, no sanitizers | Valgrind / macOS `leaks` | Definite defects, leak audit independent of ASan |
| `build/test_raft_perf` | `-O2 -g`, no sanitizers | `perf`, Instruments/`sample`, FlameGraphs | Where time goes under load |

Object dirs are per-variant (`build/san`, `build/vg`, `build/perf`) so flags can never cross-contaminate.

## 1. Commands

```sh
make san && make stress-san     # ASan/UBSan harness over the sim suite
make vg                         # build the clean diagnostic binary
make perf-bin                   # build the release diagnostic binary
```

`make stress-san` runs `tests/stress_san.sh`, which maps exit codes: `0` pass · `1` clean assertion failure (protocol regression, not a sanitizer hit) · `42` ASan/LSan report · `43` UBSan report · signal (>128) crash. LeakSanitizer is Linux-only: the harness sets `detect_leaks=1` on Linux and `0` elsewhere (macOS ASan still catches memory errors; audit leaks there with the vg binary below).

## 2. Leak audit without ASan

```sh
# Linux
valgrind --leak-check=full --error-exitcode=99 ./build/test_raft_vg
# macOS (no Valgrind)
leaks --atExit -- ./build/test_raft_vg
```

Expected: no definite leaks. Every allocation site has a documented owner (docs/02): log payloads freed on truncate/compact/destroy, membership arrays on swap/destroy, peer table on rebuild/destroy, snapshot staging on reset/destroy, wire blobs in the test harness freed on delivery/drop/destroy. The one deliberate exception is the seeded-fuzz abort path: `sim_replay_fail` writes the JSON summary then aborts with the queue undrained, so `tests/lsan_raft_fuzz.supp` suppresses exactly `leak:sim_replay_fail` (wired via `LSAN_OPTIONS` in CMake) — real leaks elsewhere in `src/` or the harness still fail `detect_leaks=1`.

## 3. Performance reading

The engine's hot paths are O(log tail) memmoves on compaction, linear peer scans (cluster-sized), and per-entry deep copies on append — all deliberately simple; Raft correctness, not throughput, is the design center. Profiling, when needed:

```sh
perf record ./build/test_raft_perf && perf report   # Linux
sample <pid> 5                                      # macOS Instruments sampling
```

A workload harness (sustained propose/replicate throughput over the sim transport) is a future addition — see docs/09 "good first tasks". Until then, `test_raft_perf` exists so the variant builds cleanly and perf workflows have a binary to attach to.

## 4. Rules

- Zero sanitizer reports is the bar; an assertion failure under ASan (exit 1) is a protocol bug to fix, not a sanitizer false positive to silence.
- Never add `-fsanitize` to the vg/perf flag sets, and never run tools across variants.
- If sanitizers are unavailable on the host (e.g. minimal Alpine), say so explicitly and run `make test` + the vg/alternative checks you can — per workspace section 9.5 honesty rules.
