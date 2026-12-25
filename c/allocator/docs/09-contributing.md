# Contributing — how to get started

[← Back to README](../README.md)

## 1. Setup

POSIX host with `gcc` or `clang`, GNU make, pthreads. No external libraries (unlike http11_server's SQLite or huffzip's OpenSSL) — `make` alone must work, warning-free (`-std=c23 -O2 -Wall -Wextra -Wpedantic`).

```sh
cd c/allocator
make clean && make && make test-unit   # 251 checks
```

## 2. Ordered reading path

1. [00 · Architecture](./00-architecture.md) — module map, concurrency model.
2. [01 · Theory](./01-theory.md) — why mmap slabs, fragmentation, arena vs free-list.
3. [02 · Design](./02-design.md) — invariants, pinning, quarantine, registries.
4. [03 · Algorithm Walkthrough](./03-algorithm-walkthrough.md) — step-by-step ops.
5. `include/allocator.h` → `src/core/alloc_internal.h` (locking discipline at the top — read it before touching core code).
6. `src/core/arena.c` (smallest module), then `heap_registrar`/`heap_registry.c`, `heap_slab.c`, `heap_guard.c`, `heap_alloc.c`, `heap_free.c`.
7. `src/business/demo.c` + `tests/` for usage/test patterns.

## 3. Module map (where things live)

| Path | Owns |
|------|------|
| `src/main.c` | argv dispatch ONLY — no logic |
| `src/core/` | reusable engine: `arena.c`, `heap_registry.c`, `heap_slab.c`, `heap_guard.c`, `heap_alloc.c`, `heap_free.c`, `alloc_internal.h` |
| `src/business/` | demo workloads over the public API |
| `include/allocator.h` | public contract (only header tests/demos include) |
| `tests/` | 7 unit binaries + `test_allocator.sh` + `stress_san.sh` |
| `Makefile` | build + test + diagnostics (san/vg/perf/tsan trees) |

## 4. Safe-change rules

- **Mirror C discipline**: Doxygen `@brief/@param/@return` on every function (headers + .c), explaining *why*; `snake_case` functions, `UPPER_SNAKE` constants, 4-space indent; one `Error:`/guard line to stderr, counters over crashes; cleanup on every path; `goto cleanup`-style discipline (early returns only where resources are provably unheld).
- **Never break the invariants** in [02 · Design](./02-design.md) §9 without updating that page and the tests in the same change. Especially: unregister-before-munmap + exact-triple matching, and the pin protocol — both were reproduced races; regressions are flaky (~1/20 runs), so re-run threaded suites repeatedly (`for i in $(seq 1 60); do ./build/test_canaries || break; done`).
- **Locking**: obey `alloc_internal.h`'s discipline (pin under registry lock → release → heap lock; slab unregister may take registry under heap lock). New lock acquisitions must document their order. Run `make tsan` after concurrency changes.
- **Overflow**: every size accumulation is guarded (`SIZE_MAX` headroom in alloc/realloc entry, slab request belt-and-braces). New arithmetic on sizes needs the same treatment + a near-SIZE_MAX test case. Verify release too (`-DALLOC_DEBUG=0`): canary headroom disappears there.
- **Tests are part of done**: unit + integration (+ stress/TSan where relevant), all green, counts reported honestly in the PR. Negative paths (double free, corruption, stray, stale-gen) are first-class tests — add yours beside them.

## 5. Verification checklist

```sh
make clean && make            # zero warnings
make test-unit                # 251 checks, 0 failed
make test-unit CFLAGS="... -DALLOC_DEBUG=0 ..."   # release: 233 checks
make test                     # demos OK
make test-full                # ALL INTEGRATION TESTS PASSED!
make stress-san               # ALL ASAN/UBSAN STRESS TESTS PASSED!
make san vg perf-bin tsan     # builds clean; tsan 0 warnings
for i in $(seq 1 60); do ./build/test_canaries >/dev/null 2>&1 || echo FLAKE; done
```

Say explicitly what you could not run (e.g. Valgrind absent).

## 6. Good first tasks

- Best-fit or segregated-fit search variant behind a compile-time switch (keep wire behavior identical; measure with perf binary).
- Slab-range registry as a sorted interval table (replace linear scan; keep exact-triple unregister semantics + stress it).
- A `mem_size(ptr)` introspection helper (slab-checked) + tests.
