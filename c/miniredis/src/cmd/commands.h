#ifndef MINIRedis_COMMANDS_H
#define MINIRedis_COMMANDS_H

#include <stdint.h>

#include "ds/dict.h"
#include "ds/sds.h"
#include "evict/evict.h"
#include "expire/expire.h"
#include "resp/resp.h"

/*
 * commands — keyspace + command table/dispatcher (see commands.c).
 *
 * The `db` layer here is the single keyspace used by everything:
 *   db       : key sds -> robj_t*
 *   expires  : key sds (shared) -> int64 deadline ms
 * Every access goes through db_get()/db_lookup() which performs the
 * PASSIVE expiry check (invariant 4): a key past its deadline is
 * deleted on the spot (and counted) and reported as a miss.
 *
 * Dispatcher contract: execute_command() takes a client output sds and
 * an argv; it appends exactly one reply. It assumes the caller is the
 * event-loop thread (invariant 1): no locks anywhere in here.
 *
 * Mutating commands append their raw RESP encoding to the AOF (when
 * appendonly=yes) and bump the dirty counter — centralised in
 * exec_maybe_aof() at the end of dispatch so no handler can forget.
 */
typedef struct db_state {
    dict_t *dict;
    expire_table_t *expires;
} db_state_t;

extern db_state_t g_db;

void db_init(void);
void db_shutdown(void);

/* Core keyspace ops (all honor passive expiry). */
struct robj;
struct robj *db_get(const sds key, int touch);        /* NULL on miss */
struct robj *db_get_no_touch(const sds key);           /* NULL on miss */
int db_exists(const sds key);
int db_delete_key(const sds key);
int db_add(const sds key, struct robj *val);           /* key is copied */
int db_set_key(const sds key, struct robj *val);       /* replace or add */
unsigned long db_size(void);
unsigned long db_expires_count(void);
void db_flush(void);
void db_delete_entry(dict_t *d, expire_table_t *exp, const sds key);
void db_delete_for_expire(void *unused, const sds key);
unsigned long db_glob_count(const char *pattern, size_t plen);

/* Dispatcher: runs one command, appends one reply to `out`.
 * `resp3` selects RESP3 encodings (HELLO map, % maps); `from_aof`
 * suppresses AOF re-append during startup replay. */
void execute_command(sds *out, int argc, sds *argv, int resp3, int from_aof);
void execute_command_raw(sds *out, sds *argv, int argc, int resp3);

/* --- Compatibility API: ops-vtable engine over resp_cmd_t/resp_buf_t ---
 * cmd_engine_t isolates a small command subset (SET/GET/DEL/EXPIRE/TTL/
 * ZADD/INFO) behind a storage vtable (cmd_db_ops_t) with per-command
 * counters, executing parsed resp_cmd_t commands into a resp_buf_t on
 * the single main thread. Storage defaults to this module's db layer
 * (db_get passive expiry, gate_oom eviction estimates before growth);
 * a custom ops table may be supplied at init. The full 55-command
 * execute_command() above remains the server's primary dispatcher
 * (main.c, AOF replay, HTTP layer) — cmd_execute() forwards the full
 * argv there after applying the ops-table eviction gate, so SET
 * options, ZADD flags, and INFO sections keep their richer semantics. */
/** @brief One ZRANGE result row (member borrowed from the zset). */
typedef struct {
    const char *member;
    double score;
    int has_score;
} cmd_zrange_item_t;

/** @brief One CONFIG GET result row (borrowed param/value strings). */
typedef struct {
    const char *param;
    const char *value;
} cmd_config_pair_t;

/** @brief Persistence counters surfaced by INFO (all numeric). */
typedef struct {
    uint64_t rdb_saves_completed;
    uint64_t aof_rewrites_completed;
    uint64_t aof_current_size;
} cmd_persist_stats_t;

typedef struct {
    void *ctx;
    int (*set_str)(void *ctx, const char *key, const char *val,
                   size_t len, size_t approx_growth);
    int (*get_str)(void *ctx, const char *key, const char **out_val,
                   size_t *out_len);
    int (*del_key)(void *ctx, const char *key);
    int (*expire_key)(void *ctx, const char *key, int64_t ttl_seconds);
    int64_t (*ttl_key)(void *ctx, const char *key); /* -2 missing, -1 no ttl */
    int (*zadd)(void *ctx, const char *key, double score,
                const char *member, size_t approx_growth);

    /* Extended collection & DB operations (default ops in commands.c
     * bind these to the db layer; returns: >0 new length/count,
     * 0 updated/no-op, -1 wrong type, -2 OOM). */
    int (*lpush)(void *ctx, const char *key, const char *val,
                 size_t len, size_t approx_growth);
    int (*rpush)(void *ctx, const char *key, const char *val,
                 size_t len, size_t approx_growth);
    int (*sadd)(void *ctx, const char *key, const char *member,
                size_t approx_growth);
    int (*hset)(void *ctx, const char *key, const char *field,
                const char *val, size_t len, size_t approx_growth);
    /* Entries written (0 if key missing); *exists=1 iff key exists. */
    size_t (*zrange)(void *ctx, const char *key, long long start,
                     long long stop, int with_scores,
                     cmd_zrange_item_t *out, size_t max_out, int *exists);
    int (*flushdb)(void *ctx);

    /* Key inspection, rename & config callbacks (default ops in
     * commands.c bind these to the db layer; config_set returns
     * 0 ok, -1 unsupported param, -2 invalid value). */
    int (*exists_key)(void *ctx, const char *key);
    const char *(*type_key)(void *ctx, const char *key);
    int (*rename_key)(void *ctx, const char *old_key, const char *new_key);
    size_t (*collect_keys)(void *ctx, const char **out_keys, size_t max_out);
    size_t (*config_get)(void *ctx, const char *pattern,
                         cmd_config_pair_t *out, size_t max_out);
    int (*config_set)(void *ctx, const char *param, const char *value);

    /* Optional persistence counters for INFO; NULL => zeroes. */
    void (*persist_stats)(void *ctx, cmd_persist_stats_t *out);

    size_t (*key_count)(void *ctx);
    size_t (*expired_total)(void *ctx);
    size_t (*connected_clients)(void *ctx);
    uint64_t (*uptime_seconds)(void *ctx);
} cmd_db_ops_t;

typedef struct {
    cmd_db_ops_t db;
    evict_engine_t *evict;
    const evict_store_ops_t *evict_ops;
    uint64_t total_commands_processed;
    uint64_t peak_allocated_bytes;
    uint64_t cmd_set, cmd_get, cmd_del, cmd_expire, cmd_ttl, cmd_zadd,
        cmd_info;
    uint64_t cmd_lpush, cmd_rpush, cmd_sadd, cmd_hset, cmd_zrange,
        cmd_flushdb, cmd_memory;
    uint64_t cmd_exists, cmd_type, cmd_rename, cmd_keys, cmd_config,
        cmd_config_set;
} cmd_engine_t;

void cmd_engine_init(cmd_engine_t *eng, cmd_db_ops_t db,
                     evict_engine_t *evict, const evict_store_ops_t *evict_ops);

/* Executes one parsed RESP command atomically on the main thread. */
int cmd_execute(cmd_engine_t *eng, const resp_cmd_t *cmd, resp_buf_t *out);

/* Command table introspection (COMMAND command). */
int command_count(void);

#endif /* MINIRedis_COMMANDS_H */
