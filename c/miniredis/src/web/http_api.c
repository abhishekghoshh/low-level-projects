/*
 * http_api.c — HTTP/1.1 router multiplexed on the data port (see
 * http_api.h). Runs in the event-loop thread; /api routes delegate to
 * the command dispatcher where sensible (GET/SET/DEL by key) and to
 * direct keyspace reads otherwise.
 *
 * Fixed blueprint bugs: verb checks are token+space with correct
 * length guards (POST -> len>=5 "POST "; DELETE -> len>=7 "DELETE "),
 * Content-Length is always exact, Connection: close on every response.
 *
 * Typed-key extension: http_db_ops_t (bound via http_api_bind, or the
 * built-in default adapter over g_db) backs
 *   GET    /api/keys?q=<prefix>   {"keys":[{key,type,ttl}...]}
 *   GET    /api/keys/<name>       {key,type,ttl,value|items|entries}
 *   POST   /api/keys              {key,type,ttl,value|items|entries}
 *                                 (507 on OOM, 400 on invalid payload)
 *   DELETE /api/keys/<name>       200 {"deleted":1} | 404 not_found
 * POST enforces evict_ensure_space() before committing; all mutations
 * stay on the event-loop thread.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmd/commands.h"
#include "config.h"
#include "ds/dict.h"
#include "ds/sds.h"
#include "ds/skiplist.h"
#include "evict/evict.h"
#include "expire/expire.h"
#include "mem/mem.h"
#include "stats/stats.h"
#include "web/http_api.h"
#include "web/ui_assets.h"

#define HTTP_MAX_KEYS 200 /* documented cap for /api/keys */

/* ------------------------------------------------------------------ */
/* http_db_ops_t binding + default adapter over the live keyspace      */
/* ------------------------------------------------------------------ */

static http_db_ops_t g_http_db;
static int g_http_db_bound = 0;
static evict_engine_t *g_http_evict = NULL;
static const evict_store_ops_t *g_http_evict_ops = NULL;

/** @brief Bind storage ops + eviction engine (once, at bootstrap). */
void http_api_bind(http_db_ops_t db, evict_engine_t *evict,
                   const evict_store_ops_t *evict_ops)
{
    g_http_db = db;
    g_http_db_bound = 1;
    g_http_evict = evict;
    g_http_evict_ops = evict_ops;
}

static int http_ensure_budget(size_t growth)
{
    if (g_http_evict && g_http_evict_ops) {
        /* Bound engine is initialized once at startup; CONFIG SET only
         * updates server_config. Re-sync so runtime policy changes
         * (e.g. -> noeviction) take effect on this gate too. */
        evict_set_policy(g_http_evict,
                         (evict_policy_t)server_config.maxmemory_policy,
                         evict_is_volatile_policy(
                             server_config.maxmemory_policy));
        return evict_ensure_space(g_http_evict, g_http_evict_ops, growth) ==
                       EVICT_OK
                   ? 0
                   : -1;
    }
    return 0; /* unbound engine: caller-side stats carry the accounting */
}

static int64_t http_ttl_seconds(const sds key)
{
    int64_t dl = expire_get(g_db.expires, key);
    int64_t remain;
    if (dl < 0)
        return -1;
    remain = dl - (int64_t)unix_ms();
    if (remain < 0)
        remain = 0;
    return remain / 1000;
}

static http_val_type_t http_map_type(int t)
{
    switch (t) {
    case VAL_LIST: return HTTP_VAL_LIST;
    case VAL_SET: return HTTP_VAL_SET;
    case VAL_HASH: return HTTP_VAL_HASH;
    case VAL_ZSET: return HTTP_VAL_ZSET;
    default: return HTTP_VAL_STRING;
    }
}

static size_t def_list_keys(void *ctx, const char *prefix,
                            http_key_meta_t *out, size_t max_out)
{
    dict_iterator_t *it;
    dict_entry_t *e;
    size_t matched = 0, plen = prefix ? strlen(prefix) : 0;
    (void)ctx;
    it = dict_get_iterator(g_db.dict);
    while ((e = dict_next(it)) != NULL) {
        sds key = (sds)e->key;
        robj_t *o = (robj_t *)e->value;
        if (expire_is_expired(g_db.expires, key))
            continue;
        if (plen && (sdslen(key) < plen || memcmp(key, prefix, plen) != 0))
            continue;
        if (matched < max_out) {
            out[matched].key = key;
            out[matched].type = http_map_type(o->type);
            out[matched].ttl = http_ttl_seconds(key);
        }
        matched++;
    }
    dict_release_iterator(it);
    return matched;
}

static void def_free_detail(http_key_detail_t *d)
{
    size_t i;
    if (!d)
        return;
    zfree(d->str_val);
    d->str_val = NULL;
    for (i = 0; i < d->item_count; i++) {
        zfree(d->items[i].field);
        zfree(d->items[i].val);
    }
    zfree(d->items);
    d->items = NULL;
    d->item_count = 0;
}

