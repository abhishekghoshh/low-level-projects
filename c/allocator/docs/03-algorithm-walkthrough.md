# Algorithm walkthrough

[← Back to README](../README.md)

Step-by-step mechanics of every operation: arena bump, heap malloc/calloc/realloc/free, split/coalesce, guarded validation, quarantine enqueue/drain, slab lifecycle, and thread-exit teardown. Design rationale: [02 · Design](./02-design.md); theory: [01 · Theory](./01-theory.md).

---

## 1. Arena allocation

```text
arena_alloc_aligned(arena, size, alignment):
  if arena/buffer NULL or size == 0: return NULL
  current  = buffer + offset
  aligned  = align_up(current, alignment)      // non-pow2 → ALIGNMENT
  padding  = aligned - current
  remain   = capacity - offset                 // offset ≤ capacity invariant
  if padding > remain or size > remain - padding: return NULL  (offset untouched)
  offset  += padding + size
  return aligned
```

`arena_reset` is `offset = 0`; `arena_destroy` munmaps iff `owns_buffer`, then zeroes the struct (double-destroy safe).

```mermaid
flowchart LR
    A["alloc(size)"] --> B{"fits?<br/>pad+size ≤ remain"}
    B -->|no| N["NULL<br/>offset unchanged"]
    B -->|yes| C["offset += pad+size<br/>return aligned ptr"]
    C --> D["arena_reset: offset=0<br/>(bulk free)"]
```

## 2. `mem_malloc_dbg(size, file, line)`

```text
1. size == 0 → NULL
2. size > SIZE_MAX - 2·CANARY - ALIGNMENT - HEADER_SIZE - PAGE_SIZE → NULL
   (overflow headroom for every downstream addition; see heap_alloc.c)
3. heap = current thread's heap (create+register on first use)
   needed_span = align_up(size + 2·CANARY_SIZE, ALIGNMENT)
   needed_span = max(needed_span, MIN_BLOCK_SPAN)   // quarantine-node room
4. lock(heap); drain_quarantine(heap)              // lazy remote frees land here
5. first-fit: scan heap list for free block with size ≥ needed_span
6. none → request_slab(heap, needed_span):        // mmap max(1MiB, page-rounded need)
     header-init (slab_size≠0, FREED magic, owner+gen), append tail,
     refcount++, register [base,end) range
7. split_block(target, needed_span) if remainder ≥ HEADER+quantum
8. stamp: is_free=0, requested_size=size, magic=LIVE, owner/gen,
   block_gen=next_block_gen++, alloc_file/line
9. debug: front canary | payload=0xCD poison | rear canary
10. unlock; return payload
```

```mermaid
flowchart TD
    A["mem_malloc(size)"] --> B{"size fits<br/>headroom?"}
    B -->|no| X["NULL"]
    B -->|yes| C["lock own heap<br/>drain quarantine"]
    C --> D{"first-fit<br/>free block?"}
    D -->|yes| E["split_block"]
    D -->|no| F["mmap new slab<br/>register range"]
    F --> E
    E --> G["stamp magic/gen/site<br/>canaries + poison"]
    G --> H["unlock · return payload"]
```

## 3. `mem_calloc_dbg`

Overflow-check `nmemb × size` (`size > SIZE_MAX/nmemb` → NULL), then `mem_malloc_dbg(total)` + `memset(ptr, 0, total)`. Zero total → NULL (via malloc(0)).

## 4. `mem_free_dbg(ptr, file, line)` — the guarded ladder

```text
1. ptr == NULL → return (free(NULL) semantics)
2. lookup_slab_for_payload(ptr):
     underflow? (ptr < HEADER+CANARY offset) → stray reject
     scan slab ranges under g_registry_lock (address math only, NO deref)
     no match → stray reject (counted globally, logged)
3. caller = my heap;  owner = acquire(slab_owner, slab_gen):
     registry verify → pin++ → unlock registry → lock owner → re-verify
     fail → ABA reject (global counter)
4. validate_header(owner, hdr):     // under owner lock
     magic==FREED && is_free → double-free reject
     magic != LIVE → corruption reject
     owner/gen/block_gen mismatch → ABA reject
5. check_canaries (debug): front/rear vs 0xFE — breach counted + logged,
   free still proceeds
6a. owner != caller || owner->exited → QUARANTINE:
     node = (RemoteFreeNode*)ptr; node={hdr, block_gen, next=owner->head}
     owner->quarantined_frees++
     owner exited? → drain now + release-ref + unpin (may destroy heap)
     else → unlock+unpin, return  (owner drains lazily)
6b. same-thread free:
     poison span 0xDD (debug); is_free=1; requested=0; block_gen=0; magic=FREED
     coalesce next (free, same slab) then prev (free)
     slab entirely free? → unlink slab, unregister range, munmap, refcount--
7. unlock + unpin
```

