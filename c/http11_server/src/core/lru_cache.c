#include "lru_cache.h"

#include <stdlib.h>
#include <string.h>

/**
 * @brief NULL-tolerant string duplicate (malloc + memcpy).
 * @param s Source string (may be NULL).
 * @return Owned copy, or NULL if @p s is NULL or OOM.
 */
static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/**
 * @brief Free every owned field of a snapshot and zero it.
 * @param[in,out] d Snapshot whose fields are released.
 */
static void free_snapshot_fields(lru_entry_snapshot_t *d) {
    free(d->content_type);
    free(d->cache_control);
    free(d->etag);
    free(d->last_modified);
    free(d->vary);
    free(d->body);
    memset(d, 0, sizeof(*d));
}

/**
 * @brief Deep-copy a snapshot (all strings + body bytes).
 *
 * On allocation failure every partial copy is freed and @p dst is
 * zeroed, so callers never see a half-populated snapshot.
 *
 * @param[out] dst Receives the copy (overwritten).
 * @param src Snapshot to copy.
 * @return 0 on success; -1 on OOM.
 */
static int copy_snapshot_fields(lru_entry_snapshot_t *dst, const lru_entry_snapshot_t *src) {
    memset(dst, 0, sizeof(*dst));
    dst->stored_at = src->stored_at;
    dst->max_age_sec = src->max_age_sec;
    dst->swr_sec = src->swr_sec;
    dst->body_len = src->body_len;

    if (src->content_type && !(dst->content_type = dup_str(src->content_type))) goto fail;
    if (src->cache_control && !(dst->cache_control = dup_str(src->cache_control))) goto fail;
    if (src->etag && !(dst->etag = dup_str(src->etag))) goto fail;
    if (src->last_modified && !(dst->last_modified = dup_str(src->last_modified))) goto fail;
    if (src->vary && !(dst->vary = dup_str(src->vary))) goto fail;

    if (src->body && src->body_len > 0) {
        dst->body = malloc(src->body_len + 1);
        if (!dst->body) goto fail;
        memcpy(dst->body, src->body, src->body_len);
        dst->body[src->body_len] = '\0';
    }
    return 0;
fail:
    free_snapshot_fields(dst);
    return -1;
}

/**
 * @brief Unlink a node from the list (head/tail maintained).
 * @param c Owning cache.
 * @param[in,out] n Node to detach (prev/next cleared).
 */
static void detach_node(lru_cache_t *c, lru_node_t *n) {
    if (n->prev) n->prev->next = n->next;
    else c->head = n->next;
    if (n->next) n->next->prev = n->prev;
    else c->tail = n->prev;
    n->prev = n->next = NULL;
}

/**
 * @brief Link a node at the head (most-recently-used end).
 * @param c Owning cache.
 * @param[in,out] n Node to insert (assumed detached).
 */
static void push_front(lru_cache_t *c, lru_node_t *n) {
    n->prev = NULL;
    n->next = c->head;
    if (c->head) c->head->prev = n;
    c->head = n;
    if (!c->tail) c->tail = n;
}

/**
 * @brief Linear key search (caller holds the lock).
 * @param c Cache to search.
 * @param key Lookup key.
 * @return Matching node, or NULL.
 */
static lru_node_t *find_node_locked(lru_cache_t *c, const char *key) {
    for (lru_node_t *cur = c->head; cur; cur = cur->next) {
        if (strcmp(cur->key, key) == 0) return cur;
    }
    return NULL;
}

/**
 * @brief SWR refresh worker loop: dequeue keys, rebuild off-lock.
 *
 * Waits on queue_not_empty while the ring is empty (and not
 * shutting down). Each job: take ownership of the key copy (under
 * lock), invoke refresh_fn WITHOUT the lock (it may touch SQLite),
 * put the fresh snapshot (which preserves the node's refreshing
 * flag), free the callback's snapshot, then clear `refreshing`
 * under lock if the node still exists. Exits only when shutting
 * down AND the ring is drained, so destroy() joins cleanly.
 *
 * @param arg lru_cache_t owning this pool.
 * @return NULL (pthread convention).
 */
