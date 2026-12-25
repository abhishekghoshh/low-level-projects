# Architecture (comprehensive)

[← Back to README](../README.md)

Custom C23 memory allocator with two engines over OS virtual memory (`mmap` slabs): a **bump arena** for bulk-lifetime scratch allocation and a **thread-local free-list heap** (`mem_*` API) for general malloc/calloc/realloc/free semantics. The heap is hardened beyond the textbook design: per-thread heaps, front/rear canaries, magic-tagged headers, a cross-thread free quarantine with generation-based ABA protection, and a slab-membership registry that rejects stray pointers before any header is dereferenced. Theory: [01 · Theory](./01-theory.md); design detail: [02 · Design](./02-design.md); step-by-step mechanics: [03 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).

---

## 1. Why two allocators, in one paragraph

Objects in a program do not share one lifetime. Per-request buffers, parse trees, and ASTs die together — freeing them one by one is wasted work, and a bump pointer (`offset += size`) makes both allocation and freeing O(1) with zero per-object metadata. Long-lived objects with arbitrary, interleaved lifetimes need the opposite: a free list that can carve, reuse, and merge individual blocks. A serious allocator offers both, chosen per call site: arena where lifetimes are uniform, free list where they are not. Both engines here sit on `mmap` slabs (1 MiB default), so memory returns to the OS in bulk when a slab empties instead of lingering in a heap break.

## 2. System overview

`src/main.c` is argv dispatch only. The reusable engine lives in `src/core/` (arena + five heap modules behind one internal header); demo workloads live in `src/business/`; the public contract is the single header `include/allocator.h`. Unit tests link everything except `main.c` (`LIB_OBJS` parity), so every core module is testable in isolation.

```mermaid
flowchart TB
    subgraph CLI["src/main.c — wiring only"]
        M["argv parse · dispatch<br/>arena / heap / threads"]
    end
    subgraph BIZ["src/business/ — demo workloads"]
        D["demo.c<br/>arena parse-tree · heap stats · thread churn"]
    end
    subgraph CORE["src/core/ — allocator engine"]
        AR["arena.c<br/>bump arena"]
        REG["heap_registry.c<br/>global registries<br/>thread heaps · pthread_key"]
        SLB["heap_slab.c<br/>mmap slabs · split/coalesce<br/>slab-range registry"]
        GRD["heap_guard.c<br/>magic/canary/ABA validation<br/>quarantine drain"]
        ALC["heap_alloc.c<br/>mem_malloc/calloc · stats"]
        FRE["heap_free.c<br/>mem_free/realloc · canary check"]
    end
    M --> D
    D --> AR
    D --> ALC
    D --> FRE
    ALC --> REG
    ALC --> SLB
    FRE --> REG
    FRE --> GRD
    FRE --> SLB
    GRD --> SLB
    SLB --> REG
```

## 3. Module map

| Module | Owns | Key entry points |
|--------|------|------------------|
| CLI | `src/main.c` | argv dispatch to demos; **no** allocator logic |
| Demos | `src/business/demo.{h,c}` | `demo_arena`, `demo_heap`, `demo_threads` — the "business" segment: how a real program uses the core |
| Arena | `src/core/arena.c` | `arena_init`, `arena_init_from_buffer`, `arena_alloc(_aligned)`, `arena_reset`, `arena_destroy` |
| Registry | `src/core/heap_registry.c` | global heap registry + slab-range list heads; `alloc_current_heap` (per-thread heap creation), `alloc_acquire_registered_heap` (ABA-guarded pin+lock), pin/release + single-winner teardown, `pthread_key_t` destructor |
| Slabs | `src/core/heap_slab.c` | `alloc_request_slab` (mmap 1 MiB), `alloc_split_block`, slab-range register/unregister (exact triple), `alloc_lookup_slab_for_payload` (pre-deref membership), `alloc_unmap_slab_locked`, `alloc_destroy_heap_slabs_locked`, `alloc_release_free_slabs_locked` |
| Guards | `src/core/heap_guard.c` | `alloc_validate_header` (double-free/corruption/ABA), `alloc_check_canaries`, `alloc_release_block_locked` (poison+coalesce+maybe-unmap), `alloc_drain_quarantine_locked` |
| Alloc | `src/core/heap_alloc.c` | `mem_malloc_dbg`, `mem_calloc_dbg`, `mem_heap_drain_quarantine`, `mem_heap_destroy_current_thread`, `mem_heap_stats_current_thread` |
| Free | `src/core/heap_free.c` | `mem_free_dbg`, `mem_realloc_dbg` (in-place shrink/grow, copy fallback), `mem_check_canary_dbg`, test helpers `mem_corrupt_header_for_test` / `mem_bump_block_gen_for_test` |
| Contract | `include/allocator.h` | `Arena`, `AllocStats`, mem_* prototypes, `mem_malloc` etc. macros capturing `__FILE__`/`__LINE__` |
| Internals | `src/core/alloc_internal.h` | `BlockHeader`, `ThreadHeap`, `SlabRange`, `RemoteFreeNode`, constants (alignment, canaries, magics, poisons), cross-module prototypes, locking discipline |

