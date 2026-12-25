# Features

[← Back to README](../README.md)

Complete feature inventory of the C allocator as implemented under `include/`, `src/`, `tests/`, and the `Makefile` — module map and internals live in [00 · Architecture](./00-architecture.md), and limits and non-goals collect in [10 · Known Issues](./10-known-issues.md).

## Feature inventory

| Feature | What it does | Where (file/module/entry point) |
| --- | --- | --- |
| Bump arena over mmap | Creates a contiguous arena the allocator owns; allocation bumps an offset and `arena_destroy` munmaps the region | `src/core/arena.c` — `arena_init`, `arena_destroy` |
| Bump arena over a caller buffer | Places an arena inside caller-supplied memory (aligned up internally, never unmapped) | `src/core/arena.c` — `arena_init_from_buffer` |
| Aligned bump allocation | Hands out offset+bump slices with optional alignment padding counted against capacity; exhaustion returns NULL with the offset untouched | `src/core/arena.c` — `arena_alloc`, `arena_alloc_aligned` |
| O(1) bulk reset | Frees everything in the arena with one store to the bump offset (previously returned pointers dangle by design) | `src/core/arena.c` — `arena_reset` |
| Ownership-aware arena destroy | Munmaps only when the arena owns its buffer, leaves caller buffers untouched, tolerates NULL and zeroed structs | `src/core/arena.c` — `arena_destroy` |
| `mem_malloc` on a per-thread heap | Allocates on the calling thread heap with overflow headroom guards; stamps live magic, owner generation, block generation, and allocation site | `src/core/heap_alloc.c` — `mem_malloc_dbg`, `mem_malloc` macro in `include/allocator.h` |
| Overflow-checked `mem_calloc` | Rejects `nmemb × size` overflow before multiplying, then zero-fills exactly the requested bytes | `src/core/heap_alloc.c` — `mem_calloc_dbg` |
| Guarded `mem_free` | Validates slab membership, heap generation, header magic, and canaries before freeing; NULL is a no-op and rejects log and count instead of crashing | `src/core/heap_free.c` — `mem_free_dbg` |
| `mem_realloc` with in-place and copy paths | Shrinks by splitting in place, grows into a free same-slab neighbour in place when the caller owns the heap, otherwise allocate-copies (also migrating cross-thread blocks); failure leaves the original valid | `src/core/heap_free.c` — `mem_realloc_dbg` |
| Explicit canary verification | Runs the full validation ladder under the owner lock and reports whether front and rear canaries are intact (blocks owned by other threads included) | `src/core/heap_free.c` — `mem_check_canary_dbg` |
| Per-thread statistics snapshot | Drains the quarantine first, then reports live blocks, free bytes, quarantined frees, and guard-reject counters for the calling thread | `src/core/heap_alloc.c` — `mem_heap_stats_current_thread`, `AllocStats` in `include/allocator.h` |
| Explicit quarantine drain | Applies queued cross-thread frees on demand instead of waiting for the next allocation or thread exit | `src/core/heap_alloc.c` — `mem_heap_drain_quarantine` |
| Explicit current-thread teardown | Unmaps every slab of the calling heap immediately while leaving the heap registered so later allocations still work | `src/core/heap_alloc.c` — `mem_heap_destroy_current_thread` |
| mmap slab supply | Backs each heap with anonymous mmap slabs (1 MiB default, page-rounded larger when a request needs more) and registers each slab range | `src/core/heap_slab.c` — `alloc_request_slab` |
| First-fit search with block splitting | Scans for the earliest fitting free block and splits it only when the remainder can hold a header plus one alignment quantum | `src/core/heap_alloc.c` — `mem_malloc_dbg` scan, `src/core/heap_slab.c` — `alloc_split_block` |
| Coalescing and whole-slab return | Merges freed blocks with free neighbours so no two adjacent free blocks survive, then unmaps a slab once every block in it is free (range unregistered before `munmap`) | `src/core/heap_guard.c` — `alloc_release_block_locked`, `src/core/heap_slab.c` — `alloc_unmap_slab_locked` |
| Slab-range registry with pre-dereference stray checks | Proves a pointer lies inside a registered slab by pure address-range comparison before any header is dereferenced; stray pointers are rejected and counted | `src/core/heap_slab.c` — `alloc_lookup_slab_for_payload`, `alloc_register_slab_range`, `alloc_unregister_slab_range` |
| Double-free and header-corruption detection | Distinguishes double frees (freed magic plus free flag) from corrupted headers (unexpected magic), logging once and charging a counter per reject | `src/core/heap_guard.c` — `alloc_validate_header` |
| ABA generation guards | Pins heap generations (never reused) and per-block generations re-validated at free and at quarantine drain, so stale aliases are rejected instead of freeing an innocent live block | `src/core/heap_guard.c` — `alloc_validate_header`, `src/core/heap_registry.c` — `alloc_acquire_registered_heap` |
| Front and rear canaries (debug) | Guards each payload with 16 bytes of `0xFE` on both sides, the rear canary placed at `requested_size` so even a 1-byte overflow is caught | `src/core/heap_guard.c` — `alloc_check_canaries` |
| Alloc and free poison fills (debug) | Fills fresh payloads with `0xCD` and freed spans with `0xDD`, surfacing use of uninitialized or freed memory in tests | `src/core/heap_alloc.c` — `mem_malloc_dbg`, `src/core/heap_guard.c` — `alloc_release_block_locked` |
| Allocation-site capture | The `mem_*` macros pass `__FILE__` and `__LINE__` into each call; headers store the site and guard diagnostics cite both call site and allocation site | `include/allocator.h` — `mem_malloc` and sibling macros, `src/core/alloc_internal.h` — `BlockHeader.alloc_file`, `alloc_line` |
| `ALLOC_DEBUG=0` release compile-out | Compiles canaries and poison out (16-byte canaries become 0, shrinking the layout by 32 bytes per block) while magic and generation validation remain | `include/allocator.h` and `src/core/alloc_internal.h` — `ALLOC_DEBUG`, `CANARY_SIZE` |
| Per-thread heap creation | Lazily creates one mmap'ed `ThreadHeap` object per thread on first use, memoized via `_Thread_local` plus `pthread_setspecific`, registered globally with a fresh generation | `src/core/heap_registry.c` — `alloc_current_heap` |
| Pin-based registered-heap acquire | Verifies (pointer, generation) under the registry lock, pins the heap, releases the registry lock, then takes the heap lock and re-verifies — closing the lookup-to-lock TOCTOU window | `src/core/heap_registry.c` — `alloc_acquire_registered_heap`, `alloc_release_registered_heap` |
| Cross-thread free quarantine | Enqueues remote frees on the owner heap as intrusive nodes stored in the freed payload itself (zero allocation on enqueue); the owner drains lazily on its next allocation, stats call, explicit drain, or exit | `src/core/heap_free.c` — `mem_free_dbg`, `src/core/heap_guard.c` — `alloc_drain_quarantine_locked` |
| Thread-exit destructor teardown | A `pthread_key_t` destructor (created once via `pthread_once`) marks the heap exited, drains its quarantine, unmaps fully-free slabs, and drops the owner reference | `src/core/heap_registry.c` — `thread_heap_destructor` via `pthread_key_create` |
| Refcounted heap and slab lifetime | Heap objects stay mapped until the owner reference and per-slab references drop to zero with the owner exited and no pins outstanding; exactly one thread claims teardown (`destroying` flag) and unmaps the heap object | `src/core/heap_registry.c` — `alloc_heap_release_ref_locked`, `alloc_unpin_maybe_destroy`, `src/core/heap_slab.c` — `alloc_request_slab` |
| CLI demo dispatch | Wiring-only argv dispatch to the arena, heap, and threads demos (all three by default, one by name, `--help` for usage); unknown or extra arguments exit 1, and the main heap is destroyed after dispatch | `src/main.c` — `main`, `print_usage` |
| Demo workloads | Exercises the allocator the way a program would: an arena-backed parse-tree build with bulk reset, the `mem_*` API with stats printout, and threaded churn with a hand-off block freed after its owner exits | `src/business/demo.c` — `demo_arena`, `demo_heap`, `demo_threads` |
| Build variants | Release binary plus separate, never-mixed diagnostic trees for sanitizers, Valgrind and `leaks`, perf, and ThreadSanitizer test runs | `Makefile` — `all`, `san`, `vg`, `perf-bin`, `tsan` targets |
| Unit, integration, and stress suites | Seven unit-test binaries linked against the library objects (everything except `main.c`), a shell integration suite driving the real binary, and an ASan/UBSan stress harness with 42/43 exit-code discipline | `Makefile` — `test-unit`, `test-full`, `stress-san` targets; `tests/test_arena.c` and siblings, `tests/test_allocator.sh`, `tests/stress_san.sh` |
| Test-only fault-injection helpers | Deterministically corrupts a block magic or bumps a block generation (slab-checked, stray-safe) so guard tests need no layout-dependent raw offsets | `src/core/heap_free.c` — `mem_corrupt_header_for_test`, `mem_bump_block_gen_for_test` |

