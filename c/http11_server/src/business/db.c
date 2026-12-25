#include "db.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static sqlite3 *g_db = NULL;

/**
 * @brief Serializes every use of the shared handle (see db_init).
 *
 * One static mutex guards prepare/step/finalize/changes/rowid/close
 * for the life of the process. Public db_* entry points lock once
 * and call *_locked helpers (never re-lock: pthread mutexes are
 * non-recursive by default, so nested public calls would deadlock).
 * Defense in depth on top of FULLMUTEX: even a future NOMUTEX open
 * stays safe, and write atomicity (insert+rowid+re-read) is atomic.
 */
static pthread_mutex_t g_db_lock = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief Escape a string for embedding in JSON output.
 * @param src Raw text.
 * @param[out] dst Destination buffer.
 * @param cap Capacity of @p dst (6-byte margin keeps escapes whole).
 */
static void json_escape(const char *src, char *dst, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 6 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

/**
 * @brief Serialize one todo as a JSON object (with string escaping).
 * @param t Row to serialize.
 * @param[out] buf Destination buffer.
 * @param cap Capacity of @p buf (truncated safely).
 */
void todo_to_json(const todo_t *t, char *buf, size_t cap) {
    char esc_title[600], esc_desc[2400];
    json_escape(t->title, esc_title, sizeof(esc_title));
    json_escape(t->description, esc_desc, sizeof(esc_desc));
    snprintf(buf, cap,
        "{\"id\":%lld,\"done\":%s,\"title\":\"%s\",\"description\":\"%s\",\"priority\":%d,\"due_at\":%lld,\"sort_order\":%lld,\"last_modified_timestamp\":%lld}",
        (long long)t->id,
        t->done ? "true" : "false",
        esc_title,
        esc_desc,
        t->priority,
        (long long)t->due_at,
        (long long)t->sort_order,
        (long long)t->last_modified_timestamp);
}

/**
 * @brief Run one setup PRAGMA (caller holds g_db_lock, handle open).
 *
 * Failures are reported but non-fatal to the caller only in the
 * sense that db_init still aborts on them — WAL/busy/synchronous
 * are load-bearing for concurrent workers, so a silent failure
 * would hide exactly the race this module exists to prevent.
 *
 * @param sql PRAGMA statement to execute.
 * @return 0 on success; -1 on failure (message freed, logged to stderr).
 */
static int exec_pragma_locked(const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(g_db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "SQLite pragma failed (%s): %s\n", sql, err ? err : "unknown");
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

/**
 * @brief Fetch one todo by id (caller holds g_db_lock).
 * @param id Primary key to look up.
 * @param[out] out Receives the row on success.
 * @return 0 found; 1 not found; -1 on DB error / no handle.
 */
static int todo_get_locked(int64_t id, todo_t *out) {
    if (!g_db) return -1;
    const char *sql =
        "SELECT id, done, title, description, priority, due_at, sort_order, last_modified_timestamp "
        "FROM todos WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(stmt, 1, id);

    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? 1 : -1;
    }
    memset(out, 0, sizeof(*out));
    out->id = sqlite3_column_int64(stmt, 0);
    out->done = sqlite3_column_int(stmt, 1) != 0;
    const unsigned char *t = sqlite3_column_text(stmt, 2);
    const unsigned char *d = sqlite3_column_text(stmt, 3);
    snprintf(out->title, sizeof(out->title), "%s", t ? (const char *)t : "");
    snprintf(out->description, sizeof(out->description), "%s", d ? (const char *)d : "");
    out->priority = sqlite3_column_int(stmt, 4);
    out->due_at = sqlite3_column_int64(stmt, 5);
    out->sort_order = sqlite3_column_int64(stmt, 6);
    out->last_modified_timestamp = sqlite3_column_int64(stmt, 7);
    sqlite3_finalize(stmt);
    return 0;
}

/**
 * @brief Paginated list under the lock (see db_todo_list_page).
 * @param filt Search/done/page/per_page filter (NULL = everything).
 * @param[out] page Receives owned JSON + pagination metadata.
 * @return 0 on success; -1 on DB error (page zeroed, json NULL).
 */
static int todo_list_page_locked(const todo_filter_t *filt, todo_page_t *page) {
    if (!g_db) return -1;
    memset(page, 0, sizeof(*page));
    const char *search = filt ? filt->search : NULL;
    int done_filter = filt ? filt->done_filter : -1;
    int want_page = filt ? filt->page : 1;
    int per_page = filt ? filt->per_page : 0;
    if (want_page < 1) want_page = 1;
    if (per_page < 0) per_page = 0;

    /* --- COUNT(*) over the same WHERE clause (for pagination meta) --- */
    char where[512] = "";
    char like_pat[1200] = "";
    bool has_search = search && *search;
    if (done_filter == 0 || done_filter == 1) {
        snprintf(where, sizeof(where), "WHERE done = %d", done_filter);
    }
    if (has_search) {
        snprintf(like_pat, sizeof(like_pat), "%%%s%%", search);
        if (where[0]) {
            strncat(where, " AND (title LIKE ? ESCAPE '\\' OR description LIKE ? ESCAPE '\\')",
                    sizeof(where) - strlen(where) - 1);
        } else {
            snprintf(where, sizeof(where),
                     "WHERE (title LIKE ? ESCAPE '\\' OR description LIKE ? ESCAPE '\\')");
        }
    }

    char count_sql[700];
    snprintf(count_sql, sizeof(count_sql), "SELECT COUNT(*) FROM todos %s;", where);
    sqlite3_stmt *cstmt = NULL;
    if (sqlite3_prepare_v2(g_db, count_sql, -1, &cstmt, NULL) != SQLITE_OK) return -1;
    if (has_search) {
        sqlite3_bind_text(cstmt, 1, like_pat, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cstmt, 2, like_pat, -1, SQLITE_TRANSIENT);
    }
    int total = 0;
    if (sqlite3_step(cstmt) == SQLITE_ROW) total = sqlite3_column_int(cstmt, 0);
    sqlite3_finalize(cstmt);

    page->total = total;
    page->page = want_page;
    page->per_page = per_page;
    page->total_pages = (per_page > 0) ? (total + per_page - 1) / per_page : 1;
    if (page->total_pages < 1) page->total_pages = 1;

    /* --- Page slice, newest-modified first (id breaks same-second ties) --- */
    char sql[900];
    if (per_page > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT id, done, title, description, priority, due_at, sort_order, "
                 "last_modified_timestamp FROM todos %s "
                 "ORDER BY (sort_order IS NULL OR sort_order < 0) ASC, sort_order ASC, "
                 "last_modified_timestamp DESC, id DESC LIMIT ? OFFSET ?;", where);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT id, done, title, description, priority, due_at, sort_order, "
                 "last_modified_timestamp FROM todos %s "
                 "ORDER BY (sort_order IS NULL OR sort_order < 0) ASC, sort_order ASC, "
                 "last_modified_timestamp DESC, id DESC;", where);
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    int idx = 1;
    if (has_search) {
        sqlite3_bind_text(stmt, idx++, like_pat, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, idx++, like_pat, -1, SQLITE_TRANSIENT);
    }
    if (per_page > 0) {
        sqlite3_bind_int(stmt, idx++, per_page);
        sqlite3_bind_int(stmt, idx++, (want_page - 1) * per_page);
    }

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { sqlite3_finalize(stmt); return -1; }
    buf[len++] = '[';

    bool first = true;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        todo_t t = {0};
        t.id = sqlite3_column_int64(stmt, 0);
        t.done = sqlite3_column_int(stmt, 1) != 0;
        const unsigned char *title = sqlite3_column_text(stmt, 2);
        const unsigned char *desc = sqlite3_column_text(stmt, 3);
        snprintf(t.title, sizeof(t.title), "%s", title ? (const char *)title : "");
        snprintf(t.description, sizeof(t.description), "%s", desc ? (const char *)desc : "");
        t.priority = sqlite3_column_int(stmt, 4);
        t.due_at = sqlite3_column_int64(stmt, 5);
        t.sort_order = sqlite3_column_int64(stmt, 6);
        t.last_modified_timestamp = sqlite3_column_int64(stmt, 7);

        char item[4096];
        todo_to_json(&t, item, sizeof(item));
        size_t item_len = strlen(item) + 2;
        while (len + item_len + 4 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); sqlite3_finalize(stmt); return -1; }
            buf = nb;
        }
        if (!first) buf[len++] = ',';
        first = false;
        memcpy(buf + len, item, strlen(item));
        len += strlen(item);
    }
    buf[len++] = ']';
    buf[len] = '\0';
    sqlite3_finalize(stmt);
    page->json = buf;
    return 0;
}