Shared layout constants live in `alloc_internal.h`: `ALIGNMENT` (= `alignof(max_align_t)`), `DEFAULT_SLAB_SIZE` (1 MiB), `PAGE_SIZE` (4096), `HEADER_SIZE` (aligned `sizeof(BlockHeader)`), magic tags (`0xA110CA7E` live / `0xDEADBEEF` freed), poison bytes (`0xCD` alloc / `0xDD` free), and canary geometry (`CANARY_SIZE` 16 B debug / 0 B release, byte `0xFE`).

## 4. Data structures

```mermaid
flowchart LR
    subgraph TH["ThreadHeap (per thread, mmap'ed page)"]
        H["lock · head · remote_free_head<br/>heap_gen · next_block_gen<br/>counters · refcount · pin_refs<br/>exited · destroying"]
    end
    subgraph SLAB["Slab (1 MiB mmap)"]
        B1["BlockHeader<br/>slab_size≠0"]
        B2["BlockHeader"]
        B3["BlockHeader"]
        B1 -.-> B2 -.-> B3
    end
    subgraph REG["Global registries (g_registry_lock)"]
        HL["heap registry list"]
        SR["slab-range list<br/>[base,end) + owner + gen"]
    end
    H -->|"head"| B1
    TH -.-> HL
    SLAB -.-> SR
```

- **`BlockHeader`** — per-block metadata in the slab: `[header][front canary][payload][rear canary][slack]`. `size` is the whole span after the header (uniform split/coalesce arithmetic); `requested_size` is the exact caller request (places the rear canary immediately after the last user byte).
- **`ThreadHeap`** — per-thread state living on its own mmap'ed page so it can **outlive its thread** (refcounted): a plain `_Thread_local` struct would vanish at thread exit while remote blocks still reference it. `refcount` = 1 (owner) + 1 per live slab; `pin_refs` (atomic) counts in-flight `acquire` users; `heap_gen`/`next_block_gen` are the ABA generation sources.
- **`SlabRange`** — `[base, end)` + owner heap + generation for every live slab, in a global list of mmap'ed nodes. Lets `alloc_lookup_slab_for_payload()` prove membership by pure address comparison before touching any header.
- **`RemoteFreeNode`** — intrusive quarantine entry stored in the freed payload's own bytes: `{hdr, block_gen, next}`. Enqueueing needs zero allocation and cannot recurse into the allocator.

## 5. Concurrency model

- **Per-thread heaps.** The common path (`mem_malloc_dbg` on the allocating thread) touches only the caller's heap: one uncontended mutex, no global lock. `alloc_current_heap()` memoizes via a `_Thread_local` pointer plus `pthread_setspecific`.
- **Cross-thread free.** `mem_free_dbg` resolves the owner heap from the slab registry (never by dereferencing untrusted memory), pins + locks it, validates, and enqueues the block on the owner's quarantine list. The owner drains lazily (next alloc / stats / explicit drain / exit). If the owner already exited, the free drains immediately and drops refs — the last release unmaps the heap object.
- **Pinning (ABA-safe acquire).** `alloc_acquire_registered_heap()`: verify (pointer, generation) under `g_registry_lock` → `pin_refs++` → release registry lock → take `heap->lock` → re-verify. The pin keeps the heap mapped across the gap; the `destroying` flag + single-winner teardown (`maybe_destroy_heap_locked`) guarantee exactly one thread unmaps a heap object. The registry lock is never held while waiting on a heap lock, so the brief registry-under-heap-lock in slab unregister cannot cycle.
- **Thread exit.** A `pthread_key_t` destructor (created once via `pthread_once`) marks the heap exited, drains its quarantine, unmaps fully-free slabs (live slabs stay mapped, refcounted, for late remote frees), and drops the owner reference.

