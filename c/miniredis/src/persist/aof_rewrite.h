#ifndef MINIRedis_AOF_REWRITE_H
#define MINIRedis_AOF_REWRITE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "resp/resp.h"

/*
 * aof_rewrite — fork-based background AOF compaction (see aof_rewrite.c).
 *
 * The child process serializes the live keyspace as canonical RESP
 * arrays (SET/RPUSH/SADD/HSET/ZADD + PEXPIREAT for TTLs, exactly the
 * on-disk AOF form aof.c uses) into a temp file, fsyncs it (BIO job +
 * direct fsync before rename), and the parent atomically renames it
 * over the live AOF. Mutations landing while the child runs are kept
 * in a delta buffer (aof_rewrite_append_delta) and appended to the
 * compacted file on reap (aof_rewrite_poll), so no write is lost and
 * the main thread never blocks on disk I/O.
 */

typedef enum {
    AOF_CMD_STRING = 0,
    AOF_CMD_LIST,
    AOF_CMD_SET,
    AOF_CMD_HASH,
    AOF_CMD_ZSET
} aof_live_type_t;

typedef struct {
    const char *key;
    aof_live_type_t type;
    int64_t expire_ms; /* absolute unix-ms deadline; -1 = no TTL */
    /* String */
    const char *str_ptr;
    size_t str_len;
    /* List / Set (arrays owned by the producer; elements borrowed) */
    const char **elems;
    size_t *elem_lens;
    size_t elem_count;
    /* Hash / ZSet */
    const char **fields;
    const char **vals;
    size_t *val_lens;
    double *scores;
    size_t pair_count;
} aof_live_record_t;

typedef struct {
    void *ctx;
    size_t (*count)(void *ctx);
    int (*get_at)(void *ctx, size_t index, aof_live_record_t *out);
} aof_rewrite_ops_t;

typedef struct {
    char aof_path[512];
    char tmp_path[640];
    pid_t child_pid;
    int active;
    resp_buf_t delta;
    uint64_t rewrites_completed;
    uint64_t rewrites_failed;
} aof_rewrite_state_t;

void aof_rewrite_init(aof_rewrite_state_t *st, const char *aof_path);
int aof_rewrite_background(aof_rewrite_state_t *st, const aof_rewrite_ops_t *ops);
int aof_rewrite_append_delta(aof_rewrite_state_t *st, const resp_cmd_t *cmd);
/* Dispatcher hook: commands.c calls this after every successful AOF
 * append so mutations landing mid-rewrite are buffered as delta.
 * Passing NULL's state / never calling set disables the hook. */
void aof_rewrite_set_hook(aof_rewrite_state_t *st);
int aof_rewrite_is_active(void);
/* Dispatcher entry (commands.c): buffer one successful mutation as
 * delta while a rewrite runs; no-op otherwise. argv borrows. */
void aof_rewrite_hook_append(int argc, sds *argv);
/* BGREWRITEAOF support: main.c registers a trigger callback (it owns
 * the store ops); the dispatcher invokes it for BGREWRITEAOF.
 * Returns 0 started, -1 already running / unavailable. */
typedef int (*aof_rewrite_trigger_fn)(void);
void aof_rewrite_set_trigger(aof_rewrite_trigger_fn fn);
int aof_rewrite_trigger(void);
/* 0 still running, 1 finalized into aof_path (fd reopened if given), -1 failed. */
int aof_rewrite_poll(aof_rewrite_state_t *st, int *target_aof_fd);
void aof_rewrite_destroy(aof_rewrite_state_t *st);

#endif /* MINIRedis_AOF_REWRITE_H */
