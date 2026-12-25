/*
 * test_lru.c — Unit tests for src/core/lru_cache.c (bounded LRU).
 *
 * Covers: put/get round-trip (deep copy both ways), miss, replace,
 * LRU promotion on get/put, tail eviction at capacity, prefix
 * invalidation, NULL tolerance, snapshot-free safety, and the SWR
 * refresh pool (dedup, async rebuild, bounded queue, no-pool).
 * Exits 0 iff every check passes.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lru_cache.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void chk(bool cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/**
 * @brief Build a snapshot with the given body/headers (borrowed strs).
 * @param body Body bytes (may be NULL).
 * @param body_len Exact body length.
 * @param etag ETag value (may be NULL).
 * @return Snapshot struct (borrowed strings; put() copies them).
 */
static lru_entry_snapshot_t make_snap(const char *body, size_t body_len, const char *etag) {
    lru_entry_snapshot_t s = {0};
    s.content_type = "application/json; charset=utf-8";
    s.cache_control = "public, max-age=0, must-revalidate, stale-while-revalidate=30";
    s.etag = (char *)etag;
    s.last_modified = "Wed, 21 Oct 2015 07:28:00 GMT";
    s.vary = "Accept";
    s.body = (char *)body;
    s.body_len = body_len;
    s.stored_at = 1445412480;
    s.max_age_sec = 0;
    s.swr_sec = 30;
    return s;
}

/**
 * @brief strdup stand-in for test callbacks (malloc + memcpy).
 * @param s Source (may be NULL).
 * @return Owned copy or NULL.
 */
static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/**
 * @brief Fast refresh callback: always rebuilds body "fresh".
 * @param key Unused.
 * @param[out] out_entry Receives the fresh snapshot.
 * @param user_data Unused.
 * @return true.
 */
static bool test_refresh_cb(const char *key, lru_entry_snapshot_t *out_entry, void *user_data) {
    (void)key; (void)user_data;
    memset(out_entry, 0, sizeof(*out_entry));
    out_entry->content_type = xstrdup("text/plain");
    out_entry->cache_control = xstrdup("public, max-age=0");
    out_entry->etag = xstrdup("W/\"new\"");
    out_entry->body = xstrdup("fresh");
    out_entry->body_len = 5;
    out_entry->stored_at = 1445412600;
    return out_entry->body != NULL;
}

/**
 * @brief Slow refresh callback: sleeps so the bounded queue fills.
 * @param key Unused.
 * @param[out] out_entry Receives the fresh snapshot.
 * @param user_data Unused.
 * @return true.
 */
static bool slow_refresh_cb(const char *key, lru_entry_snapshot_t *out_entry, void *user_data) {
    (void)key; (void)user_data;
    usleep(300000);
    return test_refresh_cb(key, out_entry, NULL);
}