static char *xstrdup_z(const char *s, size_t len)
{
    char *p = (char *)zmalloc(len + 1);
    if (!p)
        return NULL;
    if (len)
        memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static int def_get_key(void *ctx, const char *key, http_key_detail_t *out)
{
    robj_t *o;
    sds k;
    memset(out, 0, sizeof(*out));
    (void)ctx;
    k = sdsnew(key);
    o = db_get_no_touch(k);
    if (!o) {
        sdsfree(k);
        return 0;
    }
    out->type = http_map_type(o->type);
    out->ttl = http_ttl_seconds(k);
    sdsfree(k);
    if (o->type == VAL_STRING) {
        out->str_len = sdslen((sds)o->ptr);
        out->str_val = xstrdup_z((sds)o->ptr, out->str_len);
        return out->str_val != NULL;
    }
    if (o->type == VAL_LIST) {
        list_obj_t *l = (list_obj_t *)o->ptr;
        list_node_t *n;
        size_t idx = 0;
        out->items = (http_kv_entry_t *)zcalloc(
            sizeof(http_kv_entry_t) * (l->len ? l->len : 1));
        if (!out->items)
            return 0;
        for (n = l->head; n; n = n->next) {
            out->items[idx].field =
                xstrdup_z(n->elem, sdslen(n->elem));
            idx++;
        }
        out->item_count = idx;
        return 1;
    }
    if (o->type == VAL_SET || o->type == VAL_HASH) {
        dict_t *d = (dict_t *)o->ptr;
        size_t cap = dict_size(d) ? dict_size(d) : 1;
        size_t allocated = 0;
        int failed = 0;
        int is_set = (o->type == VAL_SET);
        int t;

        out->items = (http_kv_entry_t *)zcalloc(sizeof(http_kv_entry_t) * cap);
        if (!out->items)
            return 0;

        /* Walk both tables explicitly so members/fields are never
         * missed while an incremental rehash is in flight. `allocated`
         * counts fully-populated rows separately from the capacity
         * bound, so a copy failure frees exactly the populated prefix. */
        for (t = 0; t < 2 && !failed; t++) {
            dict_ht_t *ht = &d->ht[t];
            size_t i;
            if (t == 1 && !dict_is_rehashing(d))
                break;
            if (!ht->table || ht->size == 0)
                continue;
            for (i = 0; i < ht->size && allocated < cap && !failed; i++) {
                dict_entry_t *e = ht->table[i];
                while (e && allocated < cap && !failed) {
                    http_kv_entry_t *item = &out->items[allocated];
                    const char *value = "";
                    size_t value_len = 0;

                    memset(item, 0, sizeof(*item));
                    item->field = xstrdup_z((const char *)e->key,
                                            sdslen((const sds)e->key));
                    if (!item->field) {
                        failed = 1;
                        break;
                    }
                    if (!is_set) {
                        if (e->value) {
                            value = (const char *)e->value;
                            value_len = sdslen((const sds)e->value);
                        }
                        item->val = xstrdup_z(value, value_len);
                        if (!item->val) {
                            zfree(item->field);
                            item->field = NULL;
                            failed = 1;
                            break;
                        }
                    }
                    allocated++;
                    e = e->next;
                }
            }
        }
        out->item_count = allocated;
        if (failed) {
            def_free_detail(out);
            return 0;
        }
        return 1;
    }
    if (o->type == VAL_ZSET) {
        zset_t *z = (zset_t *)o->ptr;
        size_t cap = zset_card(z) ? zset_card(z) : 1, idx = 0;
        skiplist_node_t *x;
        out->items = (http_kv_entry_t *)zcalloc(sizeof(http_kv_entry_t) * cap);
        if (!out->items)
            return 0;
        for (x = z->zsl->header->level[0].forward; x && idx < cap;
             x = x->level[0].forward) {
            out->items[idx].field =
                xstrdup_z(x->member, sdslen(x->member));
            out->items[idx].score = x->score;
            idx++;
        }
        out->item_count = idx;
        return 1;
    }
    return 0;
}

/**
 * @brief Apply a TTL (or clear it) using the keyspace's canonical key sds.
 *
 * expire_set() stores the passed key pointer directly and shares it
 * with the expire dict, so callers must pass the keyspace dict's own
 * key — never a temp sds they are about to free (that dangling pointer
 * is a use-after-free in expire_cycle). The keyspace keeps its own dup
 * (db_add) or original key sds on replace (db_set_key), so resolve the
 * canonical pointer here. No-op when the key is absent (failed write).
 */
static void expire_apply(const char *key, int64_t ttl)
{
    dict_entry_t *e = dict_find(g_db.dict, key);
    if (!e)
        return;
    if (ttl >= 0)
        expire_set(g_db.expires, (sds)e->key,
                   (int64_t)unix_ms() + ttl * 1000LL);
    else
        expire_remove(g_db.expires, (const sds)e->key);
}

/**
 * @brief Delete any existing key before a typed overwrite.
 *
 * POST /api/keys is create-overwrite: the dispatcher-based set_*
 * adapters (HSET/ZADD/RPUSH/SADD) would otherwise hit WRONGTYPE on a
 * key of another type — or silently append for list/set. Deleting
 * first gives exact replacement semantics (and clears the old TTL,
 * which expire_apply then re-applies from the payload).
 */
static void del_key_first(const char *key)
{
    sds reply = sdsempty();
    sds larg[2];
    larg[0] = sdsnew("DEL");
    larg[1] = sdsnew(key);
    execute_command(&reply, 2, larg, 0, 0);
    sdsfree(larg[0]);
    sdsfree(larg[1]);
    sdsfree(reply);
}

static int def_set_string(void *ctx, const char *key, const char *val,
                          size_t len, int64_t ttl, size_t growth)
{
    robj_t *o;
    sds k;
    (void)ctx;
    (void)growth;
    o = create_string_object(val, len);
    k = sdsnew(key);
    if (!db_set_key(k, o)) {
        robj_free(o);
        sdsfree(k);
        return -1;
    }
    expire_apply(key, ttl);
    sdsfree(k);
    return 0;
}

static int def_set_list(void *ctx, const char *key, const char *const *elems,
                        size_t count, int64_t ttl, size_t growth)
{
    robj_t *o;
    sds k, reply = sdsempty();
    /* Reuse the dispatcher (LPUSH reversed = original order via RPUSH). */
    sds *args = (sds *)zcalloc(sizeof(sds) * (count + 2));
    size_t i;
    int rc = -1;
    (void)ctx;
    (void)growth;
    if (!args)
        return -1;
    k = sdsnew(key);
    args[0] = sdsnew("RPUSH");
    args[1] = sdsdup(k);
    for (i = 0; i < count; i++)
        args[2 + i] = sdsnew(elems[i]);
    del_key_first(key);
    execute_command(&reply, (int)(count + 2), args, 0, 0);
    if (sdslen(reply) > 0 && reply[0] != '-') {
        rc = 0;
        expire_apply(key, ttl);
    }
    for (i = 0; i < count + 2; i++)
        sdsfree(args[i]);
    zfree(args);
    sdsfree(reply);
    sdsfree(k);
    (void)o;
    return rc;
}

static int def_set_set(void *ctx, const char *key, const char *const *members,
                       size_t count, int64_t ttl, size_t growth)
{
    robj_t *o;
    sds k, reply = sdsempty();
    sds *args = (sds *)zcalloc(sizeof(sds) * (count + 2));
    size_t i;
    int rc = -1;
    (void)ctx;
    (void)growth;
    if (!args)
        return -1;
    k = sdsnew(key);
    args[0] = sdsnew("SADD");
    args[1] = sdsdup(k);
    for (i = 0; i < count; i++)
        args[2 + i] = sdsnew(members[i]);
    del_key_first(key);
    execute_command(&reply, (int)(count + 2), args, 0, 0);
    if (sdslen(reply) > 0 && reply[0] != '-') {
        rc = 0;
        expire_apply(key, ttl);
    }
    for (i = 0; i < count + 2; i++)
        sdsfree(args[i]);
    zfree(args);
    sdsfree(reply);
    sdsfree(k);
    (void)o;
    return rc;
}

static int def_set_hash(void *ctx, const char *key, const http_kv_entry_t *pairs,
                        size_t count, int64_t ttl, size_t growth)
{
    sds k, reply = sdsempty();
    sds *args = (sds *)zcalloc(sizeof(sds) * (2 * count + 2));
    size_t i;
    int rc = -1;
    (void)ctx;
    (void)growth;
    if (!args)
        return -1;
    k = sdsnew(key);
    args[0] = sdsnew("HSET");
    args[1] = sdsdup(k);
    for (i = 0; i < count; i++) {
        args[2 + 2 * i] = sdsnew(pairs[i].field);
        args[3 + 2 * i] = sdsnew(pairs[i].val ? pairs[i].val : "");
    }
    del_key_first(key);
    execute_command(&reply, (int)(2 * count + 2), args, 0, 0);
    if (sdslen(reply) > 0 && reply[0] != '-') {
        rc = 0;
        expire_apply(key, ttl);
    }
    for (i = 0; i < 2 * count + 2; i++)
        sdsfree(args[i]);
    zfree(args);
    sdsfree(reply);
    sdsfree(k);
    return rc;
}

static int def_set_zset(void *ctx, const char *key,
                        const http_kv_entry_t *entries, size_t count,
                        int64_t ttl, size_t growth)
{
    sds k, reply = sdsempty();
    sds *args = (sds *)zcalloc(sizeof(sds) * (2 * count + 2));
    size_t i;
    int rc = -1;
    (void)ctx;
    (void)growth;
    if (!args)
        return -1;
    k = sdsnew(key);
    args[0] = sdsnew("ZADD");
    args[1] = sdsdup(k);
    for (i = 0; i < count; i++) {
        char sbuf[64];
        snprintf(sbuf, sizeof(sbuf), "%.17g", entries[i].score);
        args[2 + 2 * i] = sdsnew(sbuf);
        args[3 + 2 * i] = sdsnew(entries[i].field);
    }
    del_key_first(key);
    execute_command(&reply, (int)(2 * count + 2), args, 0, 0);
    if (sdslen(reply) > 0 && reply[0] != '-') {
        rc = 0;
        expire_apply(key, ttl);
    }
    for (i = 0; i < 2 * count + 2; i++)
        sdsfree(args[i]);
    zfree(args);
    sdsfree(reply);
    sdsfree(k);
    return rc;
}

static int def_del_key(void *ctx, const char *key)
{
    sds k;
    int rc;
    (void)ctx;
    k = sdsnew(key);
    rc = db_delete_key(k);
    sdsfree(k);
    return rc;
}

static size_t def_key_count(void *ctx)
{
    (void)ctx;
    return dict_size(g_db.dict);
}

static uint64_t def_evicted_total(void *ctx)
{
    (void)ctx;
    return g_stats.evicted_keys;
}

/** @brief Default persistence counters (maintained at RDB/AOF transitions). */
static void def_persist_stats(void *ctx, http_persist_stats_t *out)
{
    (void)ctx;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->rdb_saves_completed = g_stats.rdb_saves;
    out->aof_rewrites_completed = g_stats.aof_rewrites_completed;
    out->aof_current_size = g_stats.aof_current_size;
}

/**
 * @brief Lazily install the default keyspace adapter.
 *
 * Triggers when unbound OR bound with NULL storage callbacks (e.g.
 * main.c binds only the eviction engine at startup). Preserves any
 * previously bound eviction engine/ops.
 */
static void http_ensure_default_ops(void)
{
    http_db_ops_t d;
    if (g_http_db_bound && g_http_db.list_keys && g_http_db.get_key &&
        g_http_db.set_string)
        return;
    memset(&d, 0, sizeof(d));
    d.key_count = def_key_count;
    d.evicted_total = def_evicted_total;
    d.list_keys = def_list_keys;
    d.get_key = def_get_key;
    d.free_detail = def_free_detail;
    d.set_string = def_set_string;
    d.set_list = def_set_list;
    d.set_set = def_set_set;
    d.set_hash = def_set_hash;
    d.set_zset = def_set_zset;
    d.del_key = def_del_key;
    d.persist_stats = def_persist_stats;
    http_api_bind(d, g_http_evict, g_http_evict_ops);
}

/** @brief Status text for the codes we emit. */
static const char *http_status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 500: return "Internal Server Error";
    default: return "OK";
    }
}