## 6. Error taxonomy

Every failure is a *value*, never a crash/panic/abort on user input. Guard rejects log one stderr line (`[ALLOC GUARD]`, `[CANARY GUARD]`, `[ABA GUARD]`, `[SLAB GUARD]`) and bump a counter in `AllocStats`.

| Condition | Surface | Counted as |
|-----------|---------|------------|
| mmap failure / oversize request | `NULL` return | — |
| `calloc` nmemb×size overflow | `NULL` | — |
| Double free (magic FREED + is_free) | reject + log | `double_frees_caught` |
| Header magic garbage | reject + log | `corruptions_caught` |
| Front/rear canary breach | reject + log (free proceeds) | `overflows_caught` |
| Stale heap/block generation (ABA) | reject + log | `stale_gen_rejects` (+ global) |
| Stray/wild/stack pointer | reject pre-dereference + log | `stray_ptr_rejects` (global) |
| Remote free queued | deferred via quarantine | `quarantined_frees` |
| Arena exhaustion | `NULL`, offset untouched | — |

`mem_realloc_dbg` mirrors `realloc(3)`: on allocation failure the original block stays valid and untouched.

## 7. Key invariants

1. Every payload starts `ALIGNMENT`-aligned (mmap page base + aligned header + canary multiple of alignment).
2. `BlockHeader.size` counts the whole span after the header; `requested_size` is the exact user request (rear canary position).
3. No two adjacent free blocks survive a free (coalescing invariant); slab-start blocks (`slab_size ≠ 0`) are never coalesced away.
4. A slab is mapped iff its range entry exists (unregister-before- munmap with exact-triple match) — lookup answers are never stale.
5. A heap object is unmapped only at refcount 0 **and** pin_refs 0 **and** owner exited, claimed by exactly one thread.
6. Quarantined blocks stay `MAGIC_LIVE` until drained; the drain re-validates the enqueued generation snapshot before releasing.
7. Generations are monotonic and never reused (atomic heap counter; per-heap block counter), closing the ABA window.

## 8. Design decisions (and where to read more)

| Decision | Why | Detail |
|----------|-----|--------|
| `mmap` slabs, not `sbrk` | per-thread regions, no heap-break contention, bulk `munmap` return | [01 · Theory](./01-theory.md) |
| First-fit search | simple, good locality for small blocks; O(n) worst case accepted | [02 · Design](./02-design.md) |
| Split threshold = header+quantum | avoids unusable slivers as blocks | [03 · Walkthrough](./03-algorithm-walkthrough.md) |
| Canaries only count rear at `requested_size` | catches 1-byte overflows, not just span overflows | [02 · Design](./02-design.md) |
| Intrusive quarantine nodes | enqueueing must not allocate (recursion + failure) | [02 · Design](./02-design.md) |
| Heap objects mmap'ed, not `_Thread_local` | must outlive thread for refcounted late frees | [02 · Design](./02-design.md) |
| Exact-triple slab unregister, before munmap | reproduced address-recycling race; first-match-by-base was wrong | [10 · Known Issues](./10-known-issues.md) |
| Pin-based acquire | closes lookup→lock TOCTOU without holding registry lock across heap lock | [10 · Known Issues](./10-known-issues.md) |
| `mem_*` names, macros for file/line | no `malloc` interposition (fragile: init order, recursion) | [10 · Known Issues](./10-known-issues.md) |

## 9. Build variants

Three diagnostic binaries in separate object trees (never mixed): `build/allocator_san` (ASan+UBSan), `build/allocator_vg` (clean, for Valgrind/`leaks`), `build/allocator_perf` (release + symbols), plus TSan binaries `build/test_{hardened,quarantine}_tsan`. Release users may compile debug guards out with `-DALLOC_DEBUG=0` (smaller headers, no canaries/poison; see [05 · Compilation](./05-compilation-and-execution.md)).

```mermaid
flowchart LR
    SRC["src/core + src/business + src/main.c"]
    SRC -->|"make"| REL["build/allocator<br/>-O2 release"]
    SRC -->|"make san"| SAN["build/allocator_san<br/>ASan+UBSan · exit 42/43"]
    SRC -->|"make vg"| VG["build/allocator_vg<br/>clean · Valgrind/leaks"]
    SRC -->|"make perf-bin"| PERF["build/allocator_perf<br/>-O2 -g · perf"]
    SRC -->|"make tsan"| TSAN["build/test_*_tsan<br/>ThreadSanitizer"]
```
