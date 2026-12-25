/*
 * test_json.c — Unit tests for src/core/json.c (recursive-descent parser).
 *
 * Covers: objects/arrays/strings/numbers/bools/null, escapes incl.
 * \uXXXX surrogate pairs, invalid inputs, trailing garbage, and the
 * typed accessors with fallbacks. Exits 0 iff every check passes.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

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

/**
 * @brief Entry point: run all JSON checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    /* Scalars */
    json_value_t *v = json_parse("null", 4);
    chk(v && v->type == JSON_NULL, "parse null");
    json_free(v);

    v = json_parse("true", 4);
    chk(v && v->type == JSON_BOOL && v->as.boolean, "parse true");
    json_free(v);

    v = json_parse("-12.5e2", 7);
    chk(v && v->type == JSON_NUMBER && v->as.number == -1250.0, "parse number -12.5e2");
    json_free(v);

    /* Object round-trip with typed accessors + fallbacks */
    const char *obj = "{\"title\":\"hi\",\"done\":true,\"priority\":3,\"x\":null}";
    v = json_parse(obj, strlen(obj));
    chk(v && v->type == JSON_OBJECT, "parse object");
    chk(v && strcmp(json_get_string(v, "title", "?"), "hi") == 0, "get_string title");
    chk(v && json_get_bool(v, "done", false) == true, "get_bool done");
    chk(v && json_get_int(v, "priority", 0) == 3, "get_int priority");
    chk(v && strcmp(json_get_string(v, "missing", "fb"), "fb") == 0, "get_string fallback");
    chk(v && json_get_int(v, "done", 9) == 9, "get_int wrong-type fallback");
    json_free(v);

    /* Escapes + surrogate pair -> UTF-8 (café, 😀) */
    const char *esc = "{\"t\":\"caf\\u00e9 \\ud83d\\ude00 \\\"q\\\" \\n\"}";
    v = json_parse(esc, strlen(esc));
    const char *got = v ? json_get_string(v, "t", NULL) : NULL;
    chk(got && strcmp(got, "café 😀 \"q\" \n") == 0, "escapes + surrogate pair UTF-8");
    json_free(v);

    /* Arrays */
    const char *nested = "[1,2,{\"a\":[]}]";
    v = json_parse(nested, strlen(nested));
    chk(v && v->type == JSON_ARRAY && v->as.array.count == 3, "parse nested array");
    json_free(v);

    v = json_parse("[]", 2);
    chk(v && v->type == JSON_ARRAY && v->as.array.count == 0, "parse empty array");
    json_free(v);

    v = json_parse("{}", 2);
    chk(v && v->type == JSON_OBJECT && v->as.object.count == 0, "parse empty object");
    json_free(v);

    /* Invalid inputs must be rejected (NULL), never crash */
    const char *bad[] = {"", "{", "{\"a\":}", "[1,]", "\"unterminated",
                          "tru", "nul", "-", "{\"a\":01x}", "{'single'}",
                          "\"bad\\xescape\"", "{\"a\":1} trailing"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        json_value_t *b = json_parse(bad[i], strlen(bad[i]));
        chk(b == NULL, "reject invalid JSON");
        json_free(b);
    }

    /* Unterminated string via explicit len (no NUL reliance) */
    chk(json_parse("\"abc", 4) == NULL, "reject unterminated (len-bounded)");

    json_free(NULL); /* must be a safe no-op */

    printf("test_json: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
