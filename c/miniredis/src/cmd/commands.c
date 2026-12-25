/*
 * commands.c — keyspace (db layer), command table and dispatcher.
 *
 * Invariants (see commands.h): single-threaded mutation, passive
 * expiry on every db_get(), OOM pre-check via evict_ensure_space()
 * (evict engine, gate_oom) before SET / collection growth, AOF
 * logging + dirty bump in the dispatcher for mutating commands.
 *
 * Error wording mirrors Redis exactly where clients match on it:
 *   -ERR wrong number of arguments for '<cmd>' command
 *   -WRONGTYPE Operation against a key holding the wrong kind of value
 *   -ERR value is not an integer or out of range
 *   -OOM command not allowed when the memory is used up.
 */
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cmd/commands.h"
#include "config.h"
#include "ds/sds.h"
#include "ds/skiplist.h"
#include "evict/evict.h"
#include "expire/expire.h"
#include "mem/mem.h"
#include "persist/aof.h"
#include "persist/aof_rewrite.h"
#include "persist/rdb.h"
#include "stats/stats.h"

db_state_t g_db;

/* Set by the dispatcher for the handler currently running (loop thread
 * only, so no race). Used by HELLO / MEMORY / HGETALL for RESP3 shapes. */
static int g_resp3_current = 0;

/* ------------------------------------------------------------------ */
/* db layer                                                            */
/* ------------------------------------------------------------------ */

/** @brief robj destructor used as the main dict's value destructor. */
static void robj_dtor(void *ptr)
{
    robj_free((robj_t *)ptr);
}

/** @brief Initialize the (single) keyspace. */
void db_init(void)
{
    g_db.dict = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                            robj_dtor);
    g_db.expires = expire_create();
}

/** @brief Free the whole keyspace (process teardown). */
void db_shutdown(void)
{
    expire_free(g_db.expires);
    dict_free(g_db.dict);
    g_db.dict = NULL;
    g_db.expires = NULL;
}

/** @brief Number of keys (including not-yet-passively-expired ones). */
unsigned long db_size(void)
{
    return dict_size(g_db.dict);
}

/** @brief Number of keys carrying a TTL. */
unsigned long db_expires_count(void)
{
    return expire_count(g_db.expires);
}

/** @brief Delete a key (and its TTL) — shared by DEL/evict/expire paths. */
void db_delete_entry(dict_t *d, expire_table_t *exp, const sds key)
{
    if (exp)
        expire_remove(exp, key);
    (void)dict_delete(d, key);
    evict_stats_refresh(d, exp);
}

/** @brief expire_cycle() callback shape: delete from the global keyspace. */
void db_delete_for_expire(void *unused, const sds key)
{
    (void)unused;
    db_delete_entry(g_db.dict, g_db.expires, key);
}

/** @brief Delete a key if present. @return 1 when removed, else 0. */
int db_delete_key(const sds key)
{
    dict_entry_t *e = dict_find(g_db.dict, key);
    if (!e)
        return 0;
    db_delete_entry(g_db.dict, g_db.expires, key);
    return 1;
}

/**
 * @brief Lookup with PASSIVE expiry (invariant 4): an overdue key is
 *        deleted on the spot, counted as expired, and reported missing.
 * @param touch When 1, refresh LRU/LFU metadata and count hit/miss.
 * @return robj or NULL.
 */
struct robj *db_get(const sds key, int touch)
{
    dict_entry_t *e = dict_find(g_db.dict, key);
    robj_t *o;
    if (!e) {
        if (touch)
            stats_on_miss();
        return NULL;
    }
    if (expire_is_expired(g_db.expires, key)) {
        db_delete_entry(g_db.dict, g_db.expires, (sds)e->key);
        stats_on_expire();
        if (touch)
            stats_on_miss();
        return NULL;
    }
    o = (robj_t *)e->value;
    if (touch) {
        robj_touch(o);
        stats_on_hit();
    }
    return o;
}

/** @brief Lookup without touching metadata or hit/miss counters. */
struct robj *db_get_no_touch(const sds key)
{
    return db_get(key, 0);
}

/** @brief Whether a (live) key exists (passive expiry applied). */
int db_exists(const sds key)
{
    return db_get(key, 0) != NULL;
}

/**
 * @brief Add a new key (key is copied). Caller frees `val` on failure.
 * @return 1 on success, 0 when the key already exists (live).
 */
int db_add(const sds key, struct robj *val)
{
    dict_entry_t *e = dict_find(g_db.dict, key);
    sds kcopy;
    if (e && !expire_is_expired(g_db.expires, key))
        return 0;
    if (e) { /* expired husk: delete first */
        db_delete_entry(g_db.dict, g_db.expires, (sds)e->key);
        stats_on_expire();
    }
    kcopy = sdsdup(key);
    if (dict_add(g_db.dict, kcopy, val) != DICT_OK) {
        sdsfree(kcopy);
        return 0;
    }
    evict_stats_refresh(g_db.dict, g_db.expires);
    return 1;
}

/**
 * @brief Set key to val (replace or add). Keeps the ORIGINAL key sds
 *        when replacing, so the shared expiry-table key stays valid.
 */
int db_set_key(const sds key, struct robj *val)
{
    dict_entry_t *e = dict_find(g_db.dict, key);
    if (e && !expire_is_expired(g_db.expires, key)) {
        robj_free((robj_t *)e->value);
        e->value = val;
        return 1;
    }
    if (e) {
        db_delete_entry(g_db.dict, g_db.expires, (sds)e->key);
        stats_on_expire();
    }
    return db_add(key, val);
}

/** @brief Flush the entire keyspace (FLUSHALL/FLUSHDB). */
void db_flush(void)
{
    expire_free(g_db.expires);
    g_db.expires = expire_create();
    dict_free(g_db.dict);
    g_db.dict = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                            robj_dtor);
    evict_stats_refresh(g_db.dict, g_db.expires);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/** @brief Reply with a wrong-arity error for command `name` (lowercase). */
static void reply_wrong_arity(sds *out, const char *name)
{
    sds tmp = sdsempty();
    tmp = sdscatprintf(tmp,
                       "ERR wrong number of arguments for '%s' command",
                       name);
    *out = resp_error(*out, tmp);
    sdsfree(tmp);
}

/** @brief Reply with the canonical WRONGTYPE error. */
static void reply_wrongtype(sds *out)
{
    *out = resp_error(*out,
                      "WRONGTYPE Operation against a key holding the wrong "
                      "kind of value");
}

/** @brief Reply with the canonical not-an-integer error. */
static void reply_not_int(sds *out)
{
    *out = resp_error(*out, "ERR value is not an integer or out of range");
}

/** @brief Reply with the canonical OOM error. */
static void reply_oom(sds *out)
{
    *out = resp_error(*out,
                      "OOM command not allowed when the memory is used up.");
}

/** @brief Reply with a syntax error. */
static void reply_syntax(sds *out)
{
    *out = resp_error(*out, "ERR syntax error");
}

/** @brief Case-insensitive equality of argv token vs C string. */
static int arg_eq(const sds a, const char *b)
{
    return sds_case_equal(a, sdslen(a), b, strlen(b));
}

/**
 * @brief Strict int64 parse (optional '-', digits only, overflow-safe).
 * @return 1 on success (*out set), 0 otherwise.
 */
static int get_int64(const sds s, long long *out)
{
    const char *p = s;
    size_t len = sdslen(s);
    size_t i = 0;
    int neg = 0;
    unsigned long long acc = 0;
    unsigned long long limit;
    if (len == 0)
        return 0;
    if (p[0] == '-') {
        neg = 1;
        i = 1;
        if (len == 1)
            return 0;
    } else if (p[0] == '+') {
        return 0;
    }
    limit = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    for (; i < len; i++) {
        unsigned int d;
        if (p[i] < '0' || p[i] > '9')
            return 0;
        d = (unsigned int)(p[i] - '0');
        if (acc > (limit - d) / 10ULL)
            return 0;
        acc = acc * 10ULL + d;
    }
    if (neg) {
        if (acc == 9223372036854775808ULL)
            *out = (-9223372036854775807LL - 1LL);
        else
            *out = -(long long)acc;
    } else {
        *out = (long long)acc;
    }
    return 1;
}

/** @brief Parse an sds as a double (full consumption required). */
static int get_double(const sds s, double *out)
{
    char *end = NULL;
    double v;
    if (sdslen(s) == 0)
        return 0;
    v = strtod(s, &end);
    if (end != s + sdslen(s))
        return 0;
    if (isnan(v))
        return 0;
    *out = v;
    return 1;
}

