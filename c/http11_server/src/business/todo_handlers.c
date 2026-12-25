#include "todo_handlers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "db.h"
#include "json.h"

/**
 * @brief GET /api/todos — paginated, searchable list (chunked envelope).
 *
 * Query params: `search` (title/description substring), `done`
 * (true/false), `page` (1-based), `per_page` (0/absent = all).
 * Response envelope: `{"items":[...],"total":N,"page":P,"per_page":M,
 * "total_pages":T}` sorted by last_modified DESC.
 *
 * @param ctx Request context (query params on ctx->http).
 * @param[out] res Receives 200 + envelope (chunked) or 500.
 * @param user_data Unused (NULL).
 */
void handle_list_todos(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    todo_filter_t filt = {.search = http_request_query(ctx->http, "search"),
                          .done_filter = -1, .page = 1, .per_page = 0};
    const char *done_q = http_request_query(ctx->http, "done");
    if (done_q && strcmp(done_q, "true") == 0) filt.done_filter = 1;
    else if (done_q && strcmp(done_q, "false") == 0) filt.done_filter = 0;
    const char *page_q = http_request_query(ctx->http, "page");
    if (page_q) filt.page = atoi(page_q);
    const char *per_q = http_request_query(ctx->http, "per_page");
    if (per_q) filt.per_page = atoi(per_q);

    todo_page_t pg = {0};
    if (db_todo_list_page(&filt, &pg) != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Database error\"}");
        return;
    }
    char env[16384];
    snprintf(env, sizeof(env),
             "{\"items\":%s,\"total\":%d,\"page\":%d,\"per_page\":%d,\"total_pages\":%d}",
             pg.json ? pg.json : "[]", pg.total, pg.page, pg.per_page, pg.total_pages);
    http_response_set_json(res, 200, env);
    res->chunked = true; /* exercise outgoing chunked framing (curl -i -N) */
    free(pg.json);
}

/**
 * @brief GET /api/todos/:id — fetch one todo.
 * @param ctx Request context (`id` path param).
 * @param[out] res Receives 200 + todo JSON, 404, or 500.
 * @param user_data Unused (NULL).
 */
void handle_get_todo(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    const char *id_str = rest_path_param(ctx, "id");
    int64_t id = id_str ? strtoll(id_str, NULL, 10) : 0;
    todo_t t;
    int rc = db_todo_get(id, &t);
    if (rc == 1) {
        http_response_set_json(res, 404, "{\"error\":\"TODO not found\"}");
        return;
    }
    if (rc != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Database error\"}");
        return;
    }
    char buf[4096];
    todo_to_json(&t, buf, sizeof(buf));
    http_response_set_json(res, 200, buf);
}

/**
 * @brief POST /api/todos — create a todo from a JSON body.
 * @param ctx Request context (JSON body in ctx->http).
 * @param[out] res Receives 201 + created todo, 400 (invalid JSON /
 *                 missing title), or 500.
 * @param user_data Unused (NULL).
 */
void handle_create_todo(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    json_value_t *root = json_parse(ctx->http->body, ctx->http->body_len);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        http_response_set_json(res, 400, "{\"error\":\"Invalid JSON body\"}");
        return;
    }

    todo_t in = {0};
    snprintf(in.title, sizeof(in.title), "%s", json_get_string(root, "title", ""));
    snprintf(in.description, sizeof(in.description), "%s", json_get_string(root, "description", ""));
    in.done = json_get_bool(root, "done", false);
    in.priority = json_get_int(root, "priority", 2);
    in.due_at = (int64_t)json_get_int(root, "due_at", 0);
    json_free(root);

    if (in.title[0] == '\0') {
        http_response_set_json(res, 400, "{\"error\":\"title is required\"}");
        return;
    }

    todo_t out;
    if (db_todo_create(&in, &out) != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Failed to create TODO\"}");
        return;
    }
    char buf[4096];
    todo_to_json(&out, buf, sizeof(buf));
    http_response_set_json(res, 201, buf);
}

