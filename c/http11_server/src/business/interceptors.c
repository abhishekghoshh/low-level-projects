#include "interceptors.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

#include "db.h"
#include "json.h"

/**
 * @brief Parsed request `Cache-Control` directives (RFC 9111 §5.2).
 *
 * The directives that gate 304 suppression (`no-cache` / `no-store`
 * flags, `max-age=<delta-seconds>` — has_max_age distinguishes
 * "absent" from max-age=0, which blocks), plus `only-if-cached`
 * (§5.2.1.7, short-circuits to 504 in cache_before) and `max-stale`
 * (parsed/tracked for completeness; an origin has no stored entries
 * to serve stale, so it never changes behavior here). Unknown
 * directives are ignored; malformed numeric values (negative,
 * overflow, non-numeric) leave their has_* flag false.
 */
typedef struct {
    bool no_cache;        /**< true iff `no-cache` directive present */
    bool no_store;        /**< true iff `no-store` directive present */
    bool only_if_cached;  /**< true iff `only-if-cached` present */
    bool has_max_age;     /**< true iff a valid `max-age=<n>` was parsed */
    long max_age;         /**< Parsed max-age seconds (valid iff has_max_age) */
    bool has_max_stale;   /**< true iff `max-stale` present (value optional) */
    long max_stale;       /**< Parsed max-stale seconds (valid iff has_max_stale) */
} req_cache_control_t;

/**
 * @brief Per-request cache metadata (attrs[1], freed by cache_after).
 *
 * `last_modified` is the collection max timestamp snapshotted by
 * cache_before for GET/HEAD `/api/todos`; `has_last_modified` is
 * false when the table is empty (max = 0) or the path is not the
 * list, in which case no Last-Modified header is emitted from meta.
 * `stale_while_revalidate_sec` is the response-directive window
 * (RFC 5861) cache_before assigns per route (30 list / 15 single;
 * 0 elsewhere) for cache_after to emit. `req_cc` holds the parsed
 * request Cache-Control directives used to suppress 304 evaluation
 * (see req_blocks_304) and to short-circuit only-if-cached.
 * `served_from_lru` marks an only-if-cached HIT response so
 * cache_after preserves it verbatim and never re-stores it.
 */
typedef struct {
    int64_t last_modified;    /**< Collection max timestamp (unix seconds) */
    bool has_last_modified;   /**< true iff last_modified > 0 */
    int stale_while_revalidate_sec; /**< RFC 5861 window for this route (0=none) */
    bool served_from_lru;     /**< true iff this response came from the LRU */
    req_cache_control_t req_cc; /**< Parsed request Cache-Control directives */
} cache_meta_t;

/**
 * @brief Logging before-hook: stamp the request start time.
 * @param ctx Request context; start time stored in attrs[0].
 * @param res Unused.
 * @param user_data Unused (NULL).
 * @return Always true (never short-circuits).
 */
bool log_before(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)res; (void)user_data;
    struct timeval *tv = malloc(sizeof(*tv));
    gettimeofday(tv, NULL);
    ctx->attrs[0] = tv;
    return true;
}

/**
 * @brief Logging after-hook: print `[ip] METHOD path -> status (µs)`.
 * @param ctx Request context (start time from attrs[0]).
 * @param res Response carrying the status code.
 * @param user_data Unused (NULL).
 */
void log_after(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    struct timeval *start = ctx->attrs[0];
    long elapsed_us = 0;
    if (start) {
        struct timeval now;
        gettimeofday(&now, NULL);
        elapsed_us = (now.tv_sec - start->tv_sec) * 1000000L + (now.tv_usec - start->tv_usec);
        free(start);
    }
    printf("[%s] %s %s -> %d (%ld us)\n",
           ctx->http->client_ip, ctx->http->method, ctx->http->path,
           res->status_code, elapsed_us);
}

/**
 * @brief Transcode a JSON body to readable plain text.
 *
 * Handles the shapes this app emits: error objects (`error: …`),
 * todo entities (field-per-line), and todo arrays (`count:` + one
 * `- [#id] title …` line per item). Anything else (or unparseable
 * input) is copied verbatim.
 *
 * @param json JSON text to transcode (may be NULL → empty output).
 * @param[out] out Destination buffer.
 * @param cap Capacity of @p out.
 */
