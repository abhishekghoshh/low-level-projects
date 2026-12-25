# Known issues

[← Back to README](../README.md)

Platform quirks, reproduced bugs (with fixes), deliberate deviations from the supplied design snippets, and accepted trade-offs. Read the race entries before touching `heap_slab.c`/`heap_registry.c`.

---

## 1. Reproduced races (fixed — do not regress)

### 1.1 Slab-range unregister window (address recycling)

**Symptom:** flaky `Stale heap generation` / `Block generation mismatch` rejects and `canary=0` in threaded tests (~1 in 20 runs). **Cause:** `alloc_unmap_slab_locked` did `munmap` *then* unregister-by-base-address. In the window, another thread mmap'ed a new slab at the recycled address and registered its node; the first thread's unregister-by-base then deleted the *new* entry and orphaned its own stale entry. Later lookups misrouted to a dead heap. **Fix:** exact-triple matching `(base, heap, gen)` + unregister *before* munmap (`heap_slab.c`). Verified: 300/300 + 60× suite scans clean (was ~1/20).

### 1.2 Registry→heap lock-order inversion

**Symptom:** latent AB-BA deadlock (never observed firing, TSan `second_deadlock_stack` bait). **Cause:** acquire held `g_registry_lock` while taking `heap->lock`; slab unregister took `g_registry_lock` under `heap->lock`. **Fix:** pin-based acquire — verify+pin under registry lock, release it, then lock the heap; single-winner teardown via the `destroying` flag (`heap_registry.c`). TSan clean after the fix.

### 1.3 Release-build align overflow (`ALLOC_DEBUG=0`)

**Symptom:** `mem_malloc(SIZE_MAX-8)` returned a pointer into a tiny bogus slab (test_heap: 2 failures, release only). **Cause:** with canaries compiled out, the old guard `size > SIZE_MAX − 2·CANARY − ALIGNMENT` admitted near-SIZE_MAX sizes whose `HEADER_SIZE + min_span` page-rounding wrapped in `request_slab`. **Fix:** full headroom guard (canaries + alignment + header + page) at malloc/realloc entry + belt-and-braces check in `alloc_request_slab`. Both configs now pass (251 / 233 checks).

### 1.4 Makefile: make-3.81 multi-target dir rules + swapped prereqs

**Symptoms:** `make san vg` in one invocation failed at `build/vg/core/*.o` (no such directory). **Causes:** (a) Apple GNU make 3.81 runs a multi-target rule's recipe once and marks the rest "made" — directories never created; (b) two pattern rules had `| $(VG_DIR)`/`| $(PERF_DIR)` instead of `| …/core`. **Fix:** per-directory rules with order-only parents + corrected prereqs. Note http11_server's Makefile uses the combined-rule idiom and can hit (a) on first combined `make san vg …` on macOS — worth a future fix there (out of scope here).

## 2. Deliberate deviations from the supplied snippets

The task text evolved through five design iterations; where its test/design snippets were flawed, this implementation records the correction instead of copying the flaw:

| Supplied snippet | Flaw | Shipped behavior |
|------------------|------|------------------|
| `test_hardened`: read `p[0]` after `mem_free(p)` | freeing the last block unmaps the slab → fault | sentinel-pinned slab; freed-poison read is safe |
| `test_aba`: bump gen then same-thread free, expect reject | validate only needs `block_gen ≠ 0` same-thread; mismatch only shows against the queued snapshot | true stale-drain scenario via quarantine (test_aba_generations) |
| `test_canaries`/hardened raw offset corruption (`memset(q-8)`) | layout-dependent, brittle | `mem_corrupt_header_for_test()` helper (slab-checked) |
| `heap_release`/`drain` reading queue nodes after possible unmap | safe only via live-block invariant | preserved + documented (§03 walkthrough) |
| ThreadHeap as `_Thread_local` struct (iteration 2) | vanishes at thread exit; remote blocks dangle | mmap'ed refcounted objects (§02.4.2) |
| `mem_heap_block_count` / `mem_heap_free_bytes` globals | incompatible with per-thread heaps | per-thread `AllocStats` snapshot |

## 3. Platform quirks

- **macOS `MAP_ANON`**: spelled `MAP_ANON` behind `__DARWIN_C_SOURCE`; aliased in `alloc_internal.h` under `__APPLE__`. Linux/glibc unaffected.
- **macOS make 3.81**: see §1.4. Also `leaks --atExit` is the leak tool on macOS (Valgrind unavailable); LeakSanitizer must never be requested there (ASan aborts).
- **`alignof(max_align_t)` is 8 on this macOS/clang** (16 on Linux/glibc): tests avoid ABI-sized assumptions.
- **Valgrind not run**: unavailable on the authoring host; the clean (`_vg`) binary is built and suite-verified, memcheck pending CI.

## 4. Accepted trade-offs / non-goals

- **First-fit O(n)** scan; no segregated bins (documented growth path).
- **Linear slab-registry scan** under `g_registry_lock` on guarded paths (free/realloc/canary). Interval tree if slab counts explode.
- **Silent register failure**: if a SlabRange node mmap fails, the slab stays usable but its blocks stray-reject on guarded paths (safe degradation, counted). Node mmaps are 1 page; failure implies address-space exhaustion where allocs fail anyway.
- **`mem_*` is not `malloc` interposition**: deliberate (init-order and recursion hazards of replacing libc malloc). Opt-in naming.
- **No realloc in-place growth for cross-thread blocks**: alloc-copy migrates to the caller's heap (correct locality, one copy).
- **`mem_heap_destroy_current_thread()` dangles live blocks** by contract (explicit teardown); thread-exit teardown never does.
- **Canary checks at free proceed after logging** a breach (returning the block is safer than leaking it into a corrupt list).

## 5. Platform matrix

| Platform | Status |
|----------|--------|
| macOS (Apple clang, arm64) | built + full ladder green (ASan/UBSan/TSan manual runs; Valgrind n/a) |
| Linux glibc (gcc/clang) | expected identical (same syscalls); LSan enabled there |
| Linux musl (Alpine) | expected fine (`-pthread` accepted); untested here |
| Windows native | unsupported (POSIX `mmap`/`pthread_once`); MSYS2 POSIX layer or `VirtualAlloc` backend would be needed |
