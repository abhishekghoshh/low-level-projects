/*
 * heap_alloc.c — mem_malloc_dbg / mem_calloc_dbg and heap introspection.
 *
 * Common path (same-thread allocate) is deliberately lean: lock own
 * heap (uncontended in practice), drain any remote frees queued for
 * us, first-fit scan, split, stamp generation/magic/site, poison +
 * canaries in debug builds. The global registry lock is never taken
 * on this path — per-thread heaps are what remove global contention.
 *
 * mem_realloc_dbg lives in heap_free.c with mem_free_dbg because
 * every cross-heap case ends in a (possibly remote) free.
 */

#include "alloc_internal.h"

/**
 * @brief Allocate @p size bytes on the calling thread's heap.
 *
 * Size guards reject requests that would overflow when canaries and
 * alignment are added. needed_span covers front canary + payload +
 * rear canary, rounded to ALIGNMENT. First-fit finds the earliest
 * free block that fits; otherwise a new slab is mmap'ed.
 *
 * @param size Bytes requested (0 yields NULL).
 * @param file Caller source file (macro-supplied).
 * @param line Caller source line (macro-supplied).
 * @return Payload pointer, or NULL on zero/oversize/OOM.
 */
void *mem_malloc_dbg(size_t size, const char *file, int line) {
    if (size == 0) {
        return NULL;
    }
    /* Overflow headroom: the request gains 2 canaries, one alignment
     * quantum, a block header, and one page of slab rounding before
     * mmap. Rejecting anything that could wrap any of those sums is
     * what keeps align_up_sz() wrap-free downstream (release builds
     * have CANARY_SIZE == 0, so the other terms carry the guard). */
    if (size > SIZE_MAX - (2u * CANARY_SIZE) - ALIGNMENT - HEADER_SIZE -
                 PAGE_SIZE) {
        return NULL;
    }

    ThreadHeap *heap = alloc_current_heap();
    if (!heap) {
        return NULL;
    }
    size_t needed_span = align_up_sz(size + (2u * CANARY_SIZE), ALIGNMENT);
    if (needed_span < MIN_BLOCK_SPAN) {
        needed_span = MIN_BLOCK_SPAN; /* room for an intrusive quarantine node */
    }

    pthread_mutex_lock(&heap->lock);
    alloc_drain_quarantine_locked(heap);

    BlockHeader *target = NULL;
    for (BlockHeader *curr = heap->head; curr; curr = curr->next) {
        if (curr->is_free && curr->size >= needed_span) {
            target = curr;
            break;
        }
    }
    if (!target) {
        target = alloc_request_slab(heap, needed_span);
        if (!target) {
            pthread_mutex_unlock(&heap->lock);
            return NULL;
        }
    }

    alloc_split_block(heap, target, needed_span);
    target->is_free = 0;
    target->requested_size = size;
    target->magic = MAGIC_LIVE;
    target->owner_heap = heap;
    target->owner_heap_gen = heap->heap_gen;
    target->block_gen = heap->next_block_gen++;
    target->alloc_file = file;
    target->alloc_line = line;

    uint8_t *payload = payload_from_header(target);
#if ALLOC_DEBUG
    memset(block_span_start(target), CANARY_BYTE, CANARY_SIZE);
    memset(payload + size, CANARY_BYTE, CANARY_SIZE);
    memset(payload, POISON_ALLOC, size);
#endif

    pthread_mutex_unlock(&heap->lock);
    return payload;
}

/**
 * @brief Allocate zero-filled memory for @p nmemb elements of @p size bytes.
 *
 * The nmemb*size product is overflow-checked before multiplying;
 * the zero-fill then covers exactly the requested bytes (canaries
 * and poison are written by mem_malloc_dbg underneath).
 *
 * @param nmemb Element count.
 * @param size Bytes per element.
 * @param file Caller source file.
 * @param line Caller source line.
 * @return Zeroed pointer, or NULL on overflow/OOM/zero total.
 */
void *mem_calloc_dbg(size_t nmemb, size_t size, const char *file, int line) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = mem_malloc_dbg(total, file, line);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

/**
 * @brief Drain the current thread's quarantine queue now.
 *
 * Convenience wrapper: acquiring the heap through the registry helper
 * keeps the lock order identical to every other entry point.
 */
void mem_heap_drain_quarantine(void) {
    ThreadHeap *heap = alloc_current_heap();
    if (!heap) {
        return;
    }
    uint64_t gen = heap->heap_gen;
    ThreadHeap *locked = alloc_acquire_registered_heap(heap, gen,
                                                       __FILE__, __LINE__);
    if (!locked) {
        return;
    }
    alloc_drain_quarantine_locked(locked);
    alloc_release_registered_heap(locked);
}

/**
 * @brief Unmap every slab of the current thread's heap immediately.
 *
 * Explicit teardown (tests, embedding shutdown): drains the queue,
 * unmaps all slabs, but leaves the heap registered and initialized
 * so later allocations still work. Discovering live blocks is the
 * caller's problem — they dangle by design here.
 */
void mem_heap_destroy_current_thread(void) {
    ThreadHeap *heap = alloc_current_heap();
    if (!heap) {
        return;
    }
    uint64_t gen = heap->heap_gen;
    ThreadHeap *locked = alloc_acquire_registered_heap(heap, gen,
                                                       __FILE__, __LINE__);
    if (!locked) {
        return;
    }
    alloc_drain_quarantine_locked(locked);
    alloc_destroy_heap_slabs_locked(locked);
    alloc_release_registered_heap(locked);
}

/**
 * @brief Snapshot counters for the calling thread's heap.
 *
 * Drains the quarantine first so live_blocks/free_bytes reflect
 * every cross-thread free enqueued so far. stale_gen_rejects sums
 * heap-local rejects plus the process-global ABA count;
 * stray_ptr_rejects is process-global (no owner heap exists for a
 * stray pointer). If the heap cannot be acquired, returns the
 * global counters only.
 *
 * @return Current-thread statistics.
 */
AllocStats mem_heap_stats_current_thread(void) {
    AllocStats stats = {0};
    ThreadHeap *heap = alloc_current_heap();
    if (!heap) {
        return stats;
    }
    uint64_t gen = heap->heap_gen;
    ThreadHeap *locked = alloc_acquire_registered_heap(heap, gen,
                                                       __FILE__, __LINE__);
    if (!locked) {
        stats.stale_gen_rejects = atomic_load(&g_global_stale_gen_rejects);
        stats.stray_ptr_rejects = atomic_load(&g_global_stray_ptr_rejects);
        return stats;
    }

    alloc_drain_quarantine_locked(locked);
    for (BlockHeader *c = locked->head; c; c = c->next) {
        if (c->is_free) {
            stats.free_bytes += c->size;
        } else {
            stats.live_blocks++;
        }
    }
    stats.quarantined_frees = locked->quarantined_frees;
    stats.double_frees_caught = locked->double_frees_caught;
    stats.corruptions_caught = locked->corruptions_caught;
    stats.overflows_caught = locked->overflows_caught;
    stats.stale_gen_rejects = locked->stale_gen_rejects +
                              atomic_load(&g_global_stale_gen_rejects);
    stats.stray_ptr_rejects = atomic_load(&g_global_stray_ptr_rejects);
    alloc_release_registered_heap(locked);
    return stats;
}