/** @brief Format a double the way replies need it (bulk string content). */
static sds format_double(double v)
{
    char tmp[64];
    int n;
    if (isinf(v))
        return sdsnew(v > 0 ? "inf" : "-inf");
    n = snprintf(tmp, sizeof(tmp), "%.17g", v);
    if (n <= 0)
        return sdsnew("0");
    return sdsnewlen(tmp, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Eviction engine wiring (evict_ensure_space over the live keyspace)  */
/* ------------------------------------------------------------------ */

static size_t store_key_count(void *ctx)
{
    (void)ctx;
    return dict_size(g_db.dict);
}

/** @brief Sample live keys into eviction candidates (main thread). */
static size_t store_sample_keys(void *ctx, evict_candidate_t *out,
                                size_t count, int volatile_only,
                                uint64_t *rng_state)
{
    size_t got = 0, guard = 0;
    (void)ctx;
    (void)rng_state; /* dict_random_entry owns its PRNG state */
    while (got < count && guard < count * 20) {
        dict_entry_t *e = dict_random_entry(g_db.dict);
        robj_t *o;
        int64_t ttl;
        guard++;
        if (!e)
            break;
        ttl = expire_get(g_db.expires, (sds)e->key);
        if (volatile_only && ttl < 0)
            continue;
        o = (robj_t *)e->value;
        out[got].key = (const char *)e->key;
        out[got].lru_clock = o->lru_clock & 0x00FFFFFFu;
        out[got].lfu_counter = o->lfu_counter & 0xFFFFu;
        out[got].insert_seq = o->fifo_seq;
        out[got].ttl_ms = ttl;
        out[got].has_ttl = (ttl >= 0) ? 1 : 0;
        got++;
    }
    return got;
}

/** @brief Delete a sampled key (also drops its TTL + refreshes stats). */
static int store_delete_key(void *ctx, const char *key)
{
    (void)ctx;
    db_delete_entry(g_db.dict, g_db.expires, (sds)key);
    return 1;
}

static uint32_t store_lru_clock(void *ctx)
{
    (void)ctx;
    return lru_clock();
}

static const evict_store_ops_t g_store_ops = {
    .ctx = NULL,
    .key_count = store_key_count,
    .sample_keys = store_sample_keys,
    .delete_key = store_delete_key,
    .lru_clock = store_lru_clock,
};

/**
 * @brief OOM gate for growth commands: ensure used + needed fits.
 *
 * Re-syncs a process-wide engine from server_config on every call
 * (cheap: policy + volatile flag), so `CONFIG SET maxmemory*` takes
 * effect without restart. `needed_bytes` is the caller's estimate of
 * the growth about to commit (value bytes + object overheads);
 * 0 keeps the legacy "evict until at/under the limit" behaviour.
 * @return 1 when the command may proceed, 0 when it must reply -OOM.
 */
static int gate_oom(size_t needed_bytes)
{
    static evict_engine_t engine;
    evict_init(&engine, (evict_policy_t)server_config.maxmemory_policy,
               evict_is_volatile_policy(server_config.maxmemory_policy),
               EVICT_SAMPLE_SIZE);
    return evict_ensure_space(&engine, &g_store_ops, needed_bytes) == EVICT_OK;
}

/** @brief Legacy zero-need gate (evict until at/under maxmemory). */
static int over_limit_after_evict(void)
{
    return !gate_oom(0);
}

/** @brief Delete a collection key that just became empty (Redis semantics). */
static void maybe_delete_empty(const sds key, robj_t *o)
{
    int empty = 0;
    switch (o->type) {
    case VAL_LIST:
        empty = (((list_obj_t *)o->ptr)->len == 0);
        break;
    case VAL_SET:
    case VAL_HASH:
        empty = (dict_size((dict_t *)o->ptr) == 0);
        break;
    case VAL_ZSET:
        empty = (dict_size((dict_t *)((zset_obj_t *)o->ptr)->dict) == 0);
        break;
    default:
        break;
    }
    if (empty)
        db_delete_key(key);
}

/** @brief Type name for the TYPE command. */
static const char *type_name(int type)
{
    switch (type) {
    case VAL_STRING: return "string";
    case VAL_LIST: return "list";
    case VAL_SET: return "set";
    case VAL_HASH: return "hash";
    case VAL_ZSET: return "zset";
    default: return "none";
    }
}

/**
 * @brief Glob matcher for KEYS: '*' '?' '[...]' (ranges + '^' negation,
 *        '\' escapes). Classic two-pointer star-backtracking algorithm.
 */
static int glob_match(const char *pat, size_t plen, const char *str, size_t slen)
{
    size_t p = 0, s = 0;
    size_t star_p = (size_t)-1, star_s = 0;
    while (s < slen) {
        if (p < plen) {
            char pc = pat[p];
            if (pc == '*') {
                star_p = p++;
                star_s = s;
                continue;
            }
            if (pc == '?') {
                p++;
                s++;
                continue;
            }
            if (pc == '\\' && p + 1 < plen) {
                if (pat[p + 1] == str[s]) {
                    p += 2;
                    s++;
                    continue;
                }
            } else if (pc == '[') {
                size_t q = p + 1;
                int neg = 0, matched = 0, first = 1;
                if (q < plen && (pat[q] == '^' || pat[q] == '!')) {
                    neg = 1;
                    q++;
                }
                while (q < plen && (first || pat[q] != ']')) {
                    first = 0;
                    if (pat[q] == '\\' && q + 1 < plen) {
                        if (str[s] == pat[q + 1])
                            matched = 1;
                        q += 2;
                    } else if (q + 2 < plen && pat[q + 1] == '-' &&
                               pat[q + 2] != ']') {
                        if (str[s] >= pat[q] && str[s] <= pat[q + 2])
                            matched = 1;
                        q += 3;
                    } else {
                        if (str[s] == pat[q])
                            matched = 1;
                        q++;
                    }
                }
                if (q < plen && pat[q] == ']') {
                    if (matched != neg) {
                        p = q + 1;
                        s++;
                        continue;
                    }
                }
                /* fall through to mismatch handling */
            } else if (pc == str[s]) {
                p++;
                s++;
                continue;
            }
        }
        if (star_p != (size_t)-1) {
            p = star_p + 1;
            s = ++star_s;
            continue;
        }
        return 0;
    }
    while (p < plen && pat[p] == '*')
        p++;
    return p == plen;
}

/** @brief qsort comparator over sds keys (byte order, then length). */
static int key_cmp_qsort(const void *a, const void *b)
{
    return sdscmp(*(sds const *)a, *(sds const *)b);
}

/** @brief Collect (sorted, duplicated) keys matching a glob pattern. */
static sds *collect_matching_keys(const char *pattern, size_t plen, int *count)
{
    dict_iterator_t *it = dict_get_iterator(g_db.dict);
    dict_entry_t *e;
    sds *arr = NULL;
    int n = 0, cap = 0;
    *count = 0;
    while ((e = dict_next(it)) != NULL) {
        sds key = (sds)e->key;
        if (expire_is_expired(g_db.expires, key))
            continue;
        if (!glob_match(pattern, plen, key, sdslen(key)))
            continue;
        if (n >= cap) {
            cap = cap ? cap * 2 : 16;
            arr = (sds *)zrealloc(arr, sizeof(sds) * (size_t)cap);
        }
        arr[n++] = sdsdup(key);
    }
    dict_release_iterator(it);
    if (n > 1)
        qsort(arr, (size_t)n, sizeof(sds), key_cmp_qsort);
    *count = n;
    return arr;
}

/** @brief Count keys matching a pattern (for /api/keys capping). */
unsigned long db_glob_count(const char *pattern, size_t plen)
{
    dict_iterator_t *it = dict_get_iterator(g_db.dict);
    dict_entry_t *e;
    unsigned long n = 0;
    while ((e = dict_next(it)) != NULL) {
        sds key = (sds)e->key;
        if (expire_is_expired(g_db.expires, key))
            continue;
        if (glob_match(pattern, plen, key, sdslen(key)))
            n++;
    }
    dict_release_iterator(it);
    return n;
}

/** @brief Normalize list/zset index range; returns 1 when non-empty range. */
static int normalize_range(long long len, long long *start, long long *stop)
{
    long long s = *start, e = *stop;
    if (s < 0)
        s = len + s;
    if (e < 0)
        e = len + e;
    if (s < 0)
        s = 0;
    if (e < 0)
        e = 0;
    if (s >= len || e < s || s > e)
        return 0;
    if (e >= len)
        e = len - 1;
    *start = s;
    *stop = e;
    return 1;
}

/* ------------------------------------------------------------------ */
/* String commands                                                     */
/* ------------------------------------------------------------------ */

/** @brief PING [message] -> +PONG or bulk echo. */
static void cmd_ping(sds *out, int argc, sds *argv)
{
    if (argc == 1) {
        *out = resp_simple(*out, "PONG");
    } else if (argc == 2) {
        *out = resp_bulk_sds(*out, argv[1]);
    } else {
        reply_wrong_arity(out, "ping");
    }
}

/** @brief ECHO msg -> bulk msg. */
static void cmd_echo(sds *out, int argc, sds *argv)
{
    if (argc != 2) {
        reply_wrong_arity(out, "echo");
        return;
    }
    *out = resp_bulk_sds(*out, argv[1]);
}

/**
 * @brief SET key value [EX s|PX ms|EXAT s|PXAT ms] [NX|XX] [KEEPTTL] [GET].
 *
 * OOM/eviction runs BEFORE commit; over limit -> -OOM. NX/XX/GET
 * semantics mirror Redis. Invalid expire -> ERR invalid expire time.
 */
static void cmd_set(sds *out, int argc, sds *argv)
{
    int got_expiry = 0, nx = 0, xx = 0, keepttl = 0, get_old = 0;
    int64_t expiry_ms = 0;
    int i;
    robj_t *existing;
    robj_t *newval;
    sds oldval_sds = NULL;
    int had_old_string = 0;

    if (argc < 3) {
        reply_wrong_arity(out, "set");
        return;
    }
    for (i = 3; i < argc; i++) {
        if (arg_eq(argv[i], "EX") || arg_eq(argv[i], "PX") ||
            arg_eq(argv[i], "EXAT") || arg_eq(argv[i], "PXAT")) {
            int is_px = arg_eq(argv[i], "PX") || arg_eq(argv[i], "PXAT");
            int is_at = arg_eq(argv[i], "EXAT") || arg_eq(argv[i], "PXAT");
            long long v;
            if (i + 1 >= argc) {
                reply_syntax(out);
                return;
            }
            if (!get_int64(argv[i + 1], &v)) {
                *out = resp_error(
                    *out, "ERR value is not an integer or out of range");
                return;
            }
            if (!is_at && v <= 0) {
                *out = resp_error(
                    *out, "ERR invalid expire time in 'set' command");
                return;
            }
            if (is_at) {
                expiry_ms = is_px ? (int64_t)v : (int64_t)(v * 1000LL);
            } else {
                expiry_ms = (int64_t)unix_ms() + (is_px ? (int64_t)v : (int64_t)(v * 1000LL));
            }
            got_expiry = 1;
            i++;
        } else if (arg_eq(argv[i], "NX")) {
            nx = 1;
        } else if (arg_eq(argv[i], "XX")) {
            xx = 1;
        } else if (arg_eq(argv[i], "KEEPTTL")) {
            keepttl = 1;
        } else if (arg_eq(argv[i], "GET")) {
            get_old = 1;
        } else {
            reply_syntax(out);
            return;
        }
    }
    if (nx && xx) {
        reply_syntax(out);
        return;
    }
    if (got_expiry && keepttl) {
        reply_syntax(out);
        return;
    }

    existing = db_get_no_touch(argv[1]);
    if (nx && existing) {
        /* NX failed: null reply (or old value with GET) */
        if (get_old) {
            if (existing->type != VAL_STRING)
                reply_wrongtype(out);
            else
                *out = resp_bulk_sds(*out, (sds)existing->ptr);
        } else {
            *out = resp_null(*out);
        }
        return;
    }
    if (xx && !existing) {
        *out = resp_null(*out);
        return;
    }
    if (existing && existing->type != VAL_STRING && get_old) {
        /* SET ... GET on a non-string old value: WRONGTYPE, no write. */
        reply_wrongtype(out);
        return;
    }
    if (existing && existing->type == VAL_STRING)
        oldval_sds = sdsdup((sds)existing->ptr);
    had_old_string = (oldval_sds != NULL);

    /* OOM gate BEFORE commit (invariant 2): estimate the new value
     * plus robj/dict-entry overhead for a fresh key. */
    if (!gate_oom(sdslen(argv[2]) + sizeof(robj_t) +
                  sizeof(dict_entry_t) + 2 * sizeof(size_t) + 16)) {
        if (oldval_sds)
            sdsfree(oldval_sds);
        reply_oom(out);
        return;
    }

    newval = create_string_object(argv[2], sdslen(argv[2]));
    db_set_key(argv[1], newval);

    /* Expiry handling */
    if (got_expiry) {
        /* key sds after set: fetch the stored key pointer */
        dict_entry_t *e = dict_find(g_db.dict, argv[1]);
        if (e)
            expire_set(g_db.expires, (sds)e->key, expiry_ms);
    } else if (!keepttl) {
        expire_remove(g_db.expires, argv[1]);
    }
    evict_stats_refresh(g_db.dict, g_db.expires);

    if (get_old) {
        if (had_old_string)
            *out = resp_bulk_sds(*out, oldval_sds);
        else
            *out = resp_null(*out);
    } else {
        *out = resp_simple(*out, "OK");
    }
    if (oldval_sds)
        sdsfree(oldval_sds);
}

/** @brief GET key -> bulk or null (WRONGTYPE on non-strings). */
static void cmd_get(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "get");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_null(*out);
        return;
    }
    if (o->type != VAL_STRING) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_bulk_sds(*out, (sds)o->ptr);
}

/** @brief DEL key [key ...] -> count removed. */
static void cmd_del(sds *out, int argc, sds *argv)
{
    long long removed = 0;
    int i;
    if (argc < 2) {
        reply_wrong_arity(out, "del");
        return;
    }
    for (i = 1; i < argc; i++) {
        if (db_delete_key(argv[i]))
            removed++;
    }
    *out = resp_integer(*out, removed);
}

/** @brief EXISTS key [key ...] -> count existing (dup keys counted each time). */
static void cmd_exists(sds *out, int argc, sds *argv)
{
    long long n = 0;
    int i;
    if (argc < 2) {
        reply_wrong_arity(out, "exists");
        return;
    }
    for (i = 1; i < argc; i++) {
        if (db_get(argv[i], 1))
            n++;
    }
    *out = resp_integer(*out, n);
}

/** @brief TYPE key -> simple string type name. */
static void cmd_type(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "type");
        return;
    }
    o = db_get(argv[1], 1);
    *out = resp_simple(*out, o ? type_name(o->type) : "none");
}

/**
 * @brief RENAME oldkey newkey -> +OK (value and TTL preserved).
 *
 * Missing/expired source -> -ERR no such key. Same-name rename is a
 * no-op +OK when the key exists. Destination is overwritten.
 * The budget gate runs first (new key entry overhead).
 */
static void cmd_rename(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 3) {
        reply_wrong_arity(out, "rename");
        return;
    }
    if (!gate_oom(sdslen(argv[2]) + sizeof(dict_entry_t) + 64)) {
        reply_oom(out);
        return;
    }
    o = db_get(argv[1], 0);
    if (!o) {
        *out = resp_error(*out, "ERR no such key");
        return;
    }
    if (sdscmp(argv[1], argv[2]) == 0) {
        *out = resp_simple(*out, "OK");
        return;
    }
    {
        /* Detach by value-swap (same technique as ops_rename_key):
         * capture deadline, unlink old entry keeping the robj alive,
         * overwrite destination, relink, restore TTL. */
        dict_entry_t *e = dict_find(g_db.dict, argv[1]);
        void *saved;
        int64_t deadline;
        if (!e) {
            *out = resp_error(*out, "ERR no such key");
            return;
        }
        saved = e->value;
        deadline = expire_get(g_db.expires, argv[1]);
        expire_remove(g_db.expires, argv[1]);
        e->value = NULL;
        if (dict_delete(g_db.dict, argv[1]) != DICT_OK) {
            e->value = saved;
            *out = resp_error(*out, "ERR no such key");
            return;
        }
        (void)db_delete_key(argv[2]);
        if (dict_add(g_db.dict, sdsdup(argv[2]), saved) != DICT_OK) {
            robj_free((robj_t *)saved);
            *out = resp_error(*out, "ERR rename failed");
            return;
        }
        if (deadline >= 0) {
            dict_entry_t *ne = dict_find(g_db.dict, argv[2]);
            if (ne)
                expire_set(g_db.expires, (sds)ne->key, deadline);
        }
        *out = resp_simple(*out, "OK");
    }
}

/**
 * @brief RENAMENX oldkey newkey -> :1 on rename, :0 when newkey exists
 *        (both keys then left untouched; value and TTL preserved on
 *        success, exactly like RENAME).
 *
 * Missing/expired source -> -ERR no such key (same as RENAME).
 * Same-name rename: the destination (itself) exists, so :0.
 */
static void cmd_renamenx(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 3) {
        reply_wrong_arity(out, "renamenx");
        return;
    }
    o = db_get(argv[1], 0);
    if (!o) {
        *out = resp_error(*out, "ERR no such key");
        return;
    }
    if (sdscmp(argv[1], argv[2]) == 0 || db_get(argv[2], 1)) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (!gate_oom(sdslen(argv[2]) + sizeof(dict_entry_t) + 64)) {
        reply_oom(out);
        return;
    }
    {
        dict_entry_t *e = dict_find(g_db.dict, argv[1]);
        void *saved;
        int64_t deadline;
        if (!e) {
            *out = resp_error(*out, "ERR no such key");
            return;
        }
        saved = e->value;
        deadline = expire_get(g_db.expires, argv[1]);
        expire_remove(g_db.expires, argv[1]);
        e->value = NULL;
        if (dict_delete(g_db.dict, argv[1]) != DICT_OK) {
            e->value = saved;
            *out = resp_error(*out, "ERR no such key");
            return;
        }
        if (dict_add(g_db.dict, sdsdup(argv[2]), saved) != DICT_OK) {
            robj_free((robj_t *)saved);
            *out = resp_error(*out, "ERR rename failed");
            return;
        }
        if (deadline >= 0) {
            dict_entry_t *ne = dict_find(g_db.dict, argv[2]);
            if (ne)
                expire_set(g_db.expires, (sds)ne->key, deadline);
        }
        *out = resp_integer(*out, 1);
    }
}

/** @brief STRLEN key -> length (0 for missing). */
static void cmd_strlen(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "strlen");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_STRING) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(*out, (long long)sdslen((sds)o->ptr));
}

/** @brief APPEND key value -> new length (creates key). */
static void cmd_append(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 3) {
        reply_wrong_arity(out, "append");
        return;
    }
    if (!gate_oom(sdslen(argv[2]) + 2 * sizeof(size_t) + 16)) {
        reply_oom(out);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        o = create_string_object(argv[2], sdslen(argv[2]));
        db_add(argv[1], o);
        *out = resp_integer(*out, (long long)sdslen(argv[2]));
        return;
    }
    if (o->type != VAL_STRING) {
        reply_wrongtype(out);
        return;
    }
    {
        sds s = (sds)o->ptr;
        s = sdscatsds(s, argv[2]);
        o->ptr = s;
        *out = resp_integer(*out, (long long)sdslen(s));
    }
}

/**
 * @brief Shared INCR/DECR implementation (delta signed).
 *        Overflow -> ERR increment or decrement would overflow.
 */
