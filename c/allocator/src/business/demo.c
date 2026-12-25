/*
 * demo.c — Workloads demonstrating the allocator the way a program
 * would use it. This is the "business" segment: domain policy built
 * on the reusable core (src/core/) via the public header only.
 *
 * demo_arena:   a parse-tree-shaped build living in one arena,
 *               freed wholesale by arena_reset (the arena textbook
 *               use case: everything shares one lifetime).
 * demo_heap:    the general mem_* API with stats introspection.
 * demo_threads: per-thread heaps under churn + one cross-thread
 *               hand-off freed after its owner exits (quarantine).
 *
 * main.c contains no logic beyond argv dispatch into these.
 */

#include "demo.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "allocator.h"

/** One node of the demo parse tree (arena-allocated, never freed singly). */
typedef struct DemoNode {
    const char *text;          /**< String-pool text (arena memory). */
    int value;                 /**< Payload value. */
    struct DemoNode *next;     /**< Next sibling in the chain. */
} DemoNode;

/**
 * @brief Copy @p s into a fresh arena string pool allocation.
 * @param arena Pool arena (must be live).
 * @param s Source string.
 * @return Arena-owned copy, or NULL if the arena is full.
 */
static const char *demo_pool_dup(Arena *arena, const char *s) {
    size_t len = strlen(s) + 1;
    char *copy = (char *)arena_alloc(arena, len);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, s, len);
    return copy;
}

/**
 * @brief Run the arena demo: build a small tree in one arena, reset it.
 *
 * Builds a linked chain whose text lives in the same arena, prints
 * it, resets (offset back to 0), then allocates again to show the
 * memory is reused from the start. Ends with arena_destroy.
 */
void demo_arena(void) {
    Arena arena;
    if (arena_init(&arena, 64 * 1024) != 0) {
        fprintf(stderr, "Error: arena_init failed\n");
        return;
    }

    const char *words[] = {"alpha", "beta", "gamma", "delta"};
    DemoNode *head = NULL;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        DemoNode *node = (DemoNode *)arena_alloc(&arena, sizeof(DemoNode));
        const char *text = demo_pool_dup(&arena, words[i]);
        if (!node || !text) {
            fprintf(stderr, "Error: arena exhausted\n");
            arena_destroy(&arena);
            return;
        }
        node->text = text;
        node->value = (int)(i + 1) * 10;
        node->next = head;
        head = node;
    }

    printf("arena demo — chain built in one arena (offset=%zu/%zu):\n",
           arena.offset, arena.capacity);
    for (DemoNode *n = head; n; n = n->next) {
        printf("  node value=%d text=%s\n", n->value, n->text);
    }

    /* Bulk free: one store. The chain above now dangles by design. */
    arena_reset(&arena);
    int *nums = (int *)arena_alloc(&arena, 4 * sizeof(int));
    printf("after arena_reset: offset=%zu, first alloc at buffer start: %s\n",
           arena.offset, nums == (int *)arena.buffer ? "yes" : "no");
    if (nums) {
        nums[0] = 42;
        printf("  nums[0]=%d\n", nums[0]);
    }
    arena_destroy(&arena);
}

/**
 * @brief Run the heap demo: malloc/calloc/realloc/free + stats printout.
 *
 * Allocates three blocks, zeroes one with calloc, grows another with
 * realloc (content preserved), frees in mixed order to exercise
 * coalescing, then prints the resulting heap statistics.
 */
void demo_heap(void) {
    int *a = (int *)mem_malloc(10 * sizeof(int));
    unsigned char *b = (unsigned char *)mem_calloc(64, 1);
    char *c = (char *)mem_malloc(32);
    if (!a || !b || !c) {
        fprintf(stderr, "Error: demo_heap allocation failed\n");
        mem_free(a);
        mem_free(b);
        mem_free(c);
        return;
    }
    for (int i = 0; i < 10; i++) {
        a[i] = i * i;
    }
    strcpy(c, "thread-local heaps");
    printf("heap demo — calloc zeroed: %s\n", b[0] == 0 && b[63] == 0 ? "yes" : "no");

    a = (int *)mem_realloc(a, 32 * sizeof(int));
    printf("heap demo — realloc grew preserved a[9]=%d (canary %s)\n",
           a ? a[9] : -1, (a && mem_check_canary(a)) ? "ok" : "BROKEN");

    mem_free(b);
    mem_free(a);
    mem_free(c);
    mem_heap_drain_quarantine();

    AllocStats st = mem_heap_stats_current_thread();
    printf("heap demo — stats: live_blocks=%zu free_bytes=%zu "
           "quarantined=%zu double_frees=%zu corruptions=%zu overflows=%zu\n",
           st.live_blocks, st.free_bytes, st.quarantined_frees,
           st.double_frees_caught, st.corruptions_caught, st.overflows_caught);
}

