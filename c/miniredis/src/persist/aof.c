/*
 * aof.c — append-only persistence (see aof.h).
 *
 * On-disk form: raw RESP arrays, byte-identical to what clients sent
 * (EXPIRE/PEXPIRE rewritten to absolute PEXPIREAT by the dispatcher so
 * replay is exact). Replay streams the file through resp_parse() in
 * 64 KiB chunks with a carry-over tail buffer; a truncated final
 * command (crash mid-write) stops replay cleanly, keeping the prefix.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "persist/aof.h"
#include "bio/bio.h"
#include "config.h"
#include "ds/sds.h"
#include "mem/mem.h"
#include "resp/resp.h"
#include "stats/stats.h"

static int aof_fd = -1;
static int aof_enabled = 0;
static int aof_policy = 1; /* everysec */
static time_t last_fsync_time = 0;
static uint64_t aof_bytes = 0;

/** @brief Live append fd (or -1 when disabled/closed). */
int aof_fd_value(void)
{
    return aof_fd;
}

/** @brief Total bytes appended since open (rewrite threshold input). */
uint64_t aof_bytes_written(void)
{
    return aof_bytes;
}

/** @brief Current on-disk AOF size (0 when missing). */
static uint64_t aof_file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 0)
        return 0;
    return (uint64_t)st.st_size;
}

/** @brief Reopen the AOF by path after a rewrite rename replaced it. */
int aof_reopen(void)
{
    char path[1024];
    int nfd;
    if (!aof_enabled)
        return 1;
    snprintf(path, sizeof(path), "%s/%s", server_config.dir,
             server_config.appendfilename);
    nfd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (nfd < 0) {
        fprintf(stderr, "Error: cannot reopen AOF '%s': %s\n", path,
                strerror(errno));
        return 0;
    }
    if (aof_fd >= 0)
        close(aof_fd);
    aof_fd = nfd;
    /* Seed from the compacted file's real size; appends add on top. */
    aof_bytes = aof_file_size(path);
    g_stats.aof_current_size = aof_bytes;
    last_fsync_time = time(NULL);
    return 1;
}

/** @brief Open (or create) the AOF file for append. */
int aof_open(const char *dir, const char *appendfilename, int appendonly,
             int appendfsync)
{
    char path[1024];
    aof_policy = appendfsync;
    aof_enabled = appendonly ? 1 : 0;
    last_fsync_time = time(NULL);
    if (!appendonly)
        return 1;
    snprintf(path, sizeof(path), "%s/%s", dir, appendfilename);
    aof_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (aof_fd < 0) {
        fprintf(stderr, "Error: cannot open AOF '%s': %s\n", path,
                strerror(errno));
        return 0;
    }
    return 1;
}

/** @brief Close the AOF fd (no final fsync; caller handles shutdown). */
void aof_close(void)
{
    if (aof_fd >= 0) {
        close(aof_fd);
        aof_fd = -1;
    }
}

/**
 * @brief Append one command (RESP array encoding) to the AOF.
 * @return 1 on success (also when disabled), 0 on write error.
 */
int aof_append_command(int argc, sds *argv)
{
    sds out;
    int i;
    ssize_t written;
    if (!aof_enabled || aof_fd < 0)
        return 1;
    {
        size_t out_len;
        out = sdsempty();
        out = resp_array_len(out, argc);
        for (i = 0; i < argc; i++)
            out = resp_bulk_sds(out, argv[i]);
        out_len = sdslen(out);
        written = write(aof_fd, out, out_len);
        if (written > 0)
            aof_bytes += (uint64_t)written;
        g_stats.aof_current_size = aof_bytes;
        sdsfree(out);
        if (written < 0 || (size_t)written != out_len) {
            /* partial write: report failure to caller (logged by
             * dispatcher as best-effort); durability relies on the
             * fsync policies below. */
            return 0;
        }
    }
    if (aof_policy == 2) { /* always: BIO fsync job (falls back inline) */
        (void)bio_submit_fsync(aof_fd);
    }
    return 1;
}

/** @brief Periodic sync tick (see aof.h): everysec fsync via BIO. */
int aof_sync_tick(void)
{
    return aof_maybe_fsync();
}

/** @brief Fsync at most once per second under everysec policy. */
int aof_maybe_fsync(void)
{
    time_t now;
    if (!aof_enabled || aof_fd < 0 || aof_policy != 1)
        return 1;
    now = time(NULL);
    if (now == last_fsync_time)
        return 1;
    last_fsync_time = now;
    if (bio_submit_fsync(aof_fd) == BIO_OK)
        return 1;
    /* queue full / not init: inline fsync is safe (own fd) */
    return fsync(aof_fd) == 0;
}

/** @brief Replay the AOF through exec_fn (streaming, crash-tail tolerant). */
int aof_load(void (*exec_fn)(sds *out, int argc, sds *argv, int resp3,
                             int from_aof))
{
    char path[1024];
    FILE *fp;
    sds buf = sdsempty();
    char chunk[65536];
    size_t nread;
    sds sink;
    int ok = 1;

    if (!server_config.appendonly)
        return 1;
    snprintf(path, sizeof(path), "%s/%s", server_config.dir,
             server_config.appendfilename);
    fp = fopen(path, "rb");
    if (!fp) {
        sdsfree(buf);
        return 1; /* no AOF yet: normal first boot */
    }
    sink = sdsempty();
    while ((nread = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        buf = sdscatlen(buf, chunk, nread);
        for (;;) {
            resp_argv_t parsed;
            size_t consumed = 0;
            int rc = resp_parse(buf, sdslen(buf), &parsed, &consumed);
            if (rc == RESP_INCOMPLETE)
                break;
            if (rc == RESP_ERR) {
                /* truncated/corrupt tail: stop, keep prefix */
                ok = 1;
                break;
            }
            {
                sds discard = sdsempty();
                exec_fn(&discard, parsed.argc, parsed.argv, 0, 1);
                sdsfree(discard);
            }
            resp_argv_free(&parsed);
            buf = resp_consume(buf, consumed);
            if (sdslen(buf) == 0)
                break;
        }
    }
    fclose(fp);
    sdsfree(sink);
    sdsfree(buf);
    g_stats.rdb_saves = g_stats.rdb_saves; /* keep stats surface warm */
    return ok;
}