/**
 * @brief PUT /api/todos/:id — update fields present in the JSON body.
 * @param ctx Request context (`id` path param + JSON body).
 * @param[out] res Receives 200 + updated todo, 404, 400, or 500.
 * @param user_data Unused (NULL).
 */
void handle_update_todo(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    const char *id_str = rest_path_param(ctx, "id");
    int64_t id = id_str ? strtoll(id_str, NULL, 10) : 0;

    todo_t existing;
    if (db_todo_get(id, &existing) == 1) {
        http_response_set_json(res, 404, "{\"error\":\"TODO not found\"}");
        return;
    }

    json_value_t *root = json_parse(ctx->http->body, ctx->http->body_len);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        http_response_set_json(res, 400, "{\"error\":\"Invalid JSON body\"}");
        return;
    }

    todo_t in = existing;
    const char *title = json_get_string(root, "title", NULL);
    const char *desc = json_get_string(root, "description", NULL);
    if (title) snprintf(in.title, sizeof(in.title), "%s", title);
    if (desc) snprintf(in.description, sizeof(in.description), "%s", desc);
    in.done = json_get_bool(root, "done", existing.done);
    in.priority = json_get_int(root, "priority", existing.priority);
    /* due_at: present (incl. explicit 0/NA) overwrites; absent keeps existing. */
    if (json_object_get(root, "due_at")) {
        in.due_at = (int64_t)json_get_int(root, "due_at", 0);
    }
    json_free(root);

    todo_t out;
    int urc = db_todo_update(id, &in, &out);
    if (urc != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Failed to update TODO\"}");
        return;
    }
    char buf[4096];
    todo_to_json(&out, buf, sizeof(buf));
    http_response_set_json(res, 200, buf);
}

/**
 * @brief PUT /api/todos/reorder — persist a drag-and-drop order.
 * @param ctx Request context (JSON body: {"done":bool,"ids":[...]}).
 * @param[out] res Receives 200 {"reordered":true}, 400, or 500.
 * @param user_data Unused (NULL).
 */
void handle_reorder_todos(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    json_value_t *root = json_parse(ctx->http->body, ctx->http->body_len);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        http_response_set_json(res, 400, "{\"error\":\"Invalid JSON body\"}");
        return;
    }
    const json_value_t *ids_v = json_object_get(root, "ids");
    if (!ids_v || ids_v->type != JSON_ARRAY) {
        json_free(root);
        http_response_set_json(res, 400, "{\"error\":\"ids array is required\"}");
        return;
    }
    bool done = json_get_bool(root, "done", false);
    size_t n = ids_v->as.array.count;
    int64_t *ids = n ? malloc(n * sizeof(*ids)) : NULL;
    if (n && !ids) {
        json_free(root);
        http_response_set_json(res, 500, "{\"error\":\"Out of memory\"}");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const json_value_t *item = ids_v->as.array.items[i];
        ids[i] = (item && item->type == JSON_NUMBER) ? (int64_t)item->as.number : 0;
    }
    json_free(root);
    int rc = db_todo_reorder(ids, n, done);
    free(ids);
    if (rc != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Failed to reorder TODOs\"}");
        return;
    }
    http_response_set_json(res, 200, "{\"reordered\":true}");
}

/**
 * @brief DELETE /api/todos/:id — remove a todo.
 * @param ctx Request context (`id` path param).
 * @param[out] res Receives 200 {"deleted":true}, 404, or 500.
 * @param user_data Unused (NULL).
 */
void handle_delete_todo(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)user_data;
    const char *id_str = rest_path_param(ctx, "id");
    int64_t id = id_str ? strtoll(id_str, NULL, 10) : 0;
    int rc = db_todo_delete(id);
    if (rc == 1) {
        http_response_set_json(res, 404, "{\"error\":\"TODO not found\"}");
        return;
    }
    if (rc != 0) {
        http_response_set_json(res, 500, "{\"error\":\"Failed to delete TODO\"}");
        return;
    }
    http_response_set_json(res, 200, "{\"deleted\":true}");
}
