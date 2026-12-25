#ifndef LRU_CACHE_H
#define LRU_CACHE_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief One cached response snapshot (owned strings + body copy).
 *
 * `lru_cache_put` deep-copies the snapshot in; `lru_cache_get`
 * deep-copies it out into the caller's struct, which must be
 * released with lru_cache_snapshot_free(). NULL header fields are
 * preserved (e.g. no Last-Modified on an empty collection); `body`
 * may be NULL iff `body_len` is 0. `stored_at` is unix seconds
 * (drives the Age header); `max_age_sec` / `swr_sec` mirror the
 * emitted Cache-Control and drive SWR refresh scheduling in the
 * cache interceptor (serve stale + background refresh inside the
 * window; entries are still never expired *by age* for ordinary
 * origin responses — mutations invalidate).
 */
typedef struct {
    char *content_type;   /**< Owned MIME string, or NULL if none */
    char *cache_control;  /**< Owned Cache-Control value, or NULL if none */
    char *etag;           /**< Owned weak ETag value, or NULL if none */
    char *last_modified;  /**< Owned IMF-fixdate value, or NULL if none */
    char *vary;           /**< Owned Vary value, or NULL if none */
    char *body;           /**< Owned body copy (NUL-terminated), or NULL */
    size_t body_len;      /**< Exact body length in bytes */
    int64_t stored_at;    /**< Unix seconds when stored (Age basis) */
    int max_age_sec;      /**< max-age from the emitted Cache-Control */
    int swr_sec;          /**< stale-while-revalidate window in seconds */
} lru_entry_snapshot_t;

/**
 * @brief Background SWR refresh callback (runs on a worker thread).
 *
 * Builds a fresh snapshot for @p key into @p out_entry (every field
 * owned by @p out_entry; the worker frees it after put). Must be
 * thread-safe (it runs concurrently with request threads) and must
 * NOT call back into this cache's put/get (deadlock-free but wasteful;
 * the worker puts the result itself). Returning false leaves the
 * stale entry served (and clears its refreshing flag).
 *
 * @param key Cache key being refreshed (borrowed, valid during call).
 * @param[out] out_entry Receives the fresh snapshot on success.
 * @param user_data Opaque pointer from lru_cache_enable_refresh_pool().
 * @return true iff a usable snapshot was built.
 */
typedef bool (*lru_cache_refresh_fn)(const char *key,
                                     lru_entry_snapshot_t *out_entry,
                                     void *user_data);

/**
 * @brief One doubly-linked LRU list node (head=MRU, tail=LRU).
 *
 * Internal to lru_cache.c's locking discipline; the type is public
 * only because lru_cache_t embeds pointers to it. `refreshing` is
 * the per-node dedup flag: set under lock by schedule_refresh,
 * cleared by the worker after the refresh callback returns.
 */
typedef struct lru_node {
    char *key;                    /**< Owned lookup key */
    lru_entry_snapshot_t data;    /**< Owned snapshot payload */
    bool refreshing;              /**< true iff a refresh is in flight/queued */
    struct lru_node *prev;        /**< Newer neighbor toward head */
    struct lru_node *next;        /**< Older neighbor toward tail */
} lru_node_t;

/**
 * @brief One queued SWR refresh job (a key to rebuild off-thread).
 */
typedef struct {
    char *key;                    /**< Owned key copy (freed by worker/destroy) */
} lru_refresh_job_t;

/**
 * @brief Thread-safe bounded LRU cache (linear scan; small N).
 *
 * Every public operation takes `lock` (a plain pthread mutex) for
 * its whole critical section — including the deep copies, so a
 * snapshot handed out can never be freed or mutated under the
 * caller. Linear key search is deliberate: at the default capacity
 * (256) it is cheaper than hashing and keeps this teaching module
 * dependency-free. Nodes are ordered MRU→LRU; get/put promote to
 * head; put evicts from the tail when full.
 *
 * Optional background pool (lru_cache_enable_refresh_pool): a
 * fixed ring queue + worker threads rebuild stale entries via the
 * refresh callback while clients keep being served the stale copy.
 * Queue full / duplicate key / no pool all make schedule_refresh a
 * no-op false (never blocks the caller). destroy() signals workers,
 * joins them (draining queued jobs first), then frees everything.
 */
