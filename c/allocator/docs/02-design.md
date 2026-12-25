# Allocator design: arena + thread-local free-list heap

[← Back to README](../README.md)

The concrete design: two engines, their invariants, and the hardening layers (canaries, quarantine, generations, slab registry, pinning) that turn a textbook free list into something safe to free *wrong* pointers into. Step-by-step operation lives in [03 · Algorithm Walkthrough](./03-algorithm-walkthrough.md); this page is the *why* and the *what-must-always-hold*.

---

## 1. Layer summary

| Layer | Responsibility | Metadata cost | Free semantics |
|-------|----------------|---------------|----------------|
| Arena | scratch buffers, ASTs, per-request state | 1 slab header total | bulk `arena_reset()` / `arena_destroy()` |
| Block heap | long-lived, out-of-order objects | `BlockHeader` per block (+64 B struct, aligned) + 32 B canaries (debug) | `mem_free()` with coalescing; whole-slab `munmap` when empty |

Both sit on `mmap` slabs; the arena is either `mmap`-owned or carved from a caller buffer (destroy never `munmap`s user memory).

## 2. Block layout

```text
slab base (page-aligned)
┌───────────────┬────────────┬──────────────────┬────────────┬────────┐
│ BlockHeader   │ front      │ payload          │ rear       │ slack  │
│ (HEADER_SIZE) │ canary 16B │ requested_size B │ canary 16B │        │
└───────────────┴────────────┴──────────────────┴────────────┴────────┘
                              ▲ rear canary sits at
                                payload + requested_size (exact)
```