## 1. Bump arena (`src/core/arena.c`)

- Two init modes share one contract: `arena_init` mmaps a capacity rounded up to `alignof(max_align_t)` and sets `owns_buffer`, while `arena_init_from_buffer` aligns the caller buffer up and subtracts the slack from the reported capacity so `capacity` always counts usable bytes from `buffer`.
- `arena_alloc` is `arena_alloc_aligned` at the default alignment; a zero or non-power-of-two alignment falls back to `alignof(max_align_t)`, alignment padding counts against capacity, a zero-size request yields NULL, and a failed request leaves `offset` untouched so the arena stays usable.
- `arena_reset` is the bulk free (one store to `offset`), and `arena_destroy` munmaps only owned buffers, zeroes the `Arena` struct, and is a harmless no-op on NULL or an already-zeroed arena.
- The arena is deliberately not thread-safe: one arena per thread or request is the intended use, exactly as stated in `include/allocator.h`.

## 2. Thread-local free-list heap (`mem_*` API)

- The `mem_malloc`, `mem_calloc`, `mem_realloc`, `mem_free`, and `mem_check_canary` macros capture `__FILE__` and `__LINE__` and forward to the `*_dbg` entry points, which stamp `alloc_file` and `alloc_line` into every live block header for guard diagnostics.
- `mem_malloc_dbg` rejects zero and oversize requests (the headroom guard covers canaries, alignment, header, and a page of slab rounding so downstream arithmetic cannot wrap), floors every span at `MIN_BLOCK_SPAN` so an intrusive quarantine node always fits the payload, and in debug builds lays both canaries and fills the payload with `POISON_ALLOC` (`0xCD`).
- `mem_calloc_dbg` overflow-checks `nmemb × size` before multiplying and zeroes exactly the requested bytes over the `mem_malloc_dbg` result.
- `mem_free_dbg` treats NULL as a no-op, runs the full validation ladder before trusting the pointer, poisons same-thread frees with `POISON_FREE` (`0xDD`) before coalescing, and never crashes on stray, double-freed, corrupted, or generation-stale pointers — each reject logs one stderr line and charges a counter.
- `mem_realloc_dbg` mirrors `realloc(3)`: NULL allocates, size 0 frees and returns NULL, allocation failure leaves the original block valid and untouched; in-place shrink splits the tail, in-place grow absorbs a free same-slab next block (same thread only), and the copy fallback copies `min(old, new)` requested bytes and migrates cross-thread blocks onto the caller's heap.
- `mem_check_canary_dbg` is safe on blocks owned by other threads, including exited owners whose slabs remain mapped, and returns 1 when canaries are intact or compiled out.
- `mem_heap_stats_current_thread` drains the quarantine first so the snapshot reflects every enqueued cross-thread free, and reports `live_blocks`, `free_bytes`, `quarantined_frees`, `double_frees_caught`, `corruptions_caught`, `overflows_caught`, `stale_gen_rejects` (heap-local plus process-global), and `stray_ptr_rejects` (process-global, since a stray pointer may have no owner heap).
- `mem_heap_drain_quarantine` applies queued remote frees immediately, while `mem_heap_destroy_current_thread` unmaps every slab of the calling heap (live blocks dangle by contract) yet leaves the heap registered so later allocations still work.