/**
 * @brief Open (creating if needed) the SQLite store and ensure the schema.
 *
 * Opens FULLMUTEX (serialized threading) under g_db_lock, then sets
 * WAL journaling + 5s busy timeout + NORMAL synchronous: concurrent
 * readers (SWR workers) never block behind a writer long enough to
 * surface SQLITE_BUSY, and a power loss loses at most the last
 * checkpointed transactions (acceptable for this demo store).
 * Every exit path unlocks and closes the handle on failure.
 * @param path Database file path, e.g. "todos.db" (or ":memory:").
 * @return 0 on success; -1 on open/pragma/schema failure.
 */
int db_init(const char *path) {
    pthread_mutex_lock(&g_db_lock);

    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    if (sqlite3_open_v2(path, &g_db, flags, NULL) != SQLITE_OK) {
        if (g_db) {
            sqlite3_close(g_db);
            g_db = NULL;
        }
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }

    if (exec_pragma_locked("PRAGMA journal_mode=WAL;") != 0 ||
        exec_pragma_locked("PRAGMA busy_timeout=5000;") != 0 ||
        exec_pragma_locked("PRAGMA synchronous=NORMAL;") != 0) {
        sqlite3_close(g_db);
        g_db = NULL;
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }

    const char *sql =
        "CREATE TABLE IF NOT EXISTS todos ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  done INTEGER NOT NULL DEFAULT 0,"
        "  title TEXT NOT NULL,"
        "  description TEXT NOT NULL DEFAULT '',"
        "  priority INTEGER NOT NULL DEFAULT 2,"
        "  due_at INTEGER NOT NULL DEFAULT 0,"
        "  sort_order INTEGER NOT NULL DEFAULT -1,"
        "  last_modified_timestamp INTEGER NOT NULL"
        ");";
    char *err = NULL;
    if (sqlite3_exec(g_db, sql, NULL, NULL, &err) != SQLITE_OK) {
        sqlite3_free(err);
        sqlite3_close(g_db);
        g_db = NULL;
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    /* Migrate pre-existing DBs: add sort_order column if missing. */
    {
        const char *alter_sort =
            "ALTER TABLE todos ADD COLUMN sort_order INTEGER NOT NULL DEFAULT -1;";
        if (sqlite3_exec(g_db, alter_sort, NULL, NULL, &err) != SQLITE_OK) {
            if (!(err && strstr(err, "duplicate column"))) {
                sqlite3_free(err);
                sqlite3_close(g_db);
                g_db = NULL;
                pthread_mutex_unlock(&g_db_lock);
                return -1;
            }
            sqlite3_free(err);
        }
    }
    /* Migrate pre-existing DBs: add due_at column if missing (idempotent). */
    const char *alter =
        "ALTER TABLE todos ADD COLUMN due_at INTEGER NOT NULL DEFAULT 0;";
    if (sqlite3_exec(g_db, alter, NULL, NULL, &err) != SQLITE_OK) {
        /* "duplicate column" on already-migrated DBs is expected. */
        if (!(err && strstr(err, "duplicate column"))) {
            sqlite3_free(err);
            sqlite3_close(g_db);
            g_db = NULL;
            pthread_mutex_unlock(&g_db_lock);
            return -1;
        }
        sqlite3_free(err);
    }
    pthread_mutex_unlock(&g_db_lock);
    return 0;
}

/**
 * @brief Close the store handle (idempotent; safe to call twice).
 *
 * Checkpoints WAL frames into the main file before closing so a
 * plain `sqlite3 todos.db` read sees all data. Callers must quiesce
 * BOTH user thread classes first: request threads (rest_app_stop
 * drain/join) and LRU refresh workers (cache_lru_destroy joins them).
 */
void db_close(void) {
    pthread_mutex_lock(&g_db_lock);
    if (g_db) {
        sqlite3_wal_checkpoint_v2(g_db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
        sqlite3_close(g_db);
        g_db = NULL;
    }
    pthread_mutex_unlock(&g_db_lock);
}

/**
 * @brief Insert a todo and read the stored row back into @p out.
 * @param in Fields to store (id ignored; timestamp set to now).
 * @param[out] out Receives the persisted row (with generated id).
 * @return 0 on success; 1 if the re-read fails; -1 on DB error.
 */
int db_todo_create(const todo_t *in, todo_t *out) {
    pthread_mutex_lock(&g_db_lock);
    if (!g_db) { pthread_mutex_unlock(&g_db_lock); return -1; }

    int64_t now = (int64_t)time(NULL);
    const char *sql =
        "INSERT INTO todos (done, title, description, priority, due_at, sort_order, last_modified_timestamp) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }

    sqlite3_bind_int(stmt, 1, in->done ? 1 : 0);
    sqlite3_bind_text(stmt, 2, in->title, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, in->description, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, in->priority);
    sqlite3_bind_int64(stmt, 5, in->due_at);
    sqlite3_bind_int64(stmt, 6, -1); /* new rows start unranked */
    sqlite3_bind_int64(stmt, 7, now);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }

    /* Rowid + re-read stay inside this lock: no other thread's
     * insert can interleave and swap the id. */
    int64_t id = sqlite3_last_insert_rowid(g_db);
    int out_rc = todo_get_locked(id, out);
    pthread_mutex_unlock(&g_db_lock);
    return out_rc;
}

/**
 * @brief Fetch one todo by id.
 * @param id Primary key to look up.
 * @param[out] out Receives the row on success.
 * @return 0 found; 1 not found; -1 on DB error.
 */
int db_todo_get(int64_t id, todo_t *out) {
    pthread_mutex_lock(&g_db_lock);
    int rc = todo_get_locked(id, out);
    pthread_mutex_unlock(&g_db_lock);
    return rc;
}

/**
 * @brief Serialize all todos (last-modified DESC) as a JSON array string.
 * @return Owned NUL-terminated JSON array (caller frees), or NULL on error.
 */
char *db_todo_list_json(void) {
    todo_filter_t all = {.search = NULL, .done_filter = -1, .page = 1, .per_page = 0};
    todo_page_t page = {0};
    pthread_mutex_lock(&g_db_lock);
    int rc = todo_list_page_locked(&all, &page);
    pthread_mutex_unlock(&g_db_lock);
    if (rc != 0) return NULL;
    return page.json;
}

/**
 * @brief Fetch one page of todos matching a filter (sorted newest first).
 * @param filt Search/done/page/per_page filter (NULL = everything).
 * @param[out] page Receives owned JSON + pagination metadata.
 * @return 0 on success; -1 on DB error (page zeroed, json NULL).
 */
int db_todo_list_page(const todo_filter_t *filt, todo_page_t *page) {
    pthread_mutex_lock(&g_db_lock);
    int rc = todo_list_page_locked(filt, page);
    pthread_mutex_unlock(&g_db_lock);
    return rc;
}

/**
 * @brief Replace a todo's fields and re-read it into @p out.
 * @param id Primary key to update.
 * @param in New field values (timestamp refreshed to now).
 * @param[out] out Receives the persisted row on success.
 * @return 0 on success; 1 if no such row; -1 on DB error.
 */
int db_todo_update(int64_t id, const todo_t *in, todo_t *out) {
    pthread_mutex_lock(&g_db_lock);
    if (!g_db) { pthread_mutex_unlock(&g_db_lock); return -1; }

    int64_t now = (int64_t)time(NULL);
    const char *sql =
        "UPDATE todos SET done = ?, title = ?, description = ?, priority = ?, due_at = ?, sort_order = ?, last_modified_timestamp = ? "
        "WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }

    sqlite3_bind_int(stmt, 1, in->done ? 1 : 0);
    sqlite3_bind_text(stmt, 2, in->title, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, in->description, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, in->priority);
    sqlite3_bind_int64(stmt, 5, in->due_at);
    sqlite3_bind_int64(stmt, 6, in->sort_order);
    sqlite3_bind_int64(stmt, 7, now);
    sqlite3_bind_int64(stmt, 8, id);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    if (sqlite3_changes(g_db) == 0) {
        pthread_mutex_unlock(&g_db_lock);
        return 1;
    }
    int out_rc = todo_get_locked(id, out);
    pthread_mutex_unlock(&g_db_lock);
    return out_rc;
}

/**
 * @brief Delete a todo by id.
 * @param id Primary key to delete.
 * @return 0 deleted; 1 no such row; -1 on DB error.
 */
int db_todo_delete(int64_t id) {
    pthread_mutex_lock(&g_db_lock);
    if (!g_db) { pthread_mutex_unlock(&g_db_lock); return -1; }

    const char *sql = "DELETE FROM todos WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    sqlite3_bind_int64(stmt, 1, id);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    int ret = (sqlite3_changes(g_db) == 0) ? 1 : 0;
    pthread_mutex_unlock(&g_db_lock);
    return ret;
}

/**
 * @brief Persist a manual drag-and-drop order for one done-group.
 * @param ids Ids in desired display order (may be empty/count 0).
 * @param count Number of ids.
 * @param done Completion state to apply to every listed id.
 * @return 0 on success; -1 on DB error (transaction rolled back).
 */
int db_todo_reorder(const int64_t *ids, size_t count, bool done) {
    if (count == 0 || !ids) return 0;
    pthread_mutex_lock(&g_db_lock);
    if (!g_db) { pthread_mutex_unlock(&g_db_lock); return -1; }

    char *err = NULL;
    if (sqlite3_exec(g_db, "BEGIN IMMEDIATE;", NULL, NULL, &err) != SQLITE_OK) {
        sqlite3_free(err);
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    const char *sql = "UPDATE todos SET sort_order = ?, done = ? WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        /* Rank in steps of 1024 so future inserts fit between neighbours. */
        sqlite3_bind_int64(stmt, 1, (int64_t)i * 1024);
        sqlite3_bind_int(stmt, 2, done ? 1 : 0);
        sqlite3_bind_int64(stmt, 3, ids[i]);
        if (sqlite3_step(stmt) != SQLITE_DONE) ok = false;
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        if (!ok) break;
    }
    sqlite3_finalize(stmt);
    if (!ok) {
        sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    if (sqlite3_exec(g_db, "COMMIT;", NULL, NULL, &err) != SQLITE_OK) {
        sqlite3_free(err);
        sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
        pthread_mutex_unlock(&g_db_lock);
        return -1;
    }
    pthread_mutex_unlock(&g_db_lock);
    return 0;
}

/**
 * @brief Maximum last_modified_timestamp across all todos (0 if none).
 * @return Max last_modified_timestamp in unix seconds, or 0.
 */
int64_t db_todo_max_timestamp(void) {
    pthread_mutex_lock(&g_db_lock);
    if (!g_db) { pthread_mutex_unlock(&g_db_lock); return 0; }

    const char *sql = "SELECT COALESCE(MAX(last_modified_timestamp), 0) FROM todos;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_db_lock);
        return 0;
    }

    int64_t max_ts = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        max_ts = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&g_db_lock);
    return max_ts;
}
