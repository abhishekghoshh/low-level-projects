/*
 * test_rest.c — Unit tests for src/core/rest.c (Accept negotiation)
 * and the cache interceptors in src/business/interceptors.c.
 *
 * Covers: q-value weighting, wildcards, specificity/order tie-breaks,
 * q=0 exclusion, absent/garbage headers, MIME mapping, and the cache
 * after-hook: Cache-Control route policy, Last-Modified (IMF-fixdate
 * from the list meta / single-todo body), ETag generation and
 * If-None-Match matching (weak comparison, `*`, lists), If-Modified-
 * Since fallback (precedence, second-resolution, malformed dates),
 * request Cache-Control suppression (no-cache/no-store/max-age=0),
 * only-if-cached → 504 short-circuit, stale-while-revalidate
 * emission, safe-method gating, 304 clearing with preservation.
 * Exits 0 iff every check passes.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "interceptors.h"
#include "rest.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void chk(bool cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/** @brief Forward declaration: defined below main(); called from it. */
static void test_cache_after(void);

/**
 * @brief Entry point: run all negotiation checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    /* Absent / empty / garbage -> JSON default */
    chk(rest_negotiate_accept(NULL) == REST_MEDIA_JSON, "absent Accept -> JSON");
    chk(rest_negotiate_accept("") == REST_MEDIA_JSON, "empty Accept -> JSON");
    chk(rest_negotiate_accept("garbage") == REST_MEDIA_JSON, "unparseable -> JSON");

    /* Exact types */
    chk(rest_negotiate_accept("application/json") == REST_MEDIA_JSON, "exact json");
    chk(rest_negotiate_accept("text/plain") == REST_MEDIA_TEXT_PLAIN, "exact plain");
    chk(rest_negotiate_accept("TEXT/PLAIN") == REST_MEDIA_TEXT_PLAIN, "case-insensitive");
    chk(rest_negotiate_accept("application/xml") == REST_MEDIA_UNSUPPORTED, "xml unsupported");

    /* Wildcards */
    chk(rest_negotiate_accept("*/*") == REST_MEDIA_JSON, "*/* -> JSON");
    chk(rest_negotiate_accept("application/*") == REST_MEDIA_JSON, "application/* -> JSON");
    chk(rest_negotiate_accept("text/*") == REST_MEDIA_TEXT_PLAIN, "text/* -> plain");

    /* q-value weighting */
    chk(rest_negotiate_accept("application/json;q=0.4, text/plain;q=0.9")
            == REST_MEDIA_TEXT_PLAIN, "higher q wins (plain)");
    chk(rest_negotiate_accept("application/json;q=0.9, text/plain;q=0.4")
            == REST_MEDIA_JSON, "higher q wins (json)");
    chk(rest_negotiate_accept("text/html, application/json;q=0.5")
            == REST_MEDIA_UNSUPPORTED, "html q=1 beats json q=0.5 -> unsupported");

    /* q=0 exclusion */
    chk(rest_negotiate_accept("application/json;q=0") == REST_MEDIA_UNSUPPORTED,
        "sole q=0 -> unsupported");
    chk(rest_negotiate_accept("application/json;q=0, text/plain;q=0.1")
            == REST_MEDIA_TEXT_PLAIN, "q=0 skipped, plain wins");

    /* Tie-breaks: specificity, then order */
    chk(rest_negotiate_accept("*/*, text/plain") == REST_MEDIA_TEXT_PLAIN,
        "equal q: exact beats wildcard");
    chk(rest_negotiate_accept("text/plain, application/json") == REST_MEDIA_TEXT_PLAIN,
        "equal q+spec: earlier order wins");

    /* Whitespace / params tolerance */
    chk(rest_negotiate_accept("  text/plain ; q=0.8 , application/json;q=0.1 ")
            == REST_MEDIA_TEXT_PLAIN, "spaces tolerated");

    /* MIME mapping */
    chk(strcmp(rest_media_mime(REST_MEDIA_JSON), "application/json; charset=utf-8") == 0,
        "mime json");
    chk(strcmp(rest_media_mime(REST_MEDIA_TEXT_PLAIN), "text/plain; charset=utf-8") == 0,
        "mime plain");
    chk(strcmp(rest_media_mime(REST_MEDIA_UNSUPPORTED), "application/json; charset=utf-8") == 0,
        "mime unsupported defaults to JSON");

    test_cache_after();

    printf("test_rest: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/** @brief Read a response header by name ("" when absent). */
static const char *resp_header(const http_response_t *res, const char *name) {
    for (size_t i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->headers[i].key, name) == 0) return res->headers[i].value;
    }
    return "";
}