## 3. Slab engine and memory return (`src/core/heap_slab.c`)

- Each slab is one anonymous mmap region of `DEFAULT_SLAB_SIZE` (1 MiB) or the page-rounded need when larger; its first block carries a non-zero `slab_size` marker, takes one heap reference, and is entered in the global slab-range registry.
- Allocation is first-fit over the heap block list; `alloc_split_block` carves the tail only when the remainder can hold a header plus one alignment quantum (`MIN_SPLIT_PAYLOAD`), otherwise the excess rides along as internal-fragmentation slack with the rear canary still placed at `requested_size`.
- Freeing coalesces with the next block (same slab only) and then with the previous block (never across a slab start), restoring the invariant that no two adjacent free blocks survive; when a slab becomes entirely free it is unlinked and unmapped after its exact-triple `(base, heap, generation)` range entry is removed and before `munmap` releases the address.
- Registry nodes are mmap'ed pages (never carved from the tracked heap), so bookkeeping cannot recurse into the allocator it guards; if a node mmap fails the slab stays usable and its blocks degrade to counted stray rejects on guarded paths, as recorded in [10 · Known Issues](./10-known-issues.md).
- `alloc_lookup_slab_for_payload` is the first line of defence: underflow-checked, registry-scanned by pure address comparison, and only then is the would-be header address handed back for dereferencing.

