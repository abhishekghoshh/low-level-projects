/*
 * test_arena.c — Unit tests for the arena (bump) allocator (arena.c).
 *
 * Covers: init failure modes, default + custom alignment, reset reuse,
 * capacity exhaustion (offset untouched on failure), external-buffer
 * arenas (aligned-up start, never munmap'ed), zero-size/null safety,
 * and destroy idempotence. Built and run via `make test-unit`;
 * exits 0 iff every check passes.
 */

#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "allocator.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void check(int cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/**
 * @brief True iff @p p is aligned to @p align bytes.
 * @param p Pointer to test.
 * @param align Alignment quantum.
 * @return 1 if aligned, 0 otherwise.
 */
static int is_aligned(const void *p, size_t align) {
    return ((uintptr_t)p % align) == 0;
}

/**
 * @brief Test init failure modes and the basic alloc/reset lifecycle.
 */
static void test_init_and_basic(void) {
    Arena arena;
    check(arena_init(NULL, 4096) == -1, "arena_init rejects NULL arena");
    check(arena_init(&arena, 0) == -1, "arena_init rejects zero capacity");
    check(arena_init(&arena, 4096) == 0, "arena_init succeeds");
    check(arena.owns_buffer == 1, "arena_init owns its buffer");
    check(arena.offset == 0, "fresh arena offset is 0");
    check(is_aligned(arena.buffer, alignof(max_align_t)),
          "arena buffer is max_align_t-aligned");

    char *msg = (char *)arena_alloc(&arena, 32);
    check(msg != NULL, "arena_alloc returns memory");
    check(is_aligned(msg, alignof(max_align_t)), "payload is aligned");
    strcpy(msg, "request-scoped");
    check(strcmp(msg, "request-scoped") == 0, "payload is writable");

    arena_reset(&arena);
    check(arena.offset == 0, "arena_reset zeroes the bump pointer");

    int *nums = (int *)arena_alloc(&arena, 10 * sizeof(int));
    check((uint8_t *)nums == arena.buffer, "alloc after reset reuses offset 0");
    nums[0] = 42;
    check(nums[0] == 42, "reused memory is writable");

    arena_destroy(&arena);
    check(arena.buffer == NULL && arena.capacity == 0 && arena.offset == 0,
          "destroy zeroes the arena");
    arena_destroy(&arena); /* Idempotent: must not crash or double-munmap. */
    check(1, "double destroy is a harmless no-op");
    arena_destroy(NULL);
    check(1, "destroy(NULL) is a harmless no-op");
    arena_reset(NULL);
    check(1, "reset(NULL) is a harmless no-op");
}

/**
 * @brief Test custom alignment (64-byte, cache-line style) and fallback.
 */
static void test_alignment(void) {
    Arena arena;
    check(arena_init(&arena, 8192) == 0, "alignment arena init");

    void *first = arena_alloc(&arena, 1);
    check(first != NULL, "1-byte alloc succeeds");
    double *vec = (double *)arena_alloc_aligned(&arena, 8 * sizeof(double), 64);
    check(vec != NULL, "64-aligned alloc succeeds");
    check(is_aligned(vec, 64), "64-aligned pointer really is 64-aligned");
    vec[0] = 3.14159;
    check(vec[0] > 3.14 && vec[0] < 3.15, "aligned payload writable");

    /* Non-power-of-two alignment falls back to max_align_t. */
    void *odd = arena_alloc_aligned(&arena, 16, 24);
    check(odd != NULL && is_aligned(odd, alignof(max_align_t)),
          "non-power-of-two alignment falls back to default");

    /* Zero alignment also falls back. */
    void *zero = arena_alloc_aligned(&arena, 16, 0);
    check(zero != NULL && is_aligned(zero, alignof(max_align_t)),
          "zero alignment falls back to default");

    check(arena_alloc(&arena, 0) == NULL, "zero-size alloc returns NULL");
    check(arena_alloc(NULL, 16) == NULL, "alloc on NULL arena returns NULL");
    arena_destroy(&arena);
}

/**
 * @brief Test exhaustion: oversize requests fail without moving offset.
 */
