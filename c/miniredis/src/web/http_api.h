#ifndef MINIRedis_HTTP_API_H
#define MINIRedis_HTTP_API_H

#include <stddef.h>
#include <stdint.h>

#include "ds/sds.h"
#include "evict/evict.h"

/*
 * http_api — HTTP/1.1 surface multiplexed on the RESP port (see main.c
 * for the first-byte sniff: '*' = RESP, G/P/D = HTTP verbs).
 *
 * The handler runs IN the event loop (same thread), so /api routes may
 * call the command dispatcher directly (execute_command) — single-
 * threaded mutation invariant preserved, no adapter locking needed.
 *
 * Routes (Connection: close semantics; one request per connection):
 *   GET  /              -> embedded SPA (ui_assets.h)
 *   GET  /api/stats     -> JSON counters (includes used_bytes)
 *   GET  /api/keys      -> JSON array of key names (capped) [legacy]
 *   GET  /api/keys?q=p  -> JSON {"keys":[{key,type,ttl}...]} prefix filter
 *   GET  /api/keys/:key -> JSON {key,type,ttl,value|items|entries} or 404
 *   POST /api/keys/:key -> set string value (body or JSON {value}) [legacy]
 *   POST /api/keys      -> typed create {key,type,ttl,value|items|entries}
 *                          (409/507 on OOM, 400 on invalid payload)
 *   DELETE /api/keys/:key -> delete key -> {"deleted":1|0}
 * Verb dispatch checks token+space with correct length guards
 * (GET needs len>=4, POST len>=5, DELETE len>=7 — the blueprint's
 * "POST reads 5 bytes with len>=4 guard" bug is fixed here and in
 * main.c's sniffer).
 *
 * Storage access goes through http_db_ops_t (bound once at bootstrap
 * via http_api_bind); the default binding in http_api.c adapts the
 * keyspace directly. POST enforces evict_ensure_space() before
 * committing typed payloads.
 */

/* Value types mirrored from mem.h's value_type_t (kept local so the
 * HTTP layer does not depend on robj internals). */
typedef enum {
    HTTP_VAL_STRING = 0,
    HTTP_VAL_LIST,
    HTTP_VAL_SET,
    HTTP_VAL_HASH,
    HTTP_VAL_ZSET
} http_val_type_t;

typedef struct {
    const char *key;        /* borrowed (owned by the keyspace dict) */
    http_val_type_t type;
    int64_t ttl;            /* -2 missing, -1 no ttl, >=0 seconds */
} http_key_meta_t;

typedef struct {
    char *field;            /* element / member / hash field (owned by detail) */
    char *val;              /* hash value (owned by detail; NULL for list/set) */
    double score;           /* zset score (hash/list/set: unused) */
} http_kv_entry_t;

/** @brief Persistence counters surfaced by /api/stats (all numeric). */
typedef struct {
    uint64_t rdb_saves_completed;
    uint64_t aof_rewrites_completed;
    uint64_t aof_current_size;
} http_persist_stats_t;

typedef struct {
    http_val_type_t type;
    int64_t ttl;            /* seconds; -1 = no ttl */
    /* String payload */
    char *str_val;
    size_t str_len;
    /* List/set elements (field) | hash pairs (field+val) | zset rows */
    http_kv_entry_t *items;
    size_t item_count;
} http_key_detail_t;

typedef struct {
    void *ctx;
    size_t (*key_count)(void *ctx);
    uint64_t (*evicted_total)(void *ctx);

    /* Fill up to max_out entries matching optional prefix (NULL/"" = all);
     * returns total matched (may exceed max_out). */
    size_t (*list_keys)(void *ctx, const char *prefix,
                        http_key_meta_t *out, size_t max_out);

    /* 1 = found and *out populated (free via free_detail); 0 = missing. */
    int (*get_key)(void *ctx, const char *key, http_key_detail_t *out);
    void (*free_detail)(http_key_detail_t *detail);

    /* Create/replace a key; 0 OK, -2 OOM, -1 error. */
    int (*set_string)(void *ctx, const char *key, const char *val,
                      size_t len, int64_t ttl, size_t growth);
    int (*set_list)(void *ctx, const char *key, const char *const *elems,
                    size_t count, int64_t ttl, size_t growth);
    int (*set_set)(void *ctx, const char *key, const char *const *members,
                   size_t count, int64_t ttl, size_t growth);
    int (*set_hash)(void *ctx, const char *key, const http_kv_entry_t *pairs,
                    size_t count, int64_t ttl, size_t growth);
    int (*set_zset)(void *ctx, const char *key, const http_kv_entry_t *entries,
                    size_t count, int64_t ttl, size_t growth);

    /* 1 deleted, 0 absent. */
    int (*del_key)(void *ctx, const char *key);

    /* Optional persistence counters for /api/stats; NULL => zeroes
     * (the default adapter supplies live counters). */
    void (*persist_stats)(void *ctx, http_persist_stats_t *out);
} http_db_ops_t;

/** @brief Bind storage ops + eviction engine (once, at bootstrap). */
void http_api_bind(http_db_ops_t db, evict_engine_t *evict,
                   const evict_store_ops_t *evict_ops);

/** @brief Route one HTTP request, appending the response to *out. */
int http_handle_request(sds *out, const char *buf, size_t len);

/**
 * @brief 1 when a full HTTP request (headers + Content-Length body)
 *        is buffered; 0 while more bytes must arrive. The socket layer
 *        waits for completeness via this predicate before dispatching,
 *        so split-segment clients never see truncated-body errors.
 */
int http_request_complete(const char *buf, size_t len);

#endif /* MINIRedis_HTTP_API_H */