static void json_to_plain_text(const char *json, char *out, size_t cap) {
    json_value_t *root = json_parse(json, strlen(json));
    if (!root) {
        snprintf(out, cap, "%s", json ? json : "");
        return;
    }

    if (root->type == JSON_OBJECT) {
        const char *err = json_get_string(root, "error", NULL);
        const json_value_t *items = json_object_get(root, "items");
        if (!err && items && items->type == JSON_ARRAY) {
            const json_value_t *total_v = json_object_get(root, "total");
            size_t used = 0;
            used += (size_t)snprintf(out + used, cap - used, "count: %d\n",
                (total_v && total_v->type == JSON_NUMBER) ? (int)total_v->as.number
                                                         : (int)items->as.array.count);
            for (size_t i = 0; i < items->as.array.count && used + 128 < cap; i++) {
                const json_value_t *item = items->as.array.items[i];
                const json_value_t *id_v = json_object_get(item, "id");
                const json_value_t *prio_v = json_object_get(item, "priority");
                used += (size_t)snprintf(out + used, cap - used,
                    "- [#%d] %s (done=%s, priority=%d)\n",
                    (id_v && id_v->type == JSON_NUMBER) ? (int)id_v->as.number : 0,
                    json_get_string(item, "title", ""),
                    json_get_bool(item, "done", false) ? "true" : "false",
                    (prio_v && prio_v->type == JSON_NUMBER) ? (int)prio_v->as.number : 0);
            }
            json_free(root);
            return;
        }
        const char *title = json_get_string(root, "title", NULL);
        if (err) {
            snprintf(out, cap, "error: %s\n", err);
        } else if (title) {
            const json_value_t *id_v = json_object_get(root, "id");
            const json_value_t *prio_v = json_object_get(root, "priority");
            const json_value_t *due_v = json_object_get(root, "due_at");
            const json_value_t *ts_v = json_object_get(root, "last_modified_timestamp");
            bool done = json_get_bool(root, "done", false);
            const char *desc = json_get_string(root, "description", "");
            long long due = (due_v && due_v->type == JSON_NUMBER) ? (long long)due_v->as.number : 0;
            char due_buf[64];
            if (due > 0) {
                time_t tt = (time_t)due;
                struct tm tmv;
                localtime_r(&tt, &tmv);
                strftime(due_buf, sizeof(due_buf), "%Y-%m-%d %H:%M", &tmv);
            } else {
                snprintf(due_buf, sizeof(due_buf), "N/A");
            }
            snprintf(out, cap,
                "id: %d\ndone: %s\ntitle: %s\ndescription: %s\npriority: %d\ndue_at: %s\nlast_modified_timestamp: %d\n",
                (id_v && id_v->type == JSON_NUMBER) ? (int)id_v->as.number : 0,
                done ? "true" : "false",
                title,
                desc,
                (prio_v && prio_v->type == JSON_NUMBER) ? (int)prio_v->as.number : 0,
                due_buf,
                (ts_v && ts_v->type == JSON_NUMBER) ? (int)ts_v->as.number : 0);
        } else {
            snprintf(out, cap, "%s", json);
        }
    } else if (root->type == JSON_ARRAY) {
        /* Bare array (legacy shape): render as a simple counted list. */
        size_t used = 0;
        used += (size_t)snprintf(out + used, cap - used, "count: %zu\n", root->as.array.count);
        for (size_t i = 0; i < root->as.array.count && used + 128 < cap; i++) {
            const json_value_t *item = root->as.array.items[i];
            const json_value_t *id_v = json_object_get(item, "id");
            const json_value_t *prio_v = json_object_get(item, "priority");
            used += (size_t)snprintf(out + used, cap - used,
                "- [#%d] %s (done=%s, priority=%d)\n",
                (id_v && id_v->type == JSON_NUMBER) ? (int)id_v->as.number : 0,
                json_get_string(item, "title", ""),
                json_get_bool(item, "done", false) ? "true" : "false",
                (prio_v && prio_v->type == JSON_NUMBER) ? (int)prio_v->as.number : 0);
        }
    } else {
        snprintf(out, cap, "%s", json);
    }

    json_free(root);
}

/**
 * @brief Content-negotiation before-hook (/api/ routes only).
 *
 * Negotiates the Accept header into ctx->accept_media. Unsupported
 * types short-circuit with 406 (returns false); otherwise sets
 * `Vary: Accept` and continues.
 *
 * @param ctx Request context (path + Accept header).
 * @param[out] res Receives the 406 response when short-circuiting.
 * @param user_data Unused (NULL).
 * @return true to continue dispatch; false to send the 406.
 */
bool content_negotiation_before(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    if (strncmp(ctx->http->path, "/api/", 5) != 0) {
        ctx->accept_media = REST_MEDIA_JSON;
        return true;
    }

    const char *accept = http_request_header(ctx->http, "Accept");
    rest_media_type_t media = rest_negotiate_accept(accept);
    ctx->accept_media = media;

    if (media == REST_MEDIA_UNSUPPORTED) {
        http_response_set_status(res, 406, "Not Acceptable");
        http_response_set_body(res, "text/plain; charset=utf-8",
                               "406 Not Acceptable: supported types are application/json and text/plain\n",
                               strlen("406 Not Acceptable: supported types are application/json and text/plain\n"));
        return false;
    }

    http_response_set_header(res, "Vary", "Accept");
    return true;
}

/**
 * @brief Content-negotiation after-hook: transcode JSON to plain text.
 *
 * When text/plain was negotiated for an /api/ request, rewrites the
 * JSON body (entities, lists, errors) as readable plain text.
 *
 * @param ctx Request context (accept_media from the before-hook).
 * @param res Response to transcode in place.
 * @param user_data Unused (NULL).
 */
void content_negotiation_after(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    if (strncmp(ctx->http->path, "/api/", 5) != 0) return;
    if (res->status_code == 0 || ctx->accept_media != REST_MEDIA_TEXT_PLAIN) return;

    char plain[8192];
    json_to_plain_text(res->body ? res->body : "{}", plain, sizeof(plain));
    http_response_set_body(res, rest_media_mime(REST_MEDIA_TEXT_PLAIN), plain, strlen(plain));
}

/**
 * @brief Common-headers before-hook: set `X-Framework`.
 * @param ctx Unused.
 * @param[out] res Receives the X-Framework header.
 * @param user_data Unused (NULL).
 * @return Always true.
 */
bool headers_before(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)ctx; (void)user_data;
    http_response_set_header(res, "X-Framework", "FromScratchC-REST/1.0");
    return true;
}

/**
 * @brief Continue an FNV-1a 64-bit hash over a byte range.
 *
 * FNV-1a (xor-then-multiply per byte) is dependency-free, fast, and
 * deterministic across platforms, which is all a weak validator
 * needs: it must be stable for one representation, not secure.
 * @p seed == 0 starts from the FNV offset basis; chaining the result
 * of a previous call as @p seed extends the hash over more input
 * without concatenating buffers (here: body → Content-Type → Vary).
 *
 * @param data Bytes to hash (NULL tolerated when len is 0).
 * @param len Exact byte count to hash.
 * @param seed Previous hash state, or 0 for a fresh hash.
 * @return Updated hash state.
 */