static void test_exhaustion(void) {
    Arena arena;
    check(arena_init(&arena, 256) == 0, "exhaustion arena init");

    void *p = arena_alloc(&arena, 200);
    check(p != NULL, "200 of 256 bytes succeeds");
    size_t before = arena.offset;
    check(arena_alloc(&arena, 128) == NULL, "oversize request fails");
    check(arena.offset == before, "failed alloc leaves offset unchanged");
    check(arena_alloc(&arena, SIZE_MAX) == NULL, "huge request fails cleanly");
    check(arena.offset == before, "huge failed alloc leaves offset unchanged");

    /* Alignment padding counts against capacity. */
    Arena small;
    check(arena_init(&small, 32) == 0, "small arena init");
    void *a = arena_alloc(&small, 8);
    check(a != NULL, "small first alloc");
    check(arena_alloc_aligned(&small, 8, 4096) == NULL,
          "alignment padding beyond capacity fails");
    arena_destroy(&small);
    arena_destroy(&arena);
}

/**
 * @brief Test arenas over caller-supplied buffers.
 */
static void test_external_buffer(void) {
    uint8_t stack_buf[1024];
    Arena arena;
    check(arena_init_from_buffer(&arena, stack_buf, sizeof(stack_buf)) == 0,
          "external-buffer init succeeds");
    check(arena.owns_buffer == 0, "external arena does not own its buffer");
    check(is_aligned(arena.buffer, alignof(max_align_t)),
          "external buffer start aligned up");
    check(arena.capacity <= sizeof(stack_buf), "capacity excludes slack");
    check(arena.capacity + (size_t)(arena.buffer - stack_buf) == sizeof(stack_buf),
          "capacity + slack == supplied size");

    void *p = arena_alloc(&arena, 256);
    check(p != NULL, "external alloc succeeds");
    check(arena_alloc(&arena, 2048) == NULL, "external oversize fails");

    /* Destroy must NOT munmap the stack buffer. */
    arena_destroy(&arena);
    stack_buf[0] = 0x5A;
    check(stack_buf[0] == 0x5A, "stack buffer untouched by destroy");

    /* Misaligned caller buffer: start rounds up, capacity shrinks. */
    Arena mis;
    uint8_t raw[1024];
    check(arena_init_from_buffer(&mis, raw + 1, sizeof(raw) - 1) == 0,
          "misaligned buffer init succeeds");
    check(is_aligned(mis.buffer, alignof(max_align_t)),
          "misaligned start rounded up");
    arena_destroy(&mis);

    /* Failure modes. */
    Arena bad;
    check(arena_init_from_buffer(NULL, stack_buf, 64) == -1, "NULL arena rejected");
    check(arena_init_from_buffer(&bad, NULL, 64) == -1, "NULL buffer rejected");
    /* 1 byte is below every platform's alignof(max_align_t) (8 or 16). */
    check(arena_init_from_buffer(&bad, stack_buf, 1) == -1,
          "undersized buffer rejected");
}

/**
 * @brief Test that many small allocations pack without per-object headers.
 */
static void test_packing(void) {
    Arena arena;
    check(arena_init(&arena, 4096) == 0, "packing arena init");
    enum { N = 100 };
    int *ptrs[N];
    for (int i = 0; i < N; i++) {
        ptrs[i] = (int *)arena_alloc(&arena, sizeof(int));
        check(ptrs[i] != NULL, "packing alloc succeeds");
        if (ptrs[i]) {
            *ptrs[i] = i;
        }
    }
    int intact = 1;
    for (int i = 0; i < N; i++) {
        if (!ptrs[i] || *ptrs[i] != i) {
            intact = 0;
        }
    }
    check(intact, "all packed payloads intact");
    /* 100 ints of 4 B rounded to 16 B slots = 1600 B; no headers charged. */
    check(arena.offset == (size_t)N * alignof(max_align_t) ||
              arena.offset <= (size_t)N * sizeof(int) + (size_t)N * 12,
          "offset charges alignment only, no headers");
    arena_destroy(&arena);
}

/**
 * @brief Test entry point: run every arena scenario, report counts.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_init_and_basic();
    test_alignment();
    test_exhaustion();
    test_external_buffer();
    test_packing();
    printf("test_arena: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