/** @brief Append an HTTP response (headers + body) to out. */
static void http_respond(sds *out, int code, const char *ctype,
                         const char *body, size_t body_len)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     code, http_status_text(code), ctype, body_len);
    *out = sdscatlen(*out, hdr, (size_t)n);
    if (body && body_len)
        *out = sdscatlen(*out, body, body_len);
}

/** @brief JSON-escape a byte string into an sds (no surrounding quotes). */
static sds json_escape(const char *p, size_t len)
{
    sds out = sdsempty();
    size_t i;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        char tmp[8];
        switch (c) {
        case '"': out = sdscatlen(out, "\\\"", 2); break;
        case '\\': out = sdscatlen(out, "\\\\", 2); break;
        case '\n': out = sdscatlen(out, "\\n", 2); break;
        case '\r': out = sdscatlen(out, "\\r", 2); break;
        case '\t': out = sdscatlen(out, "\\t", 2); break;
        default:
            if (c < 0x20) {
                int n = snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                out = sdscatlen(out, tmp, (size_t)n);
            } else {
                out = sdscatlen(out, p + i, 1);
            }
            break;
        }
    }
    return out;
}

/** @brief Percent-decode a path segment in place. @return decoded length. */
static size_t url_decode(char *s, size_t len)
{
    size_t r = 0, w = 0;
    while (r < len) {
        if (s[r] == '%' && r + 2 < len &&
            isxdigit((unsigned char)s[r + 1]) &&
            isxdigit((unsigned char)s[r + 2])) {
            char hex[3];
            hex[0] = s[r + 1];
            hex[1] = s[r + 2];
            hex[2] = '\0';
            s[w++] = (char)strtol(hex, NULL, 16);
            r += 3;
        } else if (s[r] == '+') {
            s[w++] = ' ';
            r++;
        } else {
            s[w++] = s[r++];
        }
    }
    return w;
}