/**
 * @brief Drive cache_before + cache_after over a synthetic response.
 *
 * Mirrors dispatch: cache_before allocates the attrs[1] meta (and,
 * for /api/todos, reads the DB — SQLite is uninitialized in this
 * binary, so db_todo_max_timestamp() safely returns 0 and meta
 * stays empty). Tests that need a list Last-Modified pass mc_lm > 0
 * to seed the meta after cache_before runs, before cache_after —
 * the field offsets mirror cache_meta_t in interceptors.c
 * ({ int64_t; bool; } — no padding between them on any ABI here).
 *
 * @param method HTTP method ("GET"/"POST"/...).
 * @param path Request path (drives Cache-Control/Last-Modified policy).
 * @param inm If-None-Match request header (NULL = absent; "" = present-but-empty).
 * @param ims If-Modified-Since request header (NULL = absent).
 * @param req_cc Request Cache-Control header (NULL = absent).
 * @param status Response status to pre-set (before the after-hook).
 * @param body Response body (copied; Content-Type json).
 * @param mc_lm When > 0, seed the attrs[1] meta as if the list
 *        snapshot returned this max timestamp.
 * @param[out] res Receives the post-hook response (caller frees).
 */
static void run_cache_after(const char *method, const char *path, const char *inm,
                            const char *ims, const char *req_cc,
                            int status, const char *body, int64_t mc_lm,
                            http_response_t *res) {
    http_request_t req;
    http_kv_t kv[3] = {0};
    http_request_init(&req);
    snprintf(req.method, sizeof(req.method), "%s", method);
    snprintf(req.path, sizeof(req.path), "%s", path);
    size_t hc = 0;
    if (inm) {
        kv[hc].key = strdup("If-None-Match");
        kv[hc].value = strdup(inm);
        req.headers[hc] = kv[hc];
        hc++;
    }
    if (ims) {
        kv[hc].key = strdup("If-Modified-Since");
        kv[hc].value = strdup(ims);
        req.headers[hc] = kv[hc];
        hc++;
    }
    if (req_cc) {
        kv[hc].key = strdup("Cache-Control");
        kv[hc].value = strdup(req_cc);
        req.headers[hc] = kv[hc];
        hc++;
    }
    req.header_count = hc;

    rest_context_t ctx = {0};
    ctx.http = &req;

    http_response_init(res);
    http_response_set_status(res, status, "OK");
    http_response_set_body(res, "application/json; charset=utf-8", body, strlen(body));
    http_response_set_header(res, "Vary", "Accept");

    cache_before(&ctx, res, NULL);
    if (mc_lm > 0 && ctx.attrs[1]) {
        /* cache_meta_t layout mirror (interceptors.c private):
         * { int64_t last_modified; bool has_last_modified; } */
        int64_t *lm_field = (int64_t *)ctx.attrs[1];
        bool *has_field = (bool *)((char *)ctx.attrs[1] + sizeof(int64_t));
        *lm_field = mc_lm;
        *has_field = true;
    }
    cache_after(&ctx, res, NULL);

    /* http_request_free owns the strdup'd header strings (kv aliases
     * req.headers[0]); no separate frees here. cache_after freed meta. */
    http_request_free(&req);
}

/**
 * @brief Cache checks: Cache-Control route policy, Last-Modified
 * sources (list meta / single body / absent), ETag emission and
 * determinism, If-None-Match matching (weak/strong/list/wildcard),
 * 304 clearing with header preservation, and the gates.
 */
