#ifndef JSON_H
#define JSON_H

#include <stdbool.h>
#include <stddef.h>

/** @brief JSON value kinds produced by json_parse(). */
typedef enum {
    JSON_NULL,   /**< `null` literal */
    JSON_BOOL,   /**< `true` / `false` */
    JSON_NUMBER, /**< JSON number, stored as double */
    JSON_STRING, /**< Decoded, NUL-terminated UTF-8 string (e.g. \uXXXX expanded) */
    JSON_ARRAY,  /**< Ordered list of values */
    JSON_OBJECT  /**< Key/value pairs (first duplicate key wins on lookup) */
} json_type_t;

typedef struct json_value json_value_t;

/** @brief One object member: owned key plus owned value subtree. */
typedef struct {
    char *key;              /**< Owned, decoded key string */
    json_value_t *value;    /**< Owned value node */
} json_pair_t;

/**
 * @brief JSON abstract-syntax-tree node.
 *
 * Exactly one union arm is live, selected by `type`. Arrays/objects
 * own growable child storage freed recursively by json_free().
 */
struct json_value {
    json_type_t type; /**< Active union arm */
    union {
        bool boolean;  /**< JSON_BOOL payload */
        double number; /**< JSON_NUMBER payload */
        char *string;  /**< JSON_STRING payload (owned) */
        struct {
            json_value_t **items; /**< Owned growable item array (JSON_ARRAY) */
            size_t count;         /**< Valid entries in `items` */
        } array;
        struct {
            json_pair_t *pairs;   /**< Owned growable pair array (JSON_OBJECT) */
            size_t count;         /**< Valid entries in `pairs` */
        } object;
    } as;
};

/**
 * @brief Parse a complete JSON text into an owned AST.
 *
 * Recursive descent over objects, arrays, strings (standard escapes
 * plus `\uXXXX` with surrogate pairs decoded to UTF-8), numbers
 * (strict JSON grammar), booleans, and null. Trailing non-whitespace
 * is an error. On any failure the partial tree is freed.
 *
 * @param src Input bytes (need not be NUL-terminated).
 * @param len Exact input length @p src..src+len.
 * @return Owned root node (free with json_free), or NULL if invalid.
 */
json_value_t *json_parse(const char *src, size_t len);

/**
 * @brief Recursively free a JSON tree.
 * @param val Tree root; NULL is accepted and ignored.
 */
void json_free(json_value_t *val);

/**
 * @brief Look up an object's member by key (first match wins).
 * @param obj Candidate object node.
 * @param key Exact (case-sensitive) key string.
 * @return Borrowed value node, or NULL if absent/not an object.
 */
const json_value_t *json_object_get(const json_value_t *obj, const char *key);

/**
 * @brief Typed string accessor with fallback.
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON string (may be NULL).
 * @return Borrowed string or @p fallback.
 */
const char *json_get_string(const json_value_t *obj, const char *key, const char *fallback);

/**
 * @brief Typed bool accessor with fallback.
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON bool.
 * @return Bool value or @p fallback.
 */
bool json_get_bool(const json_value_t *obj, const char *key, bool fallback);

/**
 * @brief Typed int accessor with fallback (truncates the double).
 * @param obj Object to query.
 * @param key Member key.
 * @param fallback Returned when absent or not a JSON number.
 * @return (int) number or @p fallback.
 */
int json_get_int(const json_value_t *obj, const char *key, int fallback);

#endif
