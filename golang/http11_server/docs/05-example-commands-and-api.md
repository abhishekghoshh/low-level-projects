# 5. Example Commands & API

[← Back to README](../README.md)

### Run the server

```bash
make run
# Server listening on http://localhost:8080
# Open http://localhost:8080
```

Stop with `Ctrl-C` (`SIGINT` → graceful drain (≤5s) → DB close → exit 0). Second signal during drain exits 1 immediately. Flags: `-port` (default 8080; env `PORT` overrides), `-db` (default `todos.db`; env `DB_PATH`), `-static` (default `public`; env `STATIC_DIR`).

### REST API (`/api/todos`)

Todo JSON shape (field order as emitted — note `sort_order`):

```json
{"id":1,"done":false,"title":"Ship HTTP server","description":"Verify CRUD","priority":3,"due_at":0,"sort_order":-1,"last_modified_timestamp":1798133877}
```

| Method & path | Body / params | Success | Errors |
| ------------- | ------------- | ------- | ------ |
| `GET /api/todos` | `?search=&done=true\|false&page=&per_page=` (sorted: manual rank ASC, unranked last, then `last_modified` DESC, `id` DESC) | `200` envelope `{"items":[…],"total":N,"page":P,"per_page":M,"total_pages":T}` (**chunked**, no `Content-Length`) | `500` DB error |
| `GET /api/todos/:id` | — | `200` todo | `404 {"error":"TODO not found"}` |
| `POST /api/todos` | `{"title":…,"description":…,"priority":1..3,"done":bool,"due_at":unix}` (4 MiB cap; chunked bodies accepted) | `201` created todo | `400 {"error":"Invalid JSON body"}` · `400 {"error":"title is required"}` · `400 {"error":"Payload too large"}` |
| `PUT /api/todos/:id` | any subset of fields (absent = keep; explicit `due_at: 0` clears) | `200` updated todo | `404` / `400` / `500` |
| `PUT /api/todos/reorder` | `{"done":bool,"ids":[…]}` (registered before `/:id`) | `200 {"reordered":true}` | `400 {"error":"ids array is required"}` |
| `DELETE /api/todos/:id` | — | `200 {"deleted":true}` | `404` / `500` |
| `GET /<static>` | fallback under `public/` (`/`→`index.html`) | `200` file | `400` path traversal · `404 {"error":"Not Found"}` |

Unmatched paths (including wrong-method on a known path, e.g. `PATCH /api/todos/1`) → `404 {"error":"Not Found"}`. Oversized bodies (Content-Length or chunked total > 4 MiB) are rejected by the parser before dispatch: `400 {"error":"Payload too large"}` + connection close (C `-2` parity).

**Content negotiation (`/api/` only):** send `Accept: text/plain` (or win the q-value contest, e.g. `application/json;q=0.4, text/plain;q=0.9`) for plain-text bodies; `Vary: Accept` is always set on negotiated responses. Plain formats (identical to C):

- list → `count: N` then one `- [#id] title (done=…, priority=…)` line per item
- entity → field-per-line (`id/done/title/description/priority/due_at/last_modified_timestamp`; `due_at` as `YYYY-MM-DD HH:MM` local, or `N/A`)
- error → `error: …`

Unsupported types (e.g. `application/xml`) → `406` with plain-text body `406 Not Acceptable: supported types are application/json and text/plain` and the handler is not called. Absent/`*/*`/`application/*` → JSON; `text/*` → plain. Static files ignore `Accept` and keep file MIME types.

```bash
# Quick API verification
curl -s -X POST http://localhost:8080/api/todos \
  -H 'Content-Type: application/json' \
  -d '{"title":"Ship HTTP server","description":"Verify CRUD","priority":3}'
curl -s http://localhost:8080/api/todos
curl -s -i -N http://localhost:8080/api/todos   # note Transfer-Encoding: chunked
curl -s http://localhost:8080/api/todos/1
curl -s -X PUT http://localhost:8080/api/todos/1 \
  -H 'Content-Type: application/json' -d '{"done":true}'
curl -s -X PUT http://localhost:8080/api/todos/reorder \
  -H 'Content-Type: application/json' -d '{"done":false,"ids":[1]}'
curl -s -X DELETE http://localhost:8080/api/todos/1
curl -s http://localhost:8080/            # frontend (public/index.html)

# Negotiation + chunked in
curl -s -H 'Accept: text/plain' http://localhost:8080/api/todos
curl -s -H 'Accept: application/xml' http://localhost:8080/api/todos   # 406
curl -s -X POST http://localhost:8080/api/todos \
  -H 'Content-Type: application/json' -H 'Transfer-Encoding: chunked' \
  -d '{"title":"chunked-in"}'
```

Every API response carries `X-Framework: FromScratchC-REST/1.0` and JSON errors look like `{"error":"…"}`. Requests are logged to stderr: `[127.0.0.1] POST /api/todos -> 201 (1234 us)`.
