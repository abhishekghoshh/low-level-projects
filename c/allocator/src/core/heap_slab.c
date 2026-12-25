/*
 * heap_slab.c — mmap slabs, block split/coalesce, slab-range registry.
 *
 * A slab is one anonymous mmap region (default 1 MiB) holding a
 * doubly-linked list of blocks. Splitting carves the tail of an
 * oversized free block into a new free block; coalescing merges
 * adjacent free neighbours so the list never holds two adjacent
 * free blocks. When every block of a slab is free the whole slab is
 * unmapped and the OS reclaims the pages.
 *
 * Slab-range registry: every live slab records [base, end) + owner in
 * a global list (nodes are mmap'ed pages so bookkeeping never
 * recurses into the tracked heap). lookup_slab_for_payload() uses it
 * to reject stray pointers by pure address comparison BEFORE any
 * BlockHeader is dereferenced — the first line of defense in
 * mem_free_dbg / mem_realloc_dbg / mem_check_canary_dbg.
 *
 * Locking: alloc_request_slab and alloc_split_block require the
 * caller's heap->lock held. alloc_unmap_slab_locked takes
 * g_registry_lock briefly while heap->lock is held; safe because
 * alloc_acquire_registered_heap() pins under g_registry_lock and
 * only then waits on heap->lock — it never holds the registry lock
 * across a heap lock, so the order heap->registry here cannot cycle.
 * See alloc_internal.h for the full discipline.
 */

#include "alloc_internal.h"

/**
 * @brief Register a slab's address range. Caller holds g_registry_lock.
 *
 * The node is a dedicated mmap'ed page: allocating it from the
 * tracked heap would recurse into the very guards this registry
 * supports, and a plain malloc node could be freed by user error.
 *
 * @param base Slab mapping start address.
 * @param slab_size Slab size in bytes.
 * @param heap Owning heap.
 * @param heap_gen Owner generation snapshot.
 */