static uint64_t fnv1a_64(const void *data, size_t len, uint64_t seed) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = seed ? seed : 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/**
 * @brief Look up a response header by name (first case-insensitive match).
 *
 * http.h exposes http_request_header() for requests only, so the
 * response table is searched directly (same case-insensitive rule).
 *
 * @param res Response under construction.
 * @param name Header name, e.g. "Content-Type".
 * @return Owned header value (do not free), or NULL if absent.
 */
static const char *find_response_header(const http_response_t *res, const char *name) {
    for (size_t i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->headers[i].key, name) == 0) {
            return res->headers[i].value;
        }
    }
    return NULL;
}

/**
 * @brief Normalize one entity-tag token for weak comparison.
 *
 * Trims surrounding SP/HTAB, drops a leading `W/` weak indicator and
 * the surrounding double quotes, so `W/"abc"`, `"abc"`, `W/ abc`,
 * and `abc` all compare equal — RFC 9110 weak comparison. Output is
 * truncated to @p cap-1 bytes (validators here are 16 hex digits, so
 * truncation can only matter for a foreign token).
 *
 * @param tok Raw token (may contain leading/trailing whitespace).
 * @param[out] buf Destination buffer.
 * @param cap Capacity of @p buf.
 * @return @p buf (normalized, NUL-terminated).
 */
static const char *normalize_etag_token(const char *tok, char *buf, size_t cap) {
    while (*tok == ' ' || *tok == '\t') tok++;
    if (tok[0] == 'W' && tok[1] == '/') tok += 2;
    while (*tok == ' ' || *tok == '\t') tok++;

    size_t len = strlen(tok);
    while (len > 0 && (tok[len - 1] == ' ' || tok[len - 1] == '\t')) len--;
    if (len >= 2 && tok[0] == '"' && tok[len - 1] == '"') {
        tok++;
        len -= 2;
    }
    if (len >= cap) len = cap - 1;
    memcpy(buf, tok, len);
    buf[len] = '\0';
    return buf;
}

/**
 * @brief Test an If-None-Match header against the current validator.
 *
 * Splits the header into a comma-separated entity-tag list (commas
 * inside double quotes do not split), normalizes each token, and
 * matches on the `*` wildcard or weak equality with @p current_etag.
 * For GET/HEAD a match means "not modified since" (304). Note `*`
 * is safe here because cache_after only calls this for GET/HEAD —
 * for state-changing methods `*` would mean "fail if it exists".
 *
 * @param header Raw If-None-Match value, or NULL/empty.
 * @param current_etag Validator about to be sent, e.g. `W/"…"`.
 * @return true iff any list token matches @p current_etag.
 */