static void test_cache_after(void) {
    http_response_t res;
    char etag[96];
    const char *cc;
    const char *lm;

    /* --- List: public,max-age=0 + Last-Modified from seeded meta --- */
    run_cache_after("GET", "/api/todos", NULL, NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
    cc = resp_header(&res, "Cache-Control");
    lm = resp_header(&res, "Last-Modified");
    snprintf(etag, sizeof(etag), "%s", resp_header(&res, "ETag"));
    chk(res.status_code == 200, "cache list: no If-None-Match -> stays 200");
    chk(strcmp(cc, "public, max-age=0, must-revalidate, stale-while-revalidate=30") == 0,
        "cache list: Cache-Control public/0 + SWR=30");
    chk(strcmp(lm, "Wed, 21 Oct 2015 07:28:00 GMT") == 0, "cache list: Last-Modified IMF-fixdate from meta");
    chk(strncmp(etag, "W/\"", 3) == 0 && strlen(etag) == 20 && etag[19] == '"',
        "cache list: weak W/\"<16 hex>\" emitted");
    chk(strcmp(resp_header(&res, "X-Cache"), "MISS") == 0, "cache list: X-Cache MISS (stored)");
    chk(res.body_len > 0, "cache list: body untouched without a match");
    http_response_free(&res);

    /* Determinism: identical inputs -> identical validator */
    {
        char etag2[96];
        run_cache_after("GET", "/api/todos", NULL, NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
        snprintf(etag2, sizeof(etag2), "%s", resp_header(&res, "ETag"));
        chk(strcmp(etag, etag2) == 0, "cache: deterministic for identical inputs");
        http_response_free(&res);
    }

    /* Variant sensitivity: body change -> validator change */
    {
        char etag2[96];
        run_cache_after("GET", "/api/todos", NULL, NULL, NULL, 200, "{\"items\":[1]}", 1445412480, &res);
        snprintf(etag2, sizeof(etag2), "%s", resp_header(&res, "ETag"));
        chk(strcmp(etag, etag2) != 0, "cache: body change changes validator");
        http_response_free(&res);
    }

    /* Last-Modified sensitivity: same body, newer meta -> new tag */
    {
        char etag3[96];
        run_cache_after("GET", "/api/todos", NULL, NULL, NULL, 200, "{\"items\":[]}", 1445412481, &res);
        snprintf(etag3, sizeof(etag3), "%s", resp_header(&res, "ETag"));
        chk(strcmp(etag, etag3) != 0, "cache: Last-Modified change changes validator");
        http_response_free(&res);
    }

    /* --- 304: exact tag -> cleared body, headers preserved --- */
    run_cache_after("GET", "/api/todos", etag, NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "cache: exact weak tag -> 304");
    chk(res.body_len == 0 && res.body == NULL, "cache: 304 clears body");
    chk(strcmp(resp_header(&res, "ETag"), etag) == 0, "cache: 304 preserves ETag");
    chk(strcmp(resp_header(&res, "Last-Modified"), "Wed, 21 Oct 2015 07:28:00 GMT") == 0,
        "cache: 304 preserves Last-Modified");
    chk(strcmp(resp_header(&res, "Cache-Control"),
               "public, max-age=0, must-revalidate, stale-while-revalidate=30") == 0,
        "cache: 304 preserves Cache-Control (incl. SWR)");
    chk(strcmp(resp_header(&res, "Vary"), "Accept") == 0, "cache: 304 preserves Vary");
    http_response_free(&res);

    /* Weak comparison: strong form of the same tag still matches.
     * etag is W/"<16hex>" (20 chars); the quoted core is [3,19). */
    {
        char strong[96];
        size_t core_len = strlen(etag) - 4; /* strip W/" and trailing " */
        strong[0] = '"';
        memcpy(strong + 1, etag + 3, core_len);
        strong[1 + core_len] = '"';
        strong[2 + core_len] = '\0';
        run_cache_after("GET", "/api/todos", strong, NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
        chk(res.status_code == 304, "cache: strong-form If-None-Match -> 304");
        http_response_free(&res);
    }

    /* List token and wildcard */
    {
        char listval[256];
        snprintf(listval, sizeof(listval), "\"deadbeef\", %s", etag);
        run_cache_after("GET", "/api/todos", listval, NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
        chk(res.status_code == 304, "cache: matching token inside list -> 304");
        http_response_free(&res);
        run_cache_after("GET", "/api/todos", "\"deadbeef\", W/\"cafe\"", NULL, NULL, 200,
                        "{\"items\":[]}", 1445412480, &res);
        chk(res.status_code == 200, "cache: non-matching list -> 200");
        http_response_free(&res);
        run_cache_after("GET", "/api/todos", "*", NULL, NULL, 200, "{\"items\":[]}", 1445412480, &res);
        chk(res.status_code == 304, "cache: wildcard * -> 304 (GET/HEAD only)");
        http_response_free(&res);
    }

    /* --- Single todo: private,max-age=5 + Last-Modified from body --- */
    run_cache_after("GET", "/api/todos/1", NULL, NULL, NULL, 200,
                    "{\"id\":1,\"last_modified_timestamp\":1445412480}", 0, &res);
    chk(strcmp(resp_header(&res, "Cache-Control"),
               "private, max-age=5, must-revalidate, stale-while-revalidate=15") == 0,
        "cache single: Cache-Control private/5 + SWR=15");
    chk(strcmp(resp_header(&res, "Last-Modified"), "Wed, 21 Oct 2015 07:28:00 GMT") == 0,
        "cache single: Last-Modified from body field");
    chk(strcmp(resp_header(&res, "ETag"), "W/\"1d5e7e2a54b644ea\"") == 0,
        "cache single: FNV-1a KAT (body+ct+vary+lm) matches");
    http_response_free(&res);

    /* Single todo without a parseable body timestamp → no Last-Modified */
    run_cache_after("GET", "/api/todos/1", NULL, NULL, NULL, 200, "{\"id\":1}", 0, &res);
    chk(strcmp(resp_header(&res, "Last-Modified"), "") == 0,
        "cache single: no timestamp in body -> no Last-Modified");
    http_response_free(&res);

    /* --- Other /api/ safe read: no-cache --- */
    run_cache_after("GET", "/api/reports", NULL, NULL, NULL, 200, "{}", 0, &res);
    chk(strcmp(resp_header(&res, "Cache-Control"), "no-cache") == 0,
        "cache other-api: Cache-Control no-cache");
    http_response_free(&res);

    /* --- Mutation: no-store, no ETag, no 304 even with * --- */
    run_cache_after("POST", "/api/todos", "*", NULL, NULL, 200, "{}", 0, &res);
    chk(res.status_code == 200, "cache mutation: POST untouched even with *");
    chk(strcmp(resp_header(&res, "Cache-Control"), "no-store") == 0,
        "cache mutation: Cache-Control no-store");
    chk(strcmp(resp_header(&res, "ETag"), "") == 0, "cache mutation: no ETag emitted");
    http_response_free(&res);

    /* --- Safe-read error: no-store, no ETag --- */
    run_cache_after("GET", "/api/todos/999", "*", NULL, NULL, 404, "{\"error\":\"x\"}", 0, &res);
    chk(res.status_code == 404, "cache error: 404 untouched even with *");
    chk(strcmp(resp_header(&res, "Cache-Control"), "no-store") == 0,
        "cache error: Cache-Control no-store");
    chk(strcmp(resp_header(&res, "ETag"), "") == 0, "cache error: no ETag emitted");
    http_response_free(&res);

    /* --- Static (non-/api/) 200: public,max-age=3600, no ETag --- */
    run_cache_after("GET", "/", NULL, NULL, NULL, 200, "<html></html>", 0, &res);
    chk(strcmp(resp_header(&res, "Cache-Control"), "public, max-age=3600") == 0,
        "cache static: Cache-Control public/3600");
    chk(strcmp(resp_header(&res, "ETag"), "") == 0, "cache static: no ETag emitted");
    http_response_free(&res);

    /* --- If-Modified-Since fallback (no If-None-Match present) --- */
    /* lm = 1445412480 = "Wed, 21 Oct 2015 07:28:00 GMT" */
    run_cache_after("GET", "/api/todos", NULL, "Wed, 21 Oct 2015 07:28:00 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "ims: ims == lm -> 304");
    chk(res.body_len == 0 && res.body == NULL, "ims: 304 clears body");
    chk(strcmp(resp_header(&res, "Last-Modified"), "Wed, 21 Oct 2015 07:28:00 GMT") == 0,
        "ims: 304 preserves Last-Modified");
    chk(strcmp(resp_header(&res, "ETag"), etag) == 0, "ims: 304 preserves ETag");
    http_response_free(&res);

    run_cache_after("GET", "/api/todos", NULL, "Wed, 21 Oct 2015 07:28:01 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "ims: ims one second after lm -> 304");
    http_response_free(&res);

    run_cache_after("GET", "/api/todos", NULL, "Wed, 21 Oct 2015 07:27:59 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200 && res.body_len > 0, "ims: ims one second before lm -> 200");
    http_response_free(&res);

    run_cache_after("GET", "/api/todos", NULL, "Wed, 31 Dec 2099 23:59:59 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "ims: far-future ims -> 304");
    http_response_free(&res);

    /* Malformed dates are ignored (200), never errors */
    run_cache_after("GET", "/api/todos", NULL, "not-a-date", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: garbage -> ignored (200)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", NULL, "Wed, 21 Xxx 2015 07:28:00 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: bad month -> ignored (200)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", NULL, "Wednesday, 21-Oct-15 07:28:00 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: RFC 850 form -> rejected (200)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", NULL, "Wed, 21 Oct 2015 07:28:00 PST", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: non-GMT/UTC zone -> rejected (200)");
    http_response_free(&res);

    /* Precedence: stale If-None-Match overrides a satisfied IMS */
    run_cache_after("GET", "/api/todos", "\"stale\"", "Wed, 31 Dec 2099 23:59:59 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: stale INM + future IMS -> 200 (INM wins)");
    http_response_free(&res);

    /* Precedence: present-but-empty If-None-Match also wins */
    run_cache_after("GET", "/api/todos", "", "Wed, 31 Dec 2099 23:59:59 GMT", NULL, 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "ims: empty INM + future IMS -> 200 (presence wins)");
    http_response_free(&res);

    /* No Last-Modified (empty table / no meta) → IMS cannot 304 */
    run_cache_after("GET", "/api/reports", NULL, "Wed, 31 Dec 2099 23:59:59 GMT", NULL, 200,
                    "{}", 0, &res);
    chk(res.status_code == 200, "ims: no lm -> 200 even with future IMS");
    http_response_free(&res);

    /* Single todo: IMS against the body-derived timestamp */
    run_cache_after("GET", "/api/todos/1", NULL, "Wed, 21 Oct 2015 07:28:00 GMT", NULL, 200,
                    "{\"id\":1,\"last_modified_timestamp\":1445412480}", 0, &res);
    chk(res.status_code == 304, "ims single: ims == body lm -> 304");
    http_response_free(&res);

    /* --- Request Cache-Control suppression (RFC 9111 §5.2) --- */
    /* Matching INM + no-cache → full 200, validators still emitted */
    run_cache_after("GET", "/api/todos", etag, NULL, "no-cache", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200 && res.body_len > 0, "req-cc: matching INM + no-cache -> 200");
    chk(strcmp(resp_header(&res, "ETag"), etag) == 0, "req-cc: 200 still emits ETag");
    chk(strcmp(resp_header(&res, "Last-Modified"), "Wed, 21 Oct 2015 07:28:00 GMT") == 0,
        "req-cc: 200 still emits Last-Modified");
    http_response_free(&res);

    run_cache_after("GET", "/api/todos", etag, NULL, "no-store", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: matching INM + no-store -> 200");
    http_response_free(&res);

    run_cache_after("GET", "/api/todos", etag, NULL, "max-age=0", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: matching INM + max-age=0 -> 200");
    http_response_free(&res);

    /* max-age=N>0 does NOT block: validators still govern */
    run_cache_after("GET", "/api/todos", etag, NULL, "max-age=60", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "req-cc: matching INM + max-age=60 -> 304");
    http_response_free(&res);

    /* IMS path is gated too */
    run_cache_after("GET", "/api/todos", NULL, "Wed, 31 Dec 2099 23:59:59 GMT", "no-cache", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: satisfied IMS + no-cache -> 200");
    http_response_free(&res);

    /* Parser edges: case-insensitive, spacing, quoting, combined */
    run_cache_after("GET", "/api/todos", etag, NULL, "NO-CACHE", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: NO-CACHE upper -> 200");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "max-age = 0", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: 'max-age = 0' spaced -> 200");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "max-age=\"0\"", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: quoted max-age -> 200");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "private, max-age=0", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 200, "req-cc: combined directives -> 200");
    http_response_free(&res);

    /* Malformed max-age values are ignored (304 still allowed) */
    run_cache_after("GET", "/api/todos", etag, NULL, "max-age=-1", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "req-cc: max-age=-1 invalid -> ignored (304)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "max-age=abc", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "req-cc: max-age=abc -> ignored (304)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "must-revalidate", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "req-cc: unrelated directive -> 304");
    http_response_free(&res);

    /* --- only-if-cached → 504 short-circuit (RFC 9111 §5.2.1.7) --- */
    {
        /* Earlier checks stored list entries; clear for a true miss. */
        lru_cache_invalidate_prefix(cache_lru(), "GET:/api/todos");
        lru_cache_invalidate_prefix(cache_lru(), "HEAD:/api/todos");
        http_request_t req;
        http_kv_t kv = {0};
        http_request_init(&req);
        snprintf(req.method, sizeof(req.method), "GET");
        snprintf(req.path, sizeof(req.path), "/api/todos");
        kv.key = strdup("Cache-Control");
        kv.value = strdup("only-if-cached");
        req.headers[0] = kv;
        req.header_count = 1;

        rest_context_t ctx = {0};
        ctx.http = &req;
        http_response_init(&res);
        bool proceed = cache_before(&ctx, &res, NULL);
        chk(!proceed, "oic: cache_before short-circuits (false)");
        chk(res.status_code == 504, "oic: status 504");
        chk(strcmp(resp_header(&res, "Cache-Control"), "no-store") == 0,
            "oic: Cache-Control no-store");
        chk(strcmp(resp_header(&res, "X-Cache"), "MISS") == 0, "oic: X-Cache MISS");
        chk(res.body && strstr(res.body, "only-if-cached") != NULL, "oic: JSON error body");
        /* after-hook still runs (executed links): must preserve 504 */
        cache_after(&ctx, &res, NULL);
        chk(res.status_code == 504, "oic: cache_after preserves 504");
        chk(strcmp(resp_header(&res, "ETag"), "") == 0, "oic: no ETag on 504");
        chk(strcmp(resp_header(&res, "Cache-Control"), "no-store") == 0,
            "oic: Cache-Control stays no-store after after-hook");
        http_response_free(&res);
        http_request_free(&req);
    }

    /* --- only-if-cached HIT: seeded LRU entry served verbatim --- */
    {
        /* Seed the stub cache (test stub below) with a list entry. */
        lru_entry_snapshot_t seed = {0};
        const char *seed_body = "{\"items\":[9]}";
        seed.content_type = "application/json; charset=utf-8";
        seed.cache_control = "public, max-age=0, must-revalidate, stale-while-revalidate=30";
        seed.etag = "W/\"seededtag\"";
        seed.last_modified = "Wed, 21 Oct 2015 07:28:00 GMT";
        seed.vary = "Accept";
        seed.body = (char *)seed_body;
        seed.body_len = strlen(seed_body);
        seed.stored_at = 1445412480;
        seed.max_age_sec = 0;
        seed.swr_sec = 30;
        lru_cache_put(cache_lru(), "GET:/api/todos:0", &seed);

        http_request_t req;
        http_kv_t kv = {0};
        http_request_init(&req);
        snprintf(req.method, sizeof(req.method), "GET");
        snprintf(req.path, sizeof(req.path), "/api/todos");
        kv.key = strdup("Cache-Control");
        kv.value = strdup("only-if-cached");
        req.headers[0] = kv;
        req.header_count = 1;

        rest_context_t ctx = {0};
        ctx.http = &req;
        http_response_init(&res);
        bool proceed = cache_before(&ctx, &res, NULL);
        chk(!proceed, "oic hit: short-circuits (false)");
        chk(res.status_code == 200, "oic hit: status 200");
        chk(strcmp(resp_header(&res, "X-Cache"), "HIT") == 0, "oic hit: X-Cache HIT");
        chk(strcmp(resp_header(&res, "ETag"), "W/\"seededtag\"") == 0, "oic hit: stored ETag");
        chk(strcmp(resp_header(&res, "Last-Modified"), "Wed, 21 Oct 2015 07:28:00 GMT") == 0,
            "oic hit: stored Last-Modified");
        chk(resp_header(&res, "Age")[0] != '\0', "oic hit: Age present");
        chk(res.body && strcmp(res.body, "{\"items\":[9]}") == 0, "oic hit: stored body");
        cache_after(&ctx, &res, NULL);
        chk(res.status_code == 200, "oic hit: cache_after preserves 200");
        chk(strcmp(resp_header(&res, "X-Cache"), "HIT") == 0,
            "oic hit: X-Cache stays HIT after after-hook");
        http_response_free(&res);
        http_request_free(&req);
        lru_cache_invalidate_prefix(cache_lru(), "GET:/api/todos");
    }

    /* only-if-cached on a non-/api/ path is ignored (no short-circuit) */
    {
        http_request_t req;
        http_kv_t kv = {0};
        http_request_init(&req);
        snprintf(req.method, sizeof(req.method), "GET");
        snprintf(req.path, sizeof(req.path), "/");
        kv.key = strdup("Cache-Control");
        kv.value = strdup("only-if-cached");
        req.headers[0] = kv;
        req.header_count = 1;

        rest_context_t ctx = {0};
        ctx.http = &req;
        http_response_init(&res);
        bool proceed = cache_before(&ctx, &res, NULL);
        chk(proceed, "oic static: proceeds (no short-circuit)");
        cache_after(&ctx, &res, NULL);
        http_response_free(&res);
        http_request_free(&req);
    }

    /* max-stale is tracked but inert at an origin: 304 still governs */
    run_cache_after("GET", "/api/todos", etag, NULL, "max-stale=60", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "max-stale: tracked, inert (matching INM -> 304)");
    http_response_free(&res);
    run_cache_after("GET", "/api/todos", etag, NULL, "max-stale", 200,
                    "{\"items\":[]}", 1445412480, &res);
    chk(res.status_code == 304, "max-stale bare: tracked, inert (304)");
    http_response_free(&res);

    /* --- KAT: hello + text/plain + Vary + Last-Modified chain --- */
    {
        http_request_t req;
        http_request_init(&req);
        snprintf(req.method, sizeof(req.method), "GET");
        snprintf(req.path, sizeof(req.path), "/api/todos");
        rest_context_t ctx = {0};
        ctx.http = &req;
        http_response_init(&res);
        http_response_set_status(&res, 200, "OK");
        http_response_set_body(&res, "text/plain; charset=utf-8", "hello", 5);
        http_response_set_header(&res, "Vary", "Accept");
        http_response_set_header(&res, "Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT");
        cache_before(&ctx, &res, NULL);
        cache_after(&ctx, &res, NULL);
        chk(strcmp(resp_header(&res, "ETag"), "W/\"029f2ffe8dbffb63\"") == 0,
            "cache: FNV-1a KAT (hello+ct+vary+lm) matches");
        http_response_free(&res);
        http_request_free(&req);
    }
}
