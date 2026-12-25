//! Todo REST handlers — Rust port of `src/business/todo_handlers.c`.
//!
//! Each handler is a plain function `fn(&Context, &mut Response)`
//! (C `rest_handler_fn` shape): it reads the store from the
//! context's shared state, the parsed request from `ctx.request`,
//! path params from `ctx`, and writes the JSON response. Handlers
//! never touch sockets/wire framing — `core::http` owns that.
//!
//! JSON shapes/status codes/error strings are IDENTICAL to the C
//! handlers (and to the previous framework-based Rust port):
//! * POST defaults: priority 2, done false, description "", due_at 0.
//! * PUT partial update: absent fields keep existing; `due_at`
//!   present (incl. explicit 0) overwrites, absent keeps — via
//!   `Map::contains_key`, exactly like C's `json_object_get` check.
//! * PUT `/api/todos/reorder` is registered **before** `/api/todos/:id`
//!   in `main.rs` wiring, mirroring C registration order.

use serde::Deserialize;
use serde_json::{Map, Value, json};

use crate::core::http::Response;
use crate::core::rest::Context;

use super::db::{NewTodo, StoreError, Todo, TodoFilter, TodoPage, TodoStore};
use super::interceptors::AppState;

/// Resolve the shared store from the context state: the
/// `AppState` bundle main installed (store + LRU cache), falling
/// back to a bare `TodoStore` (older tests / direct installs).
/// `TodoStore` is `Clone` (shared `Arc` inside), so the returned
/// handle drives the same connection.
pub fn resolve_store(ctx: &Context) -> Option<TodoStore> {
    if let Some(s) = ctx.state_as::<AppState>() {
        return Some((*s.store).clone());
    }
    ctx.state_as::<TodoStore>().cloned()
}

/// JSON error body in the C shape: `{"error":"…"}` with the given status.
pub fn json_error(res: &mut Response, status: i32, msg: &str) {
    res.set_json(
        status,
        &format!("{{\"error\":{}}}", serde_json::to_string(msg).unwrap()),
    );
}

fn set_json_value(res: &mut Response, status: i32, value: &Value) {
    // Serialize `value` and attach it as the response JSON body.
    let text = serde_json::to_string(value).unwrap_or_else(|_| "{}".to_string());
    res.set_json(status, &text);
}

/// 500 with the C `Database error` body (list/get/update existence paths).
fn db_error(res: &mut Response) {
    json_error(res, 500, "Database error");
}

/// Parse a request body as a JSON object (C `json_parse` + OBJECT check).
/// Returns `None` for invalid JSON or any non-object value.
pub fn parse_json_object(body: &[u8]) -> Option<Map<String, Value>> {
    match serde_json::from_slice::<Value>(body) {
        Ok(Value::Object(map)) => Some(map),
        _ => None,
    }
}

/// Query parameters for `GET /api/todos` (C `http_request_query` reads).
#[derive(Debug, Default, Deserialize)]
pub struct ListQuery {
    pub search: Option<String>,
    /// `"true"` / `"false"` (anything else = all), mirroring C strcmp.
    pub done: Option<String>,
    pub page: Option<i32>,
    pub per_page: Option<i32>,
}

impl ListQuery {
    /// Build from a parsed request's query pairs (first match per key,
    /// URL-decoded upstream by the parser). Non-numeric page/per_page
    /// degrade like C `atoi` (0) — see `done_filter` below for the C
    /// `atoi` page handling (`page=abc` → 0 → normalized to 1 by db).
    pub fn from_request(req: &crate::core::http::Request) -> ListQuery {
        ListQuery {
            search: req.query("search").map(str::to_string),
            done: req.query("done").map(str::to_string),
            page: req.query("page").and_then(|v| v.parse().ok()),
            per_page: req.query("per_page").and_then(|v| v.parse().ok()),
        }
    }
}

/// Build the C list envelope `{"items":[…],"total":N,"page":P,
/// "per_page":M,"total_pages":T}` from a store page.
pub fn envelope(page: &TodoPage) -> Value {
    json!({
        "items": page.items,
        "total": page.total,
        "page": page.page,
        "per_page": page.per_page,
        "total_pages": page.total_pages,
    })
}

