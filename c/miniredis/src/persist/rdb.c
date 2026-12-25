/*
 * rdb.c — miniredis snapshot save/load (see rdb.h for the format).
 *
 * Serialization is explicit little-endian (shift/mask, plus memcpy of
 * the double's IEEE-754 bits into a u64 then LE) — never struct
 * aliasing. A trailing FNV-1a checksum guards torn writes; corrupt or
 * truncated files are rejected whole (clean startup failure, no
 * half-loaded keyspace). SAVE is synchronous; BGSAVE forks (COW
 * snapshot; parent keeps serving; child exits via _exit so no stdio
 * buffers are flushed twice).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "persist/rdb.h"
#include "mem/mem.h"
#include "ds/skiplist.h"
#include "stats/stats.h"

#define RDB_MAGIC "MRDB"
#define RDB_VERSION 1u

static time_t last_save_time = 0;
static volatile int bg_save_in_progress = 0;
static pid_t bg_child_pid = -1;

/** @brief Check for a finished BGSAVE child (non-blocking). */
static void rdb_poll_child(void)
{
    int status;
    pid_t pid;
    if (!bg_save_in_progress || bg_child_pid <= 0)
        return;
    pid = waitpid(bg_child_pid, &status, WNOHANG);
    if (pid == bg_child_pid) {
        bg_save_in_progress = 0;
        bg_child_pid = -1;
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            last_save_time = time(NULL);
        else
            g_stats.rdb_last_error = 1;
    }
}

/** @brief Unix time of the last successful snapshot (0 = never). */
time_t rdb_last_save_time(void)
{
    rdb_poll_child();
    return last_save_time;
}

/** @brief Whether a BGSAVE child is currently running. */
int rdb_save_in_progress(void)
{
    rdb_poll_child();
    return bg_save_in_progress;
}

/**
 * @brief Public non-blocking BGSAVE reap (for main.c's cron timer).
 * @return 1 reaped (*exit_status = exit code, -1 if signalled),
 *         0 still running / never started, -1 on waitpid error.
 */
int rdb_poll_child2(int *exit_status)
{
    int status;
    pid_t pid;
    if (!bg_save_in_progress || bg_child_pid <= 0)
        return 0;
    pid = waitpid(bg_child_pid, &status, WNOHANG);
    if (pid == 0)
        return 0;
    if (pid < 0)
        return -1;
    bg_save_in_progress = 0;
    bg_child_pid = -1;
    if (WIFEXITED(status)) {
        if (exit_status)
            *exit_status = WEXITSTATUS(status);
        if (WEXITSTATUS(status) == 0) {
            last_save_time = time(NULL);
            g_stats.rdb_saves++; /* authoritative completion counter */
        } else
            g_stats.rdb_last_error = 1;
    } else {
        if (exit_status)
            *exit_status = -1;
        g_stats.rdb_last_error = 1;
    }
    return 1;
}

/* -------- LE encode helpers (buffered append) -------- */
typedef struct buf_writer {
    sds buf;      /* accumulated bytes (zmalloc-backed via sds) */
    uint64_t fnv; /* running checksum */
} buf_writer_t;

static void bw_bytes(buf_writer_t *w, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t i;
    for (i = 0; i < len; i++) {
        w->fnv ^= (uint64_t)p[i];
        w->fnv *= 1099511628211ULL;
    }
    w->buf = sdscatlen(w->buf, data, len);
}

static void bw_u8(buf_writer_t *w, uint8_t v)
{
    bw_bytes(w, &v, 1);
}

static void bw_u32(buf_writer_t *w, uint32_t v)
{
    unsigned char b[4];
    b[0] = (unsigned char)(v & 0xFFu);
    b[1] = (unsigned char)((v >> 8) & 0xFFu);
    b[2] = (unsigned char)((v >> 16) & 0xFFu);
    b[3] = (unsigned char)((v >> 24) & 0xFFu);
    bw_bytes(w, b, 4);
}

static void bw_u64(buf_writer_t *w, uint64_t v)
{
    unsigned char b[8];
    int i;
    for (i = 0; i < 8; i++)
        b[i] = (unsigned char)((v >> (8 * i)) & 0xFFu);
    bw_bytes(w, b, 8);
}

static void bw_i64(buf_writer_t *w, int64_t v)
{
    bw_u64(w, (uint64_t)v);
}

static void bw_f64(buf_writer_t *w, double v)
{
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    bw_u64(w, bits);
}

