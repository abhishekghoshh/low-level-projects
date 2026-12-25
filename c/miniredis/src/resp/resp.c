/*
 * resp.c — RESP2/RESP3 codec (see resp.h).
 *
 * Parsing is total over the buffer: either a full command is present
 * (consumed = its exact byte length) or it is incomplete — partial TCP
 * reads therefore cannot corrupt framing, and pipelining is just
 * "parse again at the remainder". Inline commands (non-'*') are split
 * on whitespace with simple double-quote handling (enough for telnet /
 * nc smoke usage; RESP arrays are the primary path).
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "resp/resp.h"
#include "mem/mem.h"

#define RESP_MAX_ARGC 1024
#define RESP_MAX_BULK (512LL * 1024 * 1024)

/** @brief Free a parsed argv (each element is an sds; NULL slots skipped). */
void resp_argv_free(resp_argv_t *a)
{
    int i;
    if (!a)
        return;
    for (i = 0; i < a->argc; i++) {
        if (a->argv && a->argv[i])
            sdsfree(a->argv[i]);
    }
    if (a->argv)
        zfree(a->argv);
    a->argv = NULL;
    a->argc = 0;
}

/** @brief Drop the first `consumed` bytes from a buffer. */
sds resp_consume(sds buf, size_t consumed)
{
    return sds_drop_head(buf, consumed);
}

/** @brief Find CRLF starting at p; returns length incl CRLF or 0 if absent. */
static size_t find_crlf(const char *p, size_t avail)
{
    size_t i;
    for (i = 0; i + 1 < avail; i++) {
        if (p[i] == '\r' && p[i + 1] == '\n')
            return i + 2;
    }
    return 0;
}

/** @brief Parse a signed decimal (strict digits, optional leading '-'). */
static int parse_long_strict(const char *p, size_t len, long long *out)
{
    long long v = 0;
    size_t i = 0;
    int neg = 0;
    if (len == 0)
        return 0;
    if (p[0] == '-') {
        neg = 1;
        i = 1;
        if (len == 1)
            return 0;
    } else if (p[0] == '+') {
        return 0; /* RESP lengths are unsigned-ish; strict */
    }
    for (; i < len; i++) {
        if (p[i] < '0' || p[i] > '9')
            return 0;
        v = v * 10 + (p[i] - '0');
        if (v > (1LL << 40))
            return 0;
    }
    *out = neg ? -v : v;
    return 1;
}

/**
 * @brief Parse one RESP array command from buf[0..len).
 * @return RESP_OK (argc/argv set, consumed set), RESP_INCOMPLETE, RESP_ERR.
 */
int resp_parse(const char *buf, size_t len, resp_argv_t *out, size_t *consumed)
{
    size_t pos = 0;
    long long argc_ll;
    size_t crlf;
    long long i;

    out->argv = NULL;
    out->argc = 0;
    *consumed = 0;

    if (len == 0)
        return RESP_INCOMPLETE;
    if (buf[0] != '*') {
        /* inline fallback (telnet) */
        return resp_parse_inline(buf, len, out, consumed);
    }
    pos = 1;
    crlf = find_crlf(buf + pos, len - pos);
    if (!crlf)
        return RESP_INCOMPLETE;
    if (!parse_long_strict(buf + pos, crlf - 2, &argc_ll))
        return RESP_ERR;
    if (argc_ll < 0 || argc_ll > RESP_MAX_ARGC)
        return RESP_ERR;
    pos += crlf;

    out->argv = (sds *)zcalloc(sizeof(sds) * (size_t)(argc_ll > 0 ? argc_ll : 1));
    /* argc tracks elements SUCCESSFULLY parsed so far, so the cleanup
     * path (resp_argv_free) never touches uninitialized slots. */
    out->argc = 0;
    for (i = 0; i < argc_ll; i++) {
        long long blen;
        size_t need;
        if (pos >= len) {
            resp_argv_free(out);
            return RESP_INCOMPLETE;
        }
        if (buf[pos] != '$') {
            resp_argv_free(out);
            return RESP_ERR;
        }
        pos++;
        crlf = find_crlf(buf + pos, len - pos);
        if (!crlf) {
            resp_argv_free(out);
            return RESP_INCOMPLETE;
        }
        if (!parse_long_strict(buf + pos, crlf - 2, &blen)) {
            resp_argv_free(out);
            return RESP_ERR;
        }
        pos += crlf;
        if (blen < -1 || blen > RESP_MAX_BULK) {
            resp_argv_free(out);
            return RESP_ERR;
        }
        if (blen == -1) {
            /* null bulk as argument: treat as empty string */
            out->argv[i] = sdsempty();
            out->argc++;
            continue;
        }
        need = (size_t)blen + 2;
        if (len - pos < need) {
            /* trailing CRLF may be split across reads: still incomplete */
            resp_argv_free(out);
            return RESP_INCOMPLETE;
        }
        if (buf[pos + (size_t)blen] != '\r' || buf[pos + (size_t)blen + 1] != '\n') {
            resp_argv_free(out);
            return RESP_ERR;
        }
        out->argv[i] = sdsnewlen(buf + pos, (size_t)blen);
        out->argc++;
        pos += need;
    }
    *consumed = pos;
    return RESP_OK;
}

