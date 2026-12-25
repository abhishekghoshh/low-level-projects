# Function reference

[← Back to README](../README.md)

Every function: signature + internal behavior, grouped by file. Public API is `include/allocator.h` (only header tests/demos may include); `src/core/alloc_internal.h` is private to `src/core/`. Conventions: `arena_*` returns `0/-1` or pointers; `mem_*` return pointers/`AllocStats`; guard rejects never crash (log + counter).

---

## Public API (`include/allocator.h`)

### Arena (`src/core/arena.c`)

**`int arena_init(Arena *arena, size_t capacity)`** — mmap a fresh region, capacity rounded up to `ALIGNMENT`; `owns_buffer=1`. `-1` on NULL/zero/mmap failure.

**`int arena_init_from_buffer(Arena *arena, void *buffer, size_t capacity)`** — align the caller's buffer up; capacity = `capacity − slack`; `owns_buffer=0` (destroy never munmaps). `-1` on NULL args, `capacity < ALIGNMENT`, or slack ≥ capacity.

**`void *arena_alloc(Arena *arena, size_t size)`** — bump with default alignment; delegates to the aligned variant.

**`void *arena_alloc_aligned(Arena *arena, size_t size, size_t alignment)`** — aligns cursor, checks padding+size against remaining with underflow-safe math; NULL on NULL/zero/exhausted (offset untouched). Non-power-of-two/zero alignment falls back to `ALIGNMENT`.

**`void arena_reset(Arena *arena)`** — `offset = 0` (bulk free; NULL ok).

**`void arena_destroy(Arena *arena)`** — munmap iff owned; zeroes the struct; NULL/double-destroy safe.

### Heap allocation (`src/core/heap_alloc.c`)

**`void *mem_malloc_dbg(size_t size, const char *file, int line)`** — overflow-guarded (`> SIZE_MAX − 2·CANARY − ALIGNMENT − HEADER − PAGE` → NULL); span floored at `MIN_BLOCK_SPAN`; drains quarantine; first-fit; new slab via `alloc_request_slab`; splits; stamps magic/gen/site; debug poison+canaries. `mem_malloc(sz)` macro passes `__FILE__/__LINE__`.

**`void *mem_calloc_dbg(size_t nmemb, size_t size, const char *file, int line)`** — `nmemb*size` overflow-checked before multiplying; zero-fills exactly the requested bytes.

**`void mem_heap_drain_quarantine(void)`** — apply queued remote frees now (acquire + drain + release).

**`void mem_heap_destroy_current_thread(void)`** — drain + unmap ALL of this thread's slabs (live blocks dangle by design); heap stays registered/initialized for later reuse.

**`AllocStats mem_heap_stats_current_thread(void)`** — drains first, then snapshots `{live_blocks, free_bytes, quarantined_frees, double_frees_caught, corruptions_caught, overflows_caught, stale_gen_rejects (heap-local + global), stray_ptr_rejects (global)}`.

### Heap free / realloc (`src/core/heap_free.c`)

**`void mem_free_dbg(void *ptr, const char *file, int line)`** — the guarded ladder (slab lookup → pin/acquire → validate → canaries) → quarantine enqueue (remote/exited owner) or local release (poison/coalesce/maybe-unmap). `mem_free(p)` macro.