static void incr_by(sds *out, const sds key, long long delta, int create_ok,
                    const char *cmdname)
{
    robj_t *o = db_get(key, 1);
    long long cur = 0;
    long long nv;
    if (!o) {
        if (!create_ok) {
            *out = resp_integer(*out, delta);
            return;
        }
        if (!gate_oom(64)) {
            reply_oom(out);
            return;
        }
        o = create_string_object("0", 1);
        db_add(key, o);
        cur = 0;
    } else {
        if (o->type != VAL_STRING) {
            reply_wrongtype(out);
            return;
        }
        if (!get_int64((sds)o->ptr, &cur)) {
            reply_not_int(out);
            return;
        }
    }
    /* overflow check before add */
    if ((delta > 0 && cur > LLONG_MAX - delta) ||
        (delta < 0 && cur < LLONG_MIN - delta)) {
        *out = resp_error(
            *out, "ERR increment or decrement would overflow");
        return;
    }
    nv = cur + delta;
    {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "%lld", nv);
        sds ns = sdsnewlen(tmp, (size_t)n);
        sdsfree((sds)o->ptr);
        o->ptr = ns;
    }
    (void)cmdname;
    *out = resp_integer(*out, nv);
}

/** @brief INCR key. */
static void cmd_incr(sds *out, int argc, sds *argv)
{
    if (argc != 2) {
        reply_wrong_arity(out, "incr");
        return;
    }
    incr_by(out, argv[1], 1, 1, "incr");
}

/** @brief DECR key. */
static void cmd_decr(sds *out, int argc, sds *argv)
{
    if (argc != 2) {
        reply_wrong_arity(out, "decr");
        return;
    }
    incr_by(out, argv[1], -1, 1, "decr");
}

/** @brief INCRBY key delta. */
static void cmd_incrby(sds *out, int argc, sds *argv)
{
    long long d;
    if (argc != 3) {
        reply_wrong_arity(out, "incrby");
        return;
    }
    if (!get_int64(argv[2], &d)) {
        reply_not_int(out);
        return;
    }
    incr_by(out, argv[1], d, 1, "incrby");
}

/** @brief DECRBY key delta. */
static void cmd_decrby(sds *out, int argc, sds *argv)
{
    long long d;
    if (argc != 3) {
        reply_wrong_arity(out, "decrby");
        return;
    }
    if (!get_int64(argv[2], &d)) {
        reply_not_int(out);
        return;
    }
    /* careful: -LLONG_MIN overflows; incr_by handles via delta check below */
    if (d == LLONG_MIN) {
        *out = resp_error(*out, "ERR increment or decrement would overflow");
        return;
    }
    incr_by(out, argv[1], -d, 1, "decrby");
}

/* ------------------------------------------------------------------ */
/* Expiry commands                                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief Shared EXPIRE-family implementation.
 * @param at_ms Absolute deadline when `absolute` is set, else relative delta.
 * @param unit_ms Multiplier for the argument (1000 for seconds, 1 for ms).
 */
static void expire_impl(sds *out, int argc, sds *argv, const char *name,
                        int absolute, long long unit_ms)
{
    long long v;
    int64_t deadline;
    robj_t *o;
    int nx = 0, xx = 0, gt = 0, lt = 0;
    int64_t cur_dl;

    if (argc < 3 || argc > 4) {
        reply_wrong_arity(out, name);
        return;
    }
    if (!get_int64(argv[2], &v)) {
        reply_not_int(out);
        return;
    }
    if (argc == 4) {
        if (arg_eq(argv[3], "NX"))
            nx = 1;
        else if (arg_eq(argv[3], "XX"))
            xx = 1;
        else if (arg_eq(argv[3], "GT"))
            gt = 1;
        else if (arg_eq(argv[3], "LT"))
            lt = 1;
        else {
            reply_syntax(out);
            return;
        }
    }
    if (!absolute) {
        deadline = (int64_t)unix_ms() + (int64_t)(v * unit_ms);
    } else {
        deadline = (int64_t)(v * unit_ms);
    }
    o = db_get_no_touch(argv[1]);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    cur_dl = expire_get(g_db.expires, argv[1]);
    if (nx && cur_dl >= 0) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (xx && cur_dl < 0) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (gt && (cur_dl < 0 || deadline <= cur_dl)) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (lt && cur_dl >= 0 && deadline >= cur_dl) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (deadline <= (int64_t)unix_ms()) {
        /* already past: delete immediately (Redis semantics) */
        db_delete_key(argv[1]);
        *out = resp_integer(*out, 1);
        return;
    }
    {
        dict_entry_t *e = dict_find(g_db.dict, argv[1]);
        if (e)
            expire_set(g_db.expires, (sds)e->key, deadline);
    }
    evict_stats_refresh(g_db.dict, g_db.expires);
    *out = resp_integer(*out, 1);
}

/** @brief EXPIRE key seconds [NX|XX|GT|LT]. */
static void cmd_expire(sds *out, int argc, sds *argv)
{
    expire_impl(out, argc, argv, "expire", 0, 1000);
}

/** @brief PEXPIRE key ms [options]. */
static void cmd_pexpire(sds *out, int argc, sds *argv)
{
    expire_impl(out, argc, argv, "pexpire", 0, 1);
}

/** @brief EXPIREAT key unix-seconds [options]. */
static void cmd_expireat(sds *out, int argc, sds *argv)
{
    expire_impl(out, argc, argv, "expireat", 1, 1000);
}

/** @brief PEXPIREAT key unix-ms [options]. */
static void cmd_pexpireat(sds *out, int argc, sds *argv)
{
    expire_impl(out, argc, argv, "pexpireat", 1, 1);
}

/** @brief TTL/PTTL key -> remaining (-2 missing, -1 no expiry). */
static void ttl_impl(sds *out, int argc, sds *argv, const char *name, int millis)
{
    robj_t *o;
    int64_t dl;
    int64_t remain;
    if (argc != 2) {
        reply_wrong_arity(out, name);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, -2);
        return;
    }
    dl = expire_get(g_db.expires, argv[1]);
    if (dl < 0) {
        *out = resp_integer(*out, -1);
        return;
    }
    remain = dl - (int64_t)unix_ms();
    if (remain < 0)
        remain = 0;
    if (!millis)
        remain = (remain + 500) / 1000; /* Redis TTL rounding */
    *out = resp_integer(*out, (long long)remain);
}

/** @brief TTL key. */
static void cmd_ttl(sds *out, int argc, sds *argv)
{
    ttl_impl(out, argc, argv, "ttl", 0);
}

/** @brief PTTL key. */
static void cmd_pttl(sds *out, int argc, sds *argv)
{
    ttl_impl(out, argc, argv, "pttl", 1);
}

/** @brief PERSIST key -> 1 when a TTL was removed. */
static void cmd_persist(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "persist");
        return;
    }
    o = db_get_no_touch(argv[1]);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (expire_get(g_db.expires, argv[1]) < 0) {
        *out = resp_integer(*out, 0);
        return;
    }
    expire_remove(g_db.expires, argv[1]);
    evict_stats_refresh(g_db.dict, g_db.expires);
    *out = resp_integer(*out, 1);
}

/* ------------------------------------------------------------------ */
/* Generic commands                                                    */
/* ------------------------------------------------------------------ */

/** @brief KEYS pattern -> array of matching keys (sorted; Redis is unordered). */
static void cmd_keys(sds *out, int argc, sds *argv)
{
    int n, i;
    sds *keys;
    if (argc != 2) {
        reply_wrong_arity(out, "keys");
        return;
    }
    keys = collect_matching_keys(argv[1], sdslen(argv[1]), &n);
    *out = resp_array_len(*out, n);
    for (i = 0; i < n; i++) {
        *out = resp_bulk_sds(*out, keys[i]);
        sdsfree(keys[i]);
    }
    if (keys)
        zfree(keys);
}

/** @brief DBSIZE -> key count. */
static void cmd_dbsize(sds *out, int argc, sds *argv)
{
    (void)argv;
    if (argc != 1) {
        reply_wrong_arity(out, "dbsize");
        return;
    }
    *out = resp_integer(*out, (long long)db_size());
}

/** @brief FLUSHALL/FLUSHDB [ASYNC|SYNC] -> +OK (always sync here). */
static void cmd_flush(sds *out, int argc, sds *argv, const char *name)
{
    if (argc > 2) {
        reply_wrong_arity(out, name);
        return;
    }
    if (argc == 2 && !arg_eq(argv[1], "ASYNC") && !arg_eq(argv[1], "SYNC")) {
        reply_syntax(out);
        return;
    }
    db_flush();
    *out = resp_simple(*out, "OK");
}

/** @brief FLUSHALL. */
static void cmd_flushall(sds *out, int argc, sds *argv)
{
    cmd_flush(out, argc, argv, "flushall");
}

/** @brief FLUSHDB. */
static void cmd_flushdb(sds *out, int argc, sds *argv)
{
    cmd_flush(out, argc, argv, "flushdb");
}

/* ------------------------------------------------------------------ */
/* List commands (singly linked list; LPUSH/LPOP at head are O(1))     */
/* ------------------------------------------------------------------ */

/** @brief Append nodes at tail (RPUSH helper). */
static void list_rpush(list_obj_t *l, const sds elem)
{
    list_node_t *n = (list_node_t *)zmalloc(sizeof(list_node_t));
    n->elem = sdsdup(elem);
    n->next = NULL;
    if (!l->tail)
        l->head = l->tail = n;
    else {
        l->tail->next = n;
        l->tail = n;
    }
    l->len++;
}

/** @brief Prepend one node at head (LPUSH helper). */
static void list_lpush(list_obj_t *l, const sds elem)
{
    list_node_t *n = (list_node_t *)zmalloc(sizeof(list_node_t));
    n->elem = sdsdup(elem);
    n->next = l->head;
    l->head = n;
    if (!l->tail)
        l->tail = n;
    l->len++;
}

/** @brief LPUSH/RPUSH key element [element ...] -> new length. */
static void push_impl(sds *out, int argc, sds *argv, const char *name, int left)
{
    robj_t *o;
    list_obj_t *l;
    int i;
    size_t est = sizeof(robj_t) + sizeof(list_obj_t) + 16;
    if (argc < 3) {
        reply_wrong_arity(out, name);
        return;
    }
    for (i = 2; i < argc; i++)
        est += sdslen(argv[i]) + sizeof(list_node_t) + 2 * sizeof(size_t);
    if (!gate_oom(est)) {
        reply_oom(out);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        o = create_list_object();
        db_add(argv[1], o);
    } else if (o->type != VAL_LIST) {
        reply_wrongtype(out);
        return;
    }
    l = (list_obj_t *)o->ptr;
    for (i = 2; i < argc; i++) {
        if (left)
            list_lpush(l, argv[i]);
        else
            list_rpush(l, argv[i]);
    }
    *out = resp_integer(*out, (long long)l->len);
}

/** @brief LPUSH. */
static void cmd_lpush(sds *out, int argc, sds *argv)
{
    push_impl(out, argc, argv, "lpush", 1);
}

/** @brief RPUSH. */
static void cmd_rpush(sds *out, int argc, sds *argv)
{
    push_impl(out, argc, argv, "rpush", 0);
}

/** @brief Shared LPOP/RPOP implementation (optional count). */
static void pop_impl(sds *out, int argc, sds *argv, const char *name, int left)
{
    robj_t *o;
    list_obj_t *l;
    long long count = -1;
    long long popped = 0;
    sds *popped_elems = NULL;

    if (argc < 2 || argc > 3) {
        reply_wrong_arity(out, name);
        return;
    }
    if (argc == 3) {
        if (!get_int64(argv[2], &count) || count < 0) {
            *out = resp_error(
                *out, "ERR value is not an integer or out of range");
            return;
        }
    }
    o = db_get(argv[1], 1);
    if (!o) {
        /* Redis: LPOP missing (no count) -> null; with count -> empty array */
        if (argc == 3)
            *out = resp_array_len(*out, 0);
        else
            *out = resp_null(*out);
        return;
    }
    if (o->type != VAL_LIST) {
        reply_wrongtype(out);
        return;
    }
    l = (list_obj_t *)o->ptr;
    if (count < 0)
        count = 1;
    if (count == 0) {
        if (argc == 3)
            *out = resp_array_len(*out, 0);
        else
            *out = resp_null(*out);
        return;
    }
    {
        long long want = count < (long long)l->len ? count : (long long)l->len;
        long long i;
        popped_elems = (sds *)zmalloc(sizeof(sds) * (size_t)want);
        for (i = 0; i < want; i++) {
            list_node_t *node;
            if (left) {
                node = l->head;
                l->head = node->next;
                if (!l->head)
                    l->tail = NULL;
            } else {
                /* tail pop: walk to predecessor (lists are short here) */
                if (l->head == l->tail) {
                    node = l->head;
                    l->head = l->tail = NULL;
                } else {
                    list_node_t *prev = l->head;
                    while (prev->next != l->tail)
                        prev = prev->next;
                    node = l->tail;
                    l->tail = prev;
                    prev->next = NULL;
                }
            }
            popped_elems[popped++] = node->elem; /* steal ownership */
            zfree(node);
            l->len--;
        }
    }
    if (argc == 3) {
        long long i;
        *out = resp_array_len(*out, popped);
        for (i = 0; i < popped; i++) {
            *out = resp_bulk_sds(*out, popped_elems[i]);
            sdsfree(popped_elems[i]);
        }
    } else {
        *out = resp_bulk_sds(*out, popped_elems[0]);
        sdsfree(popped_elems[0]);
    }
    zfree(popped_elems);
    maybe_delete_empty(argv[1], o);
}

/** @brief LPOP key [count]. */
static void cmd_lpop(sds *out, int argc, sds *argv)
{
    pop_impl(out, argc, argv, "lpop", 1);
}

/** @brief RPOP key [count]. */
static void cmd_rpop(sds *out, int argc, sds *argv)
{
    pop_impl(out, argc, argv, "rpop", 0);
}

/** @brief LLEN key. */
static void cmd_llen(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "llen");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_LIST) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(*out, (long long)((list_obj_t *)o->ptr)->len);
}

