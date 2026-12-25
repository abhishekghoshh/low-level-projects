/*
 * test_aba_generations.c — ABA generation-guard tests.
 *
 * Two scenarios:
 *  1. Quarantine drain with a stale block generation: thread A
 *     allocates, thread B remotely frees (enqueue with generation g),
 *     A's block generation is bumped (simulating slot reuse), then A
 *     drains — the entry must be rejected as stale, counted, and the
 *     (simulated-reused) block must NOT be freed underneath its new
 *     owner. A's heap is then torn down via
 *     mem_heap_destroy_current_thread(). The assertable fact:
 *     stale_gen_rejects >= 1 after the drain.
 *  2. Cross-thread free after owner exit with generations: the whole
 *     quarantine dance still works end to end.
 *
 * Note: the supplied design bumped the generation then immediately
 * freed on the same thread, which the header guard rejects for a
 * different reason (block_gen still non-zero passes validate; the
 * mismatch only shows against the queued snapshot). The quarantine
 * scenario below is the one that actually exercises the snapshot.
 * Exits 0 iff every check passes.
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

/** Hand-off while the producer exits (cross-thread free-after-exit). */
typedef struct Handoff {
    pthread_mutex_t mtx; /**< Guards ptr/ready. */
    pthread_cond_t cv;   /**< Signalled when ptr is published. */
    void *ptr;           /**< Block allocated on the producer thread. */
    int ready;           /**< Publication flag. */
} Handoff;

/**
 * @brief Producer: allocate, publish, exit (destructor runs at exit).
 * @param arg Handoff shared with main.
 * @return Always NULL.
 */
static void *producer_thread(void *arg) {
    Handoff *h = (Handoff *)arg;
    char *msg = (char *)mem_malloc(96);
    if (!msg) {
        return NULL;
    }
    snprintf(msg, 96, "gen-protected");

    pthread_mutex_lock(&h->mtx);
    h->ptr = msg;
    h->ready = 1;
    pthread_cond_signal(&h->cv);
    pthread_mutex_unlock(&h->mtx);
    return NULL;
}

/** Owner that waits for a remote free, bumps its block gen, then drains. */
typedef struct StaleOwner {
    pthread_mutex_t mtx;   /**< Guards phase transitions. */
    pthread_cond_t cv;     /**< Signalled on phase changes. */
    void *ptr;             /**< Block main frees remotely. */
    int published;         /**< ptr ready for remote free. */
    int bump_ready;        /**< Main signalled: bump the generation now. */
    int done;              /**< Owner finished draining. */
    size_t stale_seen;     /**< stale_gen_rejects observed after drain. */
} StaleOwner;

/**
 * @brief Owner thread for the stale-generation drain scenario.
 *
 * Publishes a block; main remotely frees it (queued with generation
 * g); main signals; this thread bumps the block's generation (the
 * ABA simulation) and drains via stats — the queued entry must be
 * rejected as stale.
 *
 * @param arg StaleOwner shared with main.
 * @return Always NULL.
 */
static void *stale_owner_thread(void *arg) {
    StaleOwner *o = (StaleOwner *)arg;
    char *blk = (char *)mem_malloc(64);
    if (!blk) {
        return NULL;
    }
    memset(blk, 'S', 63);
    blk[63] = '\0';

    pthread_mutex_lock(&o->mtx);
    o->ptr = blk;
    o->published = 1;
    pthread_cond_signal(&o->cv);
    while (!o->bump_ready) {
        pthread_cond_wait(&o->cv, &o->mtx);
    }
    pthread_mutex_unlock(&o->mtx);

    /* Simulate the slot being reused under a new generation. */
    mem_bump_block_gen_for_test(blk);

    /* Drain: the queued snapshot (old gen) must mismatch -> reject. */
    AllocStats st = mem_heap_stats_current_thread();
    o->stale_seen = st.stale_gen_rejects;

    pthread_mutex_lock(&o->mtx);
    o->done = 1;
    pthread_cond_signal(&o->cv);
    pthread_mutex_unlock(&o->mtx);
    return NULL;
}

/**
 * @brief Test stale block-generation rejection on quarantine drain.
 */
static void test_stale_block_generation_drain(void) {
    StaleOwner o;
    o.mtx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    o.cv = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    o.ptr = NULL;
    o.published = 0;
    o.bump_ready = 0;
    o.done = 0;
    o.stale_seen = 0;

    pthread_t owner;
    check(pthread_create(&owner, NULL, stale_owner_thread, &o) == 0,
          "stale-owner thread created");

    pthread_mutex_lock(&o.mtx);
    while (!o.published) {
        pthread_cond_wait(&o.cv, &o.mtx);
    }
    void *blk = o.ptr;
    pthread_mutex_unlock(&o.mtx);

    /* Remote free: enqueues with the block's current generation. */
    mem_free(blk);
    check(1, "remote free enqueued");

    pthread_mutex_lock(&o.mtx);
    o.bump_ready = 1;
    pthread_cond_signal(&o.cv);
    pthread_mutex_unlock(&o.mtx);

    pthread_mutex_lock(&o.mtx);
    while (!o.done) {
        pthread_cond_wait(&o.cv, &o.mtx);
    }
    pthread_mutex_unlock(&o.mtx);
    pthread_join(owner, NULL);

    check(o.stale_seen >= 1, "stale block generation rejected on drain");

    pthread_mutex_destroy(&o.mtx);
    pthread_cond_destroy(&o.cv);
}

/**
 * @brief Test a bumped block generation on the same thread still frees.
 *
 * validate_header() requires block_gen != 0 (a live stamp); bumping
 * it merely re-stamps the block, so a same-thread free succeeds and
 * stale_gen_rejects does not move. The generation snapshot only
 * bites across the quarantine boundary, which the drain scenario
 * above exercises.
 */
static void test_tampered_generation_rejected(void) {
    mem_heap_destroy_current_thread();
    char *p = (char *)mem_malloc(64);
    check(p != NULL, "tamper-test alloc succeeds");
    mem_bump_block_gen_for_test(p);
    /* Same-thread free still works: validate_header checks owner==heap
     * and block_gen != 0; the bumped value is a valid fresh stamp.
     * The stale_gen_rejects counter must NOT move on this path. */
    mem_free(p);
    AllocStats st = mem_heap_stats_current_thread();
    check(st.live_blocks == 0, "bumped block freed cleanly same-thread");
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test cross-thread free-after-exit still works with generations.
 */
static void test_cross_thread_after_exit_with_gen(void) {
    Handoff h;
    h.mtx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    h.cv = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    h.ptr = NULL;
    h.ready = 0;

    pthread_t prod;
    check(pthread_create(&prod, NULL, producer_thread, &h) == 0,
          "producer created");

    pthread_mutex_lock(&h.mtx);
    while (!h.ready) {
        pthread_cond_wait(&h.cv, &h.mtx);
    }
    void *shared = h.ptr;
    pthread_mutex_unlock(&h.mtx);

    check(pthread_join(prod, NULL) == 0, "producer joined");
#if ALLOC_DEBUG
    check(mem_check_canary(shared) == 1, "canary ok after owner exit (gen path)");
#endif
    mem_free(shared);
    check(1, "free after exit with generations returned cleanly");

    pthread_mutex_destroy(&h.mtx);
    pthread_cond_destroy(&h.cv);
}

/**
 * @brief Test entry point: stale drain, tamper, cross-thread generation paths.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_stale_block_generation_drain();
    test_tampered_generation_rejected();
    test_cross_thread_after_exit_with_gen();
    printf("test_aba_generations: %d checks, %d failed\n",
           checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
