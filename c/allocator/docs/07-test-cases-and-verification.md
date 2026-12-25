# Test cases & verification

[← Back to README](../README.md)

The ladder: unit (per-module, check-counted) → quick smoke → integration (real binary) → sanitizer stress → TSan. All green before "done"; counts reported honestly. Debug build totals below (251 checks); release (`ALLOC_DEBUG=0`) runs the same suites with canary/poison checks compiled out (233).

---

## 1. Run everything

```sh
make clean && make            # zero warnings
make test-unit                # 251 checks, 0 failed (debug)
make test                     # all demos run; build OK
make test-full                # ALL INTEGRATION TESTS PASSED!
make stress-san               # ALL ASAN/UBSAN STRESS TESTS PASSED!
make san vg perf-bin tsan     # diagnostic binaries build; tsan clean
```

## 2. Unit suites (`make test-unit`)

One binary per concern under `tests/`, linked against LIB_OBJS (main excluded). Each prints `N checks, 0 failed` and exits non-zero on any failure.

| Binary | Checks | Covers |
|--------|--------|--------|
| `test_arena` | 150 | init failures, alignment (default/64/fallback), reset reuse, exhaustion (offset untouched), external/misaligned buffers, 100-object packing |
| `test_heap` | 51 | malloc/free edges, alignment, split reuse, coalescing (240 B from merged hole at head address), calloc zero+overflow, realloc NULL/0/shrink/grow-in-place/grow-copy/oversize-intact, 2 MiB slab, 2000-block churn, stats accounting |
| `test_hardened` | 10 | poison `0xCD`/`0xDD` (sentinel-pinned slab), double-free count, corruption via helper, 4-thread churn with clean per-thread stats |
| `test_canaries` | 12 | 1-byte rear overflow, front underflow, header corruption, healthy-block no-false-positives, 8-thread destructor-only cleanup |
| `test_quarantine` | 10 | free after owner exit (content + canary survive, then free), remote free into live owner (drained on stats) |
| `test_aba_generations` | 9 | stale block-gen rejected at drain, tamper-then-free same thread, cross-thread-after-exit with generations |
| `test_slab_guard` | 9 | stack/static/libc/wild/interior pointers rejected pre-deref (stray counter ≥8), alignment sweep sizes 1..256 |

## 3. Quick smoke (`make test`)

Runs `./build/allocator` (all demos) and asserts exit 0.

## 4. Integration (`make test-full` → `tests/test_allocator.sh`)

Drives the real binary: all-demos markers (arena/heap/threads hand-off text, canary ok), per-mode exits, bad-arg → exit 1, byte-identical repeated output (determinism), 5× threaded runs.

## 5. Sanitizer stress (`make stress-san` → `tests/stress_san.sh`)

`tests/stress_san.sh` runs `build/allocator_san` (all demos, 8× threaded churn, bad-arg) under ASan+UBSan with exit discipline: clean = 0/1, ASan = 42, UBSan = 43 — any 42/43/signal fails. LeakSanitizer is Linux-gated (`detect_leaks=1` only on Linux; macOS aborts if requested — audit with `leaks --atExit` on the `_vg` binary instead).

## 6. TSan (`make tsan`)

`test_hardened_tsan` + `test_quarantine_tsan` under `halt_on_error=1:second_deadlock_stack=1` — races and lock-order inversions in the quarantine/pin paths would report here. Currently clean (10 + 10 checks, no warnings).

## 7. Configurations verified

| Config | Command sketch | Result |
|--------|---------------|--------|
| Debug (default) | `make test-unit` | 251 checks, 0 failed |
| Release guards-out | `make test-unit CFLAGS="… -DALLOC_DEBUG=0 …"` | 233 checks, 0 failed (found+fixed an align-overflow wrap) |
| ASan+UBSan | `make stress-san` | ALL PASSED (macOS: no LSan) |
| TSan | `make tsan` | clean |
| Flake scan | 60× (canaries+quarantine+hardened) + 300× threaded repro | 0 failures (post race-fix; was ~1/20) |

## 8. Reading failures

- `FAIL: <name>` + nonzero exit → the named `check()` failed; guard diagnostics (`[SLAB/ABA/ALLOC/CANARY GUARD]`) on stderr show which layer rejected what, with alloc site.
- Exit 42/43 from a `_san` binary → sanitizer abort (real memory/UB bug) — never expected; the stress harness fails loudly on it.
- TSan `WARNING: ThreadSanitizer` → data race or deadlock cycle; the pin/acquire protocol in [02 · Design](./02-design.md) §4.4 is the first place to look.