/** @brief LRANGE key start stop. */
static void cmd_lrange(sds *out, int argc, sds *argv)
{
    robj_t *o;
    list_obj_t *l;
    long long start, stop, idx = 0;
    list_node_t *node;
    long long emitted = 0;

    if (argc != 4) {
        reply_wrong_arity(out, "lrange");
        return;
    }
    if (!get_int64(argv[2], &start) || !get_int64(argv[3], &stop)) {
        reply_not_int(out);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_array_len(*out, 0);
        return;
    }
    if (o->type != VAL_LIST) {
        reply_wrongtype(out);
        return;
    }
    l = (list_obj_t *)o->ptr;
    if (!normalize_range((long long)l->len, &start, &stop)) {
        *out = resp_array_len(*out, 0);
        return;
    }
    node = l->head;
    while (node && idx < start) {
        node = node->next;
        idx++;
    }
    /* count first for the header */
    {
        long long n = 0;
        list_node_t *t = node;
        while (t && idx + n <= stop) {
            n++;
            t = t->next;
        }
        *out = resp_array_len(*out, n);
    }
    while (node && idx <= stop) {
        *out = resp_bulk_sds(*out, node->elem);
        node = node->next;
        idx++;
        emitted++;
    }
    (void)emitted;
}

/** @brief LINDEX key index. */
static void cmd_lindex(sds *out, int argc, sds *argv)
{
    robj_t *o;
    list_obj_t *l;
    long long idx, pos, i = 0;
    list_node_t *node;
    if (argc != 3) {
        reply_wrong_arity(out, "lindex");
        return;
    }
    if (!get_int64(argv[2], &idx)) {
        reply_not_int(out);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_null(*out);
        return;
    }
    if (o->type != VAL_LIST) {
        reply_wrongtype(out);
        return;
    }
    l = (list_obj_t *)o->ptr;
    pos = idx < 0 ? (long long)l->len + idx : idx;
    if (pos < 0 || pos >= (long long)l->len) {
        *out = resp_null(*out);
        return;
    }
    node = l->head;
    while (i < pos) {
        node = node->next;
        i++;
    }
    *out = resp_bulk_sds(*out, node->elem);
}

/* ------------------------------------------------------------------ */
/* Set commands                                                        */
/* ------------------------------------------------------------------ */

/** @brief SADD key member [member ...] -> added count. */
static void cmd_sadd(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *set;
    long long added = 0;
    int i;
    if (argc < 3) {
        reply_wrong_arity(out, "sadd");
        return;
    }
    {
        size_t est = sizeof(robj_t) + 32;
        int j;
        for (j = 2; j < argc; j++)
            est += sdslen(argv[j]) + sizeof(dict_entry_t) +
                   sizeof(long long) + 3 * sizeof(size_t);
        if (!gate_oom(est)) {
            reply_oom(out);
            return;
        }
    }
    o = db_get(argv[1], 1);
    if (!o) {
        o = create_set_object();
        db_add(argv[1], o);
    } else if (o->type != VAL_SET) {
        reply_wrongtype(out);
        return;
    }
    set = (dict_t *)o->ptr;
    for (i = 2; i < argc; i++) {
        sds m = sdsdup(argv[i]);
        void *one = zmalloc(sizeof(long long));
        *(long long *)one = 1;
        if (dict_add(set, m, one) == DICT_OK)
            added++;
        else {
            sdsfree(m);
            zfree(one);
        }
    }
    *out = resp_integer(*out, added);
}

/** @brief SREM key member [member ...] -> removed count. */
static void cmd_srem(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *set;
    long long removed = 0;
    int i;
    if (argc < 3) {
        reply_wrong_arity(out, "srem");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_SET) {
        reply_wrongtype(out);
        return;
    }
    set = (dict_t *)o->ptr;
    for (i = 2; i < argc; i++) {
        if (dict_delete(set, argv[i]) == DICT_OK)
            removed++;
    }
    maybe_delete_empty(argv[1], o);
    *out = resp_integer(*out, removed);
}

/** @brief SISMEMBER key member -> 1/0. */
static void cmd_sismember(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 3) {
        reply_wrong_arity(out, "sismember");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_SET) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(
        *out, dict_find((dict_t *)o->ptr, argv[2]) ? 1 : 0);
}

/** @brief SMEMBERS key -> array of members. */
static void cmd_smembers(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *set;
    dict_iterator_t *it;
    dict_entry_t *e;
    unsigned long n = 0;
    if (argc != 2) {
        reply_wrong_arity(out, "smembers");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_array_len(*out, 0);
        return;
    }
    if (o->type != VAL_SET) {
        reply_wrongtype(out);
        return;
    }
    set = (dict_t *)o->ptr;
    *out = resp_array_len(*out, (long long)dict_size(set));
    it = dict_get_iterator(set);
    while ((e = dict_next(it)) != NULL) {
        *out = resp_bulk_sds(*out, (sds)e->key);
        n++;
    }
    dict_release_iterator(it);
    (void)n;
}

/** @brief SCARD key. */
static void cmd_scard(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "scard");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_SET) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(
        *out, (long long)dict_size((dict_t *)o->ptr));
}

/* ------------------------------------------------------------------ */
/* Hash commands                                                       */
/* ------------------------------------------------------------------ */

/** @brief HSET key field value [field value ...] -> new fields count. */
static void cmd_hset(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *hash;
    long long added = 0;
    int i;
    if (argc < 4 || ((argc - 2) % 2) != 0) {
        reply_wrong_arity(out, "hset");
        return;
    }
    {
        size_t est = sizeof(robj_t) + 32;
        int j;
        for (j = 2; j < argc; j++)
            est += sdslen(argv[j]) + sizeof(dict_entry_t) +
                   3 * sizeof(size_t);
        if (!gate_oom(est)) {
            reply_oom(out);
            return;
        }
    }
    o = db_get(argv[1], 1);
    if (!o) {
        o = create_hash_object();
        db_add(argv[1], o);
    } else if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    hash = (dict_t *)o->ptr;
    for (i = 2; i < argc; i += 2) {
        dict_entry_t *e = dict_find(hash, argv[i]);
        if (e) {
            sdsfree((sds)e->value);
            e->value = sdsdup(argv[i + 1]);
        } else {
            dict_add(hash, sdsdup(argv[i]), sdsdup(argv[i + 1]));
            added++;
        }
    }
    *out = resp_integer(*out, added);
}

/** @brief HGET key field -> value or null. */
static void cmd_hget(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_entry_t *e;
    if (argc != 3) {
        reply_wrong_arity(out, "hget");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_null(*out);
        return;
    }
    if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    e = dict_find((dict_t *)o->ptr, argv[2]);
    if (!e)
        *out = resp_null(*out);
    else
        *out = resp_bulk_sds(*out, (sds)e->value);
}

/** @brief HDEL key field [field ...] -> removed count. */
static void cmd_hdel(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *hash;
    long long removed = 0;
    int i;
    if (argc < 3) {
        reply_wrong_arity(out, "hdel");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    hash = (dict_t *)o->ptr;
    for (i = 2; i < argc; i++) {
        if (dict_delete(hash, argv[i]) == DICT_OK)
            removed++;
    }
    maybe_delete_empty(argv[1], o);
    *out = resp_integer(*out, removed);
}

/** @brief HEXISTS key field -> 1/0. */
static void cmd_hexists(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 3) {
        reply_wrong_arity(out, "hexists");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(
        *out, dict_find((dict_t *)o->ptr, argv[2]) ? 1 : 0);
}

/** @brief HGETALL key -> flat array (RESP2) / map (RESP3). */
static void cmd_hgetall(sds *out, int argc, sds *argv)
{
    robj_t *o;
    dict_t *hash;
    dict_iterator_t *it;
    dict_entry_t *e;
    if (argc != 2) {
        reply_wrong_arity(out, "hgetall");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        if (g_resp3_current)
            *out = resp_map_len(*out, 0);
        else
            *out = resp_array_len(*out, 0);
        return;
    }
    if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    hash = (dict_t *)o->ptr;
    if (g_resp3_current)
        *out = resp_map_len(*out, (long long)dict_size(hash));
    else
        *out = resp_array_len(*out, (long long)dict_size(hash) * 2);
    it = dict_get_iterator(hash);
    while ((e = dict_next(it)) != NULL) {
        *out = resp_bulk_sds(*out, (sds)e->key);
        *out = resp_bulk_sds(*out, (sds)e->value);
    }
    dict_release_iterator(it);
}

/** @brief HLEN key. */
static void cmd_hlen(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "hlen");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_HASH) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(
        *out, (long long)dict_size((dict_t *)o->ptr));
}

/* ------------------------------------------------------------------ */
/* Sorted-set commands                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief ZADD key [NX|XX] [GT|LT] [CH] [INCR] score member [score member ...].
 *
 * Backed by the zset dual index (ds/skiplist.h): dict member->score for
 * O(1) membership, skiplist (score,member) for order. NX/XX/GT/LT/CH/INCR
 * gating is evaluated against the current score first; only then does
 * zset_add_sds mutate. For the new-member case the estimated cost
 * (boxed score + dict entry + sds copy + skiplist node) is checked
 * against maxmemory via mem_would_exceed() BEFORE any allocation
 * commits, on top of the global eviction gate above — a rejected member
 * therefore never leaves a half-inserted entry behind.
 */
static void cmd_zadd(sds *out, int argc, sds *argv)
{
    robj_t *o;
    zset_t *z;
    int nx = 0, xx = 0, gt = 0, lt = 0, ch = 0, incr = 0;
    int i = 2;
    long long added = 0, changed = 0;

    if (argc < 4) {
        reply_wrong_arity(out, "zadd");
        return;
    }
    while (i < argc) {
        if (arg_eq(argv[i], "NX"))
            nx = 1;
        else if (arg_eq(argv[i], "XX"))
            xx = 1;
        else if (arg_eq(argv[i], "GT"))
            gt = 1;
        else if (arg_eq(argv[i], "LT"))
            lt = 1;
        else if (arg_eq(argv[i], "CH"))
            ch = 1;
        else if (arg_eq(argv[i], "INCR"))
            incr = 1;
        else
            break;
        i++;
    }
    if ((argc - i) < 2 || ((argc - i) % 2) != 0) {
        reply_wrong_arity(out, "zadd");
        return;
    }
    if (incr && (argc - i) != 2) {
        *out = resp_error(
            *out, "ERR INCR option supports a single increment-element pair");
        return;
    }
    if (over_limit_after_evict()) {
        reply_oom(out);
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        if (xx) {
            *out = resp_integer(*out, 0);
            return;
        }
        o = create_zset_object();
        db_add(argv[1], o);
    } else if (o->type != VAL_ZSET) {
        reply_wrongtype(out);
        return;
    }
    z = (zset_t *)o->ptr;
    {
        double incr_result = 0;
        int incr_done = 0;
        for (; i < argc; i += 2) {
            double score, old_score;
            sds member = argv[i + 1];
            int exists;
            if (!get_double(argv[i], &score)) {
                *out = resp_error(
                    *out, "ERR value is not a valid float");
                return;
            }
            exists = zset_score_sds(z, member, &old_score);
            if (exists) {
                double ns = incr ? old_score + score : score;
                int rc;
                if (!incr && nx)
                    continue;
                if (gt && ns <= old_score)
                    continue;
                if (lt && ns >= old_score)
                    continue;
                rc = zset_add_sds(z, ns, member);
                if (rc < 0) {
                    reply_oom(out);
                    return;
                }
                changed++;
                if (incr) {
                    incr_result = ns;
                    incr_done = 1;
                }
            } else {
                int rc;
                size_t est;
                if (xx)
                    continue;
                /* Pre-commit estimate for a NEW member: boxed double,
                 * dict entry, member sds copy, skiplist node. The
                 * engine evicts until used + est fits (or reports
                 * EVICT_OOM) BEFORE any allocation commits. */
                est = sizeof(double) + sizeof(dict_entry_t) +
                      (sdsalloc(member) + 16) +
                      sizeof(skiplist_node_t) + 4 * sizeof(skiplist_level_t) +
                      4 * sizeof(size_t);
                if (!gate_oom(est)) {
                    reply_oom(out);
                    return;
                }
                rc = zset_add_sds(z, score, member);
                if (rc < 0) {
                    reply_oom(out);
                    return;
                }
                if (rc == 1) {
                    added++;
                    changed++;
                    if (incr) {
                        incr_result = score;
                        incr_done = 1;
                    }
                }
            }
        }
        if (incr) {
            if (incr_done) {
                sds fs = format_double(incr_result);
                *out = resp_bulk_sds(*out, fs);
                sdsfree(fs);
            } else {
                *out = resp_null(*out);
            }
            return;
        }
    }
    *out = resp_integer(*out, ch ? changed : added);
}

/** @brief ZSCORE key member -> bulk score or null. */
static void cmd_zscore(sds *out, int argc, sds *argv)
{
    robj_t *o;
    double score;
    if (argc != 3) {
        reply_wrong_arity(out, "zscore");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_null(*out);
        return;
    }
    if (o->type != VAL_ZSET) {
        reply_wrongtype(out);
        return;
    }
    if (!zset_score_sds((zset_t *)o->ptr, argv[2], &score)) {
        *out = resp_null(*out);
        return;
    }
    {
        sds fs = format_double(score);
        *out = resp_bulk_sds(*out, fs);
        sdsfree(fs);
    }
}

/** @brief ZREM key member [member ...] -> removed count. */
static void cmd_zrem(sds *out, int argc, sds *argv)
{
    robj_t *o;
    zset_t *z;
    long long removed = 0;
    int i;
    if (argc < 3) {
        reply_wrong_arity(out, "zrem");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_ZSET) {
        reply_wrongtype(out);
        return;
    }
    z = (zset_t *)o->ptr;
    for (i = 2; i < argc; i++) {
        if (zset_remove_sds(z, argv[i]))
            removed++;
    }
    maybe_delete_empty(argv[1], o);
    *out = resp_integer(*out, removed);
}

/** @brief ZCARD key. */
static void cmd_zcard(sds *out, int argc, sds *argv)
{
    robj_t *o;
    if (argc != 2) {
        reply_wrong_arity(out, "zcard");
        return;
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_integer(*out, 0);
        return;
    }
    if (o->type != VAL_ZSET) {
        reply_wrongtype(out);
        return;
    }
    *out = resp_integer(*out, (long long)zset_card((zset_t *)o->ptr));
}

/**
 * @brief ZRANGE key start stop [WITHSCORES] (index-based; BYSCORE unsupported).
 *
 * Uses the skiplist span counters: one O(log N) rank seek to `start`,
 * then a level-0 walk over just the requested window — no O(N) scan
 * from the head when the window starts deep in the list.
 */