static bool if_none_match_matches(const char *header, const char *current_etag) {
    if (!header || !*header) return false;

    char current_norm[128];
    normalize_etag_token(current_etag, current_norm, sizeof(current_norm));

    const char *p = header;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;

        const char *start = p;
        bool in_quotes = false;
        while (*p) {
            if (*p == '"' && (p == start || p[-1] != '\\')) in_quotes = !in_quotes;
            if (*p == ',' && !in_quotes) break;
            p++;
        }

        size_t span = (size_t)(p - start);
        char tok[256];
        if (span >= sizeof(tok)) span = sizeof(tok) - 1;
        memcpy(tok, start, span);
        tok[span] = '\0';

        char norm[128];
        normalize_etag_token(tok, norm, sizeof(norm));
        if (strcmp(norm, "*") == 0 || strcmp(norm, current_norm) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Format unix seconds as an IMF-fixdate (RFC 7231 §7.1.1.1).
 *
 * E.g. `Wed, 21 Oct 2015 07:28:00 GMT` — the only HTTP-date format
 * senders MUST generate (obsolete RFC 850/asctime forms are for
 * parallax-history parsing only). gmtime_r is thread-safe; the
 * fallback uses gmtime with a copy. Non-positive timestamps clamp
 * to the epoch so the output is always a valid date string.
 *
 * @param ts Unix seconds (<= 0 → epoch).
 * @param[out] buf Destination buffer (29 chars + NUL needed).
 * @param cap Capacity of @p buf.
 */
static void format_http_date(int64_t ts, char *buf, size_t cap) {
    time_t t = (time_t)(ts > 0 ? ts : 0);
    struct tm tm_utc;
#if defined(_POSIX_THREAD_SAFE_FUNCTIONS) || defined(__unix__) || defined(__APPLE__)
    gmtime_r(&t, &tm_utc);
#else
    struct tm *tmp = gmtime(&t);
    if (tmp) tm_utc = *tmp;
    else memset(&tm_utc, 0, sizeof(tm_utc));
#endif
    strftime(buf, cap, "%a, %d %b %Y %H:%M:%S GMT", &tm_utc);
}

/**
 * @brief Month index (0-11) for a 3-letter abbreviation, or -1.
 * @param s Abbreviation ("Jan".."Dec", case-sensitive).
 * @return 0-11, or -1 when unrecognized.
 */
static int month_from_abbr(const char *s) {
    static const char *const months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; i++) {
        if (strcmp(s, months[i]) == 0) return i;
    }
    return -1;
}

/**
 * @brief Gregorian leap-year test (for portable_timegm).
 * @param year Full year (e.g. 2026).
 * @return true iff @p year is a leap year.
 */
static bool is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

/**
 * @brief Convert a broken-down UTC time to unix seconds, portably.
 *
 * Manual epoch arithmetic (days since 1970-01-01 + time-of-day)
 * avoids timegm(), which is a BSD/GNU extension absent from strict
 * ISO C23, and avoids mutating TZ (setenv/tzset) in a multithreaded
 * server. Seconds == 60 (leap second) is accepted by the caller and
 * folds into the next minute — harmless at 1-second granularity.
 *
 * @param tm_utc Broken-down UTC time (fields as in struct tm).
 * @return Unix seconds (>= 0), or -1 for pre-1970/invalid input.
 */
static int64_t portable_timegm(const struct tm *tm_utc) {
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int year = tm_utc->tm_year + 1900;
    if (year < 1970 || tm_utc->tm_mon < 0 || tm_utc->tm_mon > 11) return -1;

    int64_t days = 0;
    for (int y = 1970; y < year; y++) {
        days += is_leap_year(y) ? 366 : 365;
    }
    for (int m = 0; m < tm_utc->tm_mon; m++) {
        days += mdays[m];
        if (m == 1 && is_leap_year(year)) days += 1;
    }
    days += (tm_utc->tm_mday - 1);

    return days * 86400LL +
           (int64_t)tm_utc->tm_hour * 3600LL +
           (int64_t)tm_utc->tm_min * 60LL +
           (int64_t)tm_utc->tm_sec;
}

/**
 * @brief Parse an IMF-fixdate into unix seconds.
 *
 * Accepts exactly the sender format this server emits and that
 * RFC 9110 requires recipients to parse: `Sun, 06 Nov 1994 08:49:37
 * GMT` (weekday ignored, trailing `UTC` also accepted). Obsolete
 * RFC 850 / asctime forms are rejected — a malformed
 * If-Modified-Since is ignored (caller proceeds with 200), never
 * an error. %d fields accept single-digit values and skip spaces,
 * so `6 Nov` parses; field ranges are validated.
 *
 * @param hdr Raw header value (may be NULL).
 * @param[out] out_ts Receives unix seconds on success.
 * @return true iff the date parsed and converted cleanly.
 */
static bool parse_http_date(const char *hdr, int64_t *out_ts) {
    if (!hdr || !*hdr || !out_ts) return false;
    while (*hdr == ' ' || *hdr == '\t') hdr++;

    char wkday[8] = {0};
    char mon_str[8] = {0};
    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    char tz[8] = {0};

    int n = sscanf(hdr, "%7[^,], %d %7s %d %d:%d:%d %7s",
                   wkday, &day, mon_str, &year, &hour, &min, &sec, tz);
    if (n != 8) return false;
    if (strcmp(tz, "GMT") != 0 && strcmp(tz, "UTC") != 0) return false;

    int mon = month_from_abbr(mon_str);
    if (mon < 0) return false;
    if (day < 1 || day > 31 || hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) {
        return false;
    }

    struct tm tm_utc = {0};
    tm_utc.tm_year = year - 1900;
    tm_utc.tm_mon  = mon;
    tm_utc.tm_mday = day;
    tm_utc.tm_hour = hour;
    tm_utc.tm_min  = min;
    tm_utc.tm_sec  = sec;

    int64_t ts = portable_timegm(&tm_utc);
    if (ts < 0) return false;
    *out_ts = ts;
    return true;
}

/**
 * @brief Convert a response in place to 304 Not Modified.
 *
 * Frees any owned body and clears framing (body/body_len/chunked)
 * so the sender emits `Content-Length: 0`; ETag, Last-Modified,
 * Cache-Control, and Vary headers already on @p res are preserved.
 * Shared by the If-None-Match and If-Modified-Since paths.
 *
 * @param[in,out] res Response to convert.
 */
static void apply_not_modified(http_response_t *res) {
    http_response_set_status(res, 304, "Not Modified");
    if (res->owns_body) free(res->body);
    res->body = NULL;
    res->body_len = 0;
    res->owns_body = false;
    res->chunked = false;
}

/**
 * @brief True iff @p path is `/api/todos/<one segment>` (the :id route).
 * @param path Decoded request path.
 * @return true for `/api/todos/1`, false for the list/reorder/nested.
 */
static bool is_single_todo_get_path(const char *path) {
    if (strncmp(path, "/api/todos/", 11) != 0) return false;
    const char *id_part = path + 11;
    return *id_part != '\0' && strchr(id_part, '/') == NULL;
}

/**
 * @brief Trim leading/trailing SP/HTAB in place (Cache-Control tokens).
 * @param s Mutable buffer.
 * @return Pointer into @p s at the first non-space character.
 */
static char *trim_cc_token(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
    return s;
}

/**
 * @brief Parse a request `Cache-Control` header into directives.
 *
 * Comma-separated tokens (case-insensitive names), each optionally
 * `name=value` with the value optionally quoted-string. Recognized:
 * `no-cache`, `no-store`, `only-if-cached` flags, plus
 * `max-age=<n>` / `max-stale[=<n>]` (strtol, errno-checked;
 * negative/overflow/non-numeric values ignored; bare `max-stale`
 * sets has_max_stale with max_stale left 0 = "any staleness").
 * Everything else (private, must-revalidate, extensions, …) is
 * skipped. @p out is always fully initialized (zeroed if absent).
 *
 * @param hdr Raw header value (may be NULL).
 * @param[out] out Receives the parsed directives.
 */
static void parse_req_cache_control(const char *hdr, req_cache_control_t *out) {
    memset(out, 0, sizeof(*out));
    if (!hdr || !*hdr) return;

    char *copy = malloc(strlen(hdr) + 1);
    if (!copy) return;
    strcpy(copy, hdr);

    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim_cc_token(tok);
        if (!*t) continue;

        char *eq = strchr(t, '=');
        if (eq) {
            *eq = '\0';
            char *name = trim_cc_token(t);
            char *val = trim_cc_token(eq + 1);
            if (*val == '"') {
                val++;
                size_t vlen = strlen(val);
                if (vlen > 0 && val[vlen - 1] == '"') val[vlen - 1] = '\0';
            }
            if (strcasecmp(name, "max-age") == 0 && *val) {
                char *end = NULL;
                errno = 0;
                long v = strtol(val, &end, 10);
                if (errno == 0 && end != val && v >= 0) {
                    out->has_max_age = true;
                    out->max_age = v;
                }
            } else if (strcasecmp(name, "max-stale") == 0) {
                out->has_max_stale = true;
                if (*val) {
                    char *end = NULL;
                    errno = 0;
                    long v = strtol(val, &end, 10);
                    if (errno == 0 && end != val && v >= 0) {
                        out->max_stale = v;
                    }
                }
            }
        } else {
            if (strcasecmp(t, "no-cache") == 0) out->no_cache = true;
            else if (strcasecmp(t, "no-store") == 0) out->no_store = true;
            else if (strcasecmp(t, "only-if-cached") == 0) out->only_if_cached = true;
            else if (strcasecmp(t, "max-stale") == 0) out->has_max_stale = true;
        }
    }

    free(copy);
}

