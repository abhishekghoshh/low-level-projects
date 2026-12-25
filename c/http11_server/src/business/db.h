#ifndef DB_H
#define DB_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/**
 * @brief One todo row (mirrors the `todos` SQLite table).
 *
 * Text fields are fixed-size and NUL-terminated; setters truncate
 * longer input rather than overflowing.
 */
typedef struct {
    int64_t id;                          /**< AUTOINCREMENT primary key */
    bool done;                           /**< Completion flag (0/1 in DB) */
    char title[256];                     /**< Short title (required) */
    char description[1024];              /**< Optional long-form notes, "" default */
    int priority;                        /**< 1=Low, 2=Medium, 3=High */
    int64_t due_at;                      /**< Optional due unix seconds; 0 = N/A (no due time) */
    int64_t sort_order;                  /**< Manual UI rank within its done-group; -1 = unranked */
    int64_t last_modified_timestamp;     /**< Unix seconds (time(NULL) at write) */
} todo_t;

/**
 * @brief Filters for db_todo_list_page().
 *
 * - `search`: NULL/"" matches all; else case-insensitive substring
 *   match on title OR description (SQL LIKE).
 * - `done_filter`: -1 = all, 0 = open only, 1 = completed only.
 * - `page` is 1-based; `per_page <= 0` means "return all matches".
 */
typedef struct {
    const char *search;
    int done_filter;
    int page;
    int per_page;
} todo_filter_t;

/**
 * @brief One page of list results plus pagination metadata.
 */
typedef struct {
    char *json;      /**< Owned JSON array for this page (caller frees) */
    int total;       /**< Total rows matching the filter (all pages) */
    int page;        /**< Normalized 1-based page returned */
    int per_page;    /**< Normalized page size (0 = all) */
    int total_pages; /**< ceil(total/per_page), or 1 when per_page is 0 */
} todo_page_t;

/**
 * @brief Open (creating if needed) the SQLite store and ensure the schema.
 * @param path Database file path, e.g. "todos.db" (or ":memory:").
 * @return 0 on success; -1 on open/schema failure.
 */
int db_init(const char *path);

/**
 * @brief Close the store handle (idempotent; safe to call twice).
 */
void db_close(void);

/**
 * @brief Insert a todo and read the stored row back into @p out.
 * @param in Fields to store (id/timestamp ignored; timestamp set to now).
 * @param[out] out Receives the persisted row (with generated id).
 * @return 0 on success; 1 if the re-read fails; -1 on DB error.
 */
int db_todo_create(const todo_t *in, todo_t *out);

/**
 * @brief Fetch one todo by id.
 * @param id Primary key to look up.
 * @param[out] out Receives the row on success.
 * @return 0 found; 1 not found; -1 on DB error.
 */
int db_todo_get(int64_t id, todo_t *out);

/**
 * @brief Serialize all todos (last-modified DESC) as a JSON array string.
 * @return Owned NUL-terminated JSON array (caller frees), or NULL on error.
 */
char *db_todo_list_json(void);

/**
 * @brief Fetch one page of todos matching a filter (sorted newest first).
 *
 * Rows are ordered by manual rank first (sort_order ASC, unranked
 * last), then last_modified_timestamp DESC, id DESC — so a user's
 * drag order survives reloads while untouched rows stay newest-first.
 * `page->json` is
 * an owned JSON array for the requested slice; the metadata fields
 * echo the normalized paging (and the grand total for the filter).
 *
 * @param filt Search/done/page/per_page filter (NULL = everything).
 * @param[out] page Receives owned JSON + pagination metadata (zeroed
 *             on entry; free page->json when done).
 * @return 0 on success; -1 on DB error (page zeroed, json NULL).
 */
int db_todo_list_page(const todo_filter_t *filt, todo_page_t *page);

/**
 * @brief Replace a todo's fields and re-read it into @p out.
 * @param id Primary key to update.
 * @param in New field values (timestamp refreshed to now).
 * @param[out] out Receives the persisted row on success.
 * @return 0 on success; 1 if no such row; -1 on DB error.
 */
int db_todo_update(int64_t id, const todo_t *in, todo_t *out);

/**
 * @brief Delete a todo by id.
 * @param id Primary key to delete.
 * @return 0 deleted; 1 no such row; -1 on DB error.
 */
int db_todo_delete(int64_t id);

/**
 * @brief Persist a manual drag-and-drop order for one done-group.
 *
 * Assigns sort_order = 0, 1024, 2048, … (index × 1024, leaving gaps
 * for future inserts) to the listed ids in order, and sets `done` on
 * each to @p done (cross-section drops complete/reopen the card).
 * Rows not listed keep their previous rank. List order is ranked
 * rows first (rank ASC), then unranked (sort_order -1/NULL) rows by
 * last_modified DESC, so untouched rows keep a sensible order.
 *
 * @param ids Ids in desired display order (may be empty/count 0).
 * @param count Number of ids.
 * @param done Completion state to apply to every listed id.
 * @return 0 on success; -1 on DB error (transaction rolled back).
 */
int db_todo_reorder(const int64_t *ids, size_t count, bool done);

/**
 * @brief Maximum last_modified_timestamp across all todos (0 if none).
 *
 * Drives the list endpoint's Last-Modified header (cache_after):
 * the newest write wins, so the header advances exactly when the
 * collection changes. COALESCE maps the empty table to 0, which
 * callers treat as "no Last-Modified to emit".
 *
 * @return Max last_modified_timestamp in unix seconds, or 0.
 */
int64_t db_todo_max_timestamp(void);

/**
 * @brief Serialize one todo as a JSON object (with string escaping).
 * @param t Row to serialize.
 * @param[out] buf Destination buffer.
 * @param cap Capacity of @p buf (output is truncated safely).
 */
void todo_to_json(const todo_t *t, char *buf, size_t cap);

#endif
