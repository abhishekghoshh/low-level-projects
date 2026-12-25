/*
 * heap_free.c — mem_free_dbg / mem_realloc_dbg / mem_check_canary_dbg.
 *
 * Every entry point runs the same validation ladder BEFORE trusting
 * the pointer (see heap_guard.c):
 *   slab membership -> heap registration/generation -> header magic
 *   and block generation -> canaries.
 * Only then does it act:
 *   - same-thread free: poison, coalesce, maybe unmap slab
 *   - cross-thread free (owner != caller, or owner exited):
 *     enqueue a RemoteFreeNode intrusively in the payload onto the
 *     owner's quarantine list; if the owner already exited, drain
 *     immediately and drop a reference (final release may unmap the
 *     heap object). The owner drains lazily on its next allocation,
 *     stats call, explicit drain, or exit.
 *   - realloc: shrink in place (split), grow in place when the next
 *     block is a free same-slab neighbour (caller == owner only),
 *     else allocate-copy-free — which also migrates cross-thread
 *     blocks onto the caller's heap with correct locality.
 *
 * The quarantine node lives in the payload's first bytes, which
 * requires requested_size >= sizeof(RemoteFreeNode): every span is
 * at least HEADER-flanked usable space and, in the degenerate case,
 * the node still fits because a live block's payload span is
 * CANARY_SIZE + requested + CANARY_SIZE, and the minimum live span
 * (one alignment quantum + canaries) exceeds the 24-byte node on
 * LP64. See docs/10-known-issues.md.
 */

#include "alloc_internal.h"

/**
 * @brief Return a block to its owning heap (guarded; see file header).
 *
 * NULL is a no-op (like free(NULL)). Stray, double-freed, corrupted,
 * and generation-stale pointers are rejected with one stderr line
 * and a counter bump — the heap structure is never touched on a
 * reject path. Cross-thread frees enqueue instead of mutating a
 * possibly-exited owner's lists under the wrong lock discipline.
 *
 * @param ptr Block to free (may be NULL/stray/corrupt: all handled).
 * @param file Caller source file.
 * @param line Caller source line.
 */
void mem_free_dbg(void *ptr, const char *file, int line) {
    if (!ptr) {
        return;
    }
    BlockHeader *hdr = NULL;
    ThreadHeap *slab_heap = NULL;
    uint64_t slab_gen = 0;
    if (!alloc_lookup_slab_for_payload(ptr, &hdr, &slab_heap, &slab_gen,
                                       file, line)) {
        return; /* Stray/wild pointer: never dereferenced. */
    }

    ThreadHeap *caller = alloc_current_heap();
    ThreadHeap *owner = alloc_acquire_registered_heap(slab_heap, slab_gen,
                                                      file, line);
    if (!owner) {
        return; /* Stale heap generation: ABA reject. */
    }

    if (!alloc_validate_header(owner, hdr, file, line)) {
        alloc_release_registered_heap(owner); /* unlock + unpin */
        return;
    }
    (void)alloc_check_canaries(owner, hdr, file, line);

    if (owner != caller || owner->exited) {
        /* Quarantine: hand the block back on the owner's queue.
         * The node reuses the payload's first bytes; the block
         * stays LIVE until the owner drains it, so a second free
         * of the same pointer enqueues a duplicate whose drain
         * generation check (block_gen zeroed on release) rejects. */
        RemoteFreeNode *node = (RemoteFreeNode *)ptr;
        node->hdr = hdr;
        node->block_gen = hdr->block_gen;
        node->next = owner->remote_free_head;
        owner->remote_free_head = node;
        owner->quarantined_frees++;

        if (owner->exited) {
            alloc_drain_quarantine_locked(owner);
            alloc_heap_release_ref_locked(owner); /* unlocks owner->lock */
            alloc_unpin_maybe_destroy(owner);     /* drop the acquire pin */
            return;
        }
        alloc_release_registered_heap(owner);
        return;
    }

    hdr->is_free = 1;
    hdr->requested_size = 0;
    hdr->block_gen = 0;
    hdr->magic = MAGIC_FREED;
    alloc_release_block_locked(owner, hdr);
    alloc_release_registered_heap(owner);
}

/**
 * @brief Resize a block (guarded; in-place when safe, else copy).
 *
 * NULL ptr allocates; size 0 frees. Same ladder as mem_free_dbg.
 * In-place shrink splits the tail (canary re-laid at the new end).
 * In-place grow absorbs a free same-slab next block when the caller
 * owns the heap and the merged span fits — no copy, no migration.
 * Otherwise: allocate on the caller's heap, copy min(old,new)
 * requested bytes, then free the old block (cross-thread frees
 * quarantine automatically). On allocation failure the original
 * block is untouched and NULL is returned, mirroring realloc(3).
 *
 * @param ptr Block to resize (or NULL to allocate).
 * @param size New requested size in bytes.
 * @param file Caller source file.
 * @param line Caller source line.
 * @return Pointer to the (possibly moved) block, or NULL.
 */