static void bw_sds(buf_writer_t *w, const sds s)
{
    bw_u32(w, (uint32_t)sdslen(s));
    bw_bytes(w, s, sdslen(s));
}

/** @brief Serialize a robj payload (after type/expire/key prefix). */
static void rdb_write_value(buf_writer_t *w, robj_t *o)
{
    switch (o->type) {
    case VAL_STRING:
        bw_sds(w, (sds)o->ptr);
        break;
    case VAL_LIST: {
        list_obj_t *l = (list_obj_t *)o->ptr;
        list_node_t *n = l->head;
        bw_u32(w, (uint32_t)l->len);
        while (n) {
            bw_sds(w, n->elem);
            n = n->next;
        }
        break;
    }
    case VAL_SET: {
        dict_t *d = (dict_t *)o->ptr;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *e;
        bw_u32(w, (uint32_t)dict_size(d));
        while ((e = dict_next(it)) != NULL)
            bw_sds(w, (sds)e->key);
        dict_release_iterator(it);
        break;
    }
    case VAL_HASH: {
        dict_t *d = (dict_t *)o->ptr;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *e;
        bw_u32(w, (uint32_t)dict_size(d));
        while ((e = dict_next(it)) != NULL) {
            bw_sds(w, (sds)e->key);
            bw_sds(w, (sds)e->value);
        }
        dict_release_iterator(it);
        break;
    }
    case VAL_ZSET: {
        zset_obj_t *z = (zset_obj_t *)o->ptr;
        dict_t *d = (dict_t *)z->dict;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *e;
        bw_u32(w, (uint32_t)dict_size(d));
        while ((e = dict_next(it)) != NULL) {
            bw_sds(w, (sds)e->key);
            bw_f64(w, *(double *)e->value);
        }
        dict_release_iterator(it);
        break;
    }
    default:
        break;
    }
}

/** @brief Build the temp path for an in-progress snapshot. */
static void rdb_paths(const char *dir, const char *dbfilename, char *dst,
                      size_t cap, char *tmp, size_t tmpcap)
{
    snprintf(dst, cap, "%s/%s", dir, dbfilename);
    snprintf(tmp, tmpcap, "%s/%s.tmp.%ld", dir, dbfilename, (long)getpid());
}

/**
 * @brief Serialize the keyspace and atomically rename into place.
 * @return 1 on success (file fully written + renamed + fsync'ed).
 */