static void *refresh_worker_main(void *arg) {
    lru_cache_t *cache = (lru_cache_t *)arg;

    for (;;) {
        pthread_mutex_lock(&cache->lock);
        while (!cache->shutting_down && cache->queue_len == 0) {
            pthread_cond_wait(&cache->queue_not_empty, &cache->lock);
        }
        if (cache->shutting_down && cache->queue_len == 0) {
            pthread_mutex_unlock(&cache->lock);
            break;
        }

        char *key = cache->queue[cache->queue_head].key;
        cache->queue[cache->queue_head].key = NULL;
        cache->queue_head = (cache->queue_head + 1) % cache->queue_cap;
        cache->queue_len--;
        pthread_cond_signal(&cache->queue_not_full);

        lru_cache_refresh_fn fn = cache->refresh_fn;
        void *ud = cache->refresh_user_data;
        pthread_mutex_unlock(&cache->lock);

        lru_entry_snapshot_t fresh = {0};
        bool ok = (fn && key) ? fn(key, &fresh, ud) : false;

        if (ok && key) {
            lru_cache_put(cache, key, &fresh);
            lru_cache_snapshot_free(&fresh);
        }

        pthread_mutex_lock(&cache->lock);
        lru_node_t *node = key ? find_node_locked(cache, key) : NULL;
        if (node) node->refreshing = false;
        pthread_mutex_unlock(&cache->lock);

        free(key);
    }

    return NULL;
}

/**
 * @brief Initialize a cache (capacity 0 clamps to 1).
 *
 * Also initializes the pool conds (queue starts empty/disabled;
 * enable with lru_cache_enable_refresh_pool before serving).
 *
 * @param[out] cache Cache struct to zero and initialize.
 * @param capacity Maximum retained entries.
 * @return 0 on success; -1 if the mutex cannot be initialized.
 */
int lru_cache_init(lru_cache_t *cache, size_t capacity) {
    memset(cache, 0, sizeof(*cache));
    cache->capacity = capacity > 0 ? capacity : 1;
    if (pthread_mutex_init(&cache->lock, NULL) != 0) return -1;
    pthread_cond_init(&cache->queue_not_empty, NULL);
    pthread_cond_init(&cache->queue_not_full, NULL);
    return 0;
}

/**
 * @brief Start the background SWR refresh pool (bounded ring queue).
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
                                  void *user_data) {
    if (!cache || !refresh_fn || worker_count == 0) return -1;

    pthread_mutex_lock(&cache->lock);
    cache->queue_cap = queue_capacity > 0 ? queue_capacity : 64;
    cache->queue = calloc(cache->queue_cap, sizeof(lru_refresh_job_t));
    cache->workers = calloc(worker_count, sizeof(pthread_t));
    cache->worker_count = worker_count;
    cache->refresh_fn = refresh_fn;
    cache->refresh_user_data = user_data;
    cache->shutting_down = false;

    if (!cache->queue || !cache->workers) {
        free(cache->queue);
        free(cache->workers);
        cache->queue = NULL;
        cache->workers = NULL;
        cache->worker_count = 0;
        pthread_mutex_unlock(&cache->lock);
        return -1;
    }

    for (size_t i = 0; i < worker_count; i++) {
        if (pthread_create(&cache->workers[i], NULL, refresh_worker_main, cache) != 0) {
            cache->shutting_down = true;
            pthread_cond_broadcast(&cache->queue_not_empty);
            size_t created = i;
            pthread_mutex_unlock(&cache->lock);
            for (size_t j = 0; j < created; j++) pthread_join(cache->workers[j], NULL);
            return -1;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return 0;
}

/**
 * @brief Enqueue an asynchronous SWR refresh for an existing key.
 * @param cache Target cache.
 * @param key Entry key to refresh.
 * @return true iff the job was queued (false = disabled/dedup/full).
 */
bool lru_cache_schedule_refresh(lru_cache_t *cache, const char *key) {
    if (!cache || !key) return false;

    pthread_mutex_lock(&cache->lock);
    if (cache->shutting_down || !cache->refresh_fn || cache->queue_cap == 0) {
        pthread_mutex_unlock(&cache->lock);
        return false;
    }

    lru_node_t *node = find_node_locked(cache, key);
    if (!node || node->refreshing || cache->queue_len >= cache->queue_cap) {
        pthread_mutex_unlock(&cache->lock);
        return false;
    }

    char *kcopy = dup_str(key);
    if (!kcopy) {
        pthread_mutex_unlock(&cache->lock);
        return false;
    }

    node->refreshing = true;
    cache->queue[cache->queue_tail].key = kcopy;
    cache->queue_tail = (cache->queue_tail + 1) % cache->queue_cap;
    cache->queue_len++;
    pthread_cond_signal(&cache->queue_not_empty);
    pthread_mutex_unlock(&cache->lock);
    return true;
}

/**
 * @brief Stop workers, drain the queue, then free everything.
 * @param cache Initialized cache to tear down (clients quiescent).
 */