void *mem_realloc_dbg(void *ptr, size_t size, const char *file, int line) {
    if (!ptr) {
        return mem_malloc_dbg(size, file, line);
    }
    if (size == 0) {
        mem_free_dbg(ptr, file, line);
        return NULL;
    }
    /* Same overflow headroom as mem_malloc_dbg (see heap_alloc.c). */
    if (size > SIZE_MAX - (2u * CANARY_SIZE) - ALIGNMENT - HEADER_SIZE -
                 PAGE_SIZE) {
        return NULL;
    }

    BlockHeader *hdr = NULL;
    ThreadHeap *slab_heap = NULL;
    uint64_t slab_gen = 0;
    if (!alloc_lookup_slab_for_payload(ptr, &hdr, &slab_heap, &slab_gen,
                                       file, line)) {
        return NULL;
    }

    ThreadHeap *caller = alloc_current_heap();
    ThreadHeap *owner = alloc_acquire_registered_heap(slab_heap, slab_gen,
                                                      file, line);
    if (!owner || !caller) {
        return NULL;
    }

    size_t needed_span = align_up_sz(size + (2u * CANARY_SIZE), ALIGNMENT);
    if (needed_span < MIN_BLOCK_SPAN) {
        needed_span = MIN_BLOCK_SPAN; /* mirror mem_malloc_dbg's floor */
    }
    if (!alloc_validate_header(owner, hdr, file, line)) {
        alloc_release_registered_heap(owner);
        return NULL;
    }
    (void)alloc_check_canaries(owner, hdr, file, line);
    size_t old_req = hdr->requested_size;

    if (owner == caller) {
        /* In-place shrink: split the tail off, re-lay the rear canary. */
        if (hdr->size >= needed_span) {
            alloc_split_block(owner, hdr, needed_span);
            hdr->requested_size = size;
#if ALLOC_DEBUG
            memset(payload_from_header(hdr) + size, CANARY_BYTE, CANARY_SIZE);
#endif
            alloc_release_registered_heap(owner);
            return ptr;
        }
        /* In-place grow: absorb a free same-slab neighbour. */
        BlockHeader *nxt = hdr->next;
        if (nxt && nxt->is_free && nxt->slab_size == 0 &&
            hdr->size + HEADER_SIZE + nxt->size >= needed_span) {
            hdr->size += HEADER_SIZE + nxt->size;
            hdr->next = nxt->next;
            if (nxt->next) {
                nxt->next->prev = hdr;
            }
            alloc_split_block(owner, hdr, needed_span);
            hdr->requested_size = size;
#if ALLOC_DEBUG
            memset(payload_from_header(hdr) + size, CANARY_BYTE, CANARY_SIZE);
#endif
            alloc_release_registered_heap(owner);
            return ptr;
        }
    }
    alloc_release_registered_heap(owner);

    /* Grow by copy (also the cross-thread migration path). */
    void *new_ptr = mem_malloc_dbg(size, file, line);
    if (!new_ptr) {
        return NULL; /* Original block still valid, mirroring realloc(3). */
    }
    size_t copy_bytes = old_req < size ? old_req : size;
    memcpy(new_ptr, ptr, copy_bytes);
    mem_free_dbg(ptr, file, line);
    return new_ptr;
}

/**
 * @brief Verify front+rear canaries of a (possibly remote) live block.
 *
 * Runs the full ladder (slab -> heap -> header -> canaries) under
 * the owner's lock, so it is safe to call on blocks owned by other
 * threads, including exited ones whose slabs are still mapped.
 *
 * @param ptr Block to check.
 * @param file Caller source file.
 * @param line Caller line.
 * @return 1 if intact (or canaries compiled out), 0 otherwise.
 */
int mem_check_canary_dbg(void *ptr, const char *file, int line) {
    if (!ptr) {
        return 0;
    }
    BlockHeader *hdr = NULL;
    ThreadHeap *slab_heap = NULL;
    uint64_t slab_gen = 0;
    if (!alloc_lookup_slab_for_payload(ptr, &hdr, &slab_heap, &slab_gen,
                                       file, line)) {
        return 0;
    }
    ThreadHeap *heap = alloc_acquire_registered_heap(slab_heap, slab_gen,
                                                     file, line);
    if (!heap) {
        return 0;
    }
    int ok = alloc_validate_header(heap, hdr, file, line) &&
             alloc_check_canaries(heap, hdr, file, line);
    alloc_release_registered_heap(heap);
    return ok;
}

/**
 * @brief TEST ONLY: scribble the block magic (forces a corruption reject).
 *
 * Goes through the slab lookup so the helper itself is safe on stray
 * pointers. Deterministic alternative to raw offset arithmetic in
 * tests. Call only when no other thread can touch @p ptr.
 *
 * @param ptr Live block pointer (NULL/stray accepted, ignored).
 */
void mem_corrupt_header_for_test(void *ptr) {
    BlockHeader *hdr = NULL;
    if (!alloc_lookup_slab_for_payload(ptr, &hdr, NULL, NULL,
                                       __FILE__, __LINE__)) {
        return;
    }
    hdr->magic = 0xBAD0BAD0u;
}

/**
 * @brief TEST ONLY: increment the block generation (simulates ABA staleness).
 *
 * Most meaningful between a cross-thread mem_free() enqueue and the
 * owner's quarantine drain: the queued snapshot then mismatches and
 * the drain discards the entry. Call only when no other thread can
 * touch @p ptr.
 *
 * @param ptr Live (or quarantined) block pointer.
 */
void mem_bump_block_gen_for_test(void *ptr) {
    BlockHeader *hdr = NULL;
    if (!alloc_lookup_slab_for_payload(ptr, &hdr, NULL, NULL,
                                       __FILE__, __LINE__)) {
        return;
    }
    hdr->block_gen++;
}
