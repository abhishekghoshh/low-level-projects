#ifndef CUSTOM_ALLOCATOR_H
#define CUSTOM_ALLOCATOR_H

#include <stddef.h>
#include <stdint.h>

/**
 * @file allocator.h
 * @brief Public contract of the custom memory allocator.
 *
 * Two allocators live here:
 *  - Arena (bump) allocator: O(1) allocation, bulk free via reset/destroy.
 *    For request-scoped scratch memory whose objects share a lifetime.
 *  - Thread-local free-list heap (mem_* API): general malloc/calloc/
 *    realloc/free semantics on per-thread heaps backed by mmap slabs,
 *    with splitting/coalescing, front+rear canaries (debug builds),
 *    cross-thread free quarantine, and generation-based ABA guards.
 *
 * The mem_* functions are deliberately NOT named malloc()/free():
 * interposing the process-global malloc is fragile (libc internals,
 * static-init order, recursion during pthread setup). Callers opt in
 * explicitly. See docs/10-known-issues.md.
 *
 * Set ALLOC_DEBUG to 0 at compile time (-DALLOC_DEBUG=0) to disable
 * canaries and poisoning; the default (1) enables them.
 */
#ifndef ALLOC_DEBUG
#define ALLOC_DEBUG 1
#endif

/* ---------------- Arena Allocator ---------------- */

/**
 * @brief A contiguous bump-allocation arena.
 *
 * `buffer` + `capacity` describe the usable region (already aligned up
 * to alignof(max_align_t) at init). `offset` is the bump pointer.
 * `owns_buffer` is 1 when the arena mmap'ed the memory itself (and so
 * arena_destroy() must munmap it) and 0 when the caller supplied it.
 * Not thread-safe: one arena per thread/request is the intended use.
 */
typedef struct Arena {
    uint8_t *buffer;    /**< Start of the aligned usable region. */
    size_t capacity;    /**< Usable bytes from @c buffer to region end. */
    size_t offset;      /**< Bytes handed out so far (bump pointer). */
    int owns_buffer;    /**< 1 if mmap'ed (destroy munmaps), 0 if user-supplied. */
} Arena;

/**
 * @brief Initialize an arena over a fresh anonymous mmap region.
 * @param arena Arena to initialize (must be non-NULL).
 * @param capacity Requested capacity in bytes (rounded up to alignment).
 * @return 0 on success; -1 on NULL arena, zero capacity, or mmap failure.
 */
int arena_init(Arena *arena, size_t capacity);

/**
 * @brief Initialize an arena over caller-supplied memory (never unmapped).
 *
 * The buffer start is aligned up internally; the alignment slack is
 * subtracted from the reported capacity.
 *
 * @param arena Arena to initialize (must be non-NULL).
 * @param buffer Caller buffer (must be non-NULL; ownership stays with caller).
 * @param capacity Buffer size in bytes (must be >= one alignment quantum).
 * @return 0 on success; -1 on invalid arguments.
 */
int arena_init_from_buffer(Arena *arena, void *buffer, size_t capacity);

/**
 * @brief Allocate @p size bytes from the arena (default alignment).
 * @param arena Live arena.
 * @param size Bytes requested (0 yields NULL).
 * @return Aligned pointer, or NULL if the request does not fit.
 */
void *arena_alloc(Arena *arena, size_t size);

/**
 * @brief Allocate @p size bytes aligned to @p alignment.
 *
 * Non-power-of-two (or zero) alignments fall back to
 * alignof(max_align_t). Padding counts against capacity.
 *
 * @param arena Live arena.
 * @param size Bytes requested (0 yields NULL).
 * @param alignment Required alignment of the returned pointer.
 * @return Aligned pointer, or NULL if the request does not fit.
 */
void *arena_alloc_aligned(Arena *arena, size_t size, size_t alignment);

/**
 * @brief Reset the bump pointer to 0, invalidating every allocation.
 *
 * O(1) bulk free: the signature of arena allocation. Previously
 * returned pointers become dangling by design — do not touch them.
 *
 * @param arena Arena to reset (NULL accepted, ignored).
 */
void arena_reset(Arena *arena);

/**
 * @brief Release arena storage (munmap only if the arena owns it).
 *
 * Safe on a zeroed Arena and on NULL. User-supplied buffers are left
 * untouched. The Arena struct is zeroed afterwards.
 *
 * @param arena Arena to destroy (may be NULL).
 */
void arena_destroy(Arena *arena);

/* ---------------- Thread-Local Free-List Heap ---------------- */

/**
 * @brief Point-in-time counters for one thread's heap (see
 *        mem_heap_stats_current_thread()).
 *
 * `stale_gen_rejects` sums the heap-local ABA rejects plus the process
 * global count; `stray_ptr_rejects` is the process-global slab-guard
 * count (a stray pointer may have no owner heap to charge).
 */
typedef struct AllocStats {
    size_t live_blocks;          /**< Currently allocated blocks. */
    size_t free_bytes;           /**< Usable bytes in free blocks. */
    size_t quarantined_frees;    /**< Cross-thread frees ever enqueued here. */
    size_t double_frees_caught;  /**< Double frees rejected by the magic guard. */
    size_t corruptions_caught;   /**< Header corruptions rejected. */
    size_t overflows_caught;     /**< Front/rear canary breaches caught. */
    size_t stale_gen_rejects;    /**< ABA generation mismatches rejected. */
    size_t stray_ptr_rejects;    /**< Pointers outside every slab rejected. */
} AllocStats;

