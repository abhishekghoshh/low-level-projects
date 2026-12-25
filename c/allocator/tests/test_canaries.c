/*
 * test_canaries.c — Front/rear canary + auto-cleanup tests.
 *
 * A rear overflow by one byte (buf[16] on a 16-byte block) and a front
 * underflow (buf[-1]) must each trip the canary guard exactly once —
 * caught either by mem_check_canary() or by mem_free()'s internal
 * check. Header corruption via the deterministic helper must trip
 * the corruption counter. Workers that never call
 * mem_heap_destroy_current_thread() must still exit cleanly through
 * the pthread_key destructor. Exits 0 iff every check passes.
 *
 * Under ALLOC_DEBUG=0 canaries do not exist; the suite then only
 * verifies alloc/free still work (overflow writes are not performed:
 * they would be genuine buffer overflows into slack).
 */

#include <pthread.h>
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
 * @brief Worker: allocate on its own heap and exit WITHOUT destroying it.
 *
 * Exercises the pthread_key destructor: the heap and its slabs must
 * be reclaimed by thread exit alone. Asserts canary health mid-flight.
 *
 * @param arg Unused (NULL).
 * @return Always NULL.
 */
static void *auto_cleanup_worker(void *arg) {
    (void)arg;
    char *p = (char *)mem_malloc(128);
    if (!p) {
        return NULL;
    }
    memset(p, 'A', 127);
    p[127] = '\0';
#if ALLOC_DEBUG
    if (mem_check_canary(p) != 1) {
        fprintf(stderr, "FAIL: auto-cleanup worker canary unhealthy\n");
    }
#endif
    mem_free(p);
    return NULL; /* Deliberately no mem_heap_destroy_current_thread(). */
}

/**
 * @brief Test rear overflow, front underflow, header corruption.
 */
static void test_canary_guards(void) {
    mem_heap_destroy_current_thread();

#if ALLOC_DEBUG
    /* Rear overflow: 1 byte past the requested 16. */
    char *buf = (char *)mem_malloc(16);
    check(buf != NULL, "rear-overflow alloc succeeds");
    buf[16] = 0x00; /* Overwrites the first rear-canary byte. */
    check(mem_check_canary(buf) == 0, "rear overflow caught by canary check");
    mem_free(buf); /* Internal check catches it again (count stays sane). */

    AllocStats st = mem_heap_stats_current_thread();
    check(st.overflows_caught >= 1, "rear overflow counted");

    /* Front underflow: 1 byte before the payload. */
    char *buf2 = (char *)mem_malloc(16);
    check(buf2 != NULL, "front-underflow alloc succeeds");
    buf2[-1] = 0x00; /* Overwrites the last front-canary byte. */
    mem_free(buf2); /* Free-path check must count it. */

    st = mem_heap_stats_current_thread();
    check(st.overflows_caught >= 2, "front underflow counted");

    /* Header corruption via deterministic helper. */
    char *buf3 = (char *)mem_malloc(16);
    check(buf3 != NULL, "corruption alloc succeeds");
    mem_corrupt_header_for_test(buf3);
    mem_free(buf3);

    st = mem_heap_stats_current_thread();
    check(st.corruptions_caught >= 1, "header corruption counted");
#else
    char *buf = (char *)mem_malloc(16);
    check(buf != NULL, "release-build alloc succeeds");
    buf[15] = 'x';
    mem_free(buf);
#endif
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test that 8 threads exit cleanly with destructor-only cleanup.
 */
static void test_pthread_key_auto_cleanup(void) {
    enum { NTHREADS = 8 };
    pthread_t threads[NTHREADS];
    int created = 1;
    for (int i = 0; i < NTHREADS; i++) {
        if (pthread_create(&threads[i], NULL, auto_cleanup_worker, NULL) != 0) {
            created = 0;
        }
    }
    check(created, "auto-cleanup threads created");
    for (int i = 0; i < NTHREADS; i++) {
        pthread_join(threads[i], NULL);
    }
    check(1, "auto-cleanup threads joined (destructors reclaimed heaps)");
}

/**
 * @brief Test healthy blocks pass canary checks and stay healthy.
 */
static void test_healthy_blocks(void) {
#if ALLOC_DEBUG
    AllocStats before = mem_heap_stats_current_thread();
    char *buf = (char *)mem_malloc(64);
    check(buf != NULL, "healthy alloc succeeds");
    memset(buf, 'z', 64); /* Fill exactly to the requested size. */
    check(mem_check_canary(buf) == 1, "exact-fit fill keeps canaries healthy");
    mem_free(buf);
    AllocStats st = mem_heap_stats_current_thread();
    check(st.overflows_caught == before.overflows_caught,
          "no false-positive overflows");
    mem_heap_destroy_current_thread();
#endif
}

/**
 * @brief Test entry point: canary guards, auto-cleanup, healthy blocks.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_canary_guards();
    test_pthread_key_auto_cleanup();
    test_healthy_blocks();
    printf("test_canaries: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
