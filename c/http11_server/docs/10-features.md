# 10. Features

[← Back to README](../README.md)

Complete feature inventory of `c/http11_server` as implemented (verified against the code). For signatures and internals see [03 · Function Reference](./03-function-reference.md); for the module map and request lifecycle see [Architecture](00-architecture.md).

## Core HTTP/1.1 server (`src/core/http.c`, `include/http.h`)

### Connection handling & parsing

- POSIX TCP server (`socket`/`SO_REUSEADDR`/`bind`/`listen`/`accept`), accept loop on a helper thread, one **joinable, tracked pthread per connection** (detached only as an OOM-tracking fallback). Per-connection `SO_RCVTIMEO=5s` / `SO_SNDTIMEO=10s` timeouts bound idle/stuck peers.
- Byte-wise request parsing (never over-reads, so pipelined keep-alive bytes stay buffered): request line, case-insensitive headers (≤64 stored), query-string decoding (`+`→space, `%XX`), keep-alive resolution (HTTP/1.1 default-on, HTTP/1.0 default-off).
- Request bodies via `Content-Length` **or** chunked decode; 4 MiB cap (`400 Payload too large`). Limits are compile-time constants in `http.h` (`HTTP_MAX_HEADERS`, `HTTP_MAX_QUERY_PARAMS`, `HTTP_MAX_BODY_SIZE`, …).

### Chunked transfer coding (inbound & outbound)

- Decodes `Transfer-Encoding: chunked` requests: hex chunk sizes, `;extensions` stripped/counted, trailing CRLF, zero-length terminator, trailer headers consumed.
- Chunked responses via `http_response_t.chunked` + `http_send_chunk()` / `http_finish_chunked()` streaming API, emitted in ≤1024 B frames with **no** conflicting `Content-Length` (framing header is exclusive).
- Plain responses use exactly `Content-Length` + raw body.

### Response construction & framing

- Status line + header builders (`http_response_set_status/header/body/json`), case-insensitive replace-or-append header table (≤64).
- `http_send_response()` (buffered) and `http_send_headers()` + chunk streaming for incremental bodies.

### Static file hosting

- Serves files from a configured root (`/`→`index.html`); any `..` substring in the decoded path → `400 Invalid path` before filesystem access; missing paths/directories fall through to the dispatcher 404.
- MIME inference (case-insensitive) for `.html`, `.css`, `.js`, `.json`, `.png`, `.jpg`/`.jpeg`, `.gif`, `.svg`, `.ico`; default `application/octet-stream`. Whole-file slurp; no `Range` support.

### Global thread cap (admission control)

- `max_active_threads` (0 = unbounded) via `http_server_set_max_threads()`: the accept loop parks on `clients_under_cap` while at cap (accepted fd held open, listening backlog absorbs the queue — connections are never dropped), waking when a thread finishes, the cap is raised, or stop fires.
- Lowering the cap affects only future admits; live threads are untouched.

### Dynamic socket registry & graceful drain

- Dense `client_fds` array (grows 64→128→…) tracking **every** live client socket under `clients_lock`; `active_clients` always equals the exact entry count (swap-remove on finish).
- `http_server_shutdown_listener()`: mutex-guarded listener wakeup (`shutdown()` under `listen_lock`; stop remains the sole closer).
- `http_server_wait_clients()`: unbounded in-flight gate.
- `http_server_wait_clients_timeout(srv, timeout_ms, timed_out_out)`: MONOTONIC (off-Apple) timed drain returning the force-closed count; on expiry `shutdown(fd, SHUT_RDWR)` on every registered socket — never `close()` — so each thread unwinds and performs the sole close+decrement in its finish path, then waits unbounded for survivors.
- `http_server_stop()`: exactly-once claim, listener close, idle wakeup, budget-bounded timed drain, pre-wait join snapshot (plus reap-list for threads finished before stop), force-close stragglers, joins all.
- `http_server_destroy()`: stop → drain → free registry → destroy sync primitives; idempotent via ready flags.

## REST framework (`src/core/rest.c`, `include/rest.h`)

### Routing & request context

- Registration-order routing (first method+pattern wins), `:param` segment capture (≤16 params), ≤128 routes; unmatched GETs fall back to static files, then `404 {"error":"Not Found"}`.
- `rest_context_t` exposes the parsed `http_request_t`, path params, negotiated `accept_media`, and 16 per-request `attrs[]` scratch slots for interceptors. (Static sends use a `status_code=0` sentinel to suppress double-send.)

### Interceptor chain (Chain of Responsibility)

- Linked `before()` hooks run in registration order; a `false` return short-circuits routing. `after()` hooks run in **reverse** order over executed links only. Either hook may be NULL. ≤32 interceptors.

### Per-API concurrency limits & queueing

