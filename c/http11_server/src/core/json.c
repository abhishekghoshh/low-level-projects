#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
    bool error;
} parser_t;

/**
 * @brief Skip JSON whitespace (space, tab, CR, LF).
 * @param[in,out] px Parser cursor (advanced past whitespace).
 */
static void skip_ws(parser_t *px) {
    while (px->p < px->end && (*px->p == ' ' || *px->p == '\t' || *px->p == '\r' || *px->p == '\n')) {
        px->p++;
    }
}

/**
 * @brief Parse exactly 4 hex digits (a \uXXXX code unit).
 * @param[in,out] px Parser cursor (advanced by 4 on success).
 * @param[out] out Decoded 16-bit value.
 * @return 0 on success; -1 (error flag set) if short/non-hex.
 */
static int parse_hex4(parser_t *px, unsigned int *out) {
    if (px->end - px->p < 4) { px->error = true; return -1; }
    unsigned int val = 0;
    for (int i = 0; i < 4; i++) {
        char c = px->p[i];
        val <<= 4;
        if (c >= '0' && c <= '9') val |= (unsigned int)(c - '0');
        else if (c >= 'a' && c <= 'f') val |= (unsigned int)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') val |= (unsigned int)(c - 'A' + 10);
        else { px->error = true; return -1; }
    }
    px->p += 4;
    *out = val;
    return 0;
}

/**
 * @brief Append one code point to a growing UTF-8 buffer.
 * @param[in,out] buf Buffer pointer (realloc'd as needed).
 * @param[in,out] len Current length.
 * @param[in,out] cap Current capacity.
 * @param cp Unicode code point (surrogates already combined by caller).
 */
static void append_utf8(char **buf, size_t *len, size_t *cap, unsigned int cp) {
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        tmp[n++] = (char)cp;
    } else if (cp <= 0x7FF) {
        tmp[n++] = (char)(0xC0 | (cp >> 6));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        tmp[n++] = (char)(0xE0 | (cp >> 12));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        tmp[n++] = (char)(0xF0 | (cp >> 18));
        tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    }
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap *= 2;
        char *nb = realloc(*buf, *cap);
        if (!nb) return;
        *buf = nb;
    }
    memcpy(*buf + *len, tmp, n);
    *len += n;
    (*buf)[*len] = '\0';
}

/**
 * @brief Parse a `"..."` string with escapes into owned UTF-8 text.
 * @param[in,out] px Parser cursor (starts at the opening quote).
 * @return Owned decoded string, or NULL (error flag set) if malformed.
 */