/// GET /api/todos — paginated, searchable list (chunked envelope).
pub fn list_todos(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        db_error(res);
        return;
    };
    let q = ListQuery::from_request(&ctx.request);
    let done_filter = match q.done.as_deref() {
        Some("true") => 1,
        Some("false") => 0,
        _ => -1,
    };
    let filter = TodoFilter {
        search: q.search,
        done_filter,
        page: q.page.unwrap_or(1),
        per_page: q.per_page.unwrap_or(0),
    };
    match store.list_page(&filter) {
        Ok(page) => {
            let raw = serde_json::to_string(&envelope(&page)).unwrap_or_else(|_| "{}".to_string());
            res.set_json(200, &raw);
            res.chunked = true; // exercise outgoing chunked framing (curl -i -N)
        }
        Err(_) => db_error(res),
    }
}

/// Path-param `id` parsed C-style (`strtoll`; absent/non-numeric → 0).
fn param_id(ctx: &Context) -> i64 {
    ctx.path_param("id")
        .and_then(|s| s.parse().ok())
        .unwrap_or(0)
}

/// GET /api/todos/:id — fetch one todo.
pub fn get_todo(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        db_error(res);
        return;
    };
    match store.get(param_id(ctx)) {
        Ok(todo) => set_json_value(res, 200, &serde_json::to_value(todo).unwrap()),
        Err(StoreError::NotFound) => json_error(res, 404, "TODO not found"),
        Err(_) => db_error(res),
    }
}

/// POST /api/todos — create a todo from a JSON body.
pub fn create_todo(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        json_error(res, 500, "Failed to create TODO");
        return;
    };
    let Some(obj) = parse_json_object(&ctx.request.body) else {
        json_error(res, 400, "Invalid JSON body");
        return;
    };
    // C json_get_* defaults: title "", description "", done false,
    // priority 2, due_at 0; wrong-typed fields fall back to defaults.
    let title = obj
        .get("title")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();
    if title.is_empty() {
        json_error(res, 400, "title is required");
        return;
    }
    let input = NewTodo {
        done: obj.get("done").and_then(Value::as_bool).unwrap_or(false),
        title,
        description: obj
            .get("description")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string(),
        priority: obj.get("priority").and_then(Value::as_i64).unwrap_or(2) as i32,
        due_at: obj.get("due_at").and_then(Value::as_i64).unwrap_or(0),
    };
    match store.create(&input) {
        Ok(todo) => set_json_value(res, 201, &serde_json::to_value(todo).unwrap()),
        Err(_) => json_error(res, 500, "Failed to create TODO"),
    }
}

/// PUT /api/todos/:id — update fields present in the JSON body.
pub fn update_todo(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        db_error(res);
        return;
    };
    // C order: load existing first (404 before body validation).
    let id = param_id(ctx);
    let existing = match store.get(id) {
        Ok(t) => t,
        Err(StoreError::NotFound) => {
            json_error(res, 404, "TODO not found");
            return;
        }
        Err(_) => {
            db_error(res);
            return;
        }
    };
    let Some(obj) = parse_json_object(&ctx.request.body) else {
        json_error(res, 400, "Invalid JSON body");
        return;
    };
    let mut updated: Todo = existing.clone();
    if let Some(v) = obj.get("title").and_then(Value::as_str) {
        updated.title = v.to_string();
    }
    if let Some(v) = obj.get("description").and_then(Value::as_str) {
        updated.description = v.to_string();
    }
    if let Some(v) = obj.get("done").and_then(Value::as_bool) {
        updated.done = v;
    }
    if let Some(v) = obj.get("priority").and_then(Value::as_i64) {
        updated.priority = v as i32;
    }
    // due_at: key present (incl. explicit 0) overwrites; absent keeps —
    // `Map::get` distinguishes the two exactly like C's json_object_get.
    if obj.contains_key("due_at") {
        updated.due_at = obj.get("due_at").and_then(Value::as_i64).unwrap_or(0);
    }
    match store.update(id, &updated) {
        Ok(todo) => set_json_value(res, 200, &serde_json::to_value(todo).unwrap()),
        Err(StoreError::NotFound) => json_error(res, 404, "TODO not found"),
        Err(_) => json_error(res, 500, "Failed to update TODO"),
    }
}

/// PUT /api/todos/reorder — persist a drag-and-drop order.
/// Body: `{"done":bool,"ids":[…]}`. Routed before `/:id` in main.rs.
pub fn reorder_todos(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        json_error(res, 500, "Failed to reorder TODOs");
        return;
    };
    let Some(obj) = parse_json_object(&ctx.request.body) else {
        json_error(res, 400, "Invalid JSON body");
        return;
    };
    let Some(ids_v) = obj.get("ids").and_then(Value::as_array) else {
        json_error(res, 400, "ids array is required");
        return;
    };
    // C: non-number items coerce to 0 (which then matches no row).
    let ids: Vec<i64> = ids_v.iter().map(|v| v.as_i64().unwrap_or(0)).collect();
    let done = obj.get("done").and_then(Value::as_bool).unwrap_or(false);
    match store.reorder(&ids, done) {
        Ok(()) => set_json_value(res, 200, &json!({ "reordered": true })),
        Err(_) => json_error(res, 500, "Failed to reorder TODOs"),
    }
}