/**
 * @brief Parse a single-line inline command (telnet convenience).
 *
 * Splits on whitespace; "..." groups (with \" escapes). The line must
 * end with \n (with optional preceding \r) to be complete.
 */
int resp_parse_inline(const char *buf, size_t len, resp_argv_t *out,
                      size_t *consumed)
{
    size_t line_end = 0;
    size_t pos;
    int argc = 0;
    int cap = 8;

    out->argv = NULL;
    out->argc = 0;
    *consumed = 0;
    for (pos = 0; pos < len; pos++) {
        if (buf[pos] == '\n') {
            line_end = pos;
            break;
        }
    }
    if (line_end == 0 && (len == 0 || buf[len - 1] != '\n'))
        return RESP_INCOMPLETE;
    /* tokenize buf[0..line_end) */
    out->argv = (sds *)zmalloc(sizeof(sds) * (size_t)cap);
    pos = 0;
    while (pos < line_end) {
        sds tok;
        while (pos < line_end && isspace((unsigned char)buf[pos]))
            pos++;
        if (pos >= line_end)
            break;
        if (buf[pos] == '"') {
            pos++;
            tok = sdsempty();
            while (pos < line_end && buf[pos] != '"') {
                if (buf[pos] == '\\' && pos + 1 < line_end) {
                    pos++;
                    if (buf[pos] == 'n')
                        tok = sdscatlen(tok, "\n", 1);
                    else if (buf[pos] == 't')
                        tok = sdscatlen(tok, "\t", 1);
                    else if (buf[pos] == 'r')
                        tok = sdscatlen(tok, "\r", 1);
                    else
                        tok = sdscatlen(tok, buf + pos, 1);
                    pos++;
                } else {
                    tok = sdscatlen(tok, buf + pos, 1);
                    pos++;
                }
            }
            if (pos < line_end && buf[pos] == '"')
                pos++;
        } else {
            size_t start = pos;
            while (pos < line_end && !isspace((unsigned char)buf[pos]))
                pos++;
            tok = sdsnewlen(buf + start, pos - start);
        }
        if (argc >= cap) {
            sds *nargv;
            cap *= 2;
            /* grow via zrealloc (accounted) */
            nargv = (sds *)zrealloc(out->argv, sizeof(sds) * (size_t)cap);
            out->argv = nargv;
        }
        out->argv[argc++] = tok;
        if (argc > RESP_MAX_ARGC) {
            resp_argv_free(out);
            return RESP_ERR;
        }
    }
    out->argc = argc;
    *consumed = line_end + 1;
    return RESP_OK;
}

/* ---------------- Serializers ---------------- */

/** @brief Append a RESP simple string (+OK etc.). */
sds resp_simple(sds out, const char *s)
{
    return sdscatfmt(out, "+%s\r\n", s);
}

/** @brief Append a RESP error (-ERR ...). */
sds resp_error(sds out, const char *s)
{
    return sdscatfmt(out, "-%s\r\n", s);
}

/** @brief Append a RESP integer. */
sds resp_integer(sds out, long long v)
{
    return sdscatfmt(out, ":%i\r\n", v);
}

/** @brief Append a RESP bulk string from raw bytes (binary-safe). */
sds resp_bulk(sds out, const char *data, size_t len)
{
    char hdr[64];
    int n = snprintf(hdr, sizeof(hdr), "$%zu\r\n", len);
    out = sdscatlen(out, hdr, (size_t)n);
    if (len)
        out = sdscatlen(out, data, len);
    out = sdscatlen(out, "\r\n", 2);
    return out;
}

/** @brief Append a RESP bulk string from an sds. */
sds resp_bulk_sds(sds out, const sds s)
{
    return resp_bulk(out, s, sdslen(s));
}

/** @brief Append a RESP null bulk string. */
sds resp_null(sds out)
{
    return sdscatlen(out, "$-1\r\n", 5);
}

/** @brief Append a RESP array header (or null array when n < 0). */
sds resp_array_len(sds out, long long n)
{
    if (n < 0)
        return sdscatlen(out, "*-1\r\n", 5);
    return sdscatfmt(out, "*%i\r\n", n);
}

/** @brief Append a RESP3 map header (RESP2 clients: see HELLO handling). */
sds resp_map_len(sds out, long long n)
{
    if (n < 0)
        return sdscatlen(out, "%-1\r\n", 5);
    return sdscatfmt(out, "%%%i\r\n", n);
}

/* ---------------- Compat API: resp_parse_array + resp_buf_t ---------------- */