- Per-route `max_concurrency` cap (0 = unbounded) with a permit held **only across the handler call** — never across interceptors, sends, or shutdown waits.
- Configurable `wait_timeout_ms` queue wait on `slot_freed` (MONOTONIC deadlines): saturated requests wait, then `429 Too Many Requests` + `Retry-After` on timeout (0 wait = immediate 429); `rest_app_stop()` broadcasts `slot_freed`, so queued waiters wake with `503 Service Unavailable` + `Retry-After` instead of hanging.
- Registration: `rest_app_add_route()` (unbounded), `rest_app_add_route_with_limit()` (immediate 429), `rest_app_add_route_with_policy()` (cap + queue wait), `rest_app_set_max_threads()` (app-wide cap forwarding).

## JSON parser (`src/core/json.c`, `src/core/json.h`)

- Recursive-descent AST parser: objects, arrays, strings, numbers, booleans, null; full-input validation (trailing garbage rejected); ownership via `json_free()` on every path.
- String decoding: standard escapes plus `\uXXXX` including UTF-16 surrogate pairs encoded to UTF-8.
- Typed accessors with fallbacks: `json_object_get()`, `json_get_string()`, `json_get_bool()`, `json_get_int()`.
- Known limits: numbers are `double` (large integers lose precision); no nesting depth cap.

## Interceptors, caching & content negotiation (`src/business/interceptors.c`)

Registration order in `main.c`: logger → cache → content-negotiation → common-headers. Afters therefore run common-headers → content-negotiation → cache → logger, so ETag hashing and LRU storage always see the **final transcoded** body, and the logger reports the final status (including 304/429/503 conversions).

### Request timing & logging

- Per-request start timestamp in `attrs[0]`; prints `[ip] METHOD path -> status (µs)`. NULL-guards the short-circuit case (a vetoing earlier interceptor can leave `attrs[0]` unset).

### Content negotiation (`/api/` only)

- `Accept` parsing with `q=` weights, specificity (exact > type-wildcard > full-wildcard) and order tie-breaks.
- `Vary: Accept` set on supported types; unsupported (`406`) short-circuits before dispatch.
- JSON→`text/plain` transcoding of error objects, entities, and lists when plain text is negotiated (other shapes copied verbatim).

### Validator & Cache-Control (cache interceptor)