/** @brief Extract JSON string value for "value" from a POST body. */
static sds json_extract_value(const char *body, size_t len)
{
    const char *p = NULL;
    size_t i;
    for (i = 0; i + 6 < len; i++) {
        if (memcmp(body + i, "\"value\"", 7) == 0) {
            p = body + i + 7;
            break;
        }
    }
    if (!p)
        return NULL;
    while (p < body + len && (isspace((unsigned char)*p) || *p == ':'))
        p++;
    if (p >= body + len || *p != '"')
        return NULL;
    p++;
    {
        sds out = sdsempty();
        while (p < body + len && *p != '"') {
            if (*p == '\\' && p + 1 < body + len) {
                p++;
                if (*p == 'n')
                    out = sdscatlen(out, "\n", 1);
                else if (*p == 't')
                    out = sdscatlen(out, "\t", 1);
                else if (*p == 'r')
                    out = sdscatlen(out, "\r", 1);
                else
                    out = sdscatlen(out, p, 1);
                p++;
            } else {
                out = sdscatlen(out, p, 1);
                p++;
            }
        }
        return out;
    }
}

/** @brief Body bytes of the request (after the blank line), or NULL. */
static const char *http_body(const char *buf, size_t len, size_t *body_len)
{
    size_t i;
    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
            buf[i + 3] == '\n') {
            *body_len = len - (i + 4);
            return buf + i + 4;
        }
    }
    for (i = 0; i + 1 < len; i++) {
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            *body_len = len - (i + 2);
            return buf + i + 2;
        }
    }
    *body_len = 0;
    return buf + len;
}

/**
 * @brief Whether one complete HTTP request is buffered.
 * @return 1 when the header block is terminated and at least
 *         Content-Length body bytes follow it (requests without a
 *         Content-Length header are complete at header end); 0 while
 *         more bytes must arrive. Callers buffer and retry instead of
 *         dispatching a partial request — clients such as Python's
 *         http.client/urllib routinely send headers and body in
 *         separate segments, and dispatching early yields truncated
 *         bodies (spurious 400 invalid_payload on typed POSTs).
 */
int http_request_complete(const char *buf, size_t len)
{
    size_t body_len = 0;
    const char *body = http_body(buf, len, &body_len);
    const char *hdr_end = body; /* first byte after the blank line */
    const char *cl;
    size_t clen;
    long want;

    /* http_body returns buf+len when no blank line was found. That is
     * also correct when the terminator sits exactly at the buffer end
     * with an empty body still in flight (Content-Length: 0 requests,
     * or a split right after the blank line) — distinguish by checking
     * whether the buffer actually ends with the header terminator. */
    if ((size_t)(hdr_end - buf) >= len) {
        int terminated =
            (len >= 4 && memcmp(buf + len - 4, "\r\n\r\n", 4) == 0) ||
            (len >= 2 && buf[len - 2] == '\n' && buf[len - 1] == '\n');
        if (!terminated)
            return 0;
        body_len = 0;
        /* hdr_end stays buf+len: the header scan below covers all buf. */
    }
    /* Case-insensitive Content-Length scan within the header block. */
    cl = NULL;
    clen = 0;
    {
        static const char NEEDLE[] = "content-length:";
        const size_t nlen = sizeof(NEEDLE) - 1;
        size_t i;
        for (i = 0; i + nlen <= (size_t)(hdr_end - buf); i++) {
            size_t j = 0;
            while (j < nlen &&
                   tolower((unsigned char)buf[i + j]) == NEEDLE[j])
                j++;
            if (j == nlen) {
                cl = buf + i + nlen;
                clen = (size_t)(hdr_end - buf) - (i + nlen);
                break;
            }
        }
    }
    if (!cl)
        return 1; /* no body expected */
    want = strtol(cl, NULL, 10);
    if (want < 0)
        want = 0;
    (void)clen;
    return body_len >= (size_t)want;
}

/** @brief GET /api/stats JSON. */
static void api_stats(sds *out)
{
    char buf[1280];
    http_persist_stats_t pstats;
    evict_stats_refresh(g_db.dict, g_db.expires);
    http_ensure_default_ops();
    memset(&pstats, 0, sizeof(pstats));
    if (g_http_db.persist_stats)
        g_http_db.persist_stats(g_http_db.ctx, &pstats);
    else {
        pstats.rdb_saves_completed = g_stats.rdb_saves;
        pstats.aof_rewrites_completed = g_stats.aof_rewrites_completed;
        pstats.aof_current_size = g_stats.aof_current_size;
    }
    snprintf(buf, sizeof(buf),
             "{\"used_bytes\":%zu,\"used_memory\":%zu,"
             "\"maxmemory\":%llu,\"policy\":\"%s\","
             "\"keys\":%lu,\"expires\":%lu,"
             "\"total_commands_processed\":%llu,"
             "\"total_connections\":%llu,"
             "\"expired_keys\":%llu,\"evicted_keys\":%llu,"
             "\"keyspace_hits\":%llu,\"keyspace_misses\":%llu,"
             "\"rdb_saves\":%llu,"
             "\"rdb_saves_completed\":%llu,"
             "\"aof_rewrites_completed\":%llu,"
             "\"aof_current_size\":%llu}",
             zmalloc_used(), zmalloc_used(),
             (unsigned long long)server_config.maxmemory,
             evict_policy_name(server_config.maxmemory_policy),
             stats_keyspace_keys(), stats_keyspace_expires(),
             (unsigned long long)g_stats.total_commands_processed,
             (unsigned long long)g_stats.total_connections,
             (unsigned long long)g_stats.expired_keys,
             (unsigned long long)g_stats.evicted_keys,
             (unsigned long long)g_stats.keyspace_hits,
             (unsigned long long)g_stats.keyspace_misses,
             (unsigned long long)g_stats.rdb_saves,
             (unsigned long long)pstats.rdb_saves_completed,
             (unsigned long long)pstats.aof_rewrites_completed,
             (unsigned long long)pstats.aof_current_size);
    http_respond(out, 200, "application/json", buf, strlen(buf));
}

/** @brief GET /api/keys JSON array, capped at HTTP_MAX_KEYS. */
static void api_keys(sds *out)
{
    dict_iterator_t *it = dict_get_iterator(g_db.dict);
    dict_entry_t *e;
    sds body = sdsempty();
    int first = 1;
    unsigned long n = 0;
    body = sdscatlen(body, "[", 1);
    while ((e = dict_next(it)) != NULL) {
        sds key = (sds)e->key;
        sds esc;
        if (expire_is_expired(g_db.expires, key))
            continue;
        if (n >= HTTP_MAX_KEYS)
            break;
        esc = json_escape(key, sdslen(key));
        if (!first)
            body = sdscatlen(body, ",", 1);
        first = 0;
        body = sdscatlen(body, "\"", 1);
        body = sdscatsds(body, esc);
        body = sdscatlen(body, "\"", 1);
        sdsfree(esc);
        n++;
    }
    dict_release_iterator(it);
    body = sdscatlen(body, "]", 1);
    http_respond(out, 200, "application/json", body, sdslen(body));
    sdsfree(body);
}