static char *parse_string_raw(parser_t *px) {
    if (px->p >= px->end || *px->p != '"') { px->error = true; return NULL; }
    px->p++;

    size_t cap = 64, len = 0;
    char *buf = malloc(cap);
    if (!buf) { px->error = true; return NULL; }
    buf[0] = '\0';

    while (px->p < px->end) {
        unsigned char c = (unsigned char)*px->p++;
        if (c == '"') return buf;
        if (c == '\\') {
            if (px->p >= px->end) { px->error = true; break; }
            char esc = *px->p++;
            switch (esc) {
                case '"':  append_utf8(&buf, &len, &cap, '"'); break;
                case '\\': append_utf8(&buf, &len, &cap, '\\'); break;
                case '/':  append_utf8(&buf, &len, &cap, '/'); break;
                case 'b':  append_utf8(&buf, &len, &cap, '\b'); break;
                case 'f':  append_utf8(&buf, &len, &cap, '\f'); break;
                case 'n':  append_utf8(&buf, &len, &cap, '\n'); break;
                case 'r':  append_utf8(&buf, &len, &cap, '\r'); break;
                case 't':  append_utf8(&buf, &len, &cap, '\t'); break;
                case 'u': {
                    unsigned int cp = 0;
                    if (parse_hex4(px, &cp) != 0) { px->error = true; break; }
                    if (cp >= 0xD800 && cp <= 0xDBFF && px->end - px->p >= 2 && px->p[0] == '\\' && px->p[1] == 'u') {
                        px->p += 2;
                        unsigned int low = 0;
                        if (parse_hex4(px, &low) == 0 && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                    }
                    append_utf8(&buf, &len, &cap, cp);
                    break;
                }
                default: px->error = true; break;
            }
            if (px->error) break;
        } else if (c < 0x20) {
            px->error = true;
            break;
        } else {
            append_utf8(&buf, &len, &cap, c);
        }
    }

    free(buf);
    px->error = true;
    return NULL;
}

static json_value_t *parse_value(parser_t *px);

/**
 * @brief Parse a `[...]` array into an owned node (partial tree freed on error).
 * @param[in,out] px Parser cursor (starts at '[').
 * @return Owned array node, or NULL if malformed.
 */
static json_value_t *parse_array(parser_t *px) {
    px->p++; /* '[' */
    skip_ws(px);

    json_value_t *v = calloc(1, sizeof(*v));
    v->type = JSON_ARRAY;

    if (px->p < px->end && *px->p == ']') {
        px->p++;
        return v;
    }

    size_t cap = 8;
    v->as.array.items = malloc(cap * sizeof(json_value_t *));

    for (;;) {
        skip_ws(px);
        json_value_t *item = parse_value(px);
        if (!item || px->error) { json_free(v); return NULL; }

        if (v->as.array.count == cap) {
            cap *= 2;
            v->as.array.items = realloc(v->as.array.items, cap * sizeof(json_value_t *));
        }
        v->as.array.items[v->as.array.count++] = item;

        skip_ws(px);
        if (px->p >= px->end) { json_free(v); return NULL; }
        if (*px->p == ']') { px->p++; return v; }
        if (*px->p != ',') { json_free(v); return NULL; }
        px->p++;
    }
}

/**
 * @brief Parse a `{...}` object into owned key/value pairs (freed on error).
 * @param[in,out] px Parser cursor (starts at '{').
 * @return Owned object node, or NULL if malformed.
 */
static json_value_t *parse_object(parser_t *px) {
    px->p++; /* '{' */
    skip_ws(px);

    json_value_t *v = calloc(1, sizeof(*v));
    v->type = JSON_OBJECT;

    if (px->p < px->end && *px->p == '}') {
        px->p++;
        return v;
    }

    size_t cap = 8;
    v->as.object.pairs = malloc(cap * sizeof(json_pair_t));

    for (;;) {
        skip_ws(px);
        char *key = parse_string_raw(px);
        if (!key || px->error) { json_free(v); return NULL; }

        skip_ws(px);
        if (px->p >= px->end || *px->p != ':') { free(key); json_free(v); return NULL; }
        px->p++;

        skip_ws(px);
        json_value_t *val = parse_value(px);
        if (!val || px->error) { free(key); json_free(v); return NULL; }

        if (v->as.object.count == cap) {
            cap *= 2;
            v->as.object.pairs = realloc(v->as.object.pairs, cap * sizeof(json_pair_t));
        }
        v->as.object.pairs[v->as.object.count].key = key;
        v->as.object.pairs[v->as.object.count].value = val;
        v->as.object.count++;

        skip_ws(px);
        if (px->p >= px->end) { json_free(v); return NULL; }
        if (*px->p == '}') { px->p++; return v; }
        if (*px->p != ',') { json_free(v); return NULL; }
        px->p++;
    }
}

/**
 * @brief Parse a JSON number per the strict grammar, then strtod it.
 * @param[in,out] px Parser cursor (starts at '-' or a digit).
 * @return Owned number node, or NULL if malformed/out of range.
 */
static json_value_t *parse_number(parser_t *px) {
    const char *start = px->p;
    if (*px->p == '-') px->p++;
    if (px->p >= px->end || !isdigit((unsigned char)*px->p)) { px->error = true; return NULL; }
    while (px->p < px->end && isdigit((unsigned char)*px->p)) px->p++;
    if (px->p < px->end && *px->p == '.') {
        px->p++;
        if (px->p >= px->end || !isdigit((unsigned char)*px->p)) { px->error = true; return NULL; }
        while (px->p < px->end && isdigit((unsigned char)*px->p)) px->p++;
    }
    if (px->p < px->end && (*px->p == 'e' || *px->p == 'E')) {
        px->p++;
        if (px->p < px->end && (*px->p == '+' || *px->p == '-')) px->p++;
        if (px->p >= px->end || !isdigit((unsigned char)*px->p)) { px->error = true; return NULL; }
        while (px->p < px->end && isdigit((unsigned char)*px->p)) px->p++;
    }

    size_t n = (size_t)(px->p - start);
    char *tmp = malloc(n + 1);
    memcpy(tmp, start, n);
    tmp[n] = '\0';

    errno = 0;
    char *endptr = NULL;
    double d = strtod(tmp, &endptr);
    free(tmp);
    if (errno != 0 || endptr == tmp) { px->error = true; return NULL; }

    json_value_t *v = calloc(1, sizeof(*v));
    v->type = JSON_NUMBER;
    v->as.number = d;
    return v;
}

/**
 * @brief Parse any JSON value (dispatch: object/array/string/number/literal).
 * @param[in,out] px Parser cursor.
 * @return Owned value node, or NULL (error flag set) if invalid.
 */
static json_value_t *parse_value(parser_t *px) {
    skip_ws(px);
    if (px->p >= px->end) { px->error = true; return NULL; }

    char c = *px->p;
    if (c == '{') return parse_object(px);
    if (c == '[') return parse_array(px);
    if (c == '"') {
        char *s = parse_string_raw(px);
        if (!s) return NULL;
        json_value_t *v = calloc(1, sizeof(*v));
        v->type = JSON_STRING;
        v->as.string = s;
        return v;
    }
    if (c == '-' || isdigit((unsigned char)c)) return parse_number(px);

    if ((size_t)(px->end - px->p) >= 4 && strncmp(px->p, "true", 4) == 0) {
        px->p += 4;
        json_value_t *v = calloc(1, sizeof(*v));
        v->type = JSON_BOOL;
        v->as.boolean = true;
        return v;
    }
    if ((size_t)(px->end - px->p) >= 5 && strncmp(px->p, "false", 5) == 0) {
        px->p += 5;
        json_value_t *v = calloc(1, sizeof(*v));
        v->type = JSON_BOOL;
        v->as.boolean = false;
        return v;
    }
    if ((size_t)(px->end - px->p) >= 4 && strncmp(px->p, "null", 4) == 0) {
        px->p += 4;
        json_value_t *v = calloc(1, sizeof(*v));
        v->type = JSON_NULL;
        return v;
    }

    px->error = true;
    return NULL;
}

/**
 * @brief Parse a complete JSON text into an owned AST.
 * @param src Input bytes (need not be NUL-terminated).
 * @param len Exact input length.
 * @return Owned root node, or NULL if invalid/trailing garbage.
 */
json_value_t *json_parse(const char *src, size_t len) {
    if (!src) return NULL;
    parser_t px = { .p = src, .end = src + len, .error = false };
    json_value_t *root = parse_value(&px);
    skip_ws(&px);
    if (!root || px.error || px.p != px.end) {
        json_free(root);
        return NULL;
    }
    return root;
}

/**
 * @brief Recursively free a JSON tree.
 * @param val Tree root; NULL is accepted and ignored.
 */
void json_free(json_value_t *val) {
    if (!val) return;
    switch (val->type) {
        case JSON_STRING:
            free(val->as.string);
            break;
        case JSON_ARRAY:
            for (size_t i = 0; i < val->as.array.count; i++) json_free(val->as.array.items[i]);
            free(val->as.array.items);
            break;
        case JSON_OBJECT:
            for (size_t i = 0; i < val->as.object.count; i++) {
                free(val->as.object.pairs[i].key);
                json_free(val->as.object.pairs[i].value);
            }
            free(val->as.object.pairs);
            break;
        default:
            break;
    }
    free(val);
}

const json_value_t *json_object_get(const json_value_t *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJECT || !key) return NULL;
    for (size_t i = 0; i < obj->as.object.count; i++) {
        if (strcmp(obj->as.object.pairs[i].key, key) == 0) {
            return obj->as.object.pairs[i].value;
        }
    }
    return NULL;
}

/**
 * @brief Typed string accessor with fallback.
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON string.
 * @return Borrowed string or @p fallback.
 */
const char *json_get_string(const json_value_t *obj, const char *key, const char *fallback) {
    const json_value_t *v = json_object_get(obj, key);
    return (v && v->type == JSON_STRING) ? v->as.string : fallback;
}

/**
 * @brief Typed bool accessor with fallback.
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON bool.
 * @return Bool value or @p fallback.
 */
bool json_get_bool(const json_value_t *obj, const char *key, bool fallback) {
    const json_value_t *v = json_object_get(obj, key);
    return (v && v->type == JSON_BOOL) ? v->as.boolean : fallback;
}

/**
 * @brief Typed int accessor with fallback (truncates the double).
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON number.
 * @return (int) number or @p fallback.
 */
int json_get_int(const json_value_t *obj, const char *key, int fallback) {
    const json_value_t *v = json_object_get(obj, key);
    return (v && v->type == JSON_NUMBER) ? (int)v->as.number : fallback;
}