/** Hand-off while the producer exits (cross-thread free-after-exit). */
typedef struct Handoff {
    pthread_mutex_t mtx;   /**< Guards ptr/ready. */
    pthread_cond_t cv;     /**< Signalled when ptr is published. */
    void *ptr;             /**< Heap block produced on the worker. */
    int ready;             /**< Publication flag. */
} Handoff;

/**
 * @brief Worker: churn its own heap, then publish one block and exit.
 *
 * The published block is deliberately NOT freed here: main frees it
 * after this thread (and its pthread_key destructor) has run, which
 * is exactly the dangling-owner scenario the quarantine solves.
 *
 * @param arg Handoff shared with main.
 * @return Always NULL.
 */
static void *demo_worker(void *arg) {
    Handoff *h = (Handoff *)arg;
    void *blocks[16];
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        blocks[i] = mem_malloc(48 + i);
        if (blocks[i]) {
            memset(blocks[i], (int)(0xA0 + i), 48 + i);
        }
    }
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        mem_free(blocks[i]);
    }

    char *msg = (char *)mem_malloc(64);
    if (msg) {
        snprintf(msg, 64, "allocated on worker, freed on main");
    }
    pthread_mutex_lock(&h->mtx);
    h->ptr = msg;
    h->ready = 1;
    pthread_cond_signal(&h->cv);
    pthread_mutex_unlock(&h->mtx);
    return NULL; /* No heap destroy: the key destructor handles it. */
}

/**
 * @brief Run the threaded demo: per-thread heaps under churn.
 *
 * Spawns four workers that churn their own heaps and save nothing,
 * then joins them (their destructors ran). The first worker's
 * hand-off block is freed here — after its owner exited — through
 * the quarantine path, and the main heap stats are printed.
 */
void demo_threads(void) {
    enum { NWORKERS = 4 };
    Handoff handoffs[NWORKERS];
    pthread_t threads[NWORKERS];

    for (int i = 0; i < NWORKERS; i++) {
        handoffs[i].mtx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
        handoffs[i].cv = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
        handoffs[i].ptr = NULL;
        handoffs[i].ready = 0;
        if (pthread_create(&threads[i], NULL, demo_worker, &handoffs[i]) != 0) {
            fprintf(stderr, "Error: pthread_create failed for worker %d\n", i);
            return;
        }
    }
    for (int i = 0; i < NWORKERS; i++) {
        pthread_join(threads[i], NULL);
    }

    char *msg = (char *)handoffs[0].ptr;
    printf("threads demo — hand-off block after owner exit: %s (canary %s)\n",
           msg ? msg : "(null)",
           (msg && mem_check_canary(msg)) ? "ok" : "BROKEN");
    mem_free(msg); /* Owner exited: quarantine enqueue + immediate drain. */
    for (int i = 1; i < NWORKERS; i++) {
        mem_free(handoffs[i].ptr);
    }
    for (int i = 0; i < NWORKERS; i++) {
        pthread_mutex_destroy(&handoffs[i].mtx);
        pthread_cond_destroy(&handoffs[i].cv);
    }

    AllocStats st = mem_heap_stats_current_thread();
    printf("threads demo — main heap: live_blocks=%zu quarantined_frees=%zu "
           "double=%zu corrupt=%zu overflow=%zu stale=%zu stray=%zu\n",
           st.live_blocks, st.quarantined_frees, st.double_frees_caught,
           st.corruptions_caught, st.overflows_caught, st.stale_gen_rejects,
           st.stray_ptr_rejects);
}