static void cmd_zrange(sds *out, int argc, sds *argv)
{
    robj_t *o;
    zset_t *z;
    long long start, stop;
    int withscores = 0;
    skiplist_node_t *x;
    long long len;

    if (argc < 4 || argc > 5) {
        reply_wrong_arity(out, "zrange");
        return;
    }
    if (!get_int64(argv[2], &start) || !get_int64(argv[3], &stop)) {
        reply_not_int(out);
        return;
    }
    if (argc == 5) {
        if (arg_eq(argv[4], "WITHSCORES"))
            withscores = 1;
        else {
            reply_syntax(out);
            return;
        }
    }
    o = db_get(argv[1], 1);
    if (!o) {
        *out = resp_array_len(*out, 0);
        return;
    }
    if (o->type != VAL_ZSET) {
        reply_wrongtype(out);
        return;
    }
    z = (zset_t *)o->ptr;
    len = (long long)zset_card(z);
    if (!normalize_range(len, &start, &stop)) {
        *out = resp_array_len(*out, 0);
        return;
    }
    {
        long long count = stop - start + 1;
        long long i;
        *out = resp_array_len(*out, withscores ? count * 2 : count);
        x = zsl_get_by_rank(z->zsl, (unsigned long)start + 1UL);
        for (i = start; x && i <= stop; i++) {
            *out = resp_bulk_sds(*out, x->member);
            if (withscores) {
                sds fs = format_double(x->score);
                *out = resp_bulk_sds(*out, fs);
                sdsfree(fs);
            }
            x = x->level[0].forward;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Meta commands: INFO / MEMORY / HELLO / COMMAND / CONFIG / SAVE      */
/* ------------------------------------------------------------------ */

/** @brief Extract one '#' section from INFO text (or whole text when absent). */
static sds info_section(const char *full, const char *section)
{
    char header[64];
    const char *start, *end;
    int n = snprintf(header, sizeof(header), "# %s\r\n", section);
    (void)n;
    start = strstr(full, header);
    if (!start)
        return sdsnew(full);
    end = strstr(start + strlen(header), "\r\n# ");
    if (!end)
        return sdsnewlen(start, strlen(start));
    /* include trailing CRLF before next section header */
    return sdsnewlen(start, (size_t)(end + 2 - start));
}

/** @brief INFO [section] -> bulk string. */
static void cmd_info(sds *out, int argc, sds *argv)
{
    char buf[8192];
    evict_stats_refresh(g_db.dict, g_db.expires);
    stats_build_info(buf, sizeof(buf));
    if (argc == 1) {
        *out = resp_bulk(*out, buf, strlen(buf));
        return;
    }
    if (argc == 2) {
        /* section names: server clients memory stats persistence keyspace */
        char sec[64];
        size_t L = sdslen(argv[1]);
        if (L >= sizeof(sec))
            L = sizeof(sec) - 1;
        memcpy(sec, argv[1], L);
        sec[L] = '\0';
        /* INFO sections are case-sensitive in Redis ("server" etc.) */
        {
            sds part = info_section(buf, sec);
            *out = resp_bulk_sds(*out, part);
            sdsfree(part);
        }
        return;
    }
    reply_wrong_arity(out, "info");
}

/** @brief MEMORY subcommand: STATS / USAGE key / HELP. */
static void cmd_memory(sds *out, int argc, sds *argv)
{
    if (argc < 2) {
        reply_wrong_arity(out, "memory");
        return;
    }
    if (arg_eq(argv[1], "STATS") || arg_eq(argv[1], "STATS ")) {
        char buf[4096];
        evict_stats_refresh(g_db.dict, g_db.expires);
        stats_build_memory_stats(buf, sizeof(buf));
        /* parse "key value" lines into a map (RESP3) / flat array (RESP2) */
        {
            char *saveptr = NULL;
            char *line;
            int pairs = 0;
            char tmp[4096];
            strncpy(tmp, buf, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';
            /* count lines */
            {
                const char *p = tmp;
                while (*p) {
                    if (*p == '\n')
                        pairs++;
                    p++;
                }
            }
            if (g_resp3_current)
                *out = resp_map_len(*out, pairs);
            else
                *out = resp_array_len(*out, (long long)pairs * 2);
            line = strtok_r(tmp, "\n", &saveptr);
            while (line) {
                char *sp = strchr(line, ' ');
                if (sp) {
                    *sp = '\0';
                    *out = resp_bulk(*out, line, strlen(line));
                    *out = resp_bulk(*out, sp + 1, strlen(sp + 1));
                }
                line = strtok_r(NULL, "\n", &saveptr);
            }
        }
        return;
    }
    if (arg_eq(argv[1], "USAGE")) {
        robj_t *o;
        size_t bytes;
        if (argc != 3) {
            reply_wrong_arity(out, "memory");
            return;
        }
        o = db_get(argv[2], 0);
        if (!o) {
            *out = resp_null(*out);
            return;
        }
        bytes = robj_memory_usage(o) + sdsalloc(argv[2]) + 16;
        *out = resp_integer(*out, (long long)bytes);
        return;
    }
    if (arg_eq(argv[1], "HELP")) {
        *out = resp_array_len(*out, 4);
        *out = resp_bulk(*out, "MEMORY STATS", 12);
        *out = resp_bulk(*out, "MEMORY USAGE key", 16);
        *out = resp_simple(*out, "MEMORY HELP");
        *out = resp_simple(*out, "(end of MEMORY HELP)");
        return;
    }
    *out = resp_error(
        *out,
        "ERR Unknown subcommand or wrong number of arguments for 'MEMORY'. "
        "Try MEMORY HELP");
}

/** @brief HELLO [proto] — RESP3 map or RESP2 array (see resp.h). */
static void cmd_hello(sds *out, int argc, sds *argv)
{
    long long proto = 2;
    long long id = 1;
    if (argc > 3) {
        reply_wrong_arity(out, "hello");
        return;
    }
    if (argc == 2) {
        if (!get_int64(argv[1], &proto)) {
            reply_not_int(out);
            return;
        }
    }
    if (proto != 2 && proto != 3) {
        *out = resp_error(*out, "ERR NOPROTO unsupported protocol version");
        return;
    }
    if (proto == 3) {
        *out = resp_map_len(*out, 7);
    } else {
        *out = resp_array_len(*out, 14);
    }
    *out = resp_bulk(*out, "server", 6);
    *out = resp_bulk(*out, "miniredis", 9);
    *out = resp_bulk(*out, "version", 7);
    *out = resp_bulk(*out, "1.0.0", 5);
    *out = resp_bulk(*out, "proto", 5);
    *out = resp_integer(*out, proto);
    *out = resp_bulk(*out, "id", 2);
    *out = resp_integer(*out, id);
    *out = resp_bulk(*out, "mode", 4);
    *out = resp_bulk(*out, "standalone", 10);
    *out = resp_bulk(*out, "role", 4);
    *out = resp_bulk(*out, "master", 6);
    *out = resp_bulk(*out, "modules", 7);
    *out = resp_array_len(*out, 0);
}

/** @brief Command table entry (also used by COMMAND introspection). */
typedef struct cmd_entry {
    const char *name;   /* lowercase */
    int arity;          /* negative = minimum */
    int mutating;       /* logged to AOF + dirty bump on success */
    void (*fn)(sds *out, int argc, sds *argv);
} cmd_entry_t;

static const cmd_entry_t command_table[] = {
    {"ping", -1, 0, cmd_ping},
    {"echo", 2, 0, cmd_echo},
    {"set", -3, 1, cmd_set},
    {"get", 2, 0, cmd_get},
    {"del", -2, 1, cmd_del},
    {"exists", -2, 0, cmd_exists},
    {"type", 2, 0, cmd_type},
    {"rename", 3, 1, cmd_rename},
    {"renamenx", 3, 1, cmd_renamenx},
    {"expire", -3, 1, cmd_expire},
    {"pexpire", -3, 1, cmd_pexpire},
    {"expireat", -3, 1, cmd_expireat},
    {"pexpireat", -3, 1, cmd_pexpireat},
    {"ttl", 2, 0, cmd_ttl},
    {"pttl", 2, 0, cmd_pttl},
    {"persist", 2, 1, cmd_persist},
    {"incr", 2, 1, cmd_incr},
    {"incrby", 3, 1, cmd_incrby},
    {"decr", 2, 1, cmd_decr},
    {"decrby", 3, 1, cmd_decrby},
    {"append", 3, 1, cmd_append},
    {"strlen", 2, 0, cmd_strlen},
    {"keys", 2, 0, cmd_keys},
    {"dbsize", 1, 0, cmd_dbsize},
    {"flushall", -1, 1, cmd_flushall},
    {"flushdb", -1, 1, cmd_flushdb},
    {"lpush", -3, 1, cmd_lpush},
    {"rpush", -3, 1, cmd_rpush},
    {"lpop", -2, 1, cmd_lpop},
    {"rpop", -2, 1, cmd_rpop},
    {"llen", 2, 0, cmd_llen},
    {"lrange", 4, 0, cmd_lrange},
    {"lindex", 3, 0, cmd_lindex},
    {"sadd", -3, 1, cmd_sadd},
    {"srem", -3, 1, cmd_srem},
    {"sismember", 3, 0, cmd_sismember},
    {"smembers", 2, 0, cmd_smembers},
    {"scard", 2, 0, cmd_scard},
    {"hset", -4, 1, cmd_hset},
    {"hget", 3, 0, cmd_hget},
    {"hdel", -3, 1, cmd_hdel},
    {"hexists", 3, 0, cmd_hexists},
    {"hgetall", 2, 0, cmd_hgetall},
    {"hlen", 2, 0, cmd_hlen},
    {"zadd", -4, 1, cmd_zadd},
    {"zscore", 3, 0, cmd_zscore},
    {"zrem", -3, 1, cmd_zrem},
    {"zcard", 2, 0, cmd_zcard},
    {"zrange", -4, 0, cmd_zrange},
    {"info", -1, 0, cmd_info},
    {"memory", -2, 0, cmd_memory},
    {"hello", -1, 0, cmd_hello},
    {"command", -1, 0, NULL}, /* handled in dispatcher (needs table) */
    {"config", -3, 0, NULL},  /* handled in dispatcher (needs config) */
    {"save", 1, 0, NULL},     /* handled in dispatcher (needs persist) */
    {"bgsave", -1, 0, NULL},  /* handled in dispatcher (needs persist) */
    {"lastsave", 1, 0, NULL}, /* handled in dispatcher (needs persist) */
    {"bgrewriteaof", 1, 0, NULL}, /* handled in dispatcher (needs persist) */
};

#define COMMAND_TABLE_SIZE (sizeof(command_table) / sizeof(command_table[0]))

/** @brief Number of commands in the table (COMMAND COUNT). */
int command_count(void)
{
    return (int)COMMAND_TABLE_SIZE;
}

/** @brief Find a command-table entry by (case-insensitive) name, or NULL. */
static const cmd_entry_t *find_command(const sds name)
{
    size_t i;
    for (i = 0; i < COMMAND_TABLE_SIZE; i++) {
        if (sds_case_equal(name, sdslen(name), command_table[i].name,
                           strlen(command_table[i].name)))
            return &command_table[i];
    }
    return NULL;
}

/** @brief COMMAND [COUNT|DOCS|INFO name] minimal introspection. */
static void cmd_command(sds *out, int argc, sds *argv)
{
    size_t i;
    if (argc == 1) {
        *out = resp_array_len(*out, (long long)COMMAND_TABLE_SIZE);
        for (i = 0; i < COMMAND_TABLE_SIZE; i++) {
            *out = resp_array_len(*out, 6);
            *out = resp_bulk(*out, command_table[i].name,
                             strlen(command_table[i].name));
            *out = resp_integer(*out, command_table[i].arity);
            *out = resp_array_len(*out, 0);
            *out = resp_integer(*out, 0);
            *out = resp_integer(*out, 0);
            *out = resp_integer(*out, 0);
        }
        return;
    }
    if (arg_eq(argv[1], "COUNT")) {
        if (argc != 2) {
            reply_wrong_arity(out, "command");
            return;
        }
        *out = resp_integer(*out, (long long)COMMAND_TABLE_SIZE);
        return;
    }
    if (arg_eq(argv[1], "DOCS")) {
        if (argc != 2) {
            reply_wrong_arity(out, "command");
            return;
        }
        if (g_resp3_current)
            *out = resp_map_len(*out, (long long)COMMAND_TABLE_SIZE);
        else
            *out = resp_array_len(*out, (long long)COMMAND_TABLE_SIZE * 2);
        for (i = 0; i < COMMAND_TABLE_SIZE; i++) {
            *out = resp_bulk(*out, command_table[i].name,
                             strlen(command_table[i].name));
            *out = resp_array_len(*out, 4);
            *out = resp_bulk(*out, "arity", 5);
            *out = resp_integer(*out, command_table[i].arity);
            *out = resp_bulk(*out, "flags", 5);
            *out = resp_array_len(*out, 0);
        }
        return;
    }
    if (arg_eq(argv[1], "INFO")) {
        const cmd_entry_t *e;
        if (argc != 3) {
            reply_wrong_arity(out, "command");
            return;
        }
        e = find_command(argv[2]);
        if (!e) {
            *out = resp_array_len(*out, 0);
            return;
        }
        *out = resp_array_len(*out, 1);
        *out = resp_array_len(*out, 6);
        *out = resp_bulk(*out, e->name, strlen(e->name));
        *out = resp_integer(*out, e->arity);
        *out = resp_array_len(*out, 0);
        *out = resp_integer(*out, 0);
        *out = resp_integer(*out, 0);
        *out = resp_integer(*out, 0);
        return;
    }
    *out = resp_error(
        *out,
        "ERR Unknown subcommand or wrong number of arguments for 'COMMAND'. "
        "Try COMMAND HELP");
}

/** @brief CONFIG GET pattern / CONFIG SET key value (subset). */
static void cmd_config(sds *out, int argc, sds *argv)
{
    const char *keys[] = {"maxmemory",     "maxmemory-policy",
                          "maxmemory-samples", "port", "dir",
                          "dbfilename",    "appendonly"};
    const int nkeys = 7;
    int i, matches = 0;
    char buf[512];

    if (argc < 2) {
        reply_wrong_arity(out, "config");
        return;
    }
    if (arg_eq(argv[1], "GET")) {
        if (argc != 3) {
            reply_wrong_arity(out, "config");
            return;
        }
        /* first pass: count matches */
        for (i = 0; i < nkeys; i++) {
            if (glob_match(argv[2], sdslen(argv[2]), keys[i], strlen(keys[i])))
                matches++;
        }
        *out = resp_array_len(*out, (long long)matches * 2);
        for (i = 0; i < nkeys; i++) {
            const char *val = "";
            const char *k = keys[i];
            char numbuf[64];
            if (!glob_match(argv[2], sdslen(argv[2]), k, strlen(k)))
                continue;
            if (strcmp(k, "maxmemory") == 0) {
                snprintf(numbuf, sizeof(numbuf), "%llu",
                         (unsigned long long)server_config.maxmemory);
                val = numbuf;
            } else if (strcmp(k, "maxmemory-policy") == 0) {
                val = evict_policy_name(server_config.maxmemory_policy);
            } else if (strcmp(k, "maxmemory-samples") == 0) {
                snprintf(numbuf, sizeof(numbuf), "%d",
                         server_config.maxmemory_samples);
                val = numbuf;
            } else if (strcmp(k, "port") == 0) {
                snprintf(numbuf, sizeof(numbuf), "%d", server_config.port);
                val = numbuf;
            } else if (strcmp(k, "dir") == 0) {
                val = server_config.dir;
            } else if (strcmp(k, "dbfilename") == 0) {
                val = server_config.dbfilename;
            } else if (strcmp(k, "appendonly") == 0) {
                val = server_config.appendonly ? "yes" : "no";
            }
            strncpy(buf, val, sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = '\0';
            *out = resp_bulk(*out, k, strlen(k));
            *out = resp_bulk(*out, buf, strlen(buf));
        }
        return;
    }
    if (arg_eq(argv[1], "SET")) {
        if (argc != 4) {
            reply_wrong_arity(out, "config");
            return;
        }
        if (arg_eq(argv[2], "maxmemory")) {
            if (!mem_parse_limit(argv[3]) && sdslen(argv[3]) > 0 &&
                !(sdslen(argv[3]) == 1 && argv[3][0] == '0')) {
                /* mem_parse_limit returns 0 both for "0" and garbage;
                 * re-validate strictly: */
                long long dummy;
                (void)dummy;
                /* strict check via digit scan */
                int ok = 1;
                size_t j;
                for (j = 0; j < sdslen(argv[3]); j++) {
                    if (!isdigit((unsigned char)argv[3][j]) &&
                        argv[3][j] != 'K' && argv[3][j] != 'M' &&
                        argv[3][j] != 'G' && argv[3][j] != 'B' &&
                        argv[3][j] != 'k' && argv[3][j] != 'm' &&
                        argv[3][j] != 'g' && argv[3][j] != 'b') {
                        ok = 0;
                        break;
                    }
                }
                if (!ok) {
                    *out = resp_error(
                        *out,
                        "ERR Invalid argument 'maxmemory' for CONFIG SET");
                    return;
                }
            }
            server_config.maxmemory = mem_parse_limit(argv[3]);
            mem_set_max((size_t)server_config.maxmemory);
            /* Lowering below current usage: evict now, on this thread. */
            (void)gate_oom(0);
            *out = resp_simple(*out, "OK");
            return;
        }
        if (arg_eq(argv[2], "maxmemory-policy") || arg_eq(argv[2], "policy")) {
            int p;
            if (arg_eq(argv[3], "lru"))
                p = EVICT_ALLKEYS_LRU;
            else if (arg_eq(argv[3], "lfu"))
                p = EVICT_ALLKEYS_LFU;
            else if (arg_eq(argv[3], "fifo"))
                p = EVICT_ALLKEYS_FIFO;
            else if (arg_eq(argv[3], "random"))
                p = EVICT_ALLKEYS_RANDOM;
            else
                p = evict_policy_parse(argv[3]);
            if (p < 0) {
                *out = resp_error(
                    *out,
                    "ERR Invalid argument 'maxmemory-policy' for CONFIG SET");
                return;
            }
            server_config.maxmemory_policy = p;
            *out = resp_simple(*out, "OK");
            return;
        }
        if (arg_eq(argv[2], "maxmemory-samples") ||
            arg_eq(argv[2], "samples")) {
            long n = strtol(argv[3], NULL, 10);
            if (n <= 0) {
                *out = resp_error(
                    *out,
                    "ERR Invalid argument 'maxmemory-samples' for CONFIG SET");
                return;
            }
            if (n > 64)
                n = 64;
            server_config.maxmemory_samples = (int)n;
            *out = resp_simple(*out, "OK");
            return;
        }
        {
            sds msg = sdsempty();
            msg = sdscatprintf(
                msg,
                "ERR Unsupported CONFIG parameter '%s' (only GET is "
                "supported for this key)",
                (char *)argv[2]);
            *out = resp_error(*out, msg);
            sdsfree(msg);
        }
        return;
    }
    *out = resp_error(
        *out,
        "ERR Unknown subcommand or wrong number of arguments for 'CONFIG'. "
        "Try CONFIG HELP");
}

/** @brief SAVE (sync RDB snapshot). */
static void cmd_save(sds *out, int argc, sds *argv)
{
    (void)argv;
    if (argc != 1) {
        reply_wrong_arity(out, "save");
        return;
    }
    if (rdb_save_sync(server_config.dir, server_config.dbfilename, g_db.dict,
                      g_db.expires)) {
        g_stats.rdb_saves++;
        config_snapshot_done();
        *out = resp_simple(*out, "OK");
    } else {
        *out = resp_error(*out, "ERR Unable to save RDB snapshot");
    }
}

/** @brief BGSAVE [SCHEDULE] (fork snapshot). */
static void cmd_bgsave(sds *out, int argc, sds *argv)
{
    if (argc > 2) {
        reply_wrong_arity(out, "bgsave");
        return;
    }
    if (argc == 2 && !arg_eq(argv[1], "SCHEDULE")) {
        reply_syntax(out);
        return;
    }
    if (rdb_save_background(server_config.dir, server_config.dbfilename,
                            g_db.dict, g_db.expires)) {
        *out = resp_simple(*out,
                           "Background saving started");
    } else {
        *out = resp_error(*out, "ERR Background save already in progress");
    }
}

/** @brief BGREWRITEAOF -> trigger fork-based AOF compaction. */
static void cmd_bgrewriteaof(sds *out, int argc, sds *argv)
{
    (void)argv;
    if (argc != 1) {
        reply_wrong_arity(out, "bgrewriteaof");
        return;
    }
    if (aof_rewrite_trigger() == 0) {
        *out = resp_simple(*out, "Background append only file rewriting started");
    } else {
        *out = resp_error(*out,
                          "ERR Background append only file rewrite already in progress");
    }
}

/** @brief LASTSAVE -> unix seconds of last successful snapshot. */
static void cmd_lastsave(sds *out, int argc, sds *argv)
{
    (void)argv;
    if (argc != 1) {
        reply_wrong_arity(out, "lastsave");
        return;
    }
    *out = resp_integer(*out, (long long)rdb_last_save_time());
}

/* ------------------------------------------------------------------ */
/* Dispatcher                                                          */
/* ------------------------------------------------------------------ */

/** @brief Unknown-command error (Redis wording). */
static void reply_unknown(sds *out, const sds name)
{
    sds msg = sdsempty();
    msg = sdscatfmt(msg, "ERR unknown command '%S', with args beginning with:",
                    name);
    *out = resp_error(*out, msg);
    sdsfree(msg);
}

/**
 * @brief Execute one parsed command.
 *
 * Appends exactly one reply to *out. Handles: unknown command, arity
 * (via table for fixed-arity commands; variable-arity handlers check),
 * AOF logging + dirty bump for successful mutating commands, and the
 * EXPIRE->PEXPIREAT AOF rewrite (absolute deadlines replay exactly).
 */
void execute_command(sds *out, int argc, sds *argv, int resp3, int from_aof)
{
    const cmd_entry_t *e;
    size_t before;
    int is_error_reply;

    if (argc < 1) {
        *out = resp_error(*out, "ERR empty command");
        return;
    }
    stats_on_command();
    g_resp3_current = resp3 ? 1 : 0;

    e = find_command(argv[0]);
    if (!e) {
        reply_unknown(out, argv[0]);
        return;
    }
    /* Fixed-arity check (negative arity = at-least check done by handler) */
    if (e->arity > 0 && argc != e->arity) {
        /* lowercase name for the error message */
        sds lname = sdsdup(argv[0]);
        size_t i;
        for (i = 0; i < sdslen(lname); i++)
            lname[i] = (char)tolower((unsigned char)lname[i]);
        reply_wrong_arity(out, lname);
        sdsfree(lname);
        return;
    }

    before = sdslen(*out);

    if (e->fn) {
        e->fn(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "command", 7)) {
        cmd_command(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "config", 6)) {
        cmd_config(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "save", 4)) {
        cmd_save(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "bgsave", 6)) {
        cmd_bgsave(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "bgrewriteaof", 12)) {
        cmd_bgrewriteaof(out, argc, argv);
    } else if (sds_case_equal(argv[0], sdslen(argv[0]), "lastsave", 8)) {
        cmd_lastsave(out, argc, argv);
    } else {
        reply_unknown(out, argv[0]);
    }

    /* Was the reply an error? (first byte of the new segment) */
    is_error_reply = (sdslen(*out) > before && (*out)[before] == '-');

    if (!from_aof && e->mutating && !is_error_reply) {
        config_dirty_add(1);
        if (server_config.appendonly) {
            /* EXPIRE/PEXPIRE -> log absolute PEXPIREAT for exact replay */
            if (sds_case_equal(argv[0], sdslen(argv[0]), "expire", 6) ||
                sds_case_equal(argv[0], sdslen(argv[0]), "pexpire", 7)) {
                long long v;
                int64_t deadline;
                int unit = sds_case_equal(argv[0], sdslen(argv[0]),
                                          "expire", 6)
                               ? 1000
                               : 1;
                if (argc >= 3 && get_int64(argv[2], &v)) {
                    sds larg[3];
                    char dlbuf[32];
                    deadline = (int64_t)unix_ms() + (int64_t)(v * unit);
                    larg[0] = sdsnew("PEXPIREAT");
                    larg[1] = argv[1];
                    snprintf(dlbuf, sizeof(dlbuf), "%lld",
                             (long long)deadline);
                    larg[2] = sdsnew(dlbuf);
                    (void)aof_append_command(3, larg);
                    aof_rewrite_hook_append(3, larg);
                    sdsfree(larg[0]);
                    sdsfree(larg[2]);
                } else {
                    (void)aof_append_command(argc, argv);
                    aof_rewrite_hook_append(argc, argv);
                }
            } else {
                (void)aof_append_command(argc, argv);
                aof_rewrite_hook_append(argc, argv);
            }
        }
    }
    evict_stats_refresh(g_db.dict, g_db.expires);
}

/** @brief Convenience wrapper used by the HTTP layer (RESP2 framing). */
void execute_command_raw(sds *out, sds *argv, int argc, int resp3)
{
    execute_command(out, argc, argv, resp3, 0);
}

/* ------------------------------------------------------------------ */
/* Compat engine: cmd_execute over resp_cmd_t / resp_buf_t             */
/* ------------------------------------------------------------------ */

/** @brief Default storage ops over this module's db layer. */
static int ops_set_str(void *ctx, const char *key, const char *val,
                       size_t len, size_t approx_growth)
{
    robj_t *o;
    sds k;
    int rc;
    (void)ctx;
    (void)approx_growth; /* gate already applied by cmd_execute */
    o = create_string_object(val, len);
    k = sdsnew(key);
    rc = db_set_key(k, o) ? 0 : -1;
    sdsfree(k);
    return rc;
}

static int ops_get_str(void *ctx, const char *key, const char **out_val,
                       size_t *out_len)
{
    robj_t *o;
    sds k;
    int found;
    (void)ctx;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    sdsfree(k);
    if (!o || o->type != VAL_STRING)
        return 0;
    if (out_val)
        *out_val = (const char *)o->ptr;
    if (out_len)
        *out_len = sdslen((sds)o->ptr);
    found = 1;
    return found;
}

static int ops_del_key(void *ctx, const char *key)
{
    sds k;
    int rc;
    (void)ctx;
    k = sdsnew(key);
    rc = db_delete_key(k);
    sdsfree(k);
    return rc;
}

static int ops_expire_key(void *ctx, const char *key, int64_t ttl_seconds)
{
    dict_entry_t *e;
    sds k;
    (void)ctx;
    k = sdsnew(key);
    e = dict_find(g_db.dict, k);
    if (!e) {
        sdsfree(k);
        return 0;
    }
    expire_set(g_db.expires, (sds)e->key,
               (int64_t)unix_ms() + ttl_seconds * 1000LL);
    sdsfree(k);
    return 1;
}

static int64_t ops_ttl_key(void *ctx, const char *key)
{
    (void)ctx;
    sds k = sdsnew(key);
    dict_entry_t *e = dict_find(g_db.dict, k);
    int64_t ttl_ms;
    if (!e) {
        sdsfree(k);
        return -2;
    }
    if (expire_is_expired(g_db.expires, k)) {
        db_delete_entry(g_db.dict, g_db.expires, (sds)e->key);
        stats_on_expire();
        sdsfree(k);
        return -2;
    }
    ttl_ms = expire_get(g_db.expires, k);
    sdsfree(k);
    if (ttl_ms < 0)
        return -1;
    return ttl_ms / 1000LL;
}

static int ops_zadd(void *ctx, const char *key, double score,
                    const char *member, size_t approx_growth)
{
    robj_t *o;
    sds k;
    int rc;
    (void)ctx;
    (void)approx_growth;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        o = create_zset_object();
        if (!db_add(k, o)) {
            robj_free(o);
            sdsfree(k);
            return -1;
        }
        o = db_get_no_touch(k);
    }
    if (!o || o->type != VAL_ZSET) {
        sdsfree(k);
        return -1;
    }
    rc = zset_add((zset_t *)o->ptr, score, member);
    sdsfree(k);
    return rc;
}

/** @brief Shared push implementation: returns new length, -1 wrong type. */
static int ops_push_common(void *ctx, const char *key, const char *val,
                           size_t len, int left)
{
    robj_t *o;
    sds k;
    list_obj_t *l;
    (void)ctx;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        o = create_list_object();
        if (!db_add(k, o)) {
            robj_free(o);
            sdsfree(k);
            return -1;
        }
        o = db_get_no_touch(k);
    }
    if (!o || o->type != VAL_LIST) {
        sdsfree(k);
        return -1;
    }
    l = (list_obj_t *)o->ptr;
    {
        sds elem = sdsnewlen(val, len);
        if (left)
            list_lpush(l, elem);
        else
            list_rpush(l, elem);
    }
    sdsfree(k);
    return (int)l->len;
}

static int ops_lpush(void *ctx, const char *key, const char *val,
                     size_t len, size_t approx_growth)
{
    (void)approx_growth;
    return ops_push_common(ctx, key, val, len, 1);
}

static int ops_rpush(void *ctx, const char *key, const char *val,
                     size_t len, size_t approx_growth)
{
    (void)approx_growth;
    return ops_push_common(ctx, key, val, len, 0);
}

/** @brief SADD one member. Returns 1 added, 0 already present, -1 wrong type. */
static int ops_sadd(void *ctx, const char *key, const char *member,
                    size_t approx_growth)
{
    robj_t *o;
    sds k;
    dict_t *set;
    (void)ctx;
    (void)approx_growth;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        o = create_set_object();
        if (!db_add(k, o)) {
            robj_free(o);
            sdsfree(k);
            return -1;
        }
        o = db_get_no_touch(k);
    }
    if (!o || o->type != VAL_SET) {
        sdsfree(k);
        return -1;
    }
    set = (dict_t *)o->ptr;
    {
        sds m = sdsnew(member);
        long long *one = (long long *)zmalloc(sizeof(long long));
        int rc;
        if (!one) {
            sdsfree(m);
            sdsfree(k);
            return -1;
        }
        *one = 1;
        rc = dict_add(set, m, one) == DICT_OK ? 1 : 0;
        if (rc == 0) {
            sdsfree(m);
            zfree(one);
        }
        sdsfree(k);
        return rc;
    }
}

/** @brief HSET one field. Returns 1 created, 0 updated, -1 wrong type. */
static int ops_hset(void *ctx, const char *key, const char *field,
                    const char *val, size_t len, size_t approx_growth)
{
    robj_t *o;
    sds k;
    dict_t *hash;
    (void)ctx;
    (void)approx_growth;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        o = create_hash_object();
        if (!db_add(k, o)) {
            robj_free(o);
            sdsfree(k);
            return -1;
        }
        o = db_get_no_touch(k);
    }
    if (!o || o->type != VAL_HASH) {
        sdsfree(k);
        return -1;
    }
    hash = (dict_t *)o->ptr;
    {
        sds f = sdsnew(field);
        sds v = sdsnewlen(val, len);
        dict_entry_t *e = dict_find(hash, f);
        int created;
        if (e) {
            sdsfree((sds)e->value);
            e->value = v;
            sdsfree(f);
            created = 0;
        } else {
            if (dict_add(hash, f, v) != DICT_OK) {
                sdsfree(f);
                sdsfree(v);
                sdsfree(k);
                return -1;
            }
            created = 1;
        }
        sdsfree(k);
        return created;
    }
}

/** @brief ZRANGE via span seek. Returns entries written; *exists set. */
static size_t ops_zrange(void *ctx, const char *key, long long start,
                         long long stop, int with_scores,
                         cmd_zrange_item_t *out, size_t max_out, int *exists)
{
    robj_t *o;
    sds k;
    zset_t *z;
    const char **members = NULL;
    double *scores = NULL;
    size_t n, i;
    (void)ctx;
    if (exists)
        *exists = 0;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        sdsfree(k);
        return 0;
    }
    if (o->type != VAL_ZSET) {
        sdsfree(k);
        return 0;
    }
    if (exists)
        *exists = 1;
    z = (zset_t *)o->ptr;
    if (max_out == 0) {
        sdsfree(k);
        return 0;
    }
    members = (const char **)zmalloc(sizeof(const char *) * max_out);
    if (with_scores)
        scores = (double *)zmalloc(sizeof(double) * max_out);
    if (!members || (with_scores && !scores)) {
        zfree(members);
        zfree(scores);
        sdsfree(k);
        return 0;
    }
    n = zset_range(z, start, stop, members, scores, max_out);
    for (i = 0; i < n; i++) {
        out[i].member = members[i];
        out[i].score = with_scores ? scores[i] : 0.0;
        out[i].has_score = with_scores ? 1 : 0;
    }
    zfree(members);
    zfree(scores);
    sdsfree(k);
    return n;
}

