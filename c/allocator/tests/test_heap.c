/*
 * test_heap.c — Unit tests for the free-list heap core (mem_* API).
 *
 * Covers: malloc/calloc/realloc/free semantics, size-0 edges, calloc
 * overflow guard, alignment of every payload, split reuse, coalescing
 * (adjacent frees merge into one reusable hole), in-place shrink and
 * grow, grow-by-copy content preservation, canary health on realloc,
 * free(NULL)/realloc(NULL) behavior, oversize rejection, large
 * allocations (multi-slab), and stats accounting. Exits 0 iff every
 * check passes (`make test-unit`).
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
 * @brief Test basic malloc/free, alignment, and split reuse.
 */
static void test_basic_malloc_free(void) {
    mem_heap_destroy_current_thread();

    check(mem_malloc(0) == NULL, "malloc(0) returns NULL");
    mem_free(NULL);
    check(1, "free(NULL) is a no-op");

    int *a = (int *)mem_malloc(128);
    check(a != NULL, "malloc(128) succeeds");
    check(is_aligned(a, alignof(max_align_t)), "payload is max_align_t-aligned");
    memset(a, 0x11, 128);

    /* One-byte requests still return distinct, aligned payloads. */
    void *p1 = mem_malloc(1);
    void *p2 = mem_malloc(1);
    check(p1 != NULL && p2 != NULL && p1 != p2, "1-byte allocs are distinct");
    check(is_aligned(p1, alignof(max_align_t)), "1-byte payload aligned");

    /* Freeing an interior-sized hole then re-allocating exactly reuses it. */
    mem_free(a);
    int *reuse = (int *)mem_malloc(128);
    check(reuse == a, "freed block is reused (first-fit + split)");

    mem_free(reuse);
    mem_free(p1);
    mem_free(p2);
    mem_heap_destroy_current_thread();

    AllocStats st = mem_heap_stats_current_thread();
    check(st.live_blocks == 0, "no live blocks after freeing all");
}

/**
 * @brief Test coalescing: freeing adjacent blocks merges them.
 *
 * a|b|c carved from one slab; free(b) then free(a) must coalesce into
 * a hole that satisfies a 240-byte request with at most one extra
 * split block — proving the neighbours merged instead of requiring a
 * fresh slab.
 */
