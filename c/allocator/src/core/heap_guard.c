/*
 * heap_guard.c — Validation guards and shared free-path mechanics.
 *
 * Defense in depth for every pointer that enters mem_free_dbg /
 * mem_realloc_dbg / mem_check_canary_dbg, cheapest first:
 *   1. slab membership (heap_slab.c: address-range check, no deref)
 *   2. heap registration + generation (heap_registry.c: ABA guard)
 *   3. header validation here: magic tags distinguish double free
 *      (FREED + is_free) from corruption (garbage magic), and the
 *      owner/generation/block_gen triple catches stale aliases
 *   4. canaries (debug builds): 16 bytes of 0xFE on each side of the
 *      payload, checked here on every guarded entry point
 *
 * Rejects never crash and never corrupt the list: they log once to
 * stderr, charge a counter visible via mem_heap_stats_current_thread(),
 * and the caller returns without touching the heap structure.
 *
 * alloc_release_block_locked() is the shared tail of the local-free
 * path: poison, coalesce with free neighbours, and unmap the slab
 * when it becomes entirely free. alloc_drain_quarantine_locked()
 * applies the same steps to queued cross-thread frees after
 * re-validating each entry's generation snapshot.
 */

#include "alloc_internal.h"

/**
 * @brief Validate a block header after slab + heap checks passed.
 *
 * Caller holds heap->lock. Classification:
 *  - magic == FREED and is_free: double free (free blocks are also
 *    the split remainders, hence is_free disambiguates).
 *  - magic != LIVE: header corruption (wild write over the header).
 *  - owner/gen/block_gen mismatch: stale ABA alias.
 * Each charges its counter and logs the allocation site for triage.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Block header to validate.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff live, owned, and generation-fresh.
 */
bool alloc_validate_header(ThreadHeap *heap, BlockHeader *hdr,
                           const char *file, int line) {
    if (!hdr) {
        return false;
    }
    if (hdr->magic == MAGIC_FREED && hdr->is_free) {
        heap->double_frees_caught++;
        fprintf(stderr, "[ALLOC GUARD] Double free at %s:%d "
                        "(alloc %s:%d, ptr=%p)\n",
                file ? file : "?", line,
                hdr->alloc_file ? hdr->alloc_file : "?", hdr->alloc_line,
                (void *)payload_from_header(hdr));
        return false;
    }
    if (hdr->magic != MAGIC_LIVE) {
        heap->corruptions_caught++;
        fprintf(stderr, "[ALLOC GUARD] Header corruption at %s:%d "
                        "(magic=0x%x, ptr=%p)\n",
                file ? file : "?", line, hdr->magic,
                (void *)payload_from_header(hdr));
        return false;
    }
    if (hdr->owner_heap != heap || hdr->owner_heap_gen != heap->heap_gen ||
        hdr->block_gen == 0) {
        heap->stale_gen_rejects++;
        fprintf(stderr, "[ABA GUARD] Block generation mismatch at %s:%d "
                        "(block_gen=%llu, ptr=%p)\n",
                file ? file : "?", line,
                (unsigned long long)hdr->block_gen,
                (void *)payload_from_header(hdr));
        return false;
    }
    return true;
}

/**
 * @brief Verify front/rear canaries of a live block.
 *
 * Caller holds heap->lock. The rear canary sits at
 * payload + requested_size (not at the aligned span end), so even a
 * 1-byte overflow off the last user byte is caught. A rear canary
 * that would fall outside the block span means the header itself is
 * inconsistent — counted as an overflow breach. No-op (true) when
 * ALLOC_DEBUG is 0 or the block is free.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Block header.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff canaries intact (or compiled out).
 */