/**
 * @brief Entry point: run all LRU checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    lru_cache_t cache;
    chk(lru_cache_init(&cache, 3) == 0, "init");
    chk(cache.capacity == 3 && cache.size == 0, "init state");

    /* Miss on empty cache */
    lru_entry_snapshot_t out;
    chk(!lru_cache_get(&cache, "GET:/api/todos:0", &out), "get miss on empty");

    /* Put + get round-trip with deep-copy verification */
    {
        char body[] = "{\"items\":[]}";
        char etag[] = "W/\"aaaa\"";
        lru_entry_snapshot_t in = make_snap(body, strlen(body), etag);
        lru_cache_put(&cache, "GET:/api/todos:0", &in);
        /* Mutating the source must not affect the stored copy */
        body[2] = 'X';
        etag[3] = 'z';
        chk(lru_cache_get(&cache, "GET:/api/todos:0", &out), "get hit after put");
        chk(out.body && strcmp(out.body, "{\"items\":[]}") == 0, "stored body is a copy");
        chk(out.etag && strcmp(out.etag, "W/\"aaaa\"") == 0, "stored etag is a copy");
        chk(out.vary && strcmp(out.vary, "Accept") == 0, "stored vary");
        chk(out.stored_at == 1445412480 && out.swr_sec == 30, "stored meta");
        /* Mutating the handed-out copy must not affect the cache */
        out.body[2] = 'Y';
        lru_cache_snapshot_free(&out);
        chk(out.body == NULL && out.body_len == 0, "snapshot_free zeroes");
        chk(lru_cache_get(&cache, "GET:/api/todos:0", &out), "re-get after free");
        chk(out.body && strcmp(out.body, "{\"items\":[]}") == 0,
            "cache unaffected by caller mutation");
        lru_cache_snapshot_free(&out);
    }

    /* Replace: same key overwrites, size unchanged */
    {
        lru_entry_snapshot_t in2 = make_snap("v2-body", 7, "W/\"bbbb\"");
        size_t before = cache.size;
        lru_cache_put(&cache, "GET:/api/todos:0", &in2);
        chk(cache.size == before, "replace keeps size");
        chk(lru_cache_get(&cache, "GET:/api/todos:0", &out), "get replaced");
        chk(out.body && strcmp(out.body, "v2-body") == 0, "replaced body");
        lru_cache_snapshot_free(&out);
    }

    /* Eviction + promotion: capacity 3, fill a,b,c; touch a; add d → b evicted */
    {
        lru_entry_snapshot_t s = make_snap("x", 1, NULL);
        lru_cache_put(&cache, "GET:/api/todos/1:0", &s);
        lru_cache_put(&cache, "GET:/api/todos/2:0", &s);
        chk(cache.size == 3, "filled to capacity");
        chk(lru_cache_get(&cache, "GET:/api/todos:0", &out), "touch MRU candidate");
        lru_cache_snapshot_free(&out);
        lru_cache_put(&cache, "GET:/api/todos/3:0", &s);
        chk(cache.size == 3, "eviction keeps size at capacity");
        chk(!lru_cache_get(&cache, "GET:/api/todos/1:0", &out), "LRU evicted");
        chk(lru_cache_get(&cache, "GET:/api/todos:0", &out), "touched entry survives");
        lru_cache_snapshot_free(&out);
        chk(lru_cache_get(&cache, "GET:/api/todos/3:0", &out), "newest entry present");
        lru_cache_snapshot_free(&out);
    }

    /* Prefix invalidation: drops list + items, keeps others */
    {
        chk(cache.size == 3, "pre-invalidate size");
        lru_cache_invalidate_prefix(&cache, "GET:/api/todos");
        chk(cache.size == 0, "prefix invalidation clears matches");
        lru_entry_snapshot_t s = make_snap("keep", 4, NULL);
        lru_cache_put(&cache, "GET:/api/todos:1", &s);
        lru_cache_put(&cache, "GET:/other:0", &s);
        lru_cache_invalidate_prefix(&cache, "GET:/api/todos");
        chk(cache.size == 1, "non-matching prefix kept");
        chk(lru_cache_get(&cache, "GET:/other:0", &out), "survivor readable");
        lru_cache_snapshot_free(&out);
    }

    /* NULL tolerance + capacity clamp */
    {
        lru_cache_put(NULL, "k", NULL);
        lru_cache_put(&cache, NULL, NULL);
        chk(!lru_cache_get(NULL, "k", &out), "get NULL cache -> miss");
        chk(!lru_cache_get(&cache, NULL, &out), "get NULL key -> miss");
        lru_cache_invalidate_prefix(NULL, "x");
        lru_cache_invalidate_prefix(&cache, NULL);
        lru_cache_snapshot_free(NULL);
        lru_cache_t c1;
        chk(lru_cache_init(&c1, 0) == 0 && c1.capacity == 1, "capacity 0 clamps to 1");
        lru_cache_destroy(&c1);
    }

    /* --- SWR refresh pool: dedup + async rebuild --- */
    {
        lru_cache_t pool;
        chk(lru_cache_init(&pool, 8) == 0, "pool cache init");
        /* No pool yet: schedule is a no-op */
        lru_entry_snapshot_t s0 = make_snap("stale", 5, "W/\"old\"");
        lru_cache_put(&pool, "GET:/k:0", &s0);
        chk(!lru_cache_schedule_refresh(&pool, "GET:/k:0"), "schedule without pool -> false");
        chk(lru_cache_enable_refresh_pool(&pool, 1, 4, test_refresh_cb, NULL) == 0,
            "pool enabled (1 worker, cap 4)");
        chk(lru_cache_enable_refresh_pool(&pool, 0, 4, test_refresh_cb, NULL) != 0,
            "pool rejects 0 workers");

        chk(lru_cache_schedule_refresh(&pool, "GET:/k:0"), "schedule queues refresh");
        chk(!lru_cache_schedule_refresh(&pool, "GET:/k:0"), "duplicate schedule deduped");
        chk(!lru_cache_schedule_refresh(&pool, "GET:/missing:0"), "unknown key -> false");

        /* Wait for the worker to rebuild (poll, bounded) */
        bool refreshed = false;
        for (int i = 0; i < 100 && !refreshed; i++) {
            usleep(20000);
            if (lru_cache_get(&pool, "GET:/k:0", &out)) {
                refreshed = out.body && strcmp(out.body, "fresh") == 0;
                lru_cache_snapshot_free(&out);
            }
        }
        chk(refreshed, "worker refreshed entry off-thread");
        /* Flag cleared: a second schedule succeeds */
        chk(lru_cache_schedule_refresh(&pool, "GET:/k:0"), "reschedule after refresh");
        usleep(100000);
        lru_cache_destroy(&pool);
        chk(pool.head == NULL && pool.size == 0, "pool destroy empties + joins");

        /* Bounded queue: 1 worker (busy callback), cap 2 → 3rd distinct key refused */
        lru_cache_t q;
        chk(lru_cache_init(&q, 16) == 0, "queue cache init");
        lru_entry_snapshot_t sq = make_snap("v", 1, NULL);
        lru_cache_put(&q, "GET:/a:0", &sq);
        lru_cache_put(&q, "GET:/b:0", &sq);
        lru_cache_put(&q, "GET:/c:0", &sq);
        chk(lru_cache_enable_refresh_pool(&q, 1, 2, slow_refresh_cb, NULL) == 0,
            "slow pool enabled (cap 2)");
        chk(lru_cache_schedule_refresh(&q, "GET:/a:0"), "queue: a queued");
        chk(lru_cache_schedule_refresh(&q, "GET:/b:0"), "queue: b queued");
        chk(!lru_cache_schedule_refresh(&q, "GET:/c:0"), "queue full -> c refused");
        lru_cache_destroy(&q); /* joins worker; queued jobs drain */
        chk(q.size == 0, "queue destroy clean");
    }

    lru_cache_destroy(&cache);
    chk(cache.head == NULL && cache.tail == NULL && cache.size == 0, "destroy empties");

    printf("test_lru: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
