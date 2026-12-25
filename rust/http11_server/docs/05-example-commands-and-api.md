# 5. Example Commands & API

[← Back to README](../README.md)

Base URL below assumes `http://localhost:8080`. Todo JSON shape (everywhere): `{"id":N,"done":bool,"title":"…","description":"…", "priority":1|2|3,"due_at":unix,"sort_order":N, "last_modified_timestamp":unix}` — `due_at: 0` means N/A, `sort_order: -1` means unranked.

## CRUD

```bash
# Create (201; defaults priority=2, done=false, description="")
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -d '{"title":"ship it","description":"demo","priority":3}'

# List, paginated envelope, chunked (Transfer-Encoding: chunked, no Content-Length)
curl -s -i -N 'localhost:8080/api/todos?search=ship&done=false&page=1&per_page=10'

# One
curl -s localhost:8080/api/todos/1

# Partial update; due_at present incl. 0 overwrites, absent keeps
curl -s -X PUT localhost:8080/api/todos/1 -H 'Content-Type: application/json' -d '{"done":true}'
curl -s -X PUT localhost:8080/api/todos/1 -H 'Content-Type: application/json' -d '{"due_at":0}'

# Delete
curl -s -X DELETE localhost:8080/api/todos/1   # {"deleted":true}
curl -s localhost:8080/api/todos/1             # 404 {"error":"TODO not found"}
```

List envelope: `{"items":[…],"total":N,"page":P,"per_page":M, "total_pages":T}` — sorted manual rank ASC (unranked -1 last), then `last_modified_timestamp` DESC, `id` DESC. Query: `search` (case-insensitive substring on title/description), `done=true|false`, `page` (1-based), `per_page` (0/absent = all).

## Reorder (drag & drop persistence)

```bash
curl -s -X PUT localhost:8080/api/todos/reorder -H 'Content-Type: application/json' \
  -d '{"done":true,"ids":[3,1,2]}'   # {"reordered":true}
```

Assigns `sort_order = 0,1024,2048,…` in list order and sets `done` (cross-section drops complete/reopen). Routed before `/:id`.

## Chunked bodies (in and out)

```bash
# Request: Transfer-Encoding: chunked is decoded by our own parser
# (chunk extensions/trailers tolerated, raw-wire tested).
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -H 'Transfer-Encoding: chunked' -d '{"title":"chunked-in"}'

# Response: the list endpoint streams chunked (≤1024-byte frames).
curl -s -i -N localhost:8080/api/todos
```

4 MiB request-body cap (`400 {"error":"Payload too large"}` on excess — the C `-2` path, restored).

## Content negotiation (`/api/` only)

```bash
curl -s -H 'Accept: application/json' localhost:8080/api/todos        # JSON (default)
curl -s -H 'Accept: application/json;q=0.4, text/plain;q=0.9' localhost:8080/api/todos
# → count: N
#   - [#1] ship it (done=false, priority=3)
curl -s -H 'Accept: text/plain' localhost:8080/api/todos/1
# → id: 1 / done: … / title: … / due_at: 2023-11-15 03:43 (or N/A)
curl -s -H 'Accept: application/xml' localhost:8080/api/todos         # 406 plain text
```

Rules: highest q wins (`q<=0` excluded), ties by specificity (exact > `type/*` > `*/*`) then order; `application/*`/`*/*`→JSON, `text/*`→plain; absent/garbage→JSON. Responses carry `Vary: Accept` (static files unaffected, no Vary injected there; the 406 carries it too, as in C).

## Errors

| Case | Response |
|---|---|
| Invalid JSON / non-object body | `400 {"error":"Invalid JSON body"}` |
| Empty/missing title (POST) | `400 {"error":"title is required"}` |
| `ids` missing/not array (reorder) | `400 {"error":"ids array is required"}` |
| Unknown id | `404 {"error":"TODO not found"}` |
| Path traversal (`/../`, `%2e%2e` decoded) | `400 {"error":"Invalid path"}` (Connection: close) |
| Unsupported Accept | `406` plain text (`406 Not Acceptable: …`) |
| Body > 4 MiB | `400 {"error":"Payload too large"}` (Connection: close) |
| Malformed request line | connection closed silently (C parity) |
| DB failure | `500 {"error":"Database error"}` (per-op variants) |

Every response carries `X-Framework: FromScratchC-REST/1.0`; the server logs `[ip] METHOD path -> status (N us)` per request.

## Static frontend

`GET /` serves `public/index.html`; `/app.js`, `/styles.css` served with C-identical MIME types. The UI (search, pagination, drag&drop+reorder, edit modal, priority colors) is unchanged.