void alloc_register_slab_range(uintptr_t base, size_t slab_size,
                               ThreadHeap *heap, uint64_t heap_gen) {
    if (!heap) {
        return;
    }
    size_t node_sz = align_up_sz(sizeof(SlabRange), PAGE_SIZE);
    SlabRange *range = (SlabRange *)mmap(NULL, node_sz,
                                         PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (range == MAP_FAILED) {
        return; /* Slab itself stays usable; membership checks degrade. */
    }
    range->base = base;
    range->end = base + slab_size;
    range->owner_heap = heap;
    range->owner_heap_gen = heap_gen;
    range->next = g_slab_registry_head;
    g_slab_registry_head = range;
}

/**
 * @brief Remove the exact slab range (@p base, @p heap, @p heap_gen).
 *        Caller holds g_registry_lock.
 *
 * Exact-triple matching matters: the kernel recycles slab addresses,
 * so two entries can share a base over time (stale + live). Matching
 * on base alone could delete the live entry and orphan the stale
 * one; the (heap, generation) pair pins the exact incarnation.
 *
 * @param base Slab mapping start.
 * @param heap Owning heap recorded at registration.
 * @param heap_gen Owner generation recorded at registration.
 */
void alloc_unregister_slab_range(uintptr_t base, ThreadHeap *heap,
                                 uint64_t heap_gen) {
    SlabRange **pp = &g_slab_registry_head;
    while (*pp) {
        if ((*pp)->base == base && (*pp)->owner_heap == heap &&
            (*pp)->owner_heap_gen == heap_gen) {
            SlabRange *victim = *pp;
            *pp = victim->next;
            munmap(victim, align_up_sz(sizeof(SlabRange), PAGE_SIZE));
            return;
        }
        pp = &(*pp)->next;
    }
}

/**
 * @brief Validate slab membership without dereferencing any header.
 *
 * Underflow first (ptr < MIN_PAYLOAD_OFFSET), then a registry scan
 * under g_registry_lock: the would-be header address must lie in a
 * registered slab with room for header+front-canary, and the payload
 * itself must be inside the slab. Only then may callers cast the
 * address to BlockHeader*. Rejects charge the global stray counter.
 *
 * @param ptr Candidate payload pointer (may be wild/stray).
 * @param[out] out_hdr Header address on success (may be NULL).
 * @param[out] out_heap Slab owner heap on success (may be NULL).
 * @param[out] out_gen Slab owner generation on success (may be NULL).
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff ptr is provably inside a registered slab.
 */
bool alloc_lookup_slab_for_payload(const void *ptr, BlockHeader **out_hdr,
                                   ThreadHeap **out_heap, uint64_t *out_gen,
                                   const char *file, int line) {
    if (!ptr) {
        return false;
    }
    uintptr_t p = (uintptr_t)ptr;
    if (p < MIN_PAYLOAD_OFFSET) {
        atomic_fetch_add(&g_global_stray_ptr_rejects, 1);
        fprintf(stderr, "[SLAB GUARD] Underflow pointer %p at %s:%d\n",
                ptr, file ? file : "?", line);
        return false;
    }
    uintptr_t hdr_addr = p - MIN_PAYLOAD_OFFSET;

    pthread_mutex_lock(&g_registry_lock);
    for (SlabRange *r = g_slab_registry_head; r; r = r->next) {
        if (hdr_addr >= r->base &&
            hdr_addr + HEADER_SIZE + CANARY_SIZE <= r->end &&
            p < r->end) {
            if (out_hdr) {
                *out_hdr = (BlockHeader *)hdr_addr;
            }
            if (out_heap) {
                *out_heap = r->owner_heap;
            }
            if (out_gen) {
                *out_gen = r->owner_heap_gen;
            }
            pthread_mutex_unlock(&g_registry_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_registry_lock);

    atomic_fetch_add(&g_global_stray_ptr_rejects, 1);
    fprintf(stderr, "[SLAB GUARD] Stray/non-slab pointer %p rejected at %s:%d\n",
            ptr, file ? file : "?", line);
    return false;
}

/**
 * @brief mmap a fresh slab and append it to the heap's block list.
 *
 * Size: max(DEFAULT_SLAB_SIZE, page-rounded need). The first block
 * carries slab_size (non-zero marks slab starts for coalesce/unmap
 * walks) and a FREED magic (it is free until allocated). Takes a heap
 * reference and registers the slab range.
 *
 * @param heap Owning heap (lock held by caller).
 * @param min_span Minimum usable span required (header excluded).
 * @return Free first block of the new slab, or NULL on mmap failure.
 */
BlockHeader *alloc_request_slab(ThreadHeap *heap, size_t min_span) {
    /* Belt and braces: entry guards bound min_span, but never let the
     * header+page rounding wrap into a tiny slab. */
    if (min_span > SIZE_MAX - HEADER_SIZE - PAGE_SIZE) {
        return NULL;
    }
    size_t needed = align_up_sz(HEADER_SIZE + min_span, PAGE_SIZE);
    size_t slab_size = DEFAULT_SLAB_SIZE > needed ? DEFAULT_SLAB_SIZE : needed;

    void *mem = mmap(NULL, slab_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return NULL;
    }

    BlockHeader *hdr = (BlockHeader *)mem;
    hdr->size = slab_size - HEADER_SIZE;
    hdr->requested_size = 0;
    hdr->is_free = 1;
    hdr->slab_size = slab_size;
    hdr->next = NULL;
    hdr->prev = NULL;
    hdr->owner_heap = heap;
    hdr->owner_heap_gen = heap->heap_gen;
    hdr->block_gen = 0;
    hdr->magic = MAGIC_FREED;
    hdr->alloc_file = NULL;
    hdr->alloc_line = 0;

    if (!heap->head) {
        heap->head = hdr;
    } else {
        BlockHeader *tail = heap->head;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = hdr;
        hdr->prev = tail;
    }
    heap->refcount++; /* One reference per live slab. */

    pthread_mutex_lock(&g_registry_lock);
    alloc_register_slab_range((uintptr_t)mem, slab_size, heap, heap->heap_gen);
    pthread_mutex_unlock(&g_registry_lock);

    return hdr;
}

/**
 * @brief Carve the first @p wanted_span bytes off a free block.
 *
 * Splits only when the tail can hold a header plus one alignment
 * quantum (MIN_SPLIT_PAYLOAD); otherwise the block keeps its larger
 * size and the excess is internal fragmentation (returned to the
 * caller as usable slack, canary still placed after requested_size).
 *
 * @param heap Owning heap (lock held; stamped on the remainder).
 * @param block Free block to split (its size may shrink).
 * @param wanted_span Span the caller needs.
 */
void alloc_split_block(ThreadHeap *heap, BlockHeader *block, size_t wanted_span) {
    if (block->size < wanted_span + MIN_SPLIT_PAYLOAD) {
        return;
    }
    uint8_t *base = block_span_start(block);
    BlockHeader *rem = (BlockHeader *)(base + wanted_span);

    rem->size = block->size - wanted_span - HEADER_SIZE;
    rem->requested_size = 0;
    rem->is_free = 1;
    rem->slab_size = 0; /* Interior block: never unmapped on its own. */
    rem->owner_heap = heap;
    rem->owner_heap_gen = heap->heap_gen;
    rem->block_gen = 0;
    rem->magic = MAGIC_FREED;
    rem->alloc_file = NULL;
    rem->alloc_line = 0;
    rem->prev = block;
    rem->next = block->next;

    if (block->next) {
        block->next->prev = rem;
    }
    block->next = rem;
    block->size = wanted_span;
}

/**
 * @brief Unregister then munmap a slab, and drop the heap reference.
 *
 * ORDER IS LOAD-BEARING (this was a real reproduced race): the range
 * entry is removed BEFORE munmap frees the address. Previously:
 * munmap → (window: another thread mmap's the same address and
 * registers its node) → unregister-by-base deleted the NEW entry and
 * orphaned the stale one, so later lookups misrouted to a dead heap.
 * Exact-triple unregister + unregister-first closes the window: the
 * entry is gone while the slab is still mapped, and the address
 * cannot be recycled until the entry is already removed.
 *
 * A concurrent lookup in the tiny [unregister, munmap] window finds
 * no entry and stray-rejects — safe, because this slab is being torn
 * down only when all its blocks are free (or at explicit destroy),
 * so no live-block free/realloc can race here.
 *
 * Taking g_registry_lock under heap->lock is deadlock-safe because
 * alloc_acquire_registered_heap() pins under the registry lock and
 * only then waits on heap->lock (never holds both in that order).
 *
 * @param heap Owning heap (lock held by caller).
 * @param slab_start First block of the slab (slab_size non-zero).
 */
void alloc_unmap_slab_locked(ThreadHeap *heap, BlockHeader *slab_start) {
    uintptr_t base = (uintptr_t)slab_start;
    size_t slab_sz = slab_start->slab_size;

    pthread_mutex_lock(&g_registry_lock);
    alloc_unregister_slab_range(base, heap, heap->heap_gen);
    pthread_mutex_unlock(&g_registry_lock);

    munmap(slab_start, slab_sz);

    if (heap->refcount > 0) {
        heap->refcount--;
    }
}

/**
 * @brief Unmap only the entirely-free slabs of @p heap (thread exit).
 *
 * Slabs still holding live blocks stay mapped and refcounted: their
 * blocks may be handed off and freed by other threads after this
 * thread exits (the quarantine path drains them later). Fully-free
 * slabs return their pages to the OS immediately.
 *
 * @param heap Heap whose free slabs to release (lock held by caller).
 */
void alloc_release_free_slabs_locked(ThreadHeap *heap) {
    BlockHeader *curr = heap->head;
    while (curr) {
        BlockHeader *slab_start = curr;
        BlockHeader *scan = slab_start->next;
        int all_free = slab_start->is_free;
        while (scan && scan->slab_size == 0) {
            if (!scan->is_free) {
                all_free = 0;
            }
            scan = scan->next;
        }
        if (all_free && slab_start->slab_size > 0) {
            if (slab_start->prev) {
                slab_start->prev->next = scan;
            } else {
                heap->head = scan;
            }
            if (scan) {
                scan->prev = slab_start->prev;
            }
            alloc_unmap_slab_locked(heap, slab_start);
        }
        curr = scan;
    }
}

/**
 * @brief Unmap every slab of @p heap (explicit destroy only).
 *
 * Walks slab-by-slab (start block + its interior blocks), unlinking
 * each slab from the list before unmapping it. Live blocks become
 * dangling: explicit destroy via mem_heap_destroy_current_thread()
 * accepts that because the caller asked for immediate teardown.
 * Thread-exit teardown uses alloc_release_free_slabs_locked()
 * instead so hand-off blocks stay valid.
 *
 * @param heap Heap to empty (lock held by caller).
 */
void alloc_destroy_heap_slabs_locked(ThreadHeap *heap) {
    BlockHeader *curr = heap->head;
    while (curr) {
        BlockHeader *slab_start = curr;
        BlockHeader *scan = slab_start->next;
        while (scan && scan->slab_size == 0) {
            scan = scan->next;
        }
        /* Unlink this slab from the list before unmapping it. */
        if (slab_start->prev) {
            slab_start->prev->next = scan;
        } else {
            heap->head = scan;
        }
        if (scan) {
            scan->prev = slab_start->prev;
        }
        alloc_unmap_slab_locked(heap, slab_start);
        curr = scan;
    }
    heap->head = NULL;
}