/// DELETE /api/todos/:id — remove a todo.
pub fn delete_todo(ctx: &Context, res: &mut Response) {
    let Some(store) = resolve_store(ctx) else {
        json_error(res, 500, "Failed to delete TODO");
        return;
    };
    match store.delete(param_id(ctx)) {
        Ok(()) => set_json_value(res, 200, &json!({ "deleted": true })),
        Err(StoreError::NotFound) => json_error(res, 404, "TODO not found"),
        Err(_) => json_error(res, 500, "Failed to delete TODO"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_object_rejects_non_objects_and_garbage() {
        assert!(parse_json_object(br#"{"title":"x"}"#).is_some());
        assert!(parse_json_object(br#"{}"#).is_some());
        assert!(parse_json_object(br#"[1,2]"#).is_none());
        assert!(parse_json_object(br#""str""#).is_none());
        assert!(parse_json_object(br#"42"#).is_none());
        assert!(parse_json_object(br#"null"#).is_none());
        assert!(parse_json_object(b"").is_none());
        assert!(parse_json_object(b"{not json").is_none());
        assert!(parse_json_object(br#"{"a":1} trailing"#).is_none());
    }

    #[test]
    fn envelope_shape_matches_c() {
        let page = TodoPage {
            items: vec![Todo {
                id: 3,
                done: false,
                title: "t".into(),
                description: String::new(),
                priority: 2,
                due_at: 0,
                sort_order: -1,
                last_modified_timestamp: 5,
            }],
            total: 9,
            page: 2,
            per_page: 4,
            total_pages: 3,
        };
        let v = envelope(&page);
        assert_eq!(v["total"], 9);
        assert_eq!(v["page"], 2);
        assert_eq!(v["per_page"], 4);
        assert_eq!(v["total_pages"], 3);
        assert_eq!(v["items"][0]["id"], 3);
        assert_eq!(v["items"][0]["done"], false);
    }

    #[test]
    fn priority_done_due_at_json_defaults() {
        // POST defaults via the same access pattern handlers use.
        let obj = parse_json_object(br#"{"title":"x"}"#).unwrap();
        assert_eq!(obj.get("priority").and_then(Value::as_i64).unwrap_or(2), 2);
        assert!(!obj.get("done").and_then(Value::as_bool).unwrap_or(false));
        assert_eq!(
            obj.get("description").and_then(Value::as_str).unwrap_or(""),
            ""
        );
        assert_eq!(obj.get("due_at").and_then(Value::as_i64).unwrap_or(0), 0);
    }

    /// In-process handler test: build a Context by hand, no sockets.
    #[test]
    fn handlers_via_context_create_get_update_delete() {
        use std::sync::Arc;
        let store =
            TodoStore::from_connection(rusqlite::Connection::open_in_memory().unwrap()).unwrap();
        let mut req = crate::core::http::Request::new();
        req.method = "POST".into();
        req.path = "/api/todos".into();
        req.body = br#"{"title":"ctx","priority":3}"#.to_vec();
        let mut ctx = Context::new(req);
        ctx.state = Some(Arc::new(store.clone()) as Arc<dyn std::any::Any + Send + Sync>);
        let mut res = Response::new();
        create_todo(&ctx, &mut res);
        assert_eq!(res.status_code, 201);
        let created: Value = serde_json::from_slice(&res.body).unwrap();
        assert_eq!(created["title"], "ctx");
        let id = created["id"].as_i64().unwrap();

        // GET one via path param.
        let mut req = crate::core::http::Request::new();
        req.method = "GET".into();
        req.path = format!("/api/todos/{id}");
        let mut ctx = Context::new(req);
        ctx.state = Some(Arc::new(store.clone()) as Arc<dyn std::any::Any + Send + Sync>);
        ctx.path_params.push(crate::core::rest::PathParam {
            name: "id".into(),
            value: id.to_string(),
        });
        let mut res = Response::new();
        get_todo(&ctx, &mut res);
        assert_eq!(res.status_code, 200);

        // DELETE.
        let mut res = Response::new();
        delete_todo(&ctx, &mut res);
        assert_eq!(res.body, b"{\"deleted\":true}".to_vec());
    }
}