/* ------------------------------------------------------------------ */
/* Typed-key endpoints (prefix list / detail / POST / DELETE shape)    */
/* ------------------------------------------------------------------ */

/** @brief HTTP type name for the typed endpoints. */
static const char *http_type_name(http_val_type_t t)
{
    switch (t) {
    case HTTP_VAL_LIST: return "list";
    case HTTP_VAL_SET: return "set";
    case HTTP_VAL_HASH: return "hash";
    case HTTP_VAL_ZSET: return "zset";
    default: return "string";
    }
}

/** @brief Find `"key"` in a JSON body; returns pointer after ':' skipped ws. */
static const char *json_find_key(const char *body, size_t len, const char *key)
{
    char pat[128];
    int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t i;
    if (n <= 0)
        return NULL;
    for (i = 0; i + (size_t)n < len; i++) {
        const char *p;
        if (memcmp(body + i, pat, (size_t)n) != 0)
            continue;
        p = body + i + (size_t)n;
        while (p < body + len && isspace((unsigned char)*p))
            p++;
        if (p < body + len && *p == ':') {
            p++;
            while (p < body + len && isspace((unsigned char)*p))
                p++;
            return p;
        }
    }
    return NULL;
}

/** @brief Parse a JSON string at p (escapes \" \\ \n \r \t basic). */
static int json_parse_string_at(const char *p, const char *end, sds *out)
{
    sds s;
    if (p >= end || *p != '"')
        return -1;
    p++;
    s = sdsempty();
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) {
            p++;
            switch (*p) {
            case 'n': s = sdscatlen(s, "\n", 1); break;
            case 'r': s = sdscatlen(s, "\r", 1); break;
            case 't': s = sdscatlen(s, "\t", 1); break;
            default: s = sdscatlen(s, p, 1); break;
            }
            p++;
        } else {
            s = sdscatlen(s, p, 1);
            p++;
        }
    }
    if (p >= end)
        return -1;
    *out = s;
    return 0;
}

/** @brief GET /api/keys?q=<prefix> -> {"keys":[{key,type,ttl}...]}. */
static void api_keys_typed(sds *out, const char *prefix, size_t plen)
{
    http_key_meta_t metas[HTTP_MAX_KEYS];
    size_t total, shown, i;
    sds body = sdsempty();
    char pbuf[512];

    http_ensure_default_ops();
    if (plen >= sizeof(pbuf))
        plen = sizeof(pbuf) - 1;
    if (prefix && plen)
        memcpy(pbuf, prefix, plen);
    pbuf[plen] = '\0';

    total = g_http_db.list_keys ? g_http_db.list_keys(g_http_db.ctx, pbuf,
                                                      metas, HTTP_MAX_KEYS)
                                : 0;
    shown = total < HTTP_MAX_KEYS ? total : HTTP_MAX_KEYS;
    body = sdscatlen(body, "{\"keys\":[", 9);
    for (i = 0; i < shown; i++) {
        sds esc = json_escape(metas[i].key, strlen(metas[i].key));
        char meta[160];
        if (i > 0)
            body = sdscatlen(body, ",", 1);
        body = sdscatlen(body, "{\"key\":\"", 8);
        body = sdscatsds(body, esc);
        sdsfree(esc);
        snprintf(meta, sizeof(meta), "\",\"type\":\"%s\",\"ttl\":%lld}",
                 http_type_name(metas[i].type), (long long)metas[i].ttl);
        body = sdscatlen(body, meta, strlen(meta));
    }
    body = sdscatlen(body, "]}", 2);
    http_respond(out, 200, "application/json", body, sdslen(body));
    sdsfree(body);
}

/** @brief GET /api/keys/<name> -> typed detail or 404. */
static void api_get_key_typed(sds *out, const sds key)
{
    http_key_detail_t d;
    sds body, esc;
    size_t i;

    http_ensure_default_ops();
    memset(&d, 0, sizeof(d));
    if (!g_http_db.get_key || !g_http_db.get_key(g_http_db.ctx, key, &d)) {
        http_respond(out, 404, "application/json",
                     "{\"error\":\"not_found\"}",
                     strlen("{\"error\":\"not_found\"}"));
        return;
    }
    body = sdsempty();
    esc = json_escape(key, sdslen(key));
    body = sdscatprintf(body, "{\"key\":\"%s\",\"type\":\"%s\",\"ttl\":%lld,",
                        esc, http_type_name(d.type), (long long)d.ttl);
    sdsfree(esc);
    if (d.type == HTTP_VAL_STRING) {
        sds sesc = json_escape(d.str_val ? d.str_val : "", d.str_len);
        body = sdscatlen(body, "\"value\":\"", 9);
        body = sdscatsds(body, sesc);
        body = sdscatlen(body, "\"", 1);
        sdsfree(sesc);
    } else if (d.type == HTTP_VAL_LIST || d.type == HTTP_VAL_SET) {
        body = sdscatlen(body, "\"items\":[", 9);
        for (i = 0; i < d.item_count; i++) {
            sds e2;
            if (i > 0)
                body = sdscatlen(body, ",", 1);
            e2 = json_escape(d.items[i].field ? d.items[i].field : "",
                             d.items[i].field ? strlen(d.items[i].field) : 0);
            body = sdscatlen(body, "\"", 1);
            body = sdscatsds(body, e2);
            body = sdscatlen(body, "\"", 1);
            sdsfree(e2);
        }
        body = sdscatlen(body, "]", 1);
    } else if (d.type == HTTP_VAL_HASH) {
        body = sdscatlen(body, "\"entries\":{", 11);
        for (i = 0; i < d.item_count; i++) {
            sds ef = json_escape(d.items[i].field ? d.items[i].field : "",
                                 d.items[i].field ? strlen(d.items[i].field) : 0);
            sds ev = json_escape(d.items[i].val ? d.items[i].val : "",
                                 d.items[i].val ? strlen(d.items[i].val) : 0);
            if (i > 0)
                body = sdscatlen(body, ",", 1);
            body = sdscatlen(body, "\"", 1);
            body = sdscatsds(body, ef);
            body = sdscatlen(body, "\":\"", 3);
            body = sdscatsds(body, ev);
            body = sdscatlen(body, "\"", 1);
            sdsfree(ef);
            sdsfree(ev);
        }
        body = sdscatlen(body, "}", 1);
    } else { /* zset */
        body = sdscatlen(body, "\"entries\":[", 11);
        for (i = 0; i < d.item_count; i++) {
            sds ef = json_escape(d.items[i].field ? d.items[i].field : "",
                                 d.items[i].field ? strlen(d.items[i].field) : 0);
            char num[64];
            if (i > 0)
                body = sdscatlen(body, ",", 1);
            body = sdscatlen(body, "{\"member\":\"", 11);
            body = sdscatsds(body, ef);
            snprintf(num, sizeof(num), "\",\"score\":%.17g}", d.items[i].score);
            body = sdscatlen(body, num, strlen(num));
            sdsfree(ef);
        }
        body = sdscatlen(body, "]", 1);
    }
    body = sdscatlen(body, "}", 1);
    if (g_http_db.free_detail)
        g_http_db.free_detail(&d);
    http_respond(out, 200, "application/json", body, sdslen(body));
    sdsfree(body);
}

