# 2. Algorithm Walkthrough

[← Back to README](../README.md)

### Serving one request end-to-end (POST /api/todos)

1. **Parse:** `http_parse_request` reads the request line byte-wise (`read_line`, EINTR-safe), splits `method target version`, cuts the query string (`?done=...` → `query[]`, URL-decoded), fills `headers[]` (name/value trimmed), resolves keep-alive (HTTP/1.0: only with `Connection: keep-alive`; HTTP/1.1: unless `Connection: close`), then `recv_exact` reads exactly `Content-Length` body bytes.
2. **Intercept:** `log_before` stamps `gettimeofday` into `ctx->attrs[0]`; `headers_before` sets `X-Framework`.
3. **Route:** `match_route("/api/todos", "/api/todos")` tokenizes both by `/` and compares segment-wise (`:id` would capture).
4. **Handle:** `handle_create_todo` extracts `title`/`description`/ `done`/`priority` from the JSON body with the minimal extractors in `main.c`, validates `title` non-empty (else `400`), calls `db_todo_create` (prepared `INSERT`, `time(NULL)` timestamp, `last_insert_rowid` → re-read), responds `201` + `todo_to_json`.
5. **After/send:** `log_after` prints `[ip] POST /api/todos -> 201 (µs)`; `http_send_response` writes status line + `Content-Length` + `Connection` + custom headers + body in one `send_all` sequence.

### Static fallback (GET /)

Unmatched `GET` → `http_serve_static_file(fd, "./public", path, ka)`: `/` → `/index.html`, `..` → `400`, directory/missing → return `1` ("not handled here" → dispatcher `404`s), else read the whole file, guess MIME by extension, send with keep-alive honored. The dispatcher marks `res->status_code = 0` after a successful static send so the caller doesn't double-send.

### Persistence (SQLite)

`db_init("todos.db")` opens the file and `CREATE TABLE IF NOT EXISTS todos(id INTEGER PRIMARY KEY AUTOINCREMENT, done, title, description, priority, last_modified_timestamp)`. Every operation prepares, binds, steps, finalizes:

| Operation | SQL shape | Returns |
| --------- | --------- | ------- |
| create | `INSERT … VALUES (?,?,?,?,?)` + re-read by `last_insert_rowid` | `0` ok / `-1` error |
| get | `SELECT … WHERE id=?` | `0` ok / `1` not-found / `-1` error |
| list | `SELECT … ORDER BY id DESC` streamed into a growable JSON array | `char*` (caller frees) / `NULL` |
| update | `UPDATE … WHERE id=?` (`sqlite3_changes==0` → not-found) | `0` / `1` / `-1` |
| delete | `DELETE … WHERE id=?` | `0` / `1` / `-1` |

`todo_to_json` escapes `"` `\` newline/CR/tab before formatting `{"id":…,"done":…,"title":"…","description":"…","priority":…, "last_modified_timestamp":…}`.

### Concurrency & shutdown

- Accept loop: `accept` → `malloc` a `client_ctx_t` → joinable (tracked) `pthread_create`; on thread-spawn failure the ctx + fd are freed/closed. Client sockets carry 5s recv / 10s send timeouts so idle keep-alive threads always make progress.
- `SIGPIPE` is ignored process-wide (sends to dead clients return `EPIPE` instead of killing the server).
- **Graceful shutdown (`SIGINT`/`SIGTERM`):** handlers only set a `sig_atomic_t` flag (async-signal-safe; a second signal exits `1` immediately as an operator override). The main thread polls the flag, then `rest_app_stop` → clears `running`, shuts down the listen fd (waking `accept`), wakes idle client threads via `shutdown(SHUT_RD)` on tracked fds, drains in-flight handlers for up to `HTTP_SHUTDOWN_DRAIN_SECONDS` (5s; force-close past the deadline), joins every client thread, closes the DB, and exits `0`. Responses sent during drain advertise `Connection: close` so clients don't pipeline onto a dying connection.

[← Back to README](../README.md)
