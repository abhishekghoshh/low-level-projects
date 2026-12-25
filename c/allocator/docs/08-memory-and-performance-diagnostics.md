# Memory & performance diagnostics

[← Back to README](../README.md)

Three diagnostic binaries, each in its own object tree, never mixed: sanitizer flags must not leak into Valgrind/perf objects, and never run Valgrind/perf on the sanitizer binary.

```mermaid
flowchart LR
    SRC["src/*.c"] --> SAN["build/allocator_san<br/>ASan+UBSan · ~2× slowdown<br/>memory / UB / leak bugs"]
    SRC --> VG["build/allocator_vg<br/>clean -O1 -g · ~20-50× under tools<br/>Valgrind / leaks / Instruments"]
    SRC --> PERF["build/allocator_perf<br/>-O2 -g · ~1×<br/>perf / FlameGraphs / sample"]
    SAN -.->|"never"| X["✕ Valgrind/perf"]
```

## 1. Build

```sh
make san        # build/allocator_san
make vg         # build/allocator_vg
make perf-bin   # build/allocator_perf
make tsan       # build/test_{hardened,quarantine}_tsan
```

## 2. ASan + UBSan (memory/UB/leaks)

```sh
make stress-san    # builds + runs tests/stress_san.sh
./build/allocator_san            # ad-hoc
ASAN_OPTIONS=halt_on_error=1:exitcode=42 ./build/allocator_san threads
```

Exit discipline: clean 0/1; ASan/LSan abort = 42; UBSan abort = 43. LeakSanitizer (`detect_leaks=1`) is Linux-only — the harness sets it only there; on macOS ASan aborts if `detect_leaks` is requested, so audit leaks with `leaks` instead (below). Note: slabs/heaps/range nodes are `mmap`'d, so LSan sees them as reachable while registered — a *leaked* slab whose range entry was removed but mapping leaked would still show as reachable-via-nothing... in practice the harness asserts clean exits across threaded churn (destructor paths).

## 3. Valgrind / leaks (clean-binary audits)

```sh
make vg
valgrind --tool=memcheck --leak-check=full --error-exitcode=99 ./build/allocator_vg
# macOS (no Valgrind): 
leaks --atExit -- ./build/allocator_vg
```

Valgrind intercepts `mmap`/`munmap` and pthread calls; threaded runs serialise heavily under it (~20–50×). Valgrind was **not available** on the authoring host (macOS, no install) — the clean binary builds warning-free and passes the full suite + ASan/TSan; run memcheck on Linux CI where available. Honest status: not yet run.

## 4. ThreadSanitizer (races + lock order)

```sh
make tsan
TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" ./build/test_hardened_tsan
```

Audits the pin/acquire protocol, quarantine enqueue/drain, and destructor paths with zero reports at time of writing. `second_deadlock_stack` catches lock-order inversions (the exact class of bug the pinning redesign eliminated).

## 5. Perf (hot paths)

```sh
make perf-bin
perf record -g ./build/allocator_perf threads     # Linux
sample ./build/allocator_perf                      # macOS (or Instruments)
```

Expected hot spots: `mem_malloc_dbg` first-fit scan on large heaps, `alloc_lookup_slab_for_payload` registry scan on guarded paths under many slabs (linear — see Known Issues), `pthread_mutex` lock/unlock on own-heap ops. The arena bump path is a handful of instructions and should not profile-visible unless allocation-dominated by design.

## 6. Quick cost notes

- Debug (default): +32 B/block canaries, poison memsets on alloc/free of the touched span — measurable on tiny-block churn, worth it.
- Release (`-DALLOC_DEBUG=0`): no canaries/poison; magic+generation+ slab guards remain (structural). Rebuild via documented CFLAGS override in [05 · Compilation](./05-compilation-and-execution.md) §4.
- Slab return: freeing the last block of a 1 MiB slab `munmap`s it — watch `mmap`/`munmap` counts in strace/dtrace if RSS churn matters.