/**
 * @brief True iff the request directives forbid a 304 answer.
 *
 * `no-cache` / `no-store` demand a fresh origin response, and
 * `max-age=0` refuses any cached age — all three suppress
 * conditional revalidation (full 200, validators still emitted).
 * `max-age=N` (N > 0) does NOT block: conditional requests are
 * governed by their validators, per RFC 9110 §13 / RFC 9111 §5.2.
 *
 * @param cc Parsed request directives (NULL → false).
 * @return true iff 304 evaluation must be skipped.
 */
static bool req_blocks_304(const req_cache_control_t *cc) {
    if (!cc) return false;
    if (cc->no_cache || cc->no_store) return true;
    if (cc->has_max_age && cc->max_age == 0) return true;
    return false;
}

/**
 * @brief The process-wide LRU cache instance (capacity 256).
 *
 * Lives here (not main.c) so LIB_OBJS stays self-contained for the
 * unit tests, which link everything except main.o. main() calls
 * cache_lru_init() before serving and cache_lru_destroy() after
 * drain+join; cache_lru() lazily inits on first use as a safety net
 * for tests that never call main(). Every access goes through the
 * mutex-guarded lru_* API — safe from all client threads.
 */
static lru_cache_t g_lru;
static bool g_lru_ready = false;

/**
 * @brief Initialize the process-wide LRU cache (idempotent).
 * @return 0 on success (or already initialized); else mutex error.
 */
int cache_lru_init(void) {
    if (g_lru_ready) return 0;
    int rc = lru_cache_init(&g_lru, 256);
    if (rc == 0) g_lru_ready = true;
    return rc;
}

/**
 * @brief Destroy the process-wide LRU cache (quiescent only).
 */
void cache_lru_destroy(void) {
    if (!g_lru_ready) return;
    lru_cache_destroy(&g_lru);
    g_lru_ready = false;
}

/**
 * @brief Accessor for the process-wide LRU cache (lazy-init safety net).
 * @return Pointer to the initialized cache.
 */
lru_cache_t *cache_lru(void) {
    if (!g_lru_ready) (void)cache_lru_init();
    return &g_lru;
}

/**
 * @brief NULL-tolerant string duplicate (malloc + memcpy), for refresh.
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
 * @brief Start the SWR refresh pool on the process-wide cache.
 * @return 0 on success; -1 if the pool could not start.
 */
int cache_lru_enable_pool(void) {
    return lru_cache_enable_refresh_pool(cache_lru(), 4, 64, todo_cache_refresh, NULL);
}

/**
 * @brief SWR refresh callback: rebuild a todo snapshot from SQLite.
 *
 * Runs on LRU worker threads. Mirrors the origin exactly: the list
 * body is the paginated envelope build (same filter + envelope
 * format as handle_list_todos) and the single body is todo_to_json,
 * both transcoded for text/plain; the ETag chains body →
 * Content-Type → Vary → Last-Modified just like cache_after, so a
 * refreshed entry validates identically to the origin response.
 * All heap buffers (envelope, transcoded body capped at 8 KiB like
 * negotiation) are freed on every path; @p out_entry is fully
 * owned by the caller (the worker frees it after put).
 *
 * @param key LRU key `METHOD:path:media` (GET/HEAD only).
 * @param[out] out_entry Fresh snapshot on success.
 * @param user_data Unused (NULL).
 * @return true iff a usable snapshot was built.
 */
