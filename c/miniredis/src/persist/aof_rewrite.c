/*
 * aof_rewrite.c — fork-based background AOF compaction (see aof_rewrite.h).
 *
 * Child (post-fork COW image): walks live records via the ops adapter
 * and writes canonical RESP arrays to <aof>.rewrite.<pid>, then
 * fsyncs (BIO_FSYNC job submitted for the parent's worker + direct
 * fsync before close — the child must not _exit before its bytes are
 * durable) and _exits. Parent: keeps serving; mutations append to
 * both the live AOF and the delta buffer; on reap the delta is
 * appended to the temp file, fsynced, renamed over the live AOF, and
 * the live fd is reopened at the new inode.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "persist/aof_rewrite.h"
#include "bio/bio.h"
#include "mem/mem.h"
#include "stats/stats.h"

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int write_resp_bulk(int fd, const char *ptr, size_t len)
{
    char hdr[64];
    int n = snprintf(hdr, sizeof(hdr), "$%zu\r\n", len);
    if (n < 0)
        return -1;
    return write_all(fd, hdr, (size_t)n) ||
           (len > 0 ? write_all(fd, ptr, len) : 0) ||
           write_all(fd, "\r\n", 2);
}

static int write_resp_cmd(int fd, size_t argc, const char *const *argv,
                          const size_t *lens)
{
    char hdr[64];
    int n = snprintf(hdr, sizeof(hdr), "*%zu\r\n", argc);
    size_t i;
    if (n < 0 || write_all(fd, hdr, (size_t)n) != 0)
        return -1;
    for (i = 0; i < argc; i++) {
        if (write_resp_bulk(fd, argv[i], lens[i]) != 0)
            return -1;
    }
    return 0;
}

/** @brief Serialize one live record as canonical RESP (+ PEXPIREAT). */
static int serialize_record_to_aof(int fd, const aof_live_record_t *rec)
{
    const char *k = rec->key ? rec->key : "";
    size_t klen = strlen(k);

    if (rec->type == AOF_CMD_STRING) {
        const char *argv[3] = {"SET", k, rec->str_ptr ? rec->str_ptr : ""};
        size_t lens[3] = {3, klen, rec->str_len};
        if (write_resp_cmd(fd, 3, argv, lens) != 0)
            return -1;
    } else if (rec->type == AOF_CMD_LIST || rec->type == AOF_CMD_SET) {
        if (rec->elem_count > 0) {
            size_t argc = 2 + rec->elem_count;
            const char **argv = (const char **)calloc(argc, sizeof(char *));
            size_t *lens = (size_t *)calloc(argc, sizeof(size_t));
            size_t i;
            int rc;
            if (!argv || !lens) {
                free(argv);
                free(lens);
                return -1;
            }
            argv[0] = (rec->type == AOF_CMD_LIST) ? "RPUSH" : "SADD";
            lens[0] = 5;
            argv[1] = k;
            lens[1] = klen;
            for (i = 0; i < rec->elem_count; i++) {
                argv[2 + i] = rec->elems[i];
                lens[2 + i] = rec->elem_lens[i];
            }
            rc = write_resp_cmd(fd, argc, argv, lens);
            free(argv);
            free(lens);
            if (rc != 0)
                return -1;
        }
    } else if (rec->type == AOF_CMD_HASH) {
        if (rec->pair_count > 0) {
            size_t argc = 2 + rec->pair_count * 2;
            const char **argv = (const char **)calloc(argc, sizeof(char *));
            size_t *lens = (size_t *)calloc(argc, sizeof(size_t));
            size_t i;
            int rc;
            if (!argv || !lens) {
                free(argv);
                free(lens);
                return -1;
            }
            argv[0] = "HSET";
            lens[0] = 4;
            argv[1] = k;
            lens[1] = klen;
            for (i = 0; i < rec->pair_count; i++) {
                argv[2 + i * 2] = rec->fields[i];
                lens[2 + i * 2] = strlen(rec->fields[i]);
                argv[3 + i * 2] = rec->vals[i];
                lens[3 + i * 2] = rec->val_lens[i];
            }
            rc = write_resp_cmd(fd, argc, argv, lens);
            free(argv);
            free(lens);
            if (rc != 0)
                return -1;
        }
    } else if (rec->type == AOF_CMD_ZSET) {
        if (rec->pair_count > 0) {
            size_t argc = 2 + rec->pair_count * 2;
            const char **argv = (const char **)calloc(argc, sizeof(char *));
            size_t *lens = (size_t *)calloc(argc, sizeof(size_t));
            char (*sbufs)[64] =
                (char (*)[64])calloc(rec->pair_count, sizeof(*sbufs));
            size_t i;
            int rc;
            if (!argv || !lens || !sbufs) {
                free(argv);
                free(lens);
                free(sbufs);
                return -1;
            }
            argv[0] = "ZADD";
            lens[0] = 4;
            argv[1] = k;
            lens[1] = klen;
            for (i = 0; i < rec->pair_count; i++) {
                int sn = snprintf(sbufs[i], sizeof(sbufs[i]), "%.17g",
                                  rec->scores[i]);
                argv[2 + i * 2] = sbufs[i];
                lens[2 + i * 2] = (sn > 0) ? (size_t)sn : 0;
                argv[3 + i * 2] = rec->fields[i];
                lens[3 + i * 2] = strlen(rec->fields[i]);
            }
            rc = write_resp_cmd(fd, argc, argv, lens);
            free(argv);
            free(lens);
            free(sbufs);
            if (rc != 0)
                return -1;
        }
    }

    /* Absolute deadline: replays exactly (matches aof.c convention). */
    if (rec->expire_ms >= 0) {
        char tbuf[32];
        int tn = snprintf(tbuf, sizeof(tbuf), "%lld",
                          (long long)rec->expire_ms);
        const char *argv[3] = {"PEXPIREAT", k, tbuf};
        size_t lens[3] = {9, klen, (tn > 0) ? (size_t)tn : 0};
        if (write_resp_cmd(fd, 3, argv, lens) != 0)
            return -1;
    }
    return 0;
}