- Weak ETag `W/"<16 hex>"`: seeded FNV-1a 64 chained over body → Content-Type → Vary → Last-Modified; emitted on GET/HEAD 200s only.
- Conditional evaluation (RFC 9110 §13): present `If-None-Match` (weak comparison, `*` wildcard, quoted comma lists — even empty) decides alone; absent it, `If-Modified-Since` (IMF-fixdate parse via `portable_timegm` — manual UTC math, no TZ mutation, malformed dates ignored) with `lm <= ims` at 1-second resolution → `304`. 304s clear the body and preserve ETag, Last-Modified, Cache-Control, and Vary.
- Route-aware responses: list `public, max-age=0, must-revalidate, stale-while-revalidate=30`; single `private, max-age=5, must-revalidate, stale-while-revalidate=15`; other `/api/` reads `no-cache`; mutations and ≥400 errors `no-store`. (The static branch's `public, max-age=3600` is set on the response object only — direct static sends bypass it; see [Known Issues](./09-known-issues.md).)
- Request directives (RFC 9111 §5.2): `no-cache` / `no-store` / `max-age=0` suppress 304 entirely (full 200, validators still emitted); `max-age=N>0` parsed but non-blocking; `max-stale` parsed/tracked but inert at an origin.
- `only-if-cached` (`/api/` only): LRU HIT serves the stored 200 with `Age` + `X-Cache: HIT` (or `STALE-REVALIDATING` in-window, below); MISS answers `504 Gateway Timeout` + `no-store` + `X-Cache: MISS`, handler never runs. Cacheable todo 200s are stored on the way out (skipped for request `no-store`) and tagged `X-Cache: MISS`.

## LRU cache & SWR worker pool (`include/lru_cache.h`, `src/core/lru_cache.c`)

- Bounded (default cap 256), mutex-guarded doubly-linked LRU with deep-copy snapshots keyed `METHOD:path:media` (HEAD normalized to GET; media is the negotiated representation). Get/put promote; put evicts the LRU tail when full; linear scan (no hashing dependency).
- Snapshot: Content-Type, Cache-Control, ETag, Last-Modified, Vary, body, `stored_at`, `max_age_sec`, `swr_sec`. Lookup never expires by age — eviction is capacity-only or mutation invalidation.
- `lru_cache_invalidate_prefix()`: every `/api/` POST/PUT/PATCH/DELETE drops `GET:/api/todos*` + `HEAD:/api/todos*` before dispatch.
- Background pool (`lru_cache_enable_refresh_pool`, default 4 workers / 64-deep ring): `lru_cache_schedule_refresh()` is non-blocking and deduped per node (`refreshing` flag); workers run the callback off-lock, `put` the fresh snapshot, then clear the flag. `lru_cache_destroy()` broadcasts, drains queued jobs, joins workers, then frees nodes. Triggered only on `only-if-cached` HITs inside `(max_age, max_age+swr]` (`X-Cache: STALE-REVALIDATING`, stale copy served immediately).
- Refresh callback (`todo_cache_refresh`): rebuilds byte-identical origin snapshots from SQLite (paginated envelope / single entity, text/plain transcoding, same ETag chain) on worker threads.

## SQLite persistence & TODO app (`src/business/db.c`, `todo_handlers.c`, `public/`)

### Thread-safe store

- One handle opened `SQLITE_OPEN_FULLMUTEX` with `PRAGMA journal_mode=WAL`, `busy_timeout=5000`, `synchronous=NORMAL`; every operation serialized by static `g_db_lock` (public wrappers lock once → `*_locked` helpers; insert+rowid+re-read is atomic). `db_close()` checkpoints WAL (TRUNCATE) before closing. Prepared statements with bound params only.
- Schema/migrations in `db_init` (incl. legacy `due_at`/`sort_order`).

### TODO CRUD API

Schema: `id, done, title, description, priority, due_at, sort_order, last_modified_timestamp`. Registration order is preserved in `main.c` (reorder before `:id` so it is never captured as an id):

| Route | Behavior |
| --- | --- |
| `GET /api/todos` | Paginated envelope `{items,total,page,per_page,total_pages}`; `?search=` (case-insensitive LIKE), `?done=`, `?page=`, `?per_page=` (0 = all); manual-rank then `last_modified` DESC; chunked response |
| `PUT /api/todos/reorder` | Transactional drag-order persist (ranks 0/1024/… per done-group) |
| `GET /api/todos/:id` | Single entity or `404` |
| `POST /api/todos` | Create (`201`); JSON/title validation (`400`) |
| `PUT /api/todos/:id` | Partial overlay of present fields only |
| `DELETE /api/todos/:id` | Delete (`{"deleted":true}`) or `404` |

Configured caps in `main.c`: 32 global threads; list 16, reorder 8, single-GET 32, POST 8 (+250 ms queue), PUT/DELETE `:id` 8. `db_todo_max_timestamp()` drives the list `Last-Modified`.

### Frontend (`public/`)

- Materialize (CDN) single-page UI: create with title/description/ priority/due-date, instant client search + debounced server `?search=`, pagination (10/page), complete/reopen toggle, edit modal, delete, and mouse + touch drag-and-drop reorder/move between sections persisted via `PUT /api/todos/reorder`.

## Shutdown (`src/main.c`, `src/core/http.c`)

- `sigaction` handlers (no `SA_RESTART`): first SIGINT/SIGTERM sets the stop flag and wakes `accept()` via `http_server_shutdown_listener()`; a second signal during drain `_exit(1)`s (operator override).
- Exactly-once `shutdown_app()` (mutex-guarded, also the `atexit` net): `rest_app_stop` → timed client drain (5 s, force-closed count logged) → `http_server_destroy` → `cache_lru_destroy` (joins SWR workers) → `db_close` (WAL checkpoint). Signal handlers never touch allocators, mutexes (except the documented listener wakeup), or SQLite.

## Build & test (`Makefile`, `tests/`)

Build targets (three diagnostic binaries never mixed — separate object trees so sanitizer flags cannot contaminate provisioning builds):

| Target | What it does |
| --- | --- |
| `make` | `build/server` (C23, `-O2 -Wall -Wextra`, warning-free) |
| `make test` | Build smoke check (binary exists) |
| `make test-unit` | Six unit binaries vs `LIB_OBJS`: http, rest, json, db, lru, integration |
| `make test-full` | Shell E2E suite (`tests/test_http11_server.sh`) vs the real binary |
| `make test-drain` | ASan+UBSan drain/registry harness (`test_http_drain`) |
| `make test-queue` | ASan+UBSan per-route queue harness (`test_route_queue_timeout`: queued 200, 429 timeout, 503-on-stop ×2) |
| `make tsan` | Both harnesses under ThreadSanitizer with `TSAN_OPTIONS_CI=halt_on_error=1:second_deadlock_stack=1` |
| `make san` / `make vg` / `make perf-bin` | ASan+UBSan / clean-for-Valgrind / perf diagnostic binaries |
| `make stress-san` | ASan corruption/mutation fuzz (distinct 1/42/43 exit codes) |
| `make clean` | Removes `build/` + `todos.db*` WAL/SHM sidecars |

Test coverage highlights: wire parsing (Content-Length + chunked, keep-alive rules), negotiation (q-values/wildcards/tie-breaks), cache policy + ETag/IMS/suppression unit tests (incl. FNV-1a known-answer vectors), DB CRUD/pagination/reorder + 8-thread contention hammer, LRU growth/eviction/pool dedup, drain growth/dense-removal/force-close, route queue admission/429/503, and full CRUD + negotiation + cache + error shell scenarios against the real server.