/** @brief FLUSHDB: clear the whole keyspace atomically (loop thread). */
static int ops_flushdb(void *ctx)
{
    (void)ctx;
    db_flush();
    return 0;
}

/** @brief EXISTS backing op (passive expiry via db_get). */
static int ops_exists_key(void *ctx, const char *key)
{
    sds k;
    int found;
    (void)ctx;
    k = sdsnew(key);
    found = db_get(k, 0) != NULL;
    sdsfree(k);
    return found;
}

/** @brief TYPE backing op (static type-name strings). */
static const char *ops_type_key(void *ctx, const char *key)
{
    robj_t *o;
    sds k;
    (void)ctx;
    k = sdsnew(key);
    o = db_get(k, 0);
    sdsfree(k);
    return o ? type_name(o->type) : "none";
}

/**
 * @brief RENAME backing op: move old_key's entry to new_key atomically.
 *
 * The robj pointer and its TTL move untouched; the dict entry is
 * unlinked from the old key (without freeing the value) and relinked
 * under a copied new key. Any existing destination is overwritten.
 * @return 0 renamed (or same-key exists), -1 no such key / OOM.
 */
static int ops_rename_key(void *ctx, const char *old_key, const char *new_key)
{
    sds ok_sds, nk_sds;
    dict_entry_t *e;
    void *saved;
    int64_t deadline;
    (void)ctx;
    ok_sds = sdsnewlen(old_key, strlen(old_key));
    nk_sds = sdsnewlen(new_key, strlen(new_key));
    /* passive expiry check first (also covers same-key exists) */
    if (!db_get(ok_sds, 0)) {
        sdsfree(ok_sds);
        sdsfree(nk_sds);
        return -1;
    }
    if (strcmp(old_key, new_key) == 0) {
        sdsfree(ok_sds);
        sdsfree(nk_sds);
        return 0;
    }
    e = dict_find(g_db.dict, ok_sds);
    if (!e) {
        sdsfree(ok_sds);
        sdsfree(nk_sds);
        return -1;
    }
    saved = e->value;
    deadline = expire_get(g_db.expires, ok_sds); /* -1 = none */
    expire_remove(g_db.expires, ok_sds);
    /* Detach without freeing the value: NULL the slot, delete the old
     * key (frees only the old key sds + entry), overwrite destination,
     * relink the saved robj under the new key, restore its TTL. */
    e->value = NULL;
    if (dict_delete(g_db.dict, ok_sds) != DICT_OK) {
        e->value = saved;
        sdsfree(ok_sds);
        sdsfree(nk_sds);
        return -1;
    }
    (void)db_delete_key(nk_sds);
    if (dict_add(g_db.dict, nk_sds, saved) != DICT_OK) {
        /* rollback: put the value back under the old name */
        sds rollback_key = sdsdup(ok_sds);
        if (dict_add(g_db.dict, rollback_key, saved) != DICT_OK)
            sdsfree(rollback_key);
        if (deadline >= 0)
            expire_set(g_db.expires, rollback_key, deadline);
        sdsfree(ok_sds);
        sdsfree(nk_sds);
        return -1;
    }
    if (deadline >= 0)
        expire_set(g_db.expires, nk_sds, deadline);
    sdsfree(ok_sds);
    sdsfree(nk_sds);
    return 0;
}