/** @brief POST /api/keys {key,type,ttl,value|items|entries} -> 200/400/507. */
static void api_post_typed(sds *out, const char *body_bytes, size_t body_len)
{
    const char *p;
    sds key = NULL, type = NULL;
    int64_t ttl = -1;
    int rc = -3; /* -3 invalid payload */
    size_t growth;

    http_ensure_default_ops();
    p = json_find_key(body_bytes, body_len, "key");
    if (!p || json_parse_string_at(p, body_bytes + body_len, &key) != 0)
        goto invalid;
    p = json_find_key(body_bytes, body_len, "type");
    if (!p || json_parse_string_at(p, body_bytes + body_len, &type) != 0)
        goto invalid;
    p = json_find_key(body_bytes, body_len, "ttl");
    if (p) {
        /* Strict JSON-integer ttl: optional '-' + digits, terminated by
         * whitespace, ',', '}' or end-of-body. Anything else (1.5,
         * "120", NaN, true, null) is a 400 — never silently truncated
         * or defaulted. Omitted ttl stays -1 (no expiry); explicit
         * values < -1 are rejected. */
        const char *end = body_bytes + body_len;
        const char *q = p;
        int neg = 0;
        unsigned long long mag = 0;
        while (q < end && isspace((unsigned char)*q))
            q++;
        if (q < end && *q == '-') {
            neg = 1;
            q++;
        }
        if (q >= end || !isdigit((unsigned char)*q))
            goto invalid;
        while (q < end && isdigit((unsigned char)*q)) {
            unsigned d = (unsigned)(*q - '0');
            if (mag > (ULLONG_MAX - d) / 10ULL)
                goto invalid; /* overflow */
            mag = mag * 10ULL + d;
            q++;
        }
        while (q < end && isspace((unsigned char)*q))
            q++;
        if (q < end && *q != ',' && *q != '}')
            goto invalid; /* trailing junk: 1.5, 1e3, true, null, ... */
        if (mag > (unsigned long long)LLONG_MAX + (neg ? 1ULL : 0ULL))
            goto invalid;
        if (neg) {
            ttl = (mag == (unsigned long long)LLONG_MAX + 1ULL)
                      ? LLONG_MIN
                      : -(int64_t)mag;
        } else {
            ttl = (int64_t)mag;
        }
        if (ttl < -1)
            goto invalid;
    }

    growth = sdslen(key) + body_len + 256;
    if (http_ensure_budget(growth) != 0) {
        rc = -2;
        goto done;
    }

    if (sds_case_equal(type, sdslen(type), "string", 6)) {
        sds v = NULL;
        p = json_find_key(body_bytes, body_len, "value");
        if (!p || json_parse_string_at(p, body_bytes + body_len, &v) != 0)
            goto invalid;
        rc = g_http_db.set_string ? g_http_db.set_string(g_http_db.ctx, key, v,
                                                         sdslen(v), ttl, growth)
                                  : -1;
        sdsfree(v);
    } else if (sds_case_equal(type, sdslen(type), "list", 4) ||
               sds_case_equal(type, sdslen(type), "set", 3)) {
        const char *arr = json_find_key(body_bytes, body_len, "items");
        sds *elems = NULL;
        size_t cnt = 0, cap = 0, i2;
        int bad = 0;
        if (!arr)
            goto invalid;
        {
            const char *q = arr;
            const char *end = body_bytes + body_len;
            while (q < end && *q != '[')
                q++;
            if (q >= end)
                goto invalid;
            q++;
            while (q < end) {
                while (q < end && (isspace((unsigned char)*q) || *q == ','))
                    q++;
                if (q < end && *q == ']')
                    break;
                if (q >= end || *q != '"') { bad = 1; break; }
                {
                    sds item = NULL;
                    if (json_parse_string_at(q, end, &item) != 0) { bad = 1; break; }
                    q++;
                    while (q < end && *q != '"') {
                        if (*q == '\\' && q + 1 < end)
                            q++;
                        q++;
                    }
                    if (q < end)
                        q++;
                    if (cnt == cap) {
                        size_t ncap = cap ? cap * 2 : 8;
                        sds *ne = (sds *)zrealloc(elems, sizeof(sds) * ncap);
                        if (!ne) { sdsfree(item); bad = 1; break; }
                        elems = ne;
                        cap = ncap;
                    }
                    elems[cnt++] = item;
                }
            }
        }
        if (bad) {
            for (i2 = 0; i2 < cnt; i2++)
                sdsfree(elems[i2]);
            zfree(elems);
            goto invalid;
        }
        {
            const char **carr = (const char **)zcalloc(sizeof(char *) * (cnt ? cnt : 1));
            if (!carr) {
                for (i2 = 0; i2 < cnt; i2++) sdsfree(elems[i2]);
                zfree(elems);
                goto invalid;
            }
            for (i2 = 0; i2 < cnt; i2++)
                carr[i2] = elems[i2];
            if (sds_case_equal(type, sdslen(type), "list", 4))
                rc = g_http_db.set_list ? g_http_db.set_list(g_http_db.ctx, key, carr, cnt, ttl, growth) : -1;
            else
                rc = g_http_db.set_set ? g_http_db.set_set(g_http_db.ctx, key, carr, cnt, ttl, growth) : -1;
            zfree(carr);
        }
        for (i2 = 0; i2 < cnt; i2++)
            sdsfree(elems[i2]);
        zfree(elems);
    } else if (sds_case_equal(type, sdslen(type), "hash", 4) ||
               sds_case_equal(type, sdslen(type), "zset", 4)) {
        int is_zset = sds_case_equal(type, sdslen(type), "zset", 4);
        const char *arr = json_find_key(body_bytes, body_len, "entries");
        http_kv_entry_t *ents = NULL;
        size_t cnt = 0, cap = 0, i2;
        int bad = 0;
        if (!arr)
            goto invalid;
        {
            const char *q = arr;
            const char *end = body_bytes + body_len;
            while (q < end && *q != '[')
                q++;
            if (q >= end)
                goto invalid;
            q++;
            while (q < end) {
                const char *obj_end;
                http_kv_entry_t ent;
                const char *fp, *vp;
                while (q < end && (isspace((unsigned char)*q) || *q == ','))
                    q++;
                if (q < end && *q == ']')
                    break;
                if (q >= end || *q != '{') { bad = 1; break; }
                obj_end = q;
                while (obj_end < end && *obj_end != '}')
                    obj_end++;
                if (obj_end >= end) { bad = 1; break; }
                memset(&ent, 0, sizeof(ent));
                fp = json_find_key(q, (size_t)(obj_end - q),
                                   is_zset ? "member" : "field");
                if (!fp || json_parse_string_at(fp, obj_end, &ent.field) != 0) {
                    bad = 1;
                    break;
                }
                if (is_zset) {
                    const char *sp = json_find_key(q, (size_t)(obj_end - q), "score");
                    char *ep = NULL;
                    const char *sq;
                    if (!sp) { sdsfree(ent.field); bad = 1; break; }
                    while (sp < obj_end && isspace((unsigned char)*sp))
                        sp++;
                    if (sp >= obj_end) { sdsfree(ent.field); bad = 1; break; }
                    errno = 0;
                    ent.score = strtod(sp, &ep);
                    /* Full-consume + finite: rejects "not-a-number",
                     * NaN and inf scores instead of storing 0/NaN. */
                    sq = ep;
                    while (sq < obj_end && isspace((unsigned char)*sq))
                        sq++;
                    if (ep == sp || errno == ERANGE || !isfinite(ent.score) ||
                        (sq < obj_end && *sq != ',' && *sq != '}')) {
                        sdsfree(ent.field);
                        bad = 1;
                        break;
                    }
                } else {
                    vp = json_find_key(q, (size_t)(obj_end - q), "value");
                    if (!vp || json_parse_string_at(vp, obj_end, &ent.val) != 0) {
                        sdsfree(ent.field);
                        bad = 1;
                        break;
                    }
                }
                if (cnt == cap) {
                    size_t ncap = cap ? cap * 2 : 8;
                    http_kv_entry_t *ne = (http_kv_entry_t *)zrealloc(
                        ents, sizeof(http_kv_entry_t) * ncap);
                    if (!ne) {
                        sdsfree(ent.field); sdsfree(ent.val); bad = 1; break;
                    }
                    ents = ne;
                    cap = ncap;
                }
                ents[cnt++] = ent;
                q = obj_end + 1;
            }
        }
        if (bad) {
            for (i2 = 0; i2 < cnt; i2++) {
                sdsfree(ents[i2].field);
                sdsfree(ents[i2].val);
            }
            zfree(ents);
            goto invalid;
        }
        if (is_zset)
            rc = g_http_db.set_zset ? g_http_db.set_zset(g_http_db.ctx, key, ents, cnt, ttl, growth) : -1;
        else
            rc = g_http_db.set_hash ? g_http_db.set_hash(g_http_db.ctx, key, ents, cnt, ttl, growth) : -1;
        for (i2 = 0; i2 < cnt; i2++) {
            sdsfree(ents[i2].field);
            sdsfree(ents[i2].val);
        }
        zfree(ents);
    } else {
        goto invalid;
    }

done:
    if (key) sdsfree(key);
    if (type) sdsfree(type);
    if (rc == 0) {
        http_respond(out, 200, "application/json", "{\"ok\":true}",
                     strlen("{\"ok\":true}"));
    } else if (rc == -2) {
        http_respond(out, 507, "application/json", "{\"error\":\"oom\"}",
                     strlen("{\"error\":\"oom\"}"));
    } else if (rc == -3) {
        goto invalid;
    } else {
        http_respond(out, 500, "application/json",
                     "{\"error\":\"write_failed\"}",
                     strlen("{\"error\":\"write_failed\"}"));
    }
    return;
invalid:
    if (key) sdsfree(key);
    if (type) sdsfree(type);
    http_respond(out, 400, "application/json",
                 "{\"error\":\"invalid_payload\"}",
                 strlen("{\"error\":\"invalid_payload\"}"));
}

