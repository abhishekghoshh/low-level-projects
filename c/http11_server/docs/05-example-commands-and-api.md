# 5. Example Commands & API

[← Back to README](../README.md)

### Run the server

```bash
make run
# Server listening on http://localhost:8080
# Open http://localhost:8080
```

Stop with `Ctrl-C` (`SIGINT` → graceful stop → `db_close()`).

### REST API (`/api/todos`)

Todo JSON shape (field order as emitted):

```json
{"id":1,"done":false,"title":"Ship C HTTP server","description":"Verify CRUD","priority":3,"due_at":0,"last_modified_timestamp":1798133877}
```

| Method & path | Body / params | Success | Errors |
| ------------- | ------------- | ------- | ------ |
| `GET /api/todos` | `?search=&done=true\|false&page=&per_page=` | `200` envelope `{"items":[…],"total":N,…}` (chunked), last-modified DESC | `500` DB error |

**Content negotiation (`/api/` only):** send `Accept: text/plain` (or win the q-value contest, e.g. `application/json;q=0.4, text/plain;q=0.9`) for plain-text bodies (`count: N` + `- [#id] title (done=…, priority=…)` lists, `error: …` failures); `Vary: Accept` is always set. Unsupported types (e.g. `application/xml`) → `406 Not Acceptable`. Absent/`*/*` → JSON. Static files ignore `Accept` and keep their file MIME types.
| `GET /api/todos/:id` | — | `200` todo | `404 {"error":"TODO not found"}` |
| `POST /api/todos` | `{"title":…,"description":…,"priority":1..3,"done":bool,"due_at":unix}` | `201` created todo | `400 {"error":"title is required"}` |
| `PUT /api/todos/:id` | any subset of fields (absent = keep) | `200` updated todo | `404` / `500` |
| `DELETE /api/todos/:id` | — | `200 {"deleted":true}` | `404` / `500` |
| `GET /<static>` | fallback under `public/` (`/`→`index.html`) | `200` file | `400` path traversal · `404` |

```bash
# Quick API verification
curl -s -X POST http://localhost:8080/api/todos \
  -H "Content-Type: application/json" \
  -d '{"title":"Ship C HTTP server","description":"Verify CRUD","priority":3}'
curl -s http://localhost:8080/api/todos
curl -s http://localhost:8080/api/todos/1
curl -s -X PUT http://localhost:8080/api/todos/1 \
  -H "Content-Type: application/json" -d '{"done":true}'
curl -s -X DELETE http://localhost:8080/api/todos/1
curl -s http://localhost:8080/            # frontend (public/index.html)
```

Every API response carries `X-Framework: FromScratchC-REST/1.0` and JSON errors look like `{"error":"…"}`. Requests are logged to stdout: `[127.0.0.1] POST /api/todos -> 201 (1234 us)`.

**Frontend (Materialize):** open http://localhost:8080 — dashboard with **In Progress** and **Completed** sections (checkbox moves a todo between them and back; todos persist until deleted), create form + edit modal (title/description/priority/due), dual search (instant client filter + debounced server `?search=`), and shared pagination. Lists are sorted by `last_modified_timestamp` DESC on both backend and UI.

[← Back to README](../README.md)