```mermaid
flowchart TD
    A["mem_free(ptr)"] --> B{"NULL?"}
    B -->|yes| Z["return"]
    B -->|no| C{"in a registered<br/>slab range?"}
    C -->|no| R1["stray reject<br/>counted, logged"]
    C -->|yes| D{"heap registered<br/>& gen fresh? (pin)"}
    D -->|no| R2["ABA reject"]
    D -->|yes| E{"header magic/gen<br/>valid?"}
    E -->|no| R3["double-free / corruption reject"]
    E -->|yes| F{"owner == caller<br/>& alive?"}
    F -->|no| G["enqueue quarantine node<br/>drain now if exited"]
    F -->|yes| H["poison · coalesce<br/>maybe unmap slab"]
    H --> I["unlock + unpin"]
    G --> I
```

## 5. `mem_realloc_dbg`

```text
NULL ptr → malloc;  size 0 → free + NULL;  oversize → NULL (original intact)
ladder steps 2–5 as in free (slab → pin/acquire → validate → canaries)

same-thread owner:
  hdr.size ≥ needed_span        → split in place, re-lay rear canary, return ptr
  next free in-slab & fits      → absorb next, split, re-lay canary, return ptr
otherwise (grow / cross-thread):
  new = mem_malloc(size) on CALLER heap (migration included)
  memcpy(new, ptr, min(old_requested, size));  mem_free(ptr)  // may quarantine
  return new
```

## 6. Split and coalesce

**Split** (`alloc_split_block`): if `block.size ≥ wanted + HEADER_SIZE + ALIGNMENT`, the remainder header is written at `span_start + wanted`, sized `block.size − wanted − HEADER_SIZE`, linked after the block; the block shrinks to `wanted`. Below the threshold the block keeps its size (internal fragmentation beats a useless sliver).

**Coalesce** (on free): merge with `next` iff free and not a slab start (`slab_size == 0` guards cross-slab merges); merge into `prev` iff free and this block is not a slab start. Restores the invariant: no two adjacent free blocks.

```mermaid
flowchart LR
    subgraph Before["before free(b)"]
        A["a live"] --- B["b live"] --- C["c live"]
    end
    subgraph After["after free(b), free(a)"]
        A2["a+b free<br/>(coalesced)"] --- C2["c live"]
    end
    Before -->|"free b → free a"| After
    After -->|"malloc(240)"| D["240 B block at a's address"]
```

## 7. Quarantine drain

`alloc_drain_quarantine_locked(heap)` detaches the whole list first (`remote_free_head = NULL`), then per entry: re-validate (`magic==LIVE && !is_free && owner==heap && owner_gen==heap_gen && block_gen == snapshot`) → poison/coalesce/maybe-unmap via the shared release path; mismatch → `stale_gen_rejects++`, entry discarded (the block was reused meanwhile — freeing it would corrupt an innocent owner). Triggered by: next `mem_malloc`, `mem_heap_stats_*`, `mem_heap_drain_quarantine()`, thread exit, or an exited-owner free.

```mermaid
sequenceDiagram
    participant A as thread A (owner)
    participant B as thread B (freer)
    B->>B: lookup + pin + validate (A's heap)
    B->>A: enqueue node (in payload) under A.lock
    Note over A: block stays LIVE<br/>until drain
    A->>A: next malloc/stats/exit: drain
    A->>A: re-validate gen snapshot → release/coalesce
    A->>A: slab all-free? → unregister + munmap
```

## 8. Slab lifecycle

```text
create: mmap(max(DEFAULT_SLAB, page-rounded need)) → header init →
        append to heap list → refcount++ → register range (exact triple)
live:   split/coalesce within the slab only (slab_size==0 interior blocks)
death:  all blocks free → unlink from heap list →
        unregister(base,heap,gen) → munmap → refcount--
        (explicit destroy: every slab; thread exit: only all-free slabs)
```

## 9. `mem_check_canary_dbg`

Ladder steps 2–5 (slab lookup → pin/acquire → validate → canary compare), read-only, works on remote/exited owners whose slabs remain mapped. Returns 1/0 as a plain `int` (0 also for NULL/stray/stale).

## 10. Worked micro-example

Fresh heap, `mem_malloc(16)` (ALIGNMENT=16, debug):

```text
mmap 1 MiB slab → hdr0 {size=1048576-64, slab_size=1048576, FREED}
split_block(hdr0, align16(16+32)=48):
  hdr0.size=48;  rem@hdr0+64+48 {size=1048576-48-64-64, FREED}
stamp hdr0: requested=16, LIVE, block_gen=1, site=test.c:42
bytes: [hdr0 64B][FE×16][CD×16 payload][FE×16][slack...][rem hdr]
mem_free(p): validate ✓ canary ✓ → poison span 0xDD → coalesce rem →
  hdr0.size=slab-64, slab all-free → unregister → munmap
```