/**
 * @brief Allocate @p size bytes on the calling thread's heap.
 *
 * Threads own separate heaps, so the common path takes no global lock.
 * The block is surrounded by canaries and poison-filled when
 * ALLOC_DEBUG is on. Thread-safe; cross-thread mem_free() of the
 * result is supported (see mem_free_dbg).
 *
 * @param size Bytes requested (0 yields NULL).
 * @param file Caller source file (from the mem_malloc macro).
 * @param line Caller source line (from the mem_malloc macro).
 * @return Pointer to the payload (>= size usable bytes), or NULL.
 */
void *mem_malloc_dbg(size_t size, const char *file, int line);

/**
 * @brief Allocate zero-filled memory for @p nmemb elements of @p size bytes.
 *
 * Overflow-checked: returns NULL if nmemb*size would overflow size_t.
 *
 * @param nmemb Element count.
 * @param size Bytes per element.
 * @param file Caller source file.
 * @param line Caller source line.
 * @return Zeroed pointer, or NULL on overflow/OOM/zero total.
 */
void *mem_calloc_dbg(size_t nmemb, size_t size, const char *file, int line);

/**
 * @brief Resize a block, preserving min(old, new) bytes of content.
 *
 * NULL @p ptr behaves like mem_malloc_dbg; size 0 frees and returns
 * NULL. Shrinking may split in place; growing may reuse an adjacent
 * free block in place (same thread only), otherwise allocate-copy-free
 * (which also migrates cross-thread blocks to the caller's heap).
 *
 * @param ptr Block from mem_malloc_dbg/mem_calloc_dbg (or NULL).
 * @param size New requested size in bytes.
 * @param file Caller source file.
 * @param line Caller source line.
 * @return Pointer to the (possibly moved) block, or NULL on failure
 *         (original block still valid on allocation failure).
 */
void *mem_realloc_dbg(void *ptr, size_t size, const char *file, int line);

/**
 * @brief Return a block to its owning heap.
 *
 * The pointer is validated before any header dereference: slab
 * membership, heap/block generation, magic, and (debug) canaries.
 * Double frees, corrupted headers, and stray pointers are rejected
 * with a stderr diagnostic and counted in AllocStats — never a crash.
 * Freeing a block owned by another thread (including an exited one)
 * enqueues it on the owner's quarantine list for deferred release.
 *
 * @param ptr Block to free (NULL is a no-op, like free(NULL)).
 * @param file Caller source file.
 * @param line Caller source line.
 */
void mem_free_dbg(void *ptr, const char *file, int line);

/**
 * @brief Verify front+rear canaries of a live block.
 * @param ptr Block from mem_malloc_dbg/mem_calloc_dbg.
 * @param file Caller source file.
 * @param line Caller source line.
 * @return 1 if intact (or canaries compiled out), 0 otherwise.
 */
int mem_check_canary_dbg(void *ptr, const char *file, int line);

#define mem_malloc(sz)      mem_malloc_dbg((sz), __FILE__, __LINE__)
#define mem_calloc(n, sz)   mem_calloc_dbg((n), (sz), __FILE__, __LINE__)
#define mem_realloc(p, sz)  mem_realloc_dbg((p), (sz), __FILE__, __LINE__)
#define mem_free(p)         mem_free_dbg((p), __FILE__, __LINE__)
#define mem_check_canary(p) mem_check_canary_dbg((p), __FILE__, __LINE__)

/**
 * @brief Drain the current thread's cross-thread free quarantine now.
 *
 * Normally draining is lazy (next mem_malloc_dbg / stats call /
 * thread exit). Call this when a thread wants remote frees applied
 * promptly, e.g. before asserting live_blocks == 0.
 */
void mem_heap_drain_quarantine(void);

/**
 * @brief Unmap every slab of the current thread's heap immediately.
 *
 * Live blocks become dangling. The heap object itself stays
 * registered and initialized, so later allocations still work.
 * Threads normally rely on the pthread_key destructor instead;
 * this is for tests and explicit teardown.
 */
void mem_heap_destroy_current_thread(void);

/**
 * @brief Snapshot counters for the calling thread's heap.
 *
 * Drains the quarantine queue first, so the snapshot reflects every
 * cross-thread free enqueued so far.
 *
 * @return Current-thread statistics (zeroed if no heap could be made).
 */
AllocStats mem_heap_stats_current_thread(void);

/**
 * @brief TEST ONLY: scribble the block magic to force a corruption reject.
 *
 * Deterministic alternative to writing raw offsets relative to the
 * payload pointer. Not thread-safe; call only when no other thread
 * can touch @p ptr.
 *
 * @param ptr Live block pointer (NULL/stray accepted, ignored).
 */
void mem_corrupt_header_for_test(void *ptr);

/**
 * @brief TEST ONLY: increment the block generation to simulate ABA staleness.
 *
 * Effective when called between a cross-thread mem_free() enqueue and
 * the owner's quarantine drain: the drain then rejects the entry.
 * Not thread-safe; see mem_corrupt_header_for_test.
 *
 * @param ptr Live (or quarantined) block pointer.
 */
void mem_bump_block_gen_for_test(void *ptr);

#endif /* CUSTOM_ALLOCATOR_H */