/** @brief Collect live keys (borrowed pointers) for KEYS globbing. */
static size_t ops_collect_keys(void *ctx, const char **out_keys, size_t max_out)
{
    dict_iterator_t *it;
    dict_entry_t *e;
    size_t matched = 0;
    (void)ctx;
    it = dict_get_iterator(g_db.dict);
    while ((e = dict_next(it)) != NULL) {
        sds key = (sds)e->key;
        if (expire_is_expired(g_db.expires, key))
            continue;
        if (matched < max_out)
            out_keys[matched] = key;
        matched++;
    }
    dict_release_iterator(it);
    return matched;
}

/** @brief One CONFIG parameter value (static or caller buffer). */
static const char *config_value_for(const char *name, char *numbuf, size_t cap)
{
    if (strcmp(name, "maxmemory") == 0) {
        snprintf(numbuf, cap, "%llu",
                 (unsigned long long)server_config.maxmemory);
        return numbuf;
    }
    if (strcmp(name, "maxmemory-policy") == 0)
        return evict_policy_name(server_config.maxmemory_policy);
    if (strcmp(name, "maxmemory-samples") == 0) {
        snprintf(numbuf, cap, "%d", server_config.maxmemory_samples);
        return numbuf;
    }
    if (strcmp(name, "port") == 0) {
        snprintf(numbuf, cap, "%d", server_config.port);
        return numbuf;
    }
    if (strcmp(name, "dir") == 0)
        return server_config.dir;
    if (strcmp(name, "dbfilename") == 0)
        return server_config.dbfilename;
    if (strcmp(name, "appendfilename") == 0)
        return server_config.appendfilename;
    if (strcmp(name, "appendonly") == 0)
        return server_config.appendonly ? "yes" : "no";
    if (strcmp(name, "appendfsync") == 0)
        return server_config.appendfsync == 2 ? "always"
               : server_config.appendfsync == 1 ? "everysec" : "no";
    return NULL;
}

static const char *const config_param_names[] = {
    "maxmemory", "maxmemory-policy", "maxmemory-samples", "port",
    "dir",       "dbfilename",       "appendfilename",    "appendonly",
    "appendfsync",
};

/** @brief CONFIG GET backing op (glob-filtered parameter list). */
static size_t ops_config_get(void *ctx, const char *pattern,
                             cmd_config_pair_t *out, size_t max_out)
{
    size_t n = 0, i;
    (void)ctx;
    for (i = 0; i < sizeof(config_param_names) / sizeof(config_param_names[0]); i++) {
        const char *name = config_param_names[i];
        char numbuf[64];
        const char *val;
        if (!glob_match(pattern, strlen(pattern), name, strlen(name)))
            continue;
        val = config_value_for(name, numbuf, sizeof(numbuf));
        if (!val)
            continue;
        if (n < max_out) {
            /* Numeric values live in a thread-local scratch so the
             * borrowed pointers stay valid for the reply build. */
            static char scratch[64];
            out[n].param = name;
            if (val == numbuf) {
                snprintf(scratch, sizeof(scratch), "%s", numbuf);
                out[n].value = scratch;
            } else {
                out[n].value = val;
            }
            n++;
        }
    }
    return n;
}

/**
 * @brief CONFIG SET backing op (maxmemory / maxmemory-policy / samples).
 * @return 0 ok, -1 unsupported parameter, -2 invalid value.
 */
static int ops_config_set(void *ctx, const char *param, const char *value)
{
    (void)ctx;
    if (strcasecmp(param, "maxmemory") == 0) {
        uint64_t parsed = mem_parse_limit(value);
        /* mem_parse_limit returns 0 for both "0" and garbage; accept
         * "0" explicitly, reject anything unparseable strictly. */
        if (parsed == 0 && strcmp(value, "0") != 0) {
            const char *p;
            int digits_only = value[0] != '\0';
            for (p = value; *p; p++) {
                if (!isdigit((unsigned char)*p) &&
                    *p != 'K' && *p != 'M' && *p != 'G' && *p != 'B' &&
                    *p != 'k' && *p != 'm' && *p != 'g' && *p != 'b') {
                    digits_only = 0;
                    break;
                }
            }
            if (!digits_only)
                return -2;
        }
        server_config.maxmemory = parsed;
        mem_set_max((size_t)parsed);
        return 0;
    }
    if (strcasecmp(param, "maxmemory-policy") == 0 ||
        strcasecmp(param, "policy") == 0) {
        int pol;
        if (strcasecmp(value, "lru") == 0)
            pol = EVICT_ALLKEYS_LRU;
        else if (strcasecmp(value, "lfu") == 0)
            pol = EVICT_ALLKEYS_LFU;
        else if (strcasecmp(value, "fifo") == 0)
            pol = EVICT_ALLKEYS_FIFO;
        else if (strcasecmp(value, "random") == 0)
            pol = EVICT_ALLKEYS_RANDOM;
        else
            pol = evict_policy_parse(value);
        if (pol < 0)
            return -2;
        server_config.maxmemory_policy = pol;
        return 0;
    }
    if (strcasecmp(param, "maxmemory-samples") == 0 ||
        strcasecmp(param, "samples") == 0) {
        long n = strtol(value, NULL, 10);
        if (n <= 0)
            return -2;
        if (n > 64)
            n = 64;
        server_config.maxmemory_samples = (int)n;
        return 0;
    }
    return -1;
}

static size_t ops_key_count(void *ctx)
{
    (void)ctx;
    return dict_size(g_db.dict);
}

static size_t ops_expired_total(void *ctx)
{
    (void)ctx;
    return (size_t)g_stats.expired_keys;
}

static size_t ops_connected_clients(void *ctx)
{
    (void)ctx;
    return 1; /* single-loop server: see stats_build_info connected_clients */
}

static uint64_t ops_uptime_seconds(void *ctx)
{
    (void)ctx;
    return 0; /* filled from g_stats.uptime_start by cmd_execute INFO */
}

/** @brief Default persistence counters (maintained at RDB/AOF transitions). */
static void ops_persist_stats(void *ctx, cmd_persist_stats_t *out)
{
    (void)ctx;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->rdb_saves_completed = g_stats.rdb_saves;
    out->aof_rewrites_completed = g_stats.aof_rewrites_completed;
    out->aof_current_size = g_stats.aof_current_size;
}