bool todo_cache_refresh(const char *key, lru_entry_snapshot_t *out_entry, void *user_data) {
    (void)user_data;
    if (!key || !out_entry) return false;

    /* Parse "METHOD:PATH:MEDIA" (path contains no ':' itself). */
    char copy[1200];
    snprintf(copy, sizeof(copy), "%s", key);
    char *colon1 = strchr(copy, ':');
    if (!colon1) return false;
    *colon1 = '\0';
    char *method = copy;
    char *colon2 = strrchr(colon1 + 1, ':');
    if (!colon2) return false;
    *colon2 = '\0';
    char *path = colon1 + 1;
    rest_media_type_t media = (rest_media_type_t)atoi(colon2 + 1);

    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) return false;
    if (media != REST_MEDIA_JSON && media != REST_MEDIA_TEXT_PLAIN) return false;

    char *json_body = NULL;   /* Owned origin JSON (freed below) */
    int64_t lm = 0;
    int max_age = 0;
    int swr = 30;
    const char *cc = NULL;

    if (strcmp(path, "/api/todos") == 0) {
        /* Envelope-faithful: same unfiltered page + envelope format
         * as handle_list_todos (a bare array would never match). */
        todo_filter_t filt = {.search = NULL, .done_filter = -1, .page = 1, .per_page = 0};
        todo_page_t pg = {0};
        if (db_todo_list_page(&filt, &pg) != 0) return false;
        size_t env_cap = strlen(pg.json ? pg.json : "[]") + 128;
        json_body = malloc(env_cap);
        if (!json_body) {
            free(pg.json);
            return false;
        }
        snprintf(json_body, env_cap,
                 "{\"items\":%s,\"total\":%d,\"page\":%d,\"per_page\":%d,\"total_pages\":%d}",
                 pg.json ? pg.json : "[]", pg.total, pg.page, pg.per_page, pg.total_pages);
        free(pg.json);
        lm = db_todo_max_timestamp();
        max_age = 0;
        swr = 30;
        cc = "public, max-age=0, must-revalidate, stale-while-revalidate=30";
    } else if (is_single_todo_get_path(path)) {
        int64_t id = strtoll(path + 11, NULL, 10);
        todo_t t;
        if (db_todo_get(id, &t) != 0) return false;
        json_body = malloc(4096);
        if (!json_body) return false;
        todo_to_json(&t, json_body, 4096);
        lm = t.last_modified_timestamp;
        max_age = 5;
        swr = 15;
        cc = "private, max-age=5, must-revalidate, stale-while-revalidate=15";
    } else {
        return false;
    }

    /* Transcode like negotiation (same 8 KiB cap). */
    char body_buf[8192];
    const char *final_body = json_body;
    if (media == REST_MEDIA_TEXT_PLAIN) {
        json_to_plain_text(json_body, body_buf, sizeof(body_buf));
        final_body = body_buf;
    }

    char lm_hdr[64] = {0};
    if (lm > 0) format_http_date(lm, lm_hdr, sizeof(lm_hdr));

    const char *ct = rest_media_mime(media);
    const char *vary = "Accept";
    uint64_t h = fnv1a_64(final_body, strlen(final_body), 0);
    h = fnv1a_64(ct, strlen(ct), h);
    h = fnv1a_64(vary, strlen(vary), h);
    if (lm_hdr[0]) h = fnv1a_64(lm_hdr, strlen(lm_hdr), h);

    char etag[96];
    snprintf(etag, sizeof(etag), "W/\"%016llx\"", (unsigned long long)h);

    memset(out_entry, 0, sizeof(*out_entry));
    out_entry->content_type  = dup_str(ct);
    out_entry->cache_control = dup_str(cc);
    out_entry->etag          = dup_str(etag);
    out_entry->last_modified = lm_hdr[0] ? dup_str(lm_hdr) : NULL;
    out_entry->vary          = dup_str(vary);
    out_entry->body_len      = strlen(final_body);
    out_entry->body          = malloc(out_entry->body_len + 1);
    if (out_entry->body) {
        memcpy(out_entry->body, final_body, out_entry->body_len + 1);
    }
    out_entry->stored_at   = (int64_t)time(NULL);
    out_entry->max_age_sec = max_age;
    out_entry->swr_sec     = swr;

    free(json_body);
    if (!out_entry->body) {
        lru_cache_snapshot_free(out_entry);
        return false;
    }
    return true;
}

/**
 * @brief Build the LRU key `METHOD:path:media` for a request.
 *
 * The media component is the negotiated representation (ctx->
 * accept_media when negotiation already ran — the cache_after store
 * path — or a fresh rest_negotiate_accept() here, in cache_before,
 * where negotiation has not run yet on an only-if-cached request).
 * Both paths negotiate identically, so keys always agree. HEAD
 * normalizes to GET: this app has no HEAD routes (HEAD /api/todos
 * is a 404), so a HEAD lookup/store must resolve to the GET entry.
 *
 * @param ctx Request context (method, path, accept_media, Accept).
 * @param[out] buf Key destination (truncated safely).
 * @param cap Capacity of @p buf.
 */
static void build_cache_key(const rest_context_t *ctx, char *buf, size_t cap) {
    const char *method = ctx->http->method;
    if (strcmp(method, "HEAD") == 0) method = "GET";
    /* Always negotiate from the raw Accept header: in cache_before
     * negotiation has not run yet (ctx->accept_media is still the
     * dispatch default JSON), and in cache_after it has — both calls
     * must agree, and rest_negotiate_accept is pure/deterministic. */
    rest_media_type_t media =
        rest_negotiate_accept(http_request_header(ctx->http, "Accept"));
    snprintf(buf, cap, "%s:%s:%d", method, ctx->http->path, (int)media);
}

/**
 * @brief True iff @p m is a state-changing method (write invalidation).
 * @param m HTTP method string.
 * @return true for POST/PUT/PATCH/DELETE.
 */
static bool is_mutation_method(const char *m) {
    return strcmp(m, "POST") == 0 || strcmp(m, "PUT") == 0 ||
           strcmp(m, "PATCH") == 0 || strcmp(m, "DELETE") == 0;
}

/**
 * @brief Cache before-hook: capture metadata + request CC + LRU.
 *
 * Parses the request Cache-Control header and, for GET/HEAD todo
 * routes, snapshots the list max timestamp and the route's
 * stale-while-revalidate window (30s list / 15s single).
 *
 * Mutation invalidation: any POST/PUT/PATCH/DELETE on `/api/`
 * drops the `GET:/api/todos*` and `HEAD:/api/todos*` LRU prefixes
 * before dispatch, so a write can never leave stale reads behind.
 *
 * only-if-cached (RFC 9111 §5.2.1.7): an `/api/` request tries the
 * LRU first — a hit short-circuits with the stored 200 (stored
 * headers/body, computed `Age`, `X-Cache: HIT`); a miss
 * short-circuits with 504 Gateway Timeout + `no-store` +
 * `X-Cache: MISS`. cache_after still runs (executed links) and
 * preserves both outcomes verbatim.
 *
 * @param ctx Request context (method + path + Accept); meta in attrs[1].
 * @param[out] res Receives the HIT/504 response when short-circuiting.
 * @param user_data Unused (NULL).
 * @return true to continue dispatch; false to send HIT/504.
 */