- `BlockHeader.size` = total span after the header (canaries + payload + slack). Split/coalesce arithmetic uses only `size`, so it stays uniform whether canaries exist (debug) or not (release, `CANARY_SIZE == 0` shrinks every span by 32 B automatically).
- `BlockHeader.requested_size` = exact caller bytes. Placing the rear canary at `payload + requested_size` (not at the aligned span end) catches even a 1-byte overflow — the slack after it is checked by nothing and writable by nobody sane.
- Header fields: `size`, `requested_size`, `is_free`, `slab_size` (non-zero only on a slab's first block — the marker every slab-walk keys on), `next`/`prev`, `owner_heap` + `owner_heap_gen`, `block_gen`, `magic`, `alloc_file`/`alloc_line`.

## 3. Arena design

`Arena { buffer, capacity, offset, owns_buffer }`. Allocation aligns the bump cursor up, checks `padding + size` against remaining capacity with underflow-safe comparisons (`offset ≤ capacity` is invariant), and advances. Failure leaves `offset` untouched — the arena stays usable. `arena_init_from_buffer` aligns the caller's pointer up and subtracts the slack from reported capacity, so `capacity` always counts usable bytes from `buffer`.

Arenas are single-threaded by design (one per thread/request); no locks, no headers, no per-object free. The demo builds a linked parse tree in one arena and frees it with a single store to `offset = 0`.

## 4. Thread-local heap design

### 4.1 Why per-thread

A single global free list serializes every allocation behind one mutex — the classic allocator contention point. Per-thread heaps make the common path lock-local: `mem_malloc` touches only the caller's heap (one uncontended mutex). Cross-thread frees are the rare path and take the quarantine route (§6).

### 4.2 Why heap objects are mmap'ed

A `_Thread_local ThreadHeap` struct dies with its thread — but a block allocated on thread A may be freed by thread B *after A exits*. Anything B dereferences must outlive A. So each `ThreadHeap` lives on its own mmap'ed page, registered in a global list, refcounted (1 owner + 1 per live slab + pins). The `_Thread_local` variable holds only a *pointer* to it.

### 4.3 Generations (ABA protection)

Pointers get recycled: a slab address freed today is a different slab tomorrow; a heap page freed is a new heap tomorrow. Comparing raw pointers cannot distinguish incarnations — the classic ABA problem. Two monotonic counters close it:

- `heap_gen` — from a global atomic, stamped into every `BlockHeader` and `SlabRange` at creation. Never reused.
- `block_gen` — per-heap counter stamped at each allocation, zeroed on free, snapshotted into quarantine nodes at enqueue.

Validation always compares the *pair* (pointer, generation) under the registry lock. A stale pair is rejected and counted, never trusted.

### 4.4 Pinning (safe acquire)

`alloc_acquire_registered_heap()` must lock a heap whose validity was just proven — but between proof and lock, the heap could be torn down and its page unmapped. The pin closes the gap: registration check and `pin_refs++` happen atomically under `g_registry_lock`; teardown requires `pin_refs == 0`. The registry lock is released *before* taking `heap->lock`, so no path holds registry→heap while another holds heap→registry (slab unregister). Teardown is single-winner via the `destroying` flag claimed under `heap->lock`.

```mermaid
sequenceDiagram
    participant T as freeing thread
    participant R as g_registry_lock
    participant H as owner ThreadHeap
    T->>R: lock; verify (heap, gen)
    T->>R: pin_refs++ (atomic, under R)
    T->>R: unlock
    T->>H: lock heap->lock
    T->>H: re-verify gen && !destroying
    Note over T,H: work (validate, enqueue/release)
    T->>H: unlock; pin_refs--
    H->>H: if last pin && exited && empty:<br/>claim destroying, unlink, munmap
```

## 5. Slab-range registry (pre-dereference membership)

`mem_free(wild_ptr)` must not crash — but deciding "wild" by reading the would-be header is itself a dereference of untrusted memory. Every live slab registers `[base, end)` + owner + generation in a global list (nodes are mmap'ed pages so bookkeeping never recurses into the tracked heap). `alloc_lookup_slab_for_payload()` computes the would-be header address (underflow-checked), then range-checks it under `g_registry_lock` — pure arithmetic, zero dereferences. Only a proven in-slab pointer proceeds to header reads.

Unregister matches the **exact (base, heap, generation) triple** and runs **before** `munmap`. This ordering was a real reproduced race: munmap-first + unregister-by-base could delete a *new* slab's entry (registered at the recycled address during the window) and orphan the stale entry, misrouting later frees. See [10 · Known Issues](./10-known-issues.md) for the full story.

## 6. Cross-thread quarantine

Freeing a block whose owner is another thread — possibly exited — cannot safely mutate the owner's lists under the *caller's* lock discipline, and the owner object may already be gone. Instead:

1. Validate (slab registry → heap pin → header → canaries).
2. If owner ≠ caller (or owner exited): write a `RemoteFreeNode` into the payload's own first bytes (`requested_size ≥ node` holds because every live span fits it — see §10 caveats) and push it on `owner->remote_free_head` under the owner's lock.
3. If the owner already exited, drain immediately (the block returns to its refcounted slab; last release unmaps slab + heap).
4. If alive, the owner drains lazily: next `mem_malloc`, stats call, explicit `mem_heap_drain_quarantine()`, or thread exit.

Drain re-validates every entry (magic LIVE, owner identity, heap gen, block-gen snapshot) before poison/coalesce/release — a stale entry (slot reused meanwhile) is discarded and counted, never freed under its new owner.

## 7. Debug guards (ALLOC_DEBUG, default on)

| Guard | Mechanism | Catches |
|-------|-----------|---------|
| Magic tags | `0xA110CA7E` live / `0xDEADBEEF` freed in header | double free, header overwrite |
| Front canary | 16 × `0xFE` before payload | underflow writes |
| Rear canary | 16 × `0xFE` after `requested_size` bytes | 1-byte+ overflows |
| Poison-alloc | payload filled `0xCD` at malloc | uninitialized reads |
| Poison-free | span filled `0xDD` at free | use-after-free reads/writes (partial) |
| Alloc site | `alloc_file`/`alloc_line` via macros | triage: every guard message names the allocation site |

Checks run on every guarded entry (`mem_free`, `mem_realloc`, `mem_check_canary`) under the owner's lock. A canary breach is counted and logged; `mem_free` still proceeds (the block is being returned anyway — corrupting the heap further would be worse).

Release builds (`-DALLOC_DEBUG=0`) compile canaries and poison out (smaller headers, faster hot path); magic/generation/slab guards stay (they are structural, not debug-only).

## 8. Thread-exit lifecycle

```mermaid
flowchart TD
    A["thread calls mem_* first time"] --> B["alloc_current_heap:<br/>mmap page, gen stamp,<br/>registry link, setspecific"]
    B --> C["allocations on own slabs"]
    C --> D{"thread exits"}
    D --> E["pthread_key destructor:<br/>acquire + exited=1"]
    E --> F["drain quarantine"]
    F --> G["unmap fully-free slabs<br/>(live slabs stay, refcounted)"]
    G --> H["drop owner ref; unpin"]
    H --> I{"refcount==0 && pins==0?"}
    I -->|yes| J["unlink registry, munmap heap page"]
    I -->|no| K["late remote frees drain/release<br/>last release tears down"]
```

## 9. Invariants (recap — enforced by construction + tests)

1. Payload alignment (`ALIGNMENT`) for every allocation path.
2. `size` = span; `requested_size` = exact request; rear canary at `payload + requested_size`.
3. Post-free: no two adjacent free blocks; slab starts never merged.
4. Slab mapped ⟺ range entry exists; unregister exact + before munmap.
5. Heap unmapped only at refcount 0 ∧ pins 0 ∧ exited, single-winner.
6. Quarantine entries re-validated (incl. generation snapshot) at drain.
7. Generations monotonic, never reused.
8. Rejects are counted + logged; heap structure untouched on reject.

## 10. Trade-offs accepted

- **First-fit O(n)** scan (bounded by slab count × blocks). Bins are the production answer; simplicity wins here.
- **Linear slab-registry scan** under `g_registry_lock` on guarded paths only. Interval tree if slab counts grow.
- **Intrusive quarantine node fit is floored, not assumed**: every block span is at least `MIN_BLOCK_SPAN` (node size rounded to alignment, static-asserted ≤ one page), so writing the 24-byte node at enqueue never crosses into the next block's header — in release builds too, where a 1-byte request would otherwise span only one alignment quantum.
- **`mem_heap_destroy_current_thread()`** makes live blocks dangle by design (explicit teardown contract); thread-exit teardown never unmaps slabs holding live blocks.