## 4. Guards and debug hardening (`src/core/heap_guard.c`)

- Every guarded entry point (`mem_free_dbg`, `mem_realloc_dbg`, `mem_check_canary_dbg`) climbs the same cheapest-first ladder: slab membership, heap registration and generation, header magic and block generation, then canaries.
- `alloc_validate_header` separates the failure classes by the magic tag (`MAGIC_LIVE` `0xA110CA7E` versus `MAGIC_FREED` `0xDEADBEEF`): freed-magic-plus-free-flag is a double free, any other unexpected magic is header corruption, and owner or generation mismatch is an ABA reject — each charges its own counter and logs once with the allocation site.
- Canaries are 16 bytes of `0xFE` per side in debug builds (`CANARY_SIZE` 16 with `ALLOC_DEBUG=1`, 0 with `ALLOC_DEBUG=0`); the rear canary sits at `payload + requested_size`, so a single-byte overflow past the last user byte is caught, and rear-canary bounds outside the span count as an overflow breach.
- A canary breach detected by `mem_free` or `mem_realloc` is logged and counted, then the operation proceeds — returning the block is safer than leaking it into a corrupt list, a trade-off recorded in [10 · Known Issues](./10-known-issues.md).
- Debug poison fills (`0xCD` on allocation, `0xDD` on free) and both canaries compile out under `-DALLOC_DEBUG=0` for release builds, while the magic and generation checks in `alloc_validate_header` remain active in every build flavour.
- Guard diagnostics use four stderr tags — `[SLAB GUARD]`, `[ABA GUARD]`, `[ALLOC GUARD]`, and `[CANARY GUARD]` — and every reject is a counter visible through `AllocStats`, never a crash, panic, or abort on user input.

## 5. Concurrency, quarantine, and lifecycle (`src/core/heap_registry.c`)

- The common allocation path touches only the caller's own heap (one uncontended mutex, no global lock); the global registry lock is taken only to create a heap, register or unregister a slab, or acquire another thread's heap.
- Heap objects are mmap'ed pages rather than `_Thread_local` structs so they outlive their threads: `refcount` starts at 1 (the owner) and gains 1 per live slab, and the object is unmapped only at refcount 0 with the owner exited and no outstanding pins, claimed by exactly one thread via the `destroying` flag.
- `alloc_acquire_registered_heap` closes the lookup-to-lock race in three steps — verify (pointer, generation) and pin under `g_registry_lock`, release that lock, then take `heap->lock` and re-verify — so the registry lock is never held while waiting on a heap lock.
- A cross-thread free resolves the owner from the slab registry (never by dereferencing untrusted memory), pins and locks the owner heap, validates, and enqueues an intrusive `RemoteFreeNode` in the freed payload's own bytes; the block stays live until the owner drains the queue (next allocation, stats call, explicit drain, or exit), and an already-exited owner drains immediately and drops its references.
- Drain re-validates each queued entry (magic, liveness, owner, heap generation, and the enqueued block-generation snapshot) before poisoning, coalescing, and possibly unmapping, so a block reused meanwhile is discarded as stale rather than freed under its new owner.
- Thread exit runs the `pthread_key_t` destructor created once via `pthread_once`: it marks the heap exited, drains the quarantine, unmaps fully-free slabs (slabs holding live blocks stay mapped and refcounted for late remote frees), and drops the owner reference.

## 6. CLI, demos, build, and tests

