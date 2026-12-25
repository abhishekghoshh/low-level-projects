# Theory: memory concepts behind the allocator

[← Back to README](../README.md)

This page explains the operating-systems and allocator concepts the implementation in `../src/` is built on: virtual memory and backing pages, alignment, internal vs external fragmentation, and the two classical allocation strategies (arena/bump and free-list) — before any code, so the design in [02 · Design](./02-design.md) reads as consequences rather than choices.

---

## 1. Virtual memory and backing pages

A process does not own physical RAM addresses; it owns a *virtual address space* of pages the OS maps to physical frames on demand. An allocator's real job is to carve user-visible objects out of address ranges the OS has committed. Two POSIX mechanisms hand out memory:

- **`sbrk` / the program break** — extends a single heap region at the end of the data segment. Simple, but one break per process means global contention and no way to return interior holes.
- **`mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)`** — asks the kernel for a fresh anonymous region anywhere in the address space. Regions are independent: many threads can hold many slabs concurrently, and `munmap` returns a whole slab's pages to the OS the moment it empties.

This allocator uses `mmap` exclusively. A **slab** is one page-multiple anonymous mapping (1 MiB by default, larger when a single request demands it). Fresh pages are zero-filled by the kernel, which this code does not rely on (headers are explicitly initialized; debug payloads are explicitly poisoned) — relying on kernel zeroing would make behavior differ between first-touch and recycled slabs.

```mermaid
flowchart LR
    subgraph VA["Process virtual address space"]
        T["text/libc"]
        S1["slab A<br/>1 MiB"]
        S2["slab B<br/>1 MiB"]
        S3["ThreadHeap<br/>1 page"]
        N1["SlabRange node<br/>1 page"]
        ST["stack"]
    end
    APP["allocator"] -->|"mmap / munmap"| S1
    APP --> S2
    APP --> S3
    APP --> N1
```

## 2. Alignment

x86-64 tolerates unaligned loads but penalizes them; ARM64 faults on many unaligned accesses; SIMD types *require* alignment. The contract every C allocator makes is: a payload is aligned at least to `alignof(max_align_t)` (8 or 16 bytes depending on platform ABI), and `_Alignas`/`aligned_alloc` requests get their requested quantum.

Here `ALIGNMENT` is defined once as `alignof(max_align_t)` and every size is rounded up to it with `align_up_sz()` (non-power-of-two alignments fall back to the default). Payload alignment then follows from arithmetic: slab bases are page-aligned, headers are padded to `HEADER_SIZE` (a multiple of `ALIGNMENT`), the front canary is a multiple of it, so payloads land aligned — the unit tests sweep request sizes 1..256 asserting exactly this.

## 3. Fragmentation

### 3.1 Internal fragmentation

Bytes wasted *inside* a granted block: header overhead, canaries, alignment padding, and the slack left when a block is too big to split worthwhile. The allocator fights it with a split threshold (`MIN_SPLIT_PAYLOAD` = header + one quantum: remainders smaller than that stay attached as slack rather than becoming unusable slivers) and by counting `size` as the aligned span, so slack is accounted, never lost.

### 3.2 External fragmentation

Free memory split into holes too small — or too scattered — for a request, while total free bytes suffice. Two classic countermeasures, both implemented:

- **Splitting**: serving a request from the middle of an oversized free block, leaving a smaller free remainder.
- **Coalescing**: on free, merging a block with physically adjacent free neighbors (next, then prev) so holes grow back together. The list invariant "no two adjacent blocks are both free" is restored on every free.

The test suite proves coalescing observably: free two adjacent 128-byte blocks, then satisfy a 240-byte request from the merged hole at the first block's address.

```mermaid
flowchart TB
    subgraph SPLIT["splitting"]
        direction LR
        F1["free block<br/>1024 B"] -->|"alloc 128"| A1["used 128"] --- F2["free remainder"]
    end
    subgraph COAL["coalescing"]
        direction LR
        C1["used"] --- C2["free 128"] --- C3["free 128 — merged on free"] --> C4["free hole 288 B"]
    end
```

## 4. Arena (bump) allocation

One contiguous slab, one cursor. Allocation is `ptr = buffer + offset; offset += align_up(size)` — O(1), no headers, no search, no fragmentation *between* live objects (padding only for alignment). Individual free is impossible by design; lifetime is the region's: `arena_reset()` (cursor to 0) or `arena_destroy()` ends everything at once.

Arenas win wherever objects share a lifetime: per-request scratch, parse trees/ASTs, compiler IR built for one phase, frame state in a game loop. The cost model flips if lifetimes diverge — one long-lived object pins the whole region — which is exactly why the second engine exists.

## 5. Free-list allocation (the malloc/free contract)

Arbitrary lifetimes need a directory of blocks. Each block carries a header (`size`, `is_free`, links) and the heap is a doubly-linked list of blocks per slab. Allocation strategies (first-fit here) scan for a free block that satisfies the request; splitting and coalescing (§3.2) keep the list healthy; empty slabs return to the OS with `munmap`.

Properties this implementation guarantees beyond the textbook:

- **Per-thread heaps** — the scan/split/coalesce common path needs no global lock; contention appears only on cross-thread frees.
- **Guarded frees** — a raw `free()` trusts its argument. Here every free first proves slab membership (address-range registry), heap identity + generation (ABA guard), header integrity (magic tags), and payload bounds (canaries) — each rejection is a counted, logged event instead of heap corruption.
- **Quarantined cross-thread frees** — freeing another thread's block enqueues it on the owner's list (intrusively, in the payload bytes) instead of mutating a possibly-exited thread's lists.

## 6. Why `mmap` slabs beat a single heap arena here

| Property | `sbrk` heap | `mmap` slabs (this design) |
|----------|-------------|----------------------------|
| Concurrency | one break, global lock | independent regions per thread |
| Returning memory | rarely (top-of-heap only) | any empty slab, whole |
| Large requests | must fit break growth | dedicated big slab |
| Metadata safety | headers inline (same) | same + range registry guards |
| Thread exit | n/a | destructor unmaps free slabs |

## 7. Costs worth knowing (theory → practice)

- **First-fit is O(n)** in blocks per heap; slab sizes (1 MiB) bound the scan in practice. Size-segregated freelists (bins) are the usual production answer (jemalloc/tcmalloc) and a documented non-goal here — see [10 · Known Issues](./10-known-issues.md).
- **Header + canary overhead** is `HEADER_SIZE + 32 B` per block in debug builds (0 B canaries in release) — the price of every guard in §5.
- **The slab-range scan is O(#slabs)** under the registry lock on guarded paths (free/realloc/canary-check). Allocation fast paths never scan it. An interval tree is the scaling answer; noted as a trade-off in [10 · Known Issues](./10-known-issues.md).