/** @brief POST /api/keys/<key> {value} or raw body -> SET via dispatcher. */
static void api_post_key(sds *out, const sds key, const char *body,
                         size_t body_len)
{
    sds value = json_extract_value(body, body_len);
    sds reply = sdsempty();
    sds larg[3];
    if (!value) {
        /* raw body as the value */
        value = sdsnewlen(body, body_len);
    }
    if (sdslen(value) == 0 && body_len > 0) {
        /* empty JSON value still allowed (explicit "") */
    }
    larg[0] = sdsnew("SET");
    larg[1] = sdsdup(key);
    larg[2] = value;
    execute_command(&reply, 3, larg, 0, 0);
    sdsfree(larg[0]);
    /* larg[1] is a dup of key: free it (value ownership went to larg[2],
     * but execute_command copies into the object; free ours) */
    sdsfree(larg[1]);
    sdsfree(larg[2]);
    if (sdslen(reply) > 0 && reply[0] == '-') {
        /* OOM or similar: surface as 500 with the RESP error line */
        sds msg = sdsempty();
        size_t i;
        for (i = 0; i < sdslen(reply) && reply[i] != '\r' && reply[i] != '\n';
             i++)
            msg = sdscatlen(msg, reply + i, 1);
        http_respond(out, 500, "application/json", msg, sdslen(msg));
        sdsfree(msg);
    } else {
        http_respond(out, 200, "application/json", "{\"ok\":true}",
                     strlen("{\"ok\":true}"));
    }
    sdsfree(reply);
}

/**
 * @brief DELETE /api/keys/<key> -> DEL via dispatcher.
 * @return 200 {"deleted":1} when a live key was removed; 404
 *         {"error":"not_found"} when the key is absent or expired
 *         (mirrors GET-missing, so expired keys never read as a
 *         successful no-op delete).
 */
static void api_delete_key(sds *out, const sds key)
{
    sds reply = sdsempty();
    sds larg[2];
    larg[0] = sdsnew("DEL");
    larg[1] = sdsdup(key);
    execute_command(&reply, 2, larg, 0, 0);
    sdsfree(larg[0]);
    sdsfree(larg[1]);
    if (sdslen(reply) > 1 && reply[0] == ':' && reply[1] == '1') {
        http_respond(out, 200, "application/json", "{\"deleted\":1}",
                     strlen("{\"deleted\":1}"));
    } else if (sdslen(reply) > 1 && reply[0] == ':') {
        http_respond(out, 404, "application/json",
                     "{\"error\":\"not_found\"}",
                     strlen("{\"error\":\"not_found\"}"));
    } else {
        http_respond(out, 500, "application/json",
                     "{\"error\":\"internal\"}",
                     strlen("{\"error\":\"internal\"}"));
    }
    sdsfree(reply);
}