/** @brief Track the peak zmalloc usage observed by this engine. */
static void record_peak_memory(cmd_engine_t *eng)
{
    uint64_t cur = (uint64_t)mem_used();
    if (cur > eng->peak_allocated_bytes)
        eng->peak_allocated_bytes = cur;
}

/** @brief Attach storage ops + eviction engine to a cmd_engine_t. */
void cmd_engine_init(cmd_engine_t *eng, cmd_db_ops_t db,
                     evict_engine_t *evict, const evict_store_ops_t *evict_ops)
{
    if (!eng)
        return;
    memset(eng, 0, sizeof(*eng));
    eng->db = db;
    eng->evict = evict;
    eng->evict_ops = evict_ops;
    eng->peak_allocated_bytes = (uint64_t)mem_used();
    if (eng->db.set_str == NULL && eng->db.get_str == NULL &&
        eng->db.del_key == NULL) {
        /* No custom storage supplied: bind the default db-layer ops. */
        eng->db.set_str = ops_set_str;
        eng->db.get_str = ops_get_str;
        eng->db.del_key = ops_del_key;
        eng->db.expire_key = ops_expire_key;
        eng->db.ttl_key = ops_ttl_key;
        eng->db.zadd = ops_zadd;
        eng->db.lpush = ops_lpush;
        eng->db.rpush = ops_rpush;
        eng->db.sadd = ops_sadd;
        eng->db.hset = ops_hset;
        eng->db.zrange = ops_zrange;
        eng->db.flushdb = ops_flushdb;
        eng->db.exists_key = ops_exists_key;
        eng->db.type_key = ops_type_key;
        eng->db.rename_key = ops_rename_key;
        eng->db.collect_keys = ops_collect_keys;
        eng->db.config_get = ops_config_get;
        eng->db.config_set = ops_config_set;
        eng->db.persist_stats = ops_persist_stats;
        eng->db.key_count = ops_key_count;
        eng->db.expired_total = ops_expired_total;
        eng->db.connected_clients = ops_connected_clients;
        eng->db.uptime_seconds = ops_uptime_seconds;
    }
}

/** @brief Run the eviction gate for `needed` growth bytes. */
static int engine_ensure_budget(cmd_engine_t *eng, size_t needed)
{
    /* Only trust an explicitly supplied engine when its store ops are
     * fully wired; a zeroed/half-initialized engine would spuriously
     * OOM (sample/delete callbacks NULL). Fall back to gate_oom(). */
    if (eng->evict && eng->evict_ops && eng->evict_ops->sample_keys &&
        eng->evict_ops->delete_key) {
        /* The bound engine is initialized once at startup; CONFIG SET
         * only updates server_config. Re-sync policy here so this
         * pre-gate never evicts under a stale policy (e.g. evicting
         * after the operator switched to noeviction, then OOMing). */
        evict_set_policy(eng->evict,
                         (evict_policy_t)server_config.maxmemory_policy,
                         evict_is_volatile_policy(
                             server_config.maxmemory_policy));
        return evict_ensure_space(eng->evict, eng->evict_ops, needed) ==
               EVICT_OK
                   ? 0
                   : -1;
    }
    return gate_oom(needed) ? 0 : -1;
}

/**
 * @brief MEMORY STATS compat reply: 6 key/value pairs as bulk strings.
 *
 * Shape mirrors Redis' MEMORY STATS (all values bulk-encoded):
 * total.allocated, peak.allocated, maxmemory, evicted.keys,
 * keys.count, policy. The full MEMORY handler (STATS/USAGE/HELP) in
 * execute_command remains authoritative for wire clients; this is
 * the cmd_execute-facing shape.
 */
static int handle_memory_stats_compat(cmd_engine_t *eng, resp_buf_t *out)
{
    char num_used[32], num_peak[32], num_max[32], num_evict[32], num_keys[32];
    const char *pairs[12];
    const char *policy;
    int i;

    record_peak_memory(eng);
    snprintf(num_used, sizeof(num_used), "%zu", mem_used());
    snprintf(num_peak, sizeof(num_peak), "%llu",
             (unsigned long long)eng->peak_allocated_bytes);
    snprintf(num_max, sizeof(num_max), "%zu", mem_max());
    snprintf(num_evict, sizeof(num_evict), "%llu",
             (unsigned long long)g_stats.evicted_keys);
    snprintf(num_keys, sizeof(num_keys), "%zu",
             eng->db.key_count ? eng->db.key_count(eng->db.ctx) : 0);
    policy = eng->evict ? evict_policy_name(eng->evict->policy)
                        : evict_policy_name(server_config.maxmemory_policy);
    pairs[0] = "total.allocated";  pairs[1] = num_used;
    pairs[2] = "peak.allocated";   pairs[3] = num_peak;
    pairs[4] = "maxmemory";        pairs[5] = num_max;
    pairs[6] = "evicted.keys";     pairs[7] = num_evict;
    pairs[8] = "keys.count";       pairs[9] = num_keys;
    pairs[10] = "policy";          pairs[11] = policy;
    {
        cmd_persist_stats_t pstats;
        char num_rdb[32], num_rewrite[32], num_aofsize[32];
        memset(&pstats, 0, sizeof(pstats));
        if (eng->db.persist_stats)
            eng->db.persist_stats(eng->db.ctx, &pstats);
        else {
            pstats.rdb_saves_completed = g_stats.rdb_saves;
            pstats.aof_rewrites_completed = g_stats.aof_rewrites_completed;
            pstats.aof_current_size = g_stats.aof_current_size;
        }
        snprintf(num_rdb, sizeof(num_rdb), "%llu",
                 (unsigned long long)pstats.rdb_saves_completed);
        snprintf(num_rewrite, sizeof(num_rewrite), "%llu",
                 (unsigned long long)pstats.aof_rewrites_completed);
        snprintf(num_aofsize, sizeof(num_aofsize), "%llu",
                 (unsigned long long)pstats.aof_current_size);
        if (resp_buf_append(out, "*18\r\n", 5) != 0)
            return -1;
        for (i = 0; i < 12; i++) {
            if (resp_write_bulk(out, pairs[i], strlen(pairs[i])) != 0)
                return -1;
        }
        if (resp_write_bulk(out, "rdb_saves_completed", 19) != 0 ||
            resp_write_bulk(out, num_rdb, strlen(num_rdb)) != 0 ||
            resp_write_bulk(out, "aof_rewrites_completed", 22) != 0 ||
            resp_write_bulk(out, num_rewrite, strlen(num_rewrite)) != 0 ||
            resp_write_bulk(out, "aof_current_size", 16) != 0 ||
            resp_write_bulk(out, num_aofsize, strlen(num_aofsize)) != 0)
            return -1;
        return 0;
    }
}

/**
 * @brief Execute one parsed RESP command atomically on the main thread.
 *
 * Supports SET/GET/DEL/EXPIRE/TTL/ZADD/LPUSH/RPUSH/SADD/HSET/ZRANGE/
 * FLUSHDB/MEMORY/INFO (case-insensitive) with Redis-exact error
 * wording. Growth commands (SET, ZADD, LPUSH/RPUSH, SADD, HSET) apply
 * the eviction gate with a per-item byte estimate before committing;
 * reads go through the db layer's passive expiry. Full argv (SET
 * options, ZADD flags, ZRANGE windows, MEMORY subcommands, INFO
 * sections) is forwarded to execute_command() so richer semantics are
 * preserved — except MEMORY STATS, which uses the compact 6-pair
 * shape above. The reply lands in `out` (resp_buf_t). Unknown commands
 * get Redis' unknown-command error. Returns 0 on success (reply
 * appended, possibly an error reply), -1 on buffer failure.
 */
int cmd_execute(cmd_engine_t *eng, const resp_cmd_t *cmd, resp_buf_t *out)
{
    sds *argv = NULL;
    sds reply = sdsempty();
    const char *name;
    size_t i;

    if (!eng || !cmd || cmd->argc == 0 || !cmd->items || !out)
        return resp_write_error(out, "ERR empty command");
    eng->total_commands_processed++;
    /* NOTE: stats_on_command() is intentionally NOT called here —
     * the forwarded execute_command() below counts the command
     * exactly once (avoids double-counting on the compat path). */

    name = cmd->items[0].ptr;

    /* Materialise sds argv for the core dispatcher (binary-safe: copy
     * by explicit length, never strlen). */
    argv = (sds *)zcalloc(sizeof(sds) * cmd->argc);
    if (!argv) {
        sdsfree(reply);
        return -1;
    }
    for (i = 0; i < cmd->argc; i++)
        argv[i] = sdsnewlen(cmd->items[i].ptr, cmd->items[i].len);

    if (sds_case_equal(name, strlen(name), "set", 3)) {
        eng->cmd_set++;
        if (cmd->argc >= 3) {
            size_t growth = cmd->items[2].len + sizeof(robj_t) +
                            sizeof(dict_entry_t) + 32;
            if (engine_ensure_budget(eng, growth) != 0) {
                resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
                goto cleanup;
            }
        }
    } else if (sds_case_equal(name, strlen(name), "get", 3)) {
        eng->cmd_get++;
    } else if (sds_case_equal(name, strlen(name), "del", 3)) {
        eng->cmd_del++;
    } else if (sds_case_equal(name, strlen(name), "expire", 6)) {
        eng->cmd_expire++;
    } else if (sds_case_equal(name, strlen(name), "ttl", 3)) {
        eng->cmd_ttl++;
    } else if (sds_case_equal(name, strlen(name), "zadd", 4)) {
        eng->cmd_zadd++;
        /* Per-member estimate check happens inside cmd_zadd via gate_oom;
         * also apply the engine gate with the first member's estimate. */
        if (cmd->argc >= 4) {
            size_t growth = cmd->items[3].len + 256;
            if (engine_ensure_budget(eng, growth) != 0) {
                resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
                goto cleanup;
            }
        }
    } else if (sds_case_equal(name, strlen(name), "lpush", 5) ||
               sds_case_equal(name, strlen(name), "rpush", 5)) {
        int is_right = sds_case_equal(name, strlen(name), "rpush", 5);
        size_t est = sizeof(robj_t) + sizeof(list_obj_t) + 16;
        size_t j;
        if (is_right)
            eng->cmd_rpush++;
        else
            eng->cmd_lpush++;
        for (j = 2; j < cmd->argc; j++)
            est += cmd->items[j].len + sizeof(list_node_t) +
                   2 * sizeof(size_t);
        if (!gate_oom(est)) {
            resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
            goto cleanup;
        }
    } else if (sds_case_equal(name, strlen(name), "sadd", 4)) {
        size_t est = sizeof(robj_t) + 32;
        size_t j;
        eng->cmd_sadd++;
        for (j = 2; j < cmd->argc; j++)
            est += cmd->items[j].len + sizeof(dict_entry_t) +
                   sizeof(long long) + 3 * sizeof(size_t);
        if (!gate_oom(est)) {
            resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
            goto cleanup;
        }
    } else if (sds_case_equal(name, strlen(name), "hset", 4)) {
        size_t est = sizeof(robj_t) + 32;
        size_t j;
        eng->cmd_hset++;
        for (j = 2; j < cmd->argc; j++)
            est += cmd->items[j].len + sizeof(dict_entry_t) +
                   3 * sizeof(size_t);
        if (!gate_oom(est)) {
            resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
            goto cleanup;
        }
    } else if (sds_case_equal(name, strlen(name), "zrange", 6)) {
        eng->cmd_zrange++; /* span-seek implemented in cmd_zrange */
    } else if (sds_case_equal(name, strlen(name), "flushdb", 7)) {
        eng->cmd_flushdb++; /* atomic db_flush in cmd_flushdb */
    } else if (sds_case_equal(name, strlen(name), "memory", 6)) {
        eng->cmd_memory++;
        if (cmd->argc >= 2 &&
            sds_case_equal(cmd->items[1].ptr, cmd->items[1].len, "stats", 5)) {
            handle_memory_stats_compat(eng, out);
            goto cleanup;
        }
        /* MEMORY USAGE/HELP/etc. fall through to the full handler. */
    } else if (sds_case_equal(name, strlen(name), "exists", 6)) {
        eng->cmd_exists++; /* passive-expiry count in cmd_exists */
    } else if (sds_case_equal(name, strlen(name), "type", 4)) {
        eng->cmd_type++;
    } else if (sds_case_equal(name, strlen(name), "rename", 6)) {
        eng->cmd_rename++;
        if (cmd->argc >= 3) {
            size_t growth = cmd->items[2].len + 64;
            if (engine_ensure_budget(eng, growth) != 0) {
                resp_write_error(out, "OOM command not allowed when used memory > 'maxmemory'");
                goto cleanup;
            }
        }
    } else if (sds_case_equal(name, strlen(name), "keys", 4)) {
        eng->cmd_keys++; /* glob match in cmd_keys (collect_matching_keys) */
    } else if (sds_case_equal(name, strlen(name), "config", 6)) {
        eng->cmd_config++;
        if (cmd->argc >= 2 &&
            sds_case_equal(cmd->items[1].ptr, cmd->items[1].len, "set", 3)) {
            eng->cmd_config_set++;
            /* Apply via ops/config directly here so the eviction
             * re-check below sees the NEW limit immediately. */
            if (cmd->argc == 4 && eng->db.config_set) {
                int rcfg = eng->db.config_set(eng->db.ctx,
                                              cmd->items[2].ptr,
                                              cmd->items[3].ptr);
                if (rcfg == -2) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "ERR Invalid argument '%s' for CONFIG SET",
                             cmd->items[2].ptr);
                    resp_write_error(out, msg);
                    goto cleanup;
                }
                if (rcfg != 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "ERR Unsupported CONFIG parameter '%s'",
                             cmd->items[2].ptr);
                    resp_write_error(out, msg);
                    goto cleanup;
                }
                /* Lowering maxmemory: evict now, on this thread. */
                (void)gate_oom(0);
            }
        }
    } else if (sds_case_equal(name, strlen(name), "info", 4)) {
        eng->cmd_info++;
    }

    record_peak_memory(eng);
    execute_command(&reply, (int)cmd->argc, argv, 0, 0);
    resp_buf_append(out, reply, sdslen(reply));

cleanup:
    sdsfree(reply);
    for (i = 0; i < cmd->argc; i++)
        sdsfree(argv[i]);
    zfree(argv);
    return 0;
}