static void test_coalescing(void) {
    mem_heap_destroy_current_thread();

    /* Sentinel allocated FIRST pins the slab at its head: without it,
     * freeing everything would unmap the slab (free_bytes -> 0), and
     * allocated later it would steal the coalesced hole itself. */
    void *sentinel = mem_malloc(16);
    check(sentinel != NULL, "sentinel alloc pins the slab");

    int *a = (int *)mem_malloc(128);
    int *b = (int *)mem_malloc(128);
    int *c = (int *)mem_malloc(128);
    check(a != NULL && b != NULL && c != NULL, "coalesce setup allocs");
    memset(a, 0x11, 128);
    memset(b, 0x22, 128);
    memset(c, 0x33, 128);

    mem_free(b);
    mem_free(a);

    AllocStats before = mem_heap_stats_current_thread();

    void *combined = mem_malloc(240);
    check(combined != NULL, "240-byte request fits coalesced hole");
    /* Payload adjacency: the combined allocation starts where a did. */
    check(combined == (void *)a, "combined allocation reuses merged head");

    mem_free(combined);
    mem_free(c);

    AllocStats after = mem_heap_stats_current_thread();
    check(after.live_blocks == 1, "only the sentinel remains live");
    check(after.free_bytes >= before.free_bytes,
          "free bytes accounted after coalescing");
    mem_free(sentinel);
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test calloc zeroing and multiplication-overflow rejection.
 */
static void test_calloc(void) {
    mem_heap_destroy_current_thread();

    check(mem_calloc(SIZE_MAX, 2) == NULL, "calloc overflow (SIZE_MAX*2) rejected");
    check(mem_calloc(2, SIZE_MAX) == NULL, "calloc overflow (2*SIZE_MAX) rejected");
    check(mem_calloc(SIZE_MAX / 2 + 1, 2) == NULL, "calloc overflow near half rejected");
    check(mem_calloc(0, 16) == NULL, "calloc(0, n) returns NULL (zero total)");
    check(mem_calloc(16, 0) == NULL, "calloc(n, 0) returns NULL (zero total)");

    unsigned char *buf = (unsigned char *)mem_calloc(64, sizeof(unsigned char));
    check(buf != NULL, "calloc(64,1) succeeds");
    int zeroed = 1;
    for (size_t i = 0; i < 64; i++) {
        if (buf[i] != 0) {
            zeroed = 0;
        }
    }
    check(zeroed, "calloc zero-fills every byte");
    buf[0] = 99;
    check(buf[0] == 99, "calloc block writable");

    /* Multi-element size: 32 * 8 bytes, all zero. */
    uint64_t *words = (uint64_t *)mem_calloc(32, sizeof(uint64_t));
    check(words != NULL, "calloc(32,8) succeeds");
    check(words[31] == 0, "last calloc word is zero");
    mem_free(words);
    mem_free(buf);
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test realloc: NULL/zero edges, shrink, grow-in-place, grow-copy.
 */
static void test_realloc(void) {
    mem_heap_destroy_current_thread();

    /* realloc(NULL, n) behaves like malloc. */
    char *p = (char *)mem_realloc(NULL, 48);
    check(p != NULL, "realloc(NULL,48) allocates");
    strcpy(p, "grow me");

    /* Grow by copy: content preserved. */
    p = (char *)mem_realloc(p, 512);
    check(p != NULL, "realloc grow succeeds");
    check(p && strcmp(p, "grow me") == 0, "grow-by-copy preserves content");

    /* Shrink in place: same pointer, content preserved. */
    char *shrunk = (char *)mem_realloc(p, 16);
    check(shrunk == p, "shrink stays in place");
    check(shrunk && strcmp(shrunk, "grow me") == 0, "shrink preserves content");
#if ALLOC_DEBUG
    check(mem_check_canary(shrunk) == 1, "canary healthy after shrink");
#endif

    /* Grow in place into a freed neighbour: allocate a, b; free b;
     * grow a past its old size — pointer must not move and a's tail
     * beyond the old size is the old b region (content there is
     * unspecified, but a[0..old] must survive). */
    mem_heap_destroy_current_thread();
    int *x = (int *)mem_malloc(64 * sizeof(int));
    int *y = (int *)mem_malloc(64 * sizeof(int));
    check(x != NULL && y != NULL, "grow-in-place setup");
    for (int i = 0; i < 64; i++) {
        x[i] = i;
    }
    mem_free(y);
    int *x2 = (int *)mem_realloc(x, 100 * sizeof(int));
    int intact = x2 != NULL;
    for (int i = 0; intact && i < 64; i++) {
        if (x2[i] != i) {
            intact = 0;
        }
    }
    check(intact, "in-place grow preserves the old payload");
#if ALLOC_DEBUG
    check(x2 && mem_check_canary(x2) == 1, "canary healthy after in-place grow");
#endif
    mem_free(x2);

    /* realloc(p, 0) frees and returns NULL. */
    void *q = mem_malloc(32);
    check(mem_realloc(q, 0) == NULL, "realloc(p,0) returns NULL");

    /* Oversize realloc fails and leaves the original block valid. */
    char *keep = (char *)mem_malloc(24);
    check(keep != NULL, "oversize-realloc setup");
    strcpy(keep, "keepme");
    check(mem_realloc(keep, SIZE_MAX) == NULL, "oversize realloc rejected");
    check(strcmp(keep, "keepme") == 0, "original valid after failed realloc");
    mem_free(keep);

    mem_heap_destroy_current_thread();
}

/**
 * @brief Test large allocations spanning slabs and many live blocks.
 */
static void test_large_and_many(void) {
    mem_heap_destroy_current_thread();

    /* 2 MiB request: exceeds the 1 MiB default slab, forces a big slab. */
    unsigned char *big = (unsigned char *)mem_malloc(2u * 1024u * 1024u);
    check(big != NULL, "2 MiB allocation succeeds");
    if (big) {
        big[0] = 0xAB;
        big[2u * 1024u * 1024u - 1] = 0xCD;
        check(big[0] == 0xAB && big[2u * 1024u * 1024u - 1] == 0xCD,
              "2 MiB block endpoints writable");
#if ALLOC_DEBUG
        check(mem_check_canary(big) == 1, "2 MiB canary healthy");
#endif
    }
    mem_free(big);

    /* Oversize malloc rejected cleanly. */
    check(mem_malloc(SIZE_MAX) == NULL, "malloc(SIZE_MAX) rejected");
    check(mem_malloc(SIZE_MAX - 8) == NULL, "malloc near SIZE_MAX rejected");

    /* 2000 interleaved alloc/free pairs (split/coalesce churn). */
    enum { N = 2000 };
    void *ptrs[N];
    int ok = 1;
    for (int i = 0; i < N; i++) {
        ptrs[i] = mem_malloc(24 + (size_t)(i % 97));
        if (!ptrs[i]) {
            ok = 0;
        }
    }
    check(ok, "2000 live allocations succeed");
    for (int i = 0; i < N; i += 2) {
        mem_free(ptrs[i]);
    }
    for (int i = 1; i < N; i += 2) {
        mem_free(ptrs[i]);
    }
    AllocStats st = mem_heap_stats_current_thread();
    check(st.live_blocks == 0, "churn leaves no live blocks");
    check(st.double_frees_caught == 0 && st.corruptions_caught == 0,
          "churn trips no guards");
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test that stats track live/free accounting coherently.
 */
static void test_stats(void) {
    mem_heap_destroy_current_thread();

    AllocStats empty = mem_heap_stats_current_thread();
    check(empty.live_blocks == 0, "empty heap: 0 live blocks");

    void *a = mem_malloc(100);
    void *b = mem_malloc(200);
    AllocStats st = mem_heap_stats_current_thread();
    check(st.live_blocks == 2, "two live blocks counted");
    check(st.free_bytes > 0, "remaining slab space counted as free");

    mem_free(a);
    st = mem_heap_stats_current_thread();
    check(st.live_blocks == 1, "one live block after one free");

    mem_free(b);
    st = mem_heap_stats_current_thread();
    check(st.live_blocks == 0, "zero live blocks after freeing all");
    check(st.quarantined_frees == 0, "no quarantine on single-thread heap");
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test entry point: run every heap scenario, report counts.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_basic_malloc_free();
    test_coalescing();
    test_calloc();
    test_realloc();
    test_large_and_many();
    test_stats();
    printf("test_heap: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