/**
 * @brief Route one HTTP request (full buffer available) and append the
 *        response to *out. Returns 1 always (Connection: close).
 */
int http_handle_request(sds *out, const char *buf, size_t len)
{
    int is_get = 0, is_post = 0, is_delete = 0;
    const char *path = NULL;
    size_t path_len = 0;
    const char *sp;
    /* Verb checks: token + space, with CORRECT length guards.
     * (Blueprint bug: "POST " read 5 bytes behind a len>=4 guard.) */
    if (len >= 4 && memcmp(buf, "GET ", 4) == 0)
        is_get = 1;
    else if (len >= 5 && memcmp(buf, "POST ", 5) == 0)
        is_post = 1;
    else if (len >= 7 && memcmp(buf, "DELETE ", 7) == 0)
        is_delete = 1;
    else if (len >= 5 && memcmp(buf, "HEAD ", 5) == 0) {
        http_respond(out, 200, "text/html; charset=utf-8", "", 0);
        return 1;
    } else {
        http_respond(out, 400, "text/plain", "Bad Request",
                     strlen("Bad Request"));
        return 1;
    }

    sp = strchr(buf, ' ');
    if (!sp) {
        http_respond(out, 400, "text/plain", "Bad Request",
                     strlen("Bad Request"));
        return 1;
    }
    path = sp + 1;
    {
        const char *sp2 = strchr(path, ' ');
        if (!sp2) {
            http_respond(out, 400, "text/plain", "Bad Request",
                         strlen("Bad Request"));
            return 1;
        }
        path_len = (size_t)(sp2 - path);
    }
    /* strip query string (remember it for ?q= prefix filtering) */
    {
        const char *query = NULL;
        size_t i;
        for (i = 0; i < path_len; i++) {
            if (path[i] == '?') {
                query = path + i + 1;
                path_len = i;
                break;
            }
        }
        if (is_get && path_len == 9 && memcmp(path, "/api/keys", 9) == 0 &&
            query) {
            const char *q = NULL;
            size_t qlen = 0;
            {
                const char *qp = query;
                const char *qend = buf + len;
                /* find q= value up to '&' or space */
                const char *amp = qp;
                while (amp < qend && *amp != '&' && *amp != ' ' && *amp != '\r')
                    amp++;
                /* locate "q=" by scanning the query span */
                {
                    const char *scan = qp;
                    while (scan + 1 < amp) {
                        if (scan[0] == 'q' && scan[1] == '=') {
                            q = scan + 2;
                            qlen = (size_t)(amp - q);
                            break;
                        }
                        scan++;
                    }
                }
                if (q) {
                    char pbuf[512];
                    size_t pl = qlen < sizeof(pbuf) - 1 ? qlen : sizeof(pbuf) - 1;
                    memcpy(pbuf, q, pl);
                    pl = url_decode(pbuf, pl);
                    api_keys_typed(out, pbuf, pl);
                    return 1;
                }
            }
        }
    }

    if (is_get) {
        if (path_len == 1 && path[0] == '/') {
            /* UI_HTML/UI_HTML_JS/UI_HTML_JS2 are separate literals
             * (ISO C 4095 limit); serve their concatenation as one body. */
            sds page = sdscatlen(sdsempty(), UI_HTML, strlen(UI_HTML));
            page = sdscatlen(page, UI_HTML_JS, strlen(UI_HTML_JS));
            page = sdscatlen(page, UI_HTML_JS1B, strlen(UI_HTML_JS1B));
            page = sdscatlen(page, UI_HTML_JS2, strlen(UI_HTML_JS2));
            http_respond(out, 200, "text/html; charset=utf-8", page,
                         sdslen(page));
            sdsfree(page);
            return 1;
        }
        if (path_len == 10 && memcmp(path, "/api/stats", 10) == 0) {
            api_stats(out);
            return 1;
        }
        if (path_len == 9 && memcmp(path, "/api/keys", 9) == 0) {
            api_keys(out);
            return 1;
        }
        if (path_len > 10 && memcmp(path, "/api/keys/", 10) == 0) {
            char *kbuf = (char *)zmalloc(path_len + 1);
            size_t klen;
            sds key;
            memcpy(kbuf, path + 10, path_len - 10);
            klen = url_decode(kbuf, path_len - 10);
            key = sdsnewlen(kbuf, klen);
            zfree(kbuf);
            api_get_key_typed(out, key);
            sdsfree(key);
            return 1;
        }
        http_respond(out, 404, "application/json",
                     "{\"error\":\"not found\"}",
                     strlen("{\"error\":\"not found\"}"));
        return 1;
    }

    if (is_post) {
        if (path_len == 9 && memcmp(path, "/api/keys", 9) == 0) {
            size_t body_len = 0;
            const char *body = http_body(buf, len, &body_len);
            api_post_typed(out, body, body_len);
            return 1;
        }
        if (path_len > 10 && memcmp(path, "/api/keys/", 10) == 0) {
            char *kbuf = (char *)zmalloc(path_len + 1);
            size_t klen, body_len = 0;
            const char *body = http_body(buf, len, &body_len);
            sds key;
            memcpy(kbuf, path + 10, path_len - 10);
            klen = url_decode(kbuf, path_len - 10);
            key = sdsnewlen(kbuf, klen);
            zfree(kbuf);
            api_post_key(out, key, body, body_len);
            sdsfree(key);
            return 1;
        }
        http_respond(out, 404, "application/json",
                     "{\"error\":\"not found\"}",
                     strlen("{\"error\":\"not found\"}"));
        return 1;
    }

    if (is_delete) {
        if (path_len > 10 && memcmp(path, "/api/keys/", 10) == 0) {
            char *kbuf = (char *)zmalloc(path_len + 1);
            size_t klen;
            sds key;
            memcpy(kbuf, path + 10, path_len - 10);
            klen = url_decode(kbuf, path_len - 10);
            key = sdsnewlen(kbuf, klen);
            zfree(kbuf);
            api_delete_key(out, key);
            sdsfree(key);
            return 1;
        }
        http_respond(out, 404, "application/json",
                     "{\"error\":\"not found\"}",
                     strlen("{\"error\":\"not found\"}"));
        return 1;
    }

    http_respond(out, 405, "text/plain", "Method Not Allowed",
                 strlen("Method Not Allowed"));
    return 1;
}
