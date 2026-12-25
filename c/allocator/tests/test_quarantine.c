/*
 * test_quarantine.c — Cross-thread free quarantine tests.
 *
 * The central scenario: thread A allocates, hands the pointer to
 * thread B, and EXITS (its pthread_key destructor runs, marking the
 * heap exited but keeping live slabs mapped). B then frees the
 * pointer: mem_free() must enqueue it on A's quarantine, drain
 * immediately (owner exited), and unmap the slab — never dereferencing
 * a destroyed heap. Live-thread variant: owner still running; the
 * free queues and the owner drains on its next allocation/stats call.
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

/** Mutex/cond hand-off between producer and consumer threads. */
typedef struct Handoff {
    pthread_mutex_t mtx; /**< Guards ptr/ready publication. */
    pthread_cond_t cv;   /**< Signalled when ptr is published. */
    void *ptr;           /**< Block allocated on the producer thread. */
    int ready;           /**< Publication flag. */
} Handoff;

/**
 * @brief Producer: allocate a block, publish it, exit immediately.
 *
 * The block is intentionally left allocated: the consumer frees it
 * after this thread (and its destructor) is gone.
 *
 * @param arg Handoff shared with the consumer.
 * @return Always NULL.
 */
static void *producer_thread(void *arg) {
    Handoff *h = (Handoff *)arg;
    char *msg = (char *)mem_malloc(96);
    if (!msg) {
        return NULL;
    }
    snprintf(msg, 96, "allocated-on-producer");

    pthread_mutex_lock(&h->mtx);
    h->ptr = msg;
    h->ready = 1;
    pthread_cond_signal(&h->cv);
    pthread_mutex_unlock(&h->mtx);
    return NULL; /* Exit while the consumer still holds msg. */
}

/**
 * @brief Test freeing a pointer after its allocating thread exited.
 */
static void test_free_after_owner_exits(void) {
    Handoff h;
    h.mtx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    h.cv = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    h.ptr = NULL;
    h.ready = 0;

    pthread_t prod;
    check(pthread_create(&prod, NULL, producer_thread, &h) == 0,
          "producer thread created");

    pthread_mutex_lock(&h.mtx);
    while (!h.ready) {
        pthread_cond_wait(&h.cv, &h.mtx);
    }
    void *shared = h.ptr;
    pthread_mutex_unlock(&h.mtx);
    check(shared != NULL, "producer published a block");

    /* Wait for the producer to finish AND run its key destructor. */
    check(pthread_join(prod, NULL) == 0, "producer joined (destructor ran)");

    /* The slab stayed mapped (refcounted); content is still readable. */
    check(shared != NULL && strcmp((char *)shared, "allocated-on-producer") == 0,
          "hand-off block readable after owner exit");
#if ALLOC_DEBUG
    check(mem_check_canary(shared) == 1, "canary healthy after owner exit");
#endif

    /* Free routes through the quarantine: owner exited -> drain now. */
    mem_free(shared);
    check(1, "free-after-exit returned without crashing");

    pthread_mutex_destroy(&h.mtx);
    pthread_cond_destroy(&h.cv);
}

/** Long-lived owner: stays alive, drains queued frees lazily. */
typedef struct LiveOwner {
    pthread_mutex_t mtx;    /**< Guards phase transitions. */
    pthread_cond_t cv;      /**< Signalled on phase changes. */
    void *ptr;              /**< Block other threads free remotely. */
    int published;          /**< ptr is ready for remote free. */
    int drained;            /**< Owner observed the drained queue. */
    size_t quarantined_seen;/**< quarantined_frees observed after drain. */
    size_t live_seen;       /**< live_blocks observed after drain. */
} LiveOwner;

/**
 * @brief Live owner: publish a block, wait, then drain and report.
 *
 * While this thread sleeps, main frees the block remotely: the entry
 * sits in this heap's quarantine until the stats call below drains it.
 *
 * @param arg LiveOwner shared with main.
 * @return Always NULL.
 */
static void *live_owner_thread(void *arg) {
    LiveOwner *o = (LiveOwner *)arg;
    char *blk = (char *)mem_malloc(80);
    if (!blk) {
        return NULL;
    }
    memset(blk, 'L', 79);
    blk[79] = '\0';

    pthread_mutex_lock(&o->mtx);
    o->ptr = blk;
    o->published = 1;
    pthread_cond_signal(&o->cv);
    while (!o->drained) {
        pthread_cond_wait(&o->cv, &o->mtx);
    }
    pthread_mutex_unlock(&o->mtx);

    /* Stats call drains the quarantine as a side effect. */
    AllocStats st = mem_heap_stats_current_thread();
    o->quarantined_seen = st.quarantined_frees;
    o->live_seen = st.live_blocks;
    return NULL;
}

/**
 * @brief Test remote free into a still-running owner's quarantine.
 */
static void test_free_into_live_owner(void) {
    LiveOwner o;
    o.mtx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    o.cv = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    o.ptr = NULL;
    o.published = 0;
    o.drained = 0;
    o.quarantined_seen = 0;
    o.live_seen = 999;

    pthread_t owner;
    check(pthread_create(&owner, NULL, live_owner_thread, &o) == 0,
          "live owner created");

    pthread_mutex_lock(&o.mtx);
    while (!o.published) {
        pthread_cond_wait(&o.cv, &o.mtx);
    }
    void *blk = o.ptr;
    pthread_mutex_unlock(&o.mtx);

    /* Remote free while the owner is alive: enqueues, owner drains later. */
    mem_free(blk);
    check(1, "remote free into live owner returned");

    pthread_mutex_lock(&o.mtx);
    o.drained = 1;
    pthread_cond_signal(&o.cv);
    pthread_mutex_unlock(&o.mtx);

    pthread_join(owner, NULL);
    check(o.quarantined_seen >= 1, "owner counted the quarantined free");
    check(o.live_seen == 0, "owner drained queue: 0 live blocks remain");

    pthread_mutex_destroy(&o.mtx);
    pthread_cond_destroy(&o.cv);
}

/**
 * @brief Test entry point: exited-owner and live-owner quarantine paths.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_free_after_owner_exits();
    test_free_into_live_owner();
    printf("test_quarantine: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