bool alloc_check_canaries(ThreadHeap *heap, BlockHeader *hdr,
                          const char *file, int line) {
#if ALLOC_DEBUG
    if (hdr->is_free || hdr->requested_size == 0) {
        return true;
    }
    uint8_t *front = block_span_start(hdr);
    uint8_t *rear = payload_from_header(hdr) + hdr->requested_size;

    if (rear + CANARY_SIZE > block_span_start(hdr) + hdr->size) {
        heap->overflows_caught++;
        fprintf(stderr, "[CANARY GUARD] Invalid rear bounds at %s:%d\n",
                file ? file : "?", line);
        return false;
    }

    int front_ok = 1;
    int rear_ok = 1;
    for (size_t i = 0; i < CANARY_SIZE; i++) {
        if (front[i] != CANARY_BYTE) {
            front_ok = 0;
        }
        if (rear[i] != CANARY_BYTE) {
            rear_ok = 0;
        }
    }

    if (!front_ok || !rear_ok) {
        heap->overflows_caught++;
        fprintf(stderr, "[CANARY GUARD] Buffer %s%s%s at %s:%d "
                        "(alloc %s:%d, req=%zu)\n",
                !front_ok ? "underflow" : "",
                (!front_ok && !rear_ok) ? " + " : "",
                !rear_ok ? "overflow" : "",
                file ? file : "?", line,
                hdr->alloc_file ? hdr->alloc_file : "?", hdr->alloc_line,
                hdr->requested_size);
        return false;
    }
#else
    (void)heap;
    (void)hdr;
    (void)file;
    (void)line;
#endif
    return true;
}

/**
 * @brief Poison, coalesce, and maybe unmap a block already marked free.
 *
 * Caller holds heap->lock and has set is_free/magic/bock_gen=0.
 * Merge order: next first (same slab only — slab starts belong to
 * the next slab), then prev (not when this block starts a slab).
 * Invariant restored: no two adjacent free blocks survive. Finally,
 * if the containing slab is now entirely free, unlink + unmap it.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Newly freed block (still linked).
 */
void alloc_release_block_locked(ThreadHeap *heap, BlockHeader *hdr) {
#if ALLOC_DEBUG
    memset(block_span_start(hdr), POISON_FREE, hdr->size);
#endif

    if (hdr->next && hdr->next->is_free && hdr->next->slab_size == 0) {
        BlockHeader *nxt = hdr->next;
        hdr->size += HEADER_SIZE + nxt->size;
        hdr->next = nxt->next;
        if (nxt->next) {
            nxt->next->prev = hdr;
        }
    }
    if (hdr->slab_size == 0 && hdr->prev && hdr->prev->is_free) {
        BlockHeader *prv = hdr->prev;
        prv->size += HEADER_SIZE + hdr->size;
        prv->next = hdr->next;
        if (hdr->next) {
            hdr->next->prev = prv;
        }
        hdr = prv;
    }

    BlockHeader *slab_start = hdr;
    while (slab_start->slab_size == 0 && slab_start->prev) {
        slab_start = slab_start->prev;
    }
    if (slab_start->slab_size > 0 && slab_start->is_free) {
        BlockHeader *walk = slab_start->next;
        int all_free = 1;
        while (walk && walk->slab_size == 0) {
            if (!walk->is_free) {
                all_free = 0;
                break;
            }
            walk = walk->next;
        }
        if (all_free) {
            BlockHeader *after = walk;
            if (slab_start->prev) {
                slab_start->prev->next = after;
            } else {
                heap->head = after;
            }
            if (after) {
                after->prev = slab_start->prev;
            }
            alloc_unmap_slab_locked(heap, slab_start);
        }
    }
}

/**
 * @brief Apply every queued cross-thread free. Caller holds heap->lock.
 *
 * Each RemoteFreeNode (stored intrusively in the freed payload)
 * carries the block generation observed at enqueue time. The drain
 * re-validates magic, liveness, owner identity, heap generation, and
 * the block generation snapshot before releasing the block — a stale
 * entry (block reused meanwhile, ABA) is discarded and charged to
 * stale_gen_rejects instead of freeing an innocent live block.
 * Entries whose slab was already destroyed are impossible here: the
 * heap refcount keeps slabs mapped until their blocks are drained.
 *
 * @param heap Heap whose queue to drain (lock held).
 */
void alloc_drain_quarantine_locked(ThreadHeap *heap) {
    RemoteFreeNode *node = heap->remote_free_head;
    heap->remote_free_head = NULL;

    while (node) {
        RemoteFreeNode *next_node = node->next;
        BlockHeader *hdr = node->hdr;
        uint64_t expected_block_gen = node->block_gen;

        if (hdr && hdr->magic == MAGIC_LIVE && !hdr->is_free &&
            hdr->owner_heap == heap && hdr->owner_heap_gen == heap->heap_gen &&
            hdr->block_gen == expected_block_gen) {
            hdr->is_free = 1;
            hdr->requested_size = 0;
            hdr->block_gen = 0;
            hdr->magic = MAGIC_FREED;
            alloc_release_block_locked(heap, hdr);
        } else if (hdr) {
            heap->stale_gen_rejects++;
        }
        node = next_node;
    }
}