bool cache_before(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    cache_meta_t *meta = calloc(1, sizeof(*meta));
    if (!meta) return true;

    const char *req_cc_hdr = http_request_header(ctx->http, "Cache-Control");
    parse_req_cache_control(req_cc_hdr, &meta->req_cc);

    bool is_api = (strncmp(ctx->http->path, "/api/", 5) == 0);
    bool is_safe_read = (strcmp(ctx->http->method, "GET") == 0 ||
                         strcmp(ctx->http->method, "HEAD") == 0);

    if (is_api && is_mutation_method(ctx->http->method)) {
        lru_cache_invalidate_prefix(cache_lru(), "GET:/api/todos");
        lru_cache_invalidate_prefix(cache_lru(), "HEAD:/api/todos");
    }

    if (is_api && meta->req_cc.only_if_cached) {
        char key[1200];
        build_cache_key(ctx, key, sizeof(key));
        lru_entry_snapshot_t snap;
        if (lru_cache_get(cache_lru(), key, &snap)) {
            int64_t now = (int64_t)time(NULL);
            long age = (now > snap.stored_at) ? (long)(now - snap.stored_at) : 0;
            char age_buf[32];
            snprintf(age_buf, sizeof(age_buf), "%ld", age);

            http_response_set_status(res, 200, "OK");
            if (snap.content_type) http_response_set_header(res, "Content-Type", snap.content_type);
            if (snap.cache_control) http_response_set_header(res, "Cache-Control", snap.cache_control);
            if (snap.etag) http_response_set_header(res, "ETag", snap.etag);
            if (snap.last_modified) http_response_set_header(res, "Last-Modified", snap.last_modified);
            if (snap.vary) http_response_set_header(res, "Vary", snap.vary);
            http_response_set_header(res, "Age", age_buf);
            /* SWR (RFC 5861): serve the stale copy now, refresh in
             * the background — only strictly inside (max_age,
             * max_age+swr]; age==0 (or <=max_age) stays a plain HIT,
             * and dedup/full-queue make schedule a safe no-op. */
            const char *x_cache = "HIT";
            if (age > snap.max_age_sec && age <= (long)snap.max_age_sec + snap.swr_sec) {
                if (lru_cache_schedule_refresh(cache_lru(), key)) {
                    x_cache = "STALE-REVALIDATING";
                }
            }
            http_response_set_header(res, "X-Cache", x_cache);
            http_response_set_body(res, snap.content_type, snap.body ? snap.body : "", snap.body_len);
            lru_cache_snapshot_free(&snap);
            meta->served_from_lru = true;
            ctx->attrs[1] = meta;
            return false;
        }

        http_response_set_header(res, "Cache-Control", "no-store");
        http_response_set_header(res, "X-Cache", "MISS");
        http_response_set_json(res, 504,
            "{\"error\":\"Gateway Timeout: only-if-cached miss\"}");
        http_response_set_status(res, 504, "Gateway Timeout");
        ctx->attrs[1] = meta;
        return false;
    }

    if (is_safe_read && strcmp(ctx->http->path, "/api/todos") == 0) {
        meta->last_modified = db_todo_max_timestamp();
        meta->has_last_modified = meta->last_modified > 0;
        meta->stale_while_revalidate_sec = 30;
    } else if (is_safe_read && is_single_todo_get_path(ctx->http->path)) {
        meta->stale_while_revalidate_sec = 15;
    }
    ctx->attrs[1] = meta;
    return true;
}

/**
 * @brief Cache after-hook: Cache-Control, Last-Modified, ETag → 304.
 *
 * Registration order in main.c places this BEFORE
 * content-negotiation, so this after-hook runs AFTER negotiation's
 * after-hook (afters run in reverse order): the ETag therefore
 * hashes the final negotiated representation (JSON or transcoded
 * text/plain, keyed by its Content-Type), and a validator captured
 * under one Accept variant does not validate the other. Vary and
 * Last-Modified are folded into the hash too, so the validator
 * tracks the variant dimension, not just the bytes.
 *
 * Ownership: frees the attrs[1] cache_meta_t on EVERY path
 * (cache_before allocated it; short-circuits still run executed
 * afters, so this hook always gets its chance). NULL meta (best-
 * effort when cache_before's calloc failed, or in unit tests that
 * call cache_after directly without cache_before) is tolerated.
 *
 * Precondition evaluation (RFC 9110 §13): request Cache-Control
 * directives parsed by cache_before gate everything — `no-cache`,
 * `no-store`, or `max-age=0` suppress 304 entirely (full 200,
 * validators still emitted). Otherwise If-None-Match takes
 * precedence — when present (even non-matching) If-Modified-Since
 * is ignored entirely. Only absent If-None-Match falls back to the
 * date check: parseable IMS with `lm <= ims` (1-second resolution,
 * matching SQLite storage) → 304; malformed IMS is ignored (200).
 * `only-if-cached` short-circuits in cache_before (HIT preserved
 * verbatim below; MISS 504 preserved by the status!=200 branch).
 * Todo 200s carry RFC 5861 `stale-while-revalidate` (30s list /
 * 15s single, from the meta) and are stored in the LRU (unless
 * request `no-store`) tagged `X-Cache: MISS`; request `max-stale`
 * is parsed/tracked but inert (lookup never expires by age).
 *
 * @param ctx Request context (method, path, attrs[1] meta, conditionals).
 * @param[in,out] res Response to tag / convert to 304 in place.
 * @param user_data Unused (NULL).
 */