/* Process-wide dispatcher hook (set once from main.c at startup). */
static aof_rewrite_state_t *g_hook_state = NULL;
static aof_rewrite_trigger_fn g_trigger_fn = NULL;

/** @brief Register the BGREWRITEAOF trigger (owned by main.c). */
void aof_rewrite_set_trigger(aof_rewrite_trigger_fn fn)
{
    g_trigger_fn = fn;
}

/** @brief Invoke the registered rewrite trigger (BGREWRITEAOF). */
int aof_rewrite_trigger(void)
{
    if (!g_trigger_fn)
        return -1;
    return g_trigger_fn();
}

/** @brief Register the rewrite state the dispatcher should delta into. */
void aof_rewrite_set_hook(aof_rewrite_state_t *st)
{
    g_hook_state = st;
}

/** @brief Whether a background rewrite is currently running. */
int aof_rewrite_is_active(void)
{
    return g_hook_state && g_hook_state->active;
}

/**
 * @brief Dispatcher delta hook: buffer one successful mutation.
 *
 * Called from execute_command alongside aof_append_command (never
 * during from_aof replay). No-op when no rewrite is active, so the
 * hot path costs one NULL check. The resp_cmd_t view borrows the
 * sds argv payloads (copied into the delta buffer immediately).
 */
void aof_rewrite_hook_append(int argc, sds *argv)
{
    resp_cmd_t cmd;
    size_t i;
    if (!g_hook_state || !g_hook_state->active || argc <= 0)
        return;
    memset(&cmd, 0, sizeof(cmd));
    cmd.argc = (size_t)argc;
    cmd.items = (resp_bulk_t *)zmalloc(sizeof(resp_bulk_t) * (size_t)argc);
    if (!cmd.items)
        return;
    for (i = 0; i < cmd.argc; i++) {
        cmd.items[i].ptr = argv[i];
        cmd.items[i].len = sdslen(argv[i]);
    }
    (void)aof_rewrite_append_delta(g_hook_state, &cmd);
    zfree(cmd.items);
}

/** @brief Initialize rewrite state for `aof_path` (delta buffer empty). */
void aof_rewrite_init(aof_rewrite_state_t *st, const char *aof_path)
{
    memset(st, 0, sizeof(*st));
    snprintf(st->aof_path, sizeof(st->aof_path), "%s",
             aof_path ? aof_path : "appendonly.aof");
    st->child_pid = -1;
    resp_buf_init(&st->delta);
}

/**
 * @brief Fork a child to compact the AOF in the background.
 * @return 0 started, -1 already active / fork failed / bad args.
 */