**`void *mem_realloc_dbg(void *ptr, size_t size, const char *file, int line)`** — NULL→malloc, 0→free+NULL; in-place shrink (split), in-place grow (absorb free same-slab next), else alloc-copy-free (migrates cross-thread blocks to caller's heap); failure leaves original intact.

**`int mem_check_canary_dbg(void *ptr, const char *file, int line)`** — read-only ladder; 1 iff header+canaries intact (or compiled out).

**`void mem_corrupt_header_for_test(void *ptr)`** / **`void mem_bump_block_gen_for_test(void *ptr)`** — TEST ONLY deterministic tamper helpers (slab-checked first).

## Core internals (`src/core/alloc_internal.h` + modules)

### Registry (`heap_registry.c`)

- **Globals:** `g_registry_lock`, `g_registry_head`, `g_slab_registry_head`, atomics `g_next_heap_gen`, `g_global_stale_gen_rejects`, `g_global_stray_ptr_rejects`; one-time `pthread_key_t` + `_Thread_local ThreadHeap *tl_heap_ptr`.
- **`alloc_current_heap()`** — fast path returns `tl_heap_ptr`; create path: mmap one page, zero, mutex-init, gen stamp (`atomic_fetch_add`), `refcount=1`, registry link under lock, `pthread_setspecific`.
- **`alloc_acquire_registered_heap(candidate, gen, file, line)`** — verify under registry lock → pin → unlock → lock heap → re-verify (`heap_gen`, `!destroying`). Pin+lock held on return.
- **`alloc_release_registered_heap(heap)`** — unlock + unpin (`alloc_unpin_maybe_destroy`).
- **`alloc_unpin_maybe_destroy(heap)`** — atomic pin−−; the thread reaching 0 locks the heap and attempts teardown.
- **`alloc_heap_release_ref_locked(heap)`** — `refcount−−` under lock; maybe-destroy; always unlocks.
- **`maybe_destroy_heap_locked(heap)`** (static) — single-winner teardown claim (`destroying` flag): conditions refcount==0 ∧ exited ∧ head==NULL ∧ queue empty ∧ pins==0 → unlock, unlink under registry lock, destroy mutex, munmap page.
- **`thread_heap_destructor(arg)`** — pthread_key callback: acquire, `exited=1`, drain, release-free-slabs, release-ref, unpin.

### Slabs (`heap_slab.c`)

- **`alloc_register_slab_range(base, size, heap, gen)`** — mmap one page per node; prepend. Caller holds `g_registry_lock`.
- **`alloc_unregister_slab_range(base, heap, gen)`** — exact-triple removal + node munmap. Caller holds `g_registry_lock`.
- **`alloc_lookup_slab_for_payload(ptr, &hdr, &heap, &gen, file, line)`** — underflow check, then registry scan (address math only). No dereference of the candidate header. Rejects charge global stray.
- **`alloc_request_slab(heap, min_span)`** — overflow-guarded; `mmap(max(1MiB, page-rounded(HEADER+min_span)))`; header init; tail-append; `refcount++`; register range.
- **`alloc_split_block(heap, block, wanted_span)`** — carve tail iff remainder ≥ `HEADER_SIZE + ALIGNMENT`; remainder stamped FREED.
- **`alloc_unmap_slab_locked(heap, slab_start)`** — unregister (exact triple, registry lock) **before** munmap; `refcount−−`.
- **`alloc_release_free_slabs_locked(heap)`** — thread-exit path: unmap only all-free slabs; live slabs stay refcounted.
- **`alloc_destroy_heap_slabs_locked(heap)`** — explicit destroy: unmap every slab.

### Guards (`heap_guard.c`)

- **`alloc_validate_header(heap, hdr, file, line)`** — classifies: FREED+free → double free; magic≠LIVE → corruption; owner/gen/ block_gen mismatch → ABA. Each bumps its counter + logs with the allocation site.
- **`alloc_check_canaries(heap, hdr, file, line)`** — front/rear `0xFE` compare (rear at `payload+requested_size`, bounds-checked against span). No-op true when `ALLOC_DEBUG==0`/free.
- **`alloc_release_block_locked(heap, hdr)`** — poison span, coalesce next→prev, unmap slab if entirely free.
- **`alloc_drain_quarantine_locked(heap)`** — detach list; per entry re-validate snapshot then release; stale → discard + count.

### Inline helpers (`alloc_internal.h`)

- **`align_up_sz(value, align)`** — round up; non-pow2/0 → ALIGNMENT.
- **`block_span_start(hdr)`** / **`payload_from_header(hdr)`** / **`header_from_payload(ptr)`** — layout arithmetic (hdr↔payload via `HEADER_SIZE + CANARY_SIZE`); the last is only safe post-lookup.

## Constants

| Constant | Value | Meaning |
|----------|-------|---------|
| `ALIGNMENT` | `alignof(max_align_t)` | payload quantum (8 or 16 by ABI) |
| `DEFAULT_SLAB_SIZE` | 1 MiB | default slab mmap size |
| `PAGE_SIZE` | 4096 | slab rounding unit |
| `HEADER_SIZE` | aligned `sizeof(BlockHeader)` | header+padding |
| `MIN_SPLIT_PAYLOAD` | `HEADER_SIZE + ALIGNMENT` | smallest worthwhile remainder |
| `MIN_BLOCK_SPAN` | node size aligned up | quarantine-node floor |
| `CANARY_SIZE`/`CANARY_BYTE` | 16/`0xFE` (debug), 0/`0x00` (release) | guard bands |
| `MAGIC_LIVE`/`MAGIC_FREED` | `0xA110CA7E`/`0xDEADBEEF` | header tags |
| `POISON_ALLOC`/`POISON_FREE` | `0xCD`/`0xDD` | fresh/freed fills |

## Data structures

`Arena` (public, §3 arena design), `BlockHeader`, `ThreadHeap`, `SlabRange`, `RemoteFreeNode` (internal — layouts in [02 · Design](./02-design.md) §2/§4 and the header comments), and public `AllocStats` (counters table in [00 · Architecture](./00-architecture.md) §6).
