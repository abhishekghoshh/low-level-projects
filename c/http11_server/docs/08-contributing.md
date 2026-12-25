# 7. Contributing — How to Get Started

[← Back to README](../README.md)

### 0. Set up

```sh
# install prerequisites from §4, then from the project root:
make            # ./server, zero warnings
make run        # http://localhost:8080
curl -s localhost:8080/api/todos   # []
```

Run from the project root so `./public` and `todos.db` resolve.

### 1. Read in this order

1. **Theory (§1–2)** — lifecycle, interceptor chain, CRUD/SQL shapes.
2. **`include/http.h` → `include/rest.h` → `src/business/db.h`** — the three APIs.
3. **`src/main.c`** — wiring: interceptors, routes, JSON-AST handlers extraction. Small and shows the whole app shape.
4. **`src/core/rest.c`** — `dispatch_request` (before → route/static → after).
5. **`src/core/http.c`** — parse/send/serve/threading (biggest file; read `http_parse_request` then `client_thread`).
6. **`src/business/db.c`** — prepared-statement patterns to copy for new queries.
7. **`public/app.js`** — how the frontend consumes the API.

### 2. Make a change safely

1. Keep `make` warning-free (`-Wall -Wextra`); match existing style.
2. New public functions go in the matching header with a doc comment explaining *why*; helpers stay `static` in the `.c`.
3. New routes: `rest_app_add_route` + handler in `main.c` (or a new module); new cross-cutting behavior: an interceptor, not handler edits.
4. New SQL: prepared statements only — never format user input into SQL.
5. **Add tests** (`AGENTS.md` §9.4 / docs/06): at minimum extend the manual checklist in §6 into `tests/test_*.c` (linked vs `LIB_OBJS`) and a `tests/test_http11_server.sh` driving the binary; include negative cases (404/400/traversal/oversized body).
6. Re-run §6 manual verification + sanitizer build before submitting; call out any API/output changes explicitly.

### 3. Where things live

| File | Owns | Don't put here |
| ---- | ---- | -------------- |
| `src/core/http.c` | wire format, sockets, threading, static files | routing/SQL |
| `src/core/rest.c` | route matching, interceptor chain, dispatch | parsing/SQL |
| `src/business/db.c`/`db.h` | SQLite CRUD + JSON serialization | HTTP anything |
| `src/business/todo_handlers.c` | Todo CRUD handlers (JSON in/out) | sockets, routing |
| `src/business/interceptors.c` | Logging, cache (ETag/Cache-Control/Last-Modified), negotiation, common headers | storage details |
| `src/main.c` | wiring only: signals, DB init, route/interceptor registration | any handler/interceptor logic |
| `public/` | browser UI (`index.html`/`app.js`/`styles.css`) | server logic |

Good first tasks: automated test suite (above); real `?done=` filtering in `db_todo_list_json`; `HEAD`/`OPTIONS` handling; true streaming responses via `http_send_headers` + `http_send_chunk` (list endpoint currently buffers then chunks at 1024 B) or range-request support in static serving; graceful `SIGTERM` alongside `SIGINT`; `SO_REUSEPORT`/thread-pool tuning.

### 4. Submitting

Focused diffs, one concern per change; state which §6 checks you ran (and sanitizer/Valgrind results); flag any API JSON/status changes.

[← Back to README](../README.md)