int aof_rewrite_background(aof_rewrite_state_t *st,
                           const aof_rewrite_ops_t *ops)
{
    pid_t pid;
    if (!st || st->active || !ops || !ops->count || !ops->get_at)
        return -1;
    snprintf(st->tmp_path, sizeof(st->tmp_path), "%s.rewrite.%ld",
             st->aof_path, (long)getpid());
    st->delta.len = 0;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        /* Child: COW snapshot walk. _exit avoids flushing parent stdio. */
        int fd = open(st->tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        size_t total, i;
        if (fd < 0)
            _exit(1);
        total = ops->count(ops->ctx);
        for (i = 0; i < total; i++) {
            aof_live_record_t rec;
            memset(&rec, 0, sizeof(rec));
            if (ops->get_at(ops->ctx, i, &rec) != 0 ||
                serialize_record_to_aof(fd, &rec) != 0) {
                close(fd);
                unlink(st->tmp_path);
                _exit(1);
            }
        }
        (void)bio_submit_fsync(fd);
        (void)fsync(fd);
        close(fd);
        _exit(0);
    }
    st->child_pid = pid;
    st->active = 1;
    return 0;
}

/**
 * @brief Buffer a mutation that landed during rewrite (delta replay).
 * @return 0 buffered (or no-op when inactive), -1 on OOM.
 */
int aof_rewrite_append_delta(aof_rewrite_state_t *st, const resp_cmd_t *cmd)
{
    char hdr[64];
    int hn;
    size_t need, i;
    if (!st || !st->active || !cmd || cmd->argc == 0)
        return 0;
    hn = snprintf(hdr, sizeof(hdr), "*%zu\r\n", cmd->argc);
    if (hn < 0)
        return -1;
    need = (size_t)hn;
    for (i = 0; i < cmd->argc; i++) {
        char bh[64];
        int bn = snprintf(bh, sizeof(bh), "$%zu\r\n", cmd->items[i].len);
        if (bn < 0)
            return -1;
        need += (size_t)bn + cmd->items[i].len + 2;
    }
    if (st->delta.len + need > st->delta.cap) {
        size_t ncap = st->delta.cap ? st->delta.cap * 2 : 4096;
        char *p;
        while (ncap < st->delta.len + need)
            ncap *= 2;
        p = (char *)zrealloc(st->delta.data, ncap);
        if (!p)
            return -1;
        st->delta.data = p;
        st->delta.cap = ncap;
    }
    memcpy(st->delta.data + st->delta.len, hdr, (size_t)hn);
    st->delta.len += (size_t)hn;
    for (i = 0; i < cmd->argc; i++) {
        char bh[64];
        int bn = snprintf(bh, sizeof(bh), "$%zu\r\n", cmd->items[i].len);
        memcpy(st->delta.data + st->delta.len, bh, (size_t)bn);
        st->delta.len += (size_t)bn;
        if (cmd->items[i].len > 0) {
            memcpy(st->delta.data + st->delta.len, cmd->items[i].ptr,
                   cmd->items[i].len);
            st->delta.len += cmd->items[i].len;
        }
        memcpy(st->delta.data + st->delta.len, "\r\n", 2);
        st->delta.len += 2;
    }
    return 0;
}

/**
 * @brief Poll/finalize a background rewrite (call from cron timer).
 * @return 0 still running, 1 finalized (delta drained, renamed, fd
 *         reopened when target_aof_fd given), -1 failed (temp dropped,
 *         live AOF untouched).
 */
int aof_rewrite_poll(aof_rewrite_state_t *st, int *target_aof_fd)
{
    int status = 0;
    pid_t r;
    if (!st || !st->active)
        return 0;
    r = waitpid(st->child_pid, &status, WNOHANG);
    if (r == 0)
        return 0;
    st->active = 0;
    st->child_pid = -1;
    if (r < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        unlink(st->tmp_path);
        st->delta.len = 0;
        st->rewrites_failed++;
        return -1;
    }
    if (st->delta.len > 0) {
        int tfd = open(st->tmp_path, O_WRONLY | O_APPEND);
        if (tfd < 0 || write_all(tfd, st->delta.data, st->delta.len) != 0) {
            if (tfd >= 0)
                close(tfd);
            unlink(st->tmp_path);
            st->delta.len = 0;
            st->rewrites_failed++;
            return -1;
        }
        (void)fsync(tfd);
        close(tfd);
    }
    if (rename(st->tmp_path, st->aof_path) != 0) {
        unlink(st->tmp_path);
        st->delta.len = 0;
        st->rewrites_failed++;
        return -1;
    }
    if (target_aof_fd) {
        if (*target_aof_fd >= 0)
            close(*target_aof_fd);
        *target_aof_fd = open(st->aof_path, O_RDWR | O_CREAT | O_APPEND, 0644);
    }
    st->delta.len = 0;
    st->rewrites_completed++;
    g_stats.aof_rewrites_completed++;
    return 1;
}

/** @brief Free rewrite state (delta buffer). */
void aof_rewrite_destroy(aof_rewrite_state_t *st)
{
    if (!st)
        return;
    resp_buf_free(&st->delta);
}