/**
 * @brief Parse one RESP array of bulk strings from buf[0..len).
 *
 * Delegates to resp_parse() (which is total over the buffer: partial
 * frames return RESP_INCOMPLETE before anything is copied out).
 * On RESP_OK, *out owns zmalloc copies (ptr/len, NUL-terminated) and
 * *consumed is the exact frame length, so the caller can slice a
 * pipelined remainder. Null bulks ($-1) parse as empty strings,
 * matching resp_parse() command semantics.
 */
resp_status_t resp_parse_array(const char *buf, size_t len, resp_cmd_t *out,
                               size_t *consumed)
{
    resp_argv_t parsed;
    int rc;
    long long i;

    if (!out)
        return RESP_STATUS_ERR;
    memset(out, 0, sizeof(*out));
    if (consumed)
        *consumed = 0;
    if (!buf || len == 0)
        return RESP_STATUS_INCOMPLETE;
    rc = resp_parse(buf, len, &parsed, consumed);
    if (rc != RESP_OK)
        return (resp_status_t)rc;
    if (parsed.argc < 0)
        return RESP_STATUS_ERR;
    out->argc = (size_t)parsed.argc;
    if (out->argc == 0) {
        resp_argv_free(&parsed);
        return RESP_STATUS_ERR; /* empty array: not a command */
    }
    out->items = (resp_bulk_t *)zcalloc(sizeof(resp_bulk_t) * out->argc);
    if (!out->items) {
        resp_argv_free(&parsed);
        return RESP_STATUS_ERR;
    }
    for (i = 0; i < parsed.argc; i++) {
        size_t elen = sdslen(parsed.argv[i]);
        char *copy = (char *)zmalloc(elen + 1);
        if (!copy) {
            resp_cmd_free(out);
            resp_argv_free(&parsed);
            return RESP_STATUS_ERR;
        }
        if (elen)
            memcpy(copy, parsed.argv[i], elen);
        copy[elen] = '\0';
        out->items[i].ptr = copy;
        out->items[i].len = elen;
    }
    resp_argv_free(&parsed);
    return RESP_STATUS_OK;
}

/** @brief Free a resp_cmd_t's copies (NULL-safe). */
void resp_cmd_free(resp_cmd_t *cmd)
{
    size_t i;
    if (!cmd || !cmd->items)
        return;
    for (i = 0; i < cmd->argc; i++)
        zfree(cmd->items[i].ptr);
    zfree(cmd->items);
    cmd->items = NULL;
    cmd->argc = 0;
}

static int resp_buf_reserve(resp_buf_t *b, size_t extra)
{
    size_t need, new_cap;
    char *p;
    if (b->len + extra <= b->cap)
        return 0;
    need = b->len + extra;
    new_cap = b->cap ? b->cap : 256;
    while (new_cap < need)
        new_cap *= 2;
    p = (char *)zrealloc(b->data, new_cap);
    if (!p)
        return -1;
    b->data = p;
    b->cap = new_cap;
    return 0;
}

/** @brief Initialize a reply buffer (empty, no allocation yet). */
void resp_buf_init(resp_buf_t *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/** @brief Free a reply buffer's storage (NULL-safe). */
void resp_buf_free(resp_buf_t *b)
{
    zfree(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/** @brief Append raw bytes to a reply buffer. */
int resp_buf_append(resp_buf_t *b, const char *data, size_t len)
{
    if (resp_buf_reserve(b, len) != 0)
        return -1;
    if (len)
        memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static int resp_buf_append_sds(resp_buf_t *b, sds tmp)
{
    int rc = resp_buf_append(b, tmp, sdslen(tmp));
    sdsfree(tmp);
    return rc;
}

/** @brief Append a simple string reply (+OK style). */
int resp_write_simple_string(resp_buf_t *b, const char *s)
{
    return resp_buf_append_sds(b, resp_simple(sdsempty(), s));
}

/** @brief Append an error reply (-ERR ...). */
int resp_write_error(resp_buf_t *b, const char *msg)
{
    return resp_buf_append_sds(b, resp_error(sdsempty(), msg));
}

/** @brief Append an integer reply (:n). */
int resp_write_integer(resp_buf_t *b, long long val)
{
    return resp_buf_append_sds(b, resp_integer(sdsempty(), val));
}

/** @brief Append a bulk string reply (binary-safe). */
int resp_write_bulk(resp_buf_t *b, const char *data, size_t len)
{
    return resp_buf_append_sds(b, resp_bulk(sdsempty(), data, len));
}

/** @brief Append a null bulk reply ($-1). */
int resp_write_null_bulk(resp_buf_t *b)
{
    return resp_buf_append_sds(b, resp_null(sdsempty()));
}

/** @brief Append a RESP3 double (RESP2 clients get a bulk string of the number). */
sds resp_double(sds out, double v)
{
    /* %.17g round-trips doubles; strip to shortest-ish for readability */
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.17g", v);
    if (n <= 0)
        return resp_bulk_sds(out, sdsnew("0"));
    {
        sds s = sdsnewlen(tmp, (size_t)n);
        sds r = resp_bulk(out, s, sdslen(s));
        sdsfree(s);
        return r;
    }
}