- `src/main.c` is wiring only: no argument runs all three demos and then destroys the main heap, `arena`, `heap`, and `threads` select one demo, `--help` and `-h` print usage and exit successfully, and unknown or extra arguments print an `Error:` line plus usage and exit 1.
- `demo_arena` builds a linked chain with an arena string pool in a 64 KiB arena, resets it wholesale, and shows reuse from offset 0; `demo_heap` exercises malloc, calloc, realloc, free, and a canary check, then prints `AllocStats`; `demo_threads` runs four workers churning their own heaps and frees one worker's hand-off block after that owner has exited, through the quarantine path.
- `make` alone builds `build/allocator` warning-free under `-std=c23 -O2 -Wall -Wextra -Wpedantic` with only POSIX and pthread dependencies, and `-DALLOC_DEBUG=0` may be added for release builds as documented in the header.
- Diagnostic variants live in separate object trees so flags never cross-contaminate: `make san` builds ASan+UBSan `build/allocator_san`, `make vg` builds the clean `build/allocator_vg` for Valgrind or `leaks`, `make perf-bin` builds `build/allocator_perf`, and `make tsan` builds and runs the hardened and quarantine suites under ThreadSanitizer.
- `make test-unit` runs seven binaries (`test_arena`, `test_heap`, `test_hardened`, `test_canaries`, `test_quarantine`, `test_aba_generations`, `test_slab_guard`) linked against everything except `main.c`; `make test` is the quick all-demos smoke run; `make test-full` drives `tests/test_allocator.sh` (demo markers, bad-argument exits, byte-identical repeated output, five consecutive threaded runs); and `make stress-san` runs `tests/stress_san.sh` under ASan+UBSan with the 42/43 exit-code discipline separating clean runs from sanitizer aborts.
- The test-only helpers `mem_corrupt_header_for_test` and `mem_bump_block_gen_for_test` go through the slab lookup themselves, so deterministically tripping the corruption and ABA guards never depends on raw offsets from the payload pointer.

## 7. Main flow

A run starts at the wiring-only dispatcher, branches into the arena path or the guarded heap paths, and every heap free, realloc, and canary check climbs the same validation ladder before acting.

```mermaid
flowchart TD
    A["main.c parses argv and dispatches"] --> B{"Selected demo"}
    B -->|"arena"| C["demo_arena in src/business/demo.c"]
    B -->|"heap"| D["demo_heap in src/business/demo.c"]
    B -->|"threads"| E["demo_threads in src/business/demo.c"]
    C --> F["arena_init or arena_init_from_buffer"]
    F --> G["arena_alloc / arena_alloc_aligned bump"]
    G --> H["arena_reset or arena_destroy"]
    D --> I["mem_malloc / mem_calloc on caller heap"]
    E --> I
    I --> J["alloc_current_heap lazy per-thread heap"]
    J --> K["drain quarantine then first-fit scan"]
    K --> L{"Free block fits?"}
    L -->|"no"| M["alloc_request_slab mmap slab"]
    L -->|"yes"| N["alloc_split_block"]
    M --> N
    N --> O["stamp magic, generations, site; canaries and poison in debug"]
    O --> P["return payload"]
    P --> Q{"mem_free, mem_realloc or mem_check_canary"}
    Q --> R["alloc_lookup_slab_for_payload pre-deref check"]
    R --> S{"Inside a registered slab?"}
    S -->|"no"| T["stray reject, log and count"]
    S -->|"yes"| U["alloc_acquire_registered_heap pin and lock"]
    U --> V["alloc_validate_header and alloc_check_canaries"]
    V --> W{"Owner is caller and alive?"}
    W -->|"yes"| X["release, coalesce, unmap slab if fully free"]
    W -->|"no"| Y["enqueue RemoteFreeNode on owner quarantine"]
    Y --> Z["owner drains on alloc, stats, explicit drain or exit"]
    Z --> X
```

## 8. Limits and non-goals

The authoritative list lives in [10 · Known Issues](./10-known-issues.md) (reproduced races and fixes, deliberate deviations, platform quirks, accepted trade-offs, and the platform matrix); the standing limits are:

- The `mem_*` API is deliberately not `malloc` interposition — callers opt in by name, avoiding the init-order and recursion hazards of replacing libc malloc process-wide.
- Allocation search is first-fit O(n) with no segregated size classes, and the slab registry is scanned linearly under `g_registry_lock` on guarded paths.
- If registering a slab-range node fails, the slab stays usable but its blocks stray-reject on guarded paths (a counted, safe degradation).
- `mem_realloc` never grows a cross-thread block in place; such blocks migrate to the caller's heap by allocate-copy-free.
- `mem_heap_destroy_current_thread()` dangles live blocks by contract (explicit teardown only); the thread-exit teardown never does.
- A canary breach found during free is logged and counted, then the free proceeds rather than leaking the block.
- The arena is single-threaded by contract (one arena per thread or request), and Windows native builds are unsupported because the engine relies on POSIX `mmap` and `pthread_once`; see the platform matrix in [10 · Known Issues](./10-known-issues.md).