typedef struct {
    size_t capacity;          /**< Max entries (>= 1 after init) */
    size_t size;              /**< Current entry count (<= capacity) */
    lru_node_t *head;         /**< Most-recently-used node, or NULL */
    lru_node_t *tail;         /**< Least-recently-used node, or NULL */
    pthread_mutex_t lock;     /**< Guards every field below */

    /* Background SWR refresh worker pool (all guarded by `lock`) */
    pthread_t *workers;               /**< Worker thread handles (joined array) */
    size_t worker_count;              /**< Number of worker threads */
    lru_refresh_job_t *queue;         /**< Ring buffer of pending keys */
    size_t queue_cap;                 /**< Ring capacity (0 = pool disabled) */
    size_t queue_head;                /**< Dequeue index */
    size_t queue_tail;                /**< Enqueue index */
    size_t queue_len;                 /**< Jobs currently queued */
    pthread_cond_t queue_not_empty;   /**< Signalled on enqueue / shutdown */
    pthread_cond_t queue_not_full;    /**< Signalled on dequeue (informational) */
    bool shutting_down;               /**< true once destroy() has begun */

    lru_cache_refresh_fn refresh_fn;  /**< Worker callback (NULL = no pool) */
    void *refresh_user_data;          /**< Opaque pointer for refresh_fn */
} lru_cache_t;

/**
 * @brief Initialize a cache (capacity 0 clamps to 1).
 * @param[out] cache Cache struct to zero and initialize.
 * @param capacity Maximum retained entries.
 * @return pthread_mutex_init() result (0 ok, else error code).
 */
int lru_cache_init(lru_cache_t *cache, size_t capacity);

/**
 * @brief Start the background SWR refresh pool (bounded ring queue).
 *
 * Spawns @p worker_count threads consuming keys from a
 * @p queue_capacity ring (0 → 64). Intended to be called once,
 * right after init, before serving. On partial thread-creation
 * failure the already-started workers are signalled and joined.
 *
 * @param cache Initialized cache.
 * @param worker_count Worker threads to spawn (> 0).
 * @param queue_capacity Pending-job ring size (0 → 64).
 * @param refresh_fn Rebuild callback (must be non-NULL).
 * @param user_data Opaque pointer forwarded to refresh_fn.
 * @return 0 on success; -1 on bad args / OOM / thread-create failure.
 */
int lru_cache_enable_refresh_pool(lru_cache_t *cache,
                                  size_t worker_count,
                                  size_t queue_capacity,
                                  lru_cache_refresh_fn refresh_fn,
                                  void *user_data);

/**
 * @brief Stop workers, drain the queue, then free everything.
 *
 * Signals shutdown, broadcasts both conds, joins every worker
 * (queued jobs are processed first — workers exit only on empty
 * queue during shutdown), frees queued keys + queue + handles,
 * frees all nodes, then destroys conds and the mutex. Must be
 * called only when no *client* thread is concurrently using the
 * cache (in this server: after rest_app_stop() joined them;
 * workers are joined here). Safe without a pool (no-op pool part).
 * @param cache Initialized cache to tear down.
 */
void lru_cache_destroy(lru_cache_t *cache);

/**
 * @brief Insert or replace an entry; promotes it to MRU.
 *
 * Deep-copies @p entry (all strings + body). On a full cache the
 * LRU (tail) entry is evicted first. Allocation failure silently
 * drops the put (caching is best-effort; the origin response is
 * unaffected). No-op on NULL cache/key/entry.
 *
 * @param cache Target cache.
 * @param key Lookup key (copied).
 * @param entry Snapshot to store (borrowed; copied).
 */
void lru_cache_put(lru_cache_t *cache, const char *key, const lru_entry_snapshot_t *entry);

/**
 * @brief Look up an entry; promotes it to MRU on a hit.
 *
 * @param cache Target cache.
 * @param key Lookup key.
 * @param[out] out Receives a deep copy (caller frees via
 *             lru_cache_snapshot_free). Untouched on a miss.
 * @return true iff found and copied successfully.
 */
bool lru_cache_get(lru_cache_t *cache, const char *key, lru_entry_snapshot_t *out);

/**
 * @brief Enqueue an asynchronous SWR refresh for an existing key.
 *
 * Non-blocking: returns false (no-op) when the pool is disabled,
 * shutting down, the key is unknown, a refresh is already in
 * flight for it (dedup via the node's refreshing flag), or the
 * bounded queue is full. On success the worker invokes the refresh
 * callback off-lock and puts the fresh snapshot (preserving the
 * entry's refreshing flag until it clears it under lock).
 *
 * @param cache Target cache.
 * @param key Entry key to refresh.
 * @return true iff the job was queued.
 */
bool lru_cache_schedule_refresh(lru_cache_t *cache, const char *key);

/**
 * @brief Remove every entry whose key starts with @p prefix.
 *
 * Used for write invalidation (`GET:/api/todos`, `HEAD:/api/todos`,
 * `GET:/api/todos/<id>`). No-op on NULL cache/prefix.
 *
 * @param cache Target cache.
 * @param prefix Key prefix to match.
 */
void lru_cache_invalidate_prefix(lru_cache_t *cache, const char *prefix);

/**
 * @brief Free a snapshot obtained from lru_cache_get (NULL-safe).
 * @param snap Snapshot copy to release (fields zeroed).
 */
void lru_cache_snapshot_free(lru_entry_snapshot_t *snap);

#endif /* LRU_CACHE_H */