void lru_cache_destroy(lru_cache_t *cache) {
    if (!cache) return;

    pthread_mutex_lock(&cache->lock);
    cache->shutting_down = true;
    pthread_cond_broadcast(&cache->queue_not_empty);
    pthread_cond_broadcast(&cache->queue_not_full);
    size_t wcount = cache->worker_count;
    pthread_t *workers = cache->workers;
    pthread_mutex_unlock(&cache->lock);

    for (size_t i = 0; i < wcount; i++) {
        pthread_join(workers[i], NULL);
    }

    pthread_mutex_lock(&cache->lock);
    for (size_t i = 0; i < cache->queue_cap; i++) {
        free(cache->queue[i].key);
    }
    free(cache->queue);
    free(cache->workers);
    cache->queue = NULL;
    cache->workers = NULL;
    cache->worker_count = 0;

    lru_node_t *cur = cache->head;
    while (cur) {
        lru_node_t *next = cur->next;
        free(cur->key);
        free_snapshot_fields(&cur->data);
        free(cur);
        cur = next;
    }
    cache->head = cache->tail = NULL;
    cache->size = 0;
    pthread_mutex_unlock(&cache->lock);

    pthread_cond_destroy(&cache->queue_not_empty);
    pthread_cond_destroy(&cache->queue_not_full);
    pthread_mutex_destroy(&cache->lock);
}

/**
 * @brief Insert or replace an entry; promotes it to MRU.
 * @param cache Target cache.
 * @param key Lookup key (copied).
 * @param entry Snapshot to store (borrowed; copied).
 */
void lru_cache_put(lru_cache_t *cache, const char *key, const lru_entry_snapshot_t *entry) {
    if (!cache || !key || !entry) return;

    pthread_mutex_lock(&cache->lock);
    lru_node_t *existing = find_node_locked(cache, key);
    if (existing) {
        lru_entry_snapshot_t copy;
        if (copy_snapshot_fields(&copy, entry) == 0) {
            free_snapshot_fields(&existing->data);
            existing->data = copy;
            detach_node(cache, existing);
            push_front(cache, existing);
        }
        pthread_mutex_unlock(&cache->lock);
        return;
    }

    if (cache->size >= cache->capacity && cache->tail) {
        lru_node_t *evict = cache->tail;
        detach_node(cache, evict);
        free(evict->key);
        free_snapshot_fields(&evict->data);
        free(evict);
        cache->size--;
    }

    lru_node_t *node = calloc(1, sizeof(*node));
    if (!node) {
        pthread_mutex_unlock(&cache->lock);
        return;
    }
    node->key = dup_str(key);
    if (!node->key || copy_snapshot_fields(&node->data, entry) != 0) {
        free(node->key);
        free(node);
        pthread_mutex_unlock(&cache->lock);
        return;
    }
    push_front(cache, node);
    cache->size++;
    pthread_mutex_unlock(&cache->lock);
}

/**
 * @brief Look up an entry; promotes it to MRU on a hit.
 * @param cache Target cache.
 * @param key Lookup key.
 * @param[out] out Receives a deep copy on a hit (caller frees).
 * @return true iff found and copied successfully.
 */
bool lru_cache_get(lru_cache_t *cache, const char *key, lru_entry_snapshot_t *out) {
    if (!cache || !key || !out) return false;

    pthread_mutex_lock(&cache->lock);
    lru_node_t *node = find_node_locked(cache, key);
    if (!node) {
        pthread_mutex_unlock(&cache->lock);
        return false;
    }
    int rc = copy_snapshot_fields(out, &node->data);
    detach_node(cache, node);
    push_front(cache, node);
    pthread_mutex_unlock(&cache->lock);
    return rc == 0;
}

/**
 * @brief Remove every entry whose key starts with @p prefix.
 * @param cache Target cache.
 * @param prefix Key prefix to match.
 */
void lru_cache_invalidate_prefix(lru_cache_t *cache, const char *prefix) {
    if (!cache || !prefix) return;
    size_t plen = strlen(prefix);

    pthread_mutex_lock(&cache->lock);
    lru_node_t *cur = cache->head;
    while (cur) {
        lru_node_t *next = cur->next;
        if (strncmp(cur->key, prefix, plen) == 0) {
            detach_node(cache, cur);
            free(cur->key);
            free_snapshot_fields(&cur->data);
            free(cur);
            cache->size--;
        }
        cur = next;
    }
    pthread_mutex_unlock(&cache->lock);
}

/**
 * @brief Free a snapshot obtained from lru_cache_get (NULL-safe).
 * @param snap Snapshot copy to release (fields zeroed).
 */
void lru_cache_snapshot_free(lru_entry_snapshot_t *snap) {
    if (!snap) return;
    free_snapshot_fields(snap);
}