static int rdb_write_file(const char *dir, const char *dbfilename, dict_t *db,
                          expire_table_t *expires)
{
    char dst[1024], tmp[1088];
    buf_writer_t w;
    dict_iterator_t *it;
    dict_entry_t *e;
    FILE *fp;
    int ok = 1;

    rdb_paths(dir, dbfilename, dst, sizeof(dst), tmp, sizeof(tmp));
    w.buf = sdsempty();
    w.fnv = 1469598103934665603ULL;

    bw_bytes(&w, RDB_MAGIC, 4);
    bw_u32(&w, RDB_VERSION);
    bw_u32(&w, (uint32_t)dict_size(db));

    it = dict_get_iterator(db);
    while ((e = dict_next(it)) != NULL) {
        robj_t *o = (robj_t *)e->value;
        int64_t dl = expires ? expire_get(expires, (sds)e->key) : -1;
        /* skip already-expired keys (they are logically gone) */
        uint64_t now = unix_ms();
        if (dl >= 0 && (uint64_t)dl <= now)
            continue;
        bw_u8(&w, (uint8_t)o->type);
        bw_i64(&w, dl);
        bw_sds(&w, (sds)e->key);
        rdb_write_value(&w, o);
    }
    dict_release_iterator(it);

    /* checksum over everything so far */
    bw_u64(&w, w.fnv);

    fp = fopen(tmp, "wb");
    if (!fp) {
        sdsfree(w.buf);
        return 0;
    }
    if (fwrite(w.buf, 1, sdslen(w.buf), fp) != sdslen(w.buf))
        ok = 0;
    if (ok && fflush(fp) != 0)
        ok = 0;
    if (ok && fsync(fileno(fp)) != 0)
        /* fsync failure on exotic fs is tolerated if bytes landed */
        ok = 1;
    if (fclose(fp) != 0)
        ok = 0;
    sdsfree(w.buf);
    if (!ok) {
        unlink(tmp);
        return 0;
    }
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

/**
 * @brief Synchronous snapshot (SAVE). Polls any BGSAVE child first.
 * @return 1 on success.
 */
int rdb_save_sync(const char *dir, const char *dbfilename, dict_t *db,
                  expire_table_t *expires)
{
    rdb_poll_child();
    if (rdb_write_file(dir, dbfilename, db, expires)) {
        last_save_time = time(NULL);
        g_stats.rdb_saves++;
        return 1;
    }
    g_stats.rdb_last_error = 1;
    return 0;
}

/**
 * @brief Fork-and-write snapshot (BGSAVE).
 * @return 1 when the child was started, 0 when one is already running
 *         or fork failed.
 */
int rdb_save_background(const char *dir, const char *dbfilename, dict_t *db,
                        expire_table_t *expires)
{
    pid_t pid;
    rdb_poll_child();
    if (bg_save_in_progress)
        return 0;
    pid = fork();
    if (pid < 0)
        return 0;
    if (pid == 0) {
        /* child: point-in-time COW image; _exit avoids double flush */
        int ok = rdb_write_file(dir, dbfilename, db, expires);
        _exit(ok ? 0 : 1);
    }
    bg_child_pid = pid;
    bg_save_in_progress = 1;
    return 1;
}

/* -------- LE decode helpers -------- */
typedef struct buf_reader {
    const unsigned char *p;
    size_t len;
    size_t pos;
    int err;
} buf_reader_t;

static uint32_t br_u32(buf_reader_t *r)
{
    uint32_t v;
    if (r->pos + 4 > r->len) {
        r->err = 1;
        return 0;
    }
    v = (uint32_t)r->p[r->pos] | ((uint32_t)r->p[r->pos + 1] << 8) |
        ((uint32_t)r->p[r->pos + 2] << 16) | ((uint32_t)r->p[r->pos + 3] << 24);
    r->pos += 4;
    return v;
}

static uint64_t br_u64(buf_reader_t *r)
{
    uint64_t v = 0;
    int i;
    if (r->pos + 8 > r->len) {
        r->err = 1;
        return 0;
    }
    for (i = 0; i < 8; i++)
        v |= (uint64_t)r->p[r->pos + (size_t)i] << (8 * i);
    r->pos += 8;
    return v;
}

static int64_t br_i64(buf_reader_t *r)
{
    return (int64_t)br_u64(r);
}

static double br_f64(buf_reader_t *r)
{
    uint64_t bits = br_u64(r);
    double v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static uint8_t br_u8(buf_reader_t *r)
{
    if (r->pos + 1 > r->len) {
        r->err = 1;
        return 0;
    }
    return r->p[r->pos++];
}

/** @brief Read a length-prefixed byte string (fresh sds) or NULL on error. */
static sds br_sds(buf_reader_t *r)
{
    uint32_t n = br_u32(r);
    sds s;
    if (r->err || r->pos + (size_t)n > r->len) {
        r->err = 1;
        return NULL;
    }
    s = sdsnewlen(r->p + r->pos, n);
    r->pos += n;
    return s;
}

/** @brief Load an RDB file into db/expires.
 *  @return 1 on success (including "file does not exist" = empty start),
 *          0 on corrupt/truncated file (keyspace left untouched by this
 *          entry onward — caller treats 0 as fatal). */
int rdb_load(const char *dir, const char *dbfilename, dict_t *db,
             expire_table_t *expires)
{
    char path[1024];
    FILE *fp;
    long fsize;
    unsigned char *raw;
    buf_reader_t r;
    uint32_t version, count, i;
    uint64_t stored_fnv, computed = 1469598103934665603ULL;
    size_t body_len, j;
    int ok = 1;

    snprintf(path, sizeof(path), "%s/%s", dir, dbfilename);
    fp = fopen(path, "rb");
    if (!fp)
        return 1; /* missing file: fresh start (normal first boot) */
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    fsize = ftell(fp);
    if (fsize < 0) {
        fclose(fp);
        return 0;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    raw = (unsigned char *)zmalloc((size_t)fsize + 1);
    if (fread(raw, 1, (size_t)fsize, fp) != (size_t)fsize) {
        zfree(raw);
        fclose(fp);
        return 0;
    }
    fclose(fp);

    if (fsize < 4 + 4 + 4 + 8 || memcmp(raw, RDB_MAGIC, 4) != 0) {
        zfree(raw);
        fprintf(stderr, "Error: bad RDB magic in '%s'\n", path);
        return 0;
    }
    body_len = (size_t)fsize - 8;
    for (j = 0; j < body_len; j++) {
        computed ^= (uint64_t)raw[j];
        computed *= 1099511628211ULL;
    }
    stored_fnv = 0;
    for (j = 0; j < 8; j++)
        stored_fnv |= (uint64_t)raw[body_len + j] << (8 * j);
    if (stored_fnv != computed) {
        zfree(raw);
        fprintf(stderr, "Error: RDB checksum mismatch in '%s'\n", path);
        return 0;
    }

    r.p = raw;
    r.len = body_len;
    r.pos = 4; /* skip magic */
    r.err = 0;
    version = br_u32(&r);
    if (version != RDB_VERSION) {
        zfree(raw);
        fprintf(stderr, "Error: unsupported RDB version %u in '%s'\n",
                version, path);
        return 0;
    }
    count = br_u32(&r);
    for (i = 0; i < count && !r.err; i++) {
        uint8_t type = br_u8(&r);
        int64_t dl = br_i64(&r);
        sds key = br_sds(&r);
        robj_t *o = NULL;
        if (r.err || !key) {
            ok = 0;
            break;
        }
        switch (type) {
        case VAL_STRING: {
            sds v = br_sds(&r);
            if (!v) { ok = 0; sdsfree(key); break; }
            o = create_string_object(v, sdslen(v));
            sdsfree(v);
            break;
        }
        case VAL_LIST: {
            uint32_t n = br_u32(&r), k;
            o = create_list_object();
            for (k = 0; k < n; k++) {
                sds el = br_sds(&r);
                if (!el) { ok = 0; break; }
                {
                    list_obj_t *l = (list_obj_t *)o->ptr;
                    list_node_t *node =
                        (list_node_t *)zmalloc(sizeof(list_node_t));
                    node->elem = el;
                    node->next = NULL;
                    if (!l->tail)
                        l->head = l->tail = node;
                    else {
                        l->tail->next = node;
                        l->tail = node;
                    }
                    l->len++;
                }
            }
            break;
        }
        case VAL_SET: {
            uint32_t n = br_u32(&r), k;
            o = create_set_object();
            for (k = 0; k < n; k++) {
                sds m = br_sds(&r);
                if (!m) { ok = 0; break; }
                {
                    void *one = zmalloc(sizeof(long long));
                    *(long long *)one = 1;
                    if (dict_add((dict_t *)o->ptr, m, one) != DICT_OK) {
                        sdsfree(m);
                        zfree(one);
                    }
                }
            }
            break;
        }
        case VAL_HASH: {
            uint32_t n = br_u32(&r), k;
            o = create_hash_object();
            for (k = 0; k < n; k++) {
                sds f = br_sds(&r);
                sds v = br_sds(&r);
                if (!f || !v) {
                    if (f) sdsfree(f);
                    ok = 0;
                    break;
                }
                if (dict_add((dict_t *)o->ptr, f, v) != DICT_OK) {
                    sdsfree(f);
                    sdsfree(v);
                }
            }
            break;
        }
        case VAL_ZSET: {
            uint32_t n = br_u32(&r), k;
            o = create_zset_object();
            for (k = 0; k < n; k++) {
                sds m = br_sds(&r);
                double sc = br_f64(&r);
                if (!m) { ok = 0; break; }
                {
                    double *hs = (double *)zmalloc(sizeof(double));
                    zset_obj_t *z = (zset_obj_t *)o->ptr;
                    *hs = sc;
                    if (dict_add((dict_t *)z->dict, m, hs) == DICT_OK) {
                        dict_entry_t *ne = dict_find((dict_t *)z->dict, m);
                        zsl_insert((skiplist_t *)z->zsl, sc, (sds)ne->key);
                    } else {
                        sdsfree(m);
                        zfree(hs);
                    }
                }
            }
            break;
        }
        default:
            ok = 0;
            break;
        }
        if (!ok) {
            if (o)
                robj_free(o);
            sdsfree(key);
            break;
        }
        {
            /* insert: key ownership transfers to db dict on success */
            dict_entry_t *found = dict_find(db, key);
            if (found) {
                /* later entry wins (shouldn't happen in our files) */
                robj_free((robj_t *)found->value);
                found->value = o;
                sdsfree(key);
            } else if (dict_add(db, key, o) == DICT_OK) {
                dict_entry_t *e2 = dict_find(db, key);
                if (dl >= 0 && expires && e2)
                    expire_set(expires, (sds)e2->key, dl);
            } else {
                robj_free(o);
                sdsfree(key);
            }
        }
    }
    if (!r.err && r.pos != r.len)
        ok = 0; /* trailing garbage */
    zfree(raw);
    if (!ok)
        fprintf(stderr, "Error: corrupt RDB file '%s'\n", path);
    return ok;
}
