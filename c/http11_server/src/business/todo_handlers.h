#ifndef TODO_HANDLERS_H
#define TODO_HANDLERS_H

#include "rest.h"

/**
 * @brief Todo CRUD handlers (business logic).
 *
 * Registered by main.c via rest_app_add_route(). Each handler reads
 * the parsed request from the context, calls the db layer
 * (src/business/db.h), and writes a JSON response. Handlers never
 * touch sockets or wire framing.
 */

/**
 * @brief GET /api/todos — list all todos (chunked JSON).
 * @param ctx Request context (query `done` currently pass-through).
 * @param[out] res Receives 200 + JSON array (chunked) or 500.
 * @param user_data Unused (NULL).
 */
void handle_list_todos(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief GET /api/todos/:id — fetch one todo.
 * @param ctx Request context (`id` path param).
 * @param[out] res Receives 200 + todo JSON, 404, or 500.
 * @param user_data Unused (NULL).
 */
void handle_get_todo(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief POST /api/todos — create a todo from a JSON body.
 * @param ctx Request context (JSON body in ctx->http).
 * @param[out] res Receives 201 + created todo, 400 (invalid JSON /
 *                 missing title), or 500.
 * @param user_data Unused (NULL).
 */
void handle_create_todo(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief PUT /api/todos/:id — update fields present in the JSON body.
 * @param ctx Request context (`id` path param + JSON body).
 * @param[out] res Receives 200 + updated todo, 404, 400, or 500.
 * @param user_data Unused (NULL).
 */
void handle_update_todo(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief PUT /api/todos/reorder — persist a drag-and-drop order.
 *
 * Body: `{"done":false,"ids":[3,1,2]}` — assigns ranks in list order
 * and sets `done` on each id (cross-section drops complete/reopen).
 * Must be registered BEFORE `/api/todos/:id` so "reorder" is not
 * captured as an id.
 *
 * @param ctx Request context (JSON body in ctx->http).
 * @param[out] res Receives 200 {"reordered":true}, 400, or 500.
 * @param user_data Unused (NULL).
 */
void handle_reorder_todos(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief DELETE /api/todos/:id — remove a todo.
 * @param ctx Request context (`id` path param).
 * @param[out] res Receives 200 {"deleted":true}, 404, or 500.
 * @param user_data Unused (NULL).
 */
void handle_delete_todo(rest_context_t *ctx, http_response_t *res, void *user_data);

#endif /* TODO_HANDLERS_H */
