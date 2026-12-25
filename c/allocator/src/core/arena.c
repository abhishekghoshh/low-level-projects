/*
 * arena.c — Bump (arena) allocator over a single contiguous region.
 *
 * Allocation is a pointer bump plus alignment padding: O(1), zero
 * per-object metadata, zero fragmentation between live objects.
 * Freeing is bulk-only (arena_reset / arena_destroy), which is the
 * right model when every object in the region shares a lifetime:
 * request-scoped buffers, parse trees, per-frame state.
 *
 * The arena is either mmap-owned (arena_init) or carved out of a
 * caller buffer (arena_init_from_buffer). Destroy only munmaps in
 * the owned case. Arenas are deliberately single-threaded: give each
 * thread/request its own Arena instead of synchronizing one.
 */

#include "alloc_internal.h"

/**
 * @brief Initialize an arena over a fresh anonymous mmap region.
 *
 * The requested capacity is rounded up to ALIGNMENT so the usable
 * region start and length are both aligned. mmap returns page-aligned
 * memory, which trivially satisfies the payload invariant.
 *
 * @param arena Arena to initialize (must be non-NULL).
 * @param capacity Requested capacity in bytes (rounded up internally).
 * @return 0 on success; -1 on NULL arena, zero capacity, or mmap failure.
 */
int arena_init(Arena *arena, size_t capacity) {
    if (!arena || capacity == 0) {
        return -1;
    }
    size_t aligned_cap = align_up_sz(capacity, ALIGNMENT);
    void *mem = mmap(NULL, aligned_cap, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return -1;
    }
    arena->buffer = (uint8_t *)mem;
    arena->capacity = aligned_cap;
    arena->offset = 0;
    arena->owns_buffer = 1;
    return 0;
}

/**
 * @brief Initialize an arena over caller-supplied memory (never unmapped).
 *
 * The buffer start is aligned up internally; the alignment slack is
 * subtracted from the reported capacity so `capacity` always counts
 * usable bytes from `buffer`.
 *
 * @param arena Arena to initialize (must be non-NULL).
 * @param buffer Caller buffer (must be non-NULL; ownership stays with caller).
 * @param capacity Buffer size in bytes (must be >= one alignment quantum).
 * @return 0 on success; -1 on invalid arguments.
 */
int arena_init_from_buffer(Arena *arena, void *buffer, size_t capacity) {
    if (!arena || !buffer || capacity < ALIGNMENT) {
        return -1;
    }
    uintptr_t addr = (uintptr_t)buffer;
    uintptr_t aligned_addr = align_up_sz(addr, ALIGNMENT);
    size_t adjustment = (size_t)(aligned_addr - addr);
    if (adjustment >= capacity) {
        return -1;
    }
    arena->buffer = (uint8_t *)aligned_addr;
    arena->capacity = capacity - adjustment;
    arena->offset = 0;
    arena->owns_buffer = 0;
    return 0;
}

/**
 * @brief Allocate @p size bytes from the arena at @p alignment.
 *
 * Computes current address, aligns it up, and checks padding+size
 * against remaining capacity with underflow-safe comparisons
 * (offset never exceeds capacity, so the subtractions are safe).
 * On failure offset is untouched — the arena stays usable.
 *
 * @param arena Live arena.
 * @param size Bytes requested (0 yields NULL).
 * @param alignment Required alignment (non-power-of-two falls back).
 * @return Aligned pointer, or NULL if the request does not fit.
 */
void *arena_alloc_aligned(Arena *arena, size_t size, size_t alignment) {
    if (!arena || !arena->buffer || size == 0) {
        return NULL;
    }
    uintptr_t current = (uintptr_t)(arena->buffer + arena->offset);
    uintptr_t aligned = align_up_sz(current, alignment);
    size_t padding = (size_t)(aligned - current);
    size_t remaining = arena->capacity - arena->offset;

    if (padding > remaining || size > remaining - padding) {
        return NULL; /* Out of arena space; offset unchanged. */
    }

    arena->offset += padding + size;
    return (void *)aligned;
}

/**
 * @brief Allocate @p size bytes at the default (max_align_t) alignment.
 * @param arena Live arena.
 * @param size Bytes requested (0 yields NULL).
 * @return Aligned pointer, or NULL if the request does not fit.
 */
void *arena_alloc(Arena *arena, size_t size) {
    return arena_alloc_aligned(arena, size, ALIGNMENT);
}

/**
 * @brief Reset the bump pointer to 0, invalidating every allocation.
 *
 * This is the whole point of arena allocation: freeing everything is
 * one store. Previously returned pointers dangle by design.
 *
 * @param arena Arena to reset (NULL accepted, ignored).
 */
void arena_reset(Arena *arena) {
    if (arena) {
        arena->offset = 0;
    }
}

/**
 * @brief Release arena storage (munmap only if the arena owns it).
 *
 * User-supplied buffers are left untouched (e.g. a stack array).
 * The Arena struct is zeroed so a second destroy is a harmless no-op.
 *
 * @param arena Arena to destroy (may be NULL).
 */
void arena_destroy(Arena *arena) {
    if (!arena) {
        return;
    }
    if (arena->owns_buffer && arena->buffer && arena->capacity > 0) {
        munmap(arena->buffer, arena->capacity);
    }
    arena->buffer = NULL;
    arena->capacity = 0;
    arena->offset = 0;
    arena->owns_buffer = 0;
}