void cache_after(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    cache_meta_t *meta = (cache_meta_t *)ctx->attrs[1];

    /* only-if-cached HIT: cache_before already built the full 200
     * from the snapshot (Age/X-Cache included). Preserve verbatim:
     * re-tagging would clobber Cache-Control, and re-storing would
     * reset stored_at (Age would never advance). */
    if (meta && meta->served_from_lru) {
        free(meta);
        return;
    }

    bool is_safe_read = (strcmp(ctx->http->method, "GET") == 0 ||
                         strcmp(ctx->http->method, "HEAD") == 0);
    bool is_api = (strncmp(ctx->http->path, "/api/", 5) == 0);

    if (!is_api) {
        if (is_safe_read && res->status_code == 200) {
            http_response_set_header(res, "Cache-Control", "public, max-age=3600");
        }
        free(meta);
        return;
    }

    if (!is_safe_read) {
        http_response_set_header(res, "Cache-Control", "no-store");
        free(meta);
        return;
    }

    if (res->status_code != 200) {
        if (res->status_code >= 400) {
            http_response_set_header(res, "Cache-Control", "no-store");
        }
        free(meta);
        return;
    }

    /* 504 from the only-if-cached short-circuit already returned
     * above (status != 200); this guard keeps that contract explicit
     * if the 504 ever reaches the 200 path. */
    if (res->status_code == 504) {
        free(meta);
        return;
    }

    char cc_buf[160];
    if (strcmp(ctx->http->path, "/api/todos") == 0) {
        int swr = meta ? meta->stale_while_revalidate_sec : 30;
        snprintf(cc_buf, sizeof(cc_buf),
                 "public, max-age=0, must-revalidate, stale-while-revalidate=%d", swr);
        http_response_set_header(res, "Cache-Control", cc_buf);
    } else if (is_single_todo_get_path(ctx->http->path)) {
        int swr = meta ? meta->stale_while_revalidate_sec : 15;
        snprintf(cc_buf, sizeof(cc_buf),
                 "private, max-age=5, must-revalidate, stale-while-revalidate=%d", swr);
        http_response_set_header(res, "Cache-Control", cc_buf);
    } else {
        http_response_set_header(res, "Cache-Control", "no-cache");
    }

    int64_t lm = 0;
    if (meta && meta->has_last_modified) {
        lm = meta->last_modified;
    } else if (is_single_todo_get_path(ctx->http->path) && res->body && res->body_len > 0) {
        /* Single-item Last-Modified comes from the entity itself.
         * The body here is post-negotiation: JSON still carries the
         * numeric field; text/plain carries it as a line, which
         * json_parse rejects (returns NULL) → no header. */
        json_value_t *root = json_parse(res->body, res->body_len);
        if (root && root->type == JSON_OBJECT) {
            const json_value_t *ts_v = json_object_get(root, "last_modified_timestamp");
            if (ts_v && ts_v->type == JSON_NUMBER) {
                lm = (int64_t)ts_v->as.number;
            }
        }
        json_free(root);
    }

    if (lm > 0) {
        char date_buf[64];
        format_http_date(lm, date_buf, sizeof(date_buf));
        http_response_set_header(res, "Last-Modified", date_buf);
    }

    uint64_t h = fnv1a_64(res->body ? res->body : "", res->body_len, 0);
    const char *ct = find_response_header(res, "Content-Type");
    const char *vary = find_response_header(res, "Vary");
    const char *last_mod = find_response_header(res, "Last-Modified");
    if (ct)       h = fnv1a_64(ct, strlen(ct), h);
    if (vary)     h = fnv1a_64(vary, strlen(vary), h);
    if (last_mod) h = fnv1a_64(last_mod, strlen(last_mod), h);

    char etag[96];
    snprintf(etag, sizeof(etag), "W/\"%016llx\"", (unsigned long long)h);
    http_response_set_header(res, "ETag", etag);

    const req_cache_control_t *req_cc = meta ? &meta->req_cc : NULL;

    /* Store cacheable todo 200s (final negotiated body, this thread's
     * response object — borrowed pointers are deep-copied by put).
     * Skipped for request no-store and served-from-LRU (handled
     * above). Stored BEFORE any 304 conversion so the snapshot holds
     * the full 200 body/validators; X-Cache: MISS marks origin-served. */
    if ((!meta || !meta->served_from_lru) && (!req_cc || !req_cc->no_store) &&
        (strcmp(ctx->http->path, "/api/todos") == 0 || is_single_todo_get_path(ctx->http->path))) {
        char key[1200];
        build_cache_key(ctx, key, sizeof(key));
        lru_entry_snapshot_t snap = {
            .content_type  = (char *)find_response_header(res, "Content-Type"),
            .cache_control = (char *)find_response_header(res, "Cache-Control"),
            .etag          = etag,
            .last_modified = (char *)find_response_header(res, "Last-Modified"),
            .vary          = (char *)find_response_header(res, "Vary"),
            .body          = res->body,
            .body_len      = res->body_len,
            .stored_at     = (int64_t)time(NULL),
            .max_age_sec   = strcmp(ctx->http->path, "/api/todos") == 0 ? 0 : 5,
            .swr_sec       = meta ? meta->stale_while_revalidate_sec : 30
        };
        lru_cache_put(cache_lru(), key, &snap);
        http_response_set_header(res, "X-Cache", "MISS");
    }

    bool is_304 = false;

    if (!req_blocks_304(req_cc)) {
        const char *inm = http_request_header(ctx->http, "If-None-Match");
        if (inm) {
            /* If-None-Match present (even empty/non-matching): IMS ignored. */
            is_304 = if_none_match_matches(inm, etag);
        } else if (lm > 0) {
            const char *ims = http_request_header(ctx->http, "If-Modified-Since");
            int64_t ims_ts = 0;
            if (parse_http_date(ims, &ims_ts) && lm <= ims_ts) {
                is_304 = true;
            }
        }
    }

    if (is_304) {
        apply_not_modified(res);
    }

    free(meta);
}
