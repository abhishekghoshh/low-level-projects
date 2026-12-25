# Architecture (comprehensive)

[← Back to README](../README.md)

From-scratch HTTP/1.1 REST todo server in **C23**: hand-written POSIX sockets + pthreads, a tiny REST framework (router + Chain-of- Responsibility interceptors), SQLite storage, static frontend in `public/`. This is the **reference implementation**: the Go and Rust ports in this workspace mirror it module-for-module. Deep dives: [01 · Architecture & Request Lifecycle](./01-architecture-and-lifecycle.md), [02 · Algorithm Walkthrough](./02-algorithm-walkthrough.md), [03 · Function Reference](./03-function-reference.md).

---

## 1. System overview

A single-process, multi-threaded HTTP/1.1 server. One `main` thread polls a signal flag; one accept thread owns the listening socket; each client connection gets a joinable, tracked pthread that loops *parse → dispatch → send* on a keep-alive connection. There is no framework library, no thread pool, and no async runtime — the wire format, the router, and JSON are all implemented in-tree. External dependencies: POSIX sockets/pthreads and `libsqlite3` only.

```mermaid
flowchart TB
    subgraph PROC["Process"]
        MT["main thread<br/>poll stop flag · 100 ms nap"]
        AT["accept thread<br/>http_server_run"]
        CT["client threads (1/conn)<br/>parse → dispatch → send loop"]
        MT -->|"rest_app_stop<br/>(drain ≤5s, join)"| AT
        AT --> CT
    end
    subgraph FRAME["Framework — src/core (domain-free)"]
        HTTP["http.c · wire layer<br/>sockets · parse · framing · static"]
        REST["rest.c · router<br/>routes · interceptors · negotiation"]
        JSON["json.c · parser"]
        HTTP --> REST
    end
    subgraph BIZ["Domain — src/business"]
        HND["todo_handlers.c<br/>6 CRUD/reorder handlers"]
        INT["interceptors.c<br/>logger · cache (LRU) · negotiation · headers"]
        DB["db.c · SQLite store"]
        HND --> DB
    end
    REST --> HND
    REST -.-> INT
    HTTP -.-> OS["POSIX sockets · pthreads"]
    DB -.-> SQL[("SQLite<br/>todos.db")]
    JSON -.-> HND
```

## 2. Module map (what lives where, and why)

Dependencies flow one way: `main → business → core`. Core never includes business headers, so the framework is extractable unchanged and unit-testable in isolation.

| Module | Files | Responsibility | Key entry points |
|--------|-------|----------------|------------------|
| Wiring | `src/main.c` | Process concerns only: `SIGINT`/`SIGTERM` (flag handlers), `SIGPIPE` ignore, DB init, static dir, **interceptor + route registration**, accept-thread spawn, stop/join | `main()`, `on_signal()`, `accept_thread_main()` |
| Wire layer | `src/core/http.c`, `include/http.h` | TCP lifecycle (`socket/bind/listen/accept`), byte-wise request parse (line → headers → body; `Content-Length` **and** chunked decode with extensions/trailers), response framing (`Content-Length` XOR chunked ≤1024 B frames), MIME guessing, static files, per-connection timeouts, graceful drain, global thread cap (`max_active_threads`, accept-loop admission) | `http_server_init/run/stop`, `http_server_set_max_threads`, `http_parse_request`, `http_send_response`, `http_serve_static_file` |
| Router | `src/core/rest.c`, `include/rest.h` | Registration-order route matching with `:param` capture (≤16), interceptor chain (befores head→tail, afters reverse over *executed* links), static fallback, 404, `Accept` negotiation (q-values, specificity tie-break), per-route concurrency admission (timed queue → 429, shutdown → 503) | `rest_app_init/add_route/add_route_with_limit/add_route_with_policy/add_interceptor/start/stop`, `rest_app_set_max_threads`, `dispatch_request`, `rest_negotiate_accept` |
| JSON | `src/core/json.c/h` | Recursive-descent JSON parser (owned tree, surrogate-pair decoding, `json_free` on every path) | `json_parse`, `json_get_*` |
| Handlers | `src/business/todo_handlers.c/h` | One handler per route; JSON in/out; status codes and error strings are the API contract | `handle_list_todos`, `handle_create_todo`, `handle_get_todo`, `handle_update_todo`, `handle_reorder_todos`, `handle_delete_todo` |
| Interceptors | `src/business/interceptors.c/h` | Request logger (`[ip] METHOD path -> status (µs)`), cache (`Cache-Control` route policy + request-directive suppression, `Last-Modified` IMF-fixdate, FNV-1a weak ETag + `If-None-Match`/`If-Modified-Since` → 304, LRU-backed `only-if-cached`), content negotiation (406 short-circuit, JSON→plain transcode), common headers (`X-Framework`) | `log_before/after`, `cache_before/after`, `content_negotiation_before/after`, `headers_before`, `cache_lru{,_init,_destroy}` |
| Response cache | `src/core/lru_cache.c`, `include/lru_cache.h` | Thread-safe bounded LRU (cap 256, mutex-guarded, deep-copy snapshots) of todo 200s keyed `METHOD:path:media`; `only-if-cached` HIT/MISS + mutation prefix invalidation; bounded SWR refresh pool (4 workers, 64-deep ring, per-key dedup) rebuilding stale entries off-thread | `lru_cache_init/destroy/put/get/invalidate_prefix/snapshot_free`, `lru_cache_enable_refresh_pool/schedule_refresh` |
| Store | `src/business/db.c/h` | SQLite schema/migrations, CRUD, paging, transactional reorder, collection max timestamp (list Last-Modified); prepared statements with bound params only; FULLMUTEX + WAL + busy-timeout, every op serialized by `g_db_lock` (request threads + SWR workers) | `db_init/close`, `db_todo_*`, `db_todo_max_timestamp` |

**Public contracts** (`include/http.h`, `include/rest.h`, `include/lru_cache.h`) are what `business/` and `main.c` compile against; module-internal headers (`db.h`, `json.h`, `todo_handlers.h`, `interceptors.h`) live beside their `.c` files. Limits are compile-time constants in those headers (`HTTP_MAX_HEADERS=64`, `HTTP_MAX_BODY_SIZE=4 MiB`, `REST_MAX_ROUTES=128`, `HTTP_SHUTDOWN_DRAIN_SECONDS=5`, …) so every call site shares one definition and tests pin the boundaries.

## 3. Request lifecycle (one connection)

```mermaid
sequenceDiagram
    participant C as Client
    participant T as client_thread
    participant R as dispatch_request
    participant D as db (SQLite)
    C->>T: GET /api/todos HTTP/1.1 (keep-alive)
    T->>T: http_parse_request<br/>line · headers · body (≤4 MiB)
    T->>R: on_request(req, res)
    R->>R: before: logger stamp → negotiation (Vary/406) → X-Framework
    R->>D: db handler query (bound params)
    D-->>R: rows / JSON
    R->>R: after (reverse): transcode if plain · log line
    R-->>T: res (status/body/chunked flag)
    T-->>C: HTTP/1.1 200 · headers · body (CL or chunked)
    Note over T,C: loop while keep-alive && running, else close(fd)
```

1. **Accept + spawn.** `http_server_run` blocks in `accept()` (EINTR-retried), allocates a `client_ctx_t`, spawns a joinable pthread, and registers `(thread, fd)` via `track_client` (mutex-guarded, doubling arrays).
2. **Timeouts.** `set_client_timeouts`: `SO_RCVTIMEO=5s` (idle keep-alive threads time out and exit), `SO_SNDTIMEO=10s` (a stuck peer can't pin a thread past the drain budget).
3. **Parse.** `http_parse_request` reads the request line **byte-wise** (`recv(fd,&c,1)`) — deliberately never over-reading, so pipelined keep-alive bytes stay in the kernel buffer for the next loop iteration. Target splits at `?`; path and query are URL-decoded (`%XX`, `+`→space, invalid `%` literal). Headers to the blank line, capped at 64 stored (extras consumed and dropped, as C semantics require). Keep-alive resolved: HTTP/1.0 only with `Connection: keep-alive`; otherwise unless `Connection: close`. Body: chunked wins when `Transfer-Encoding` has a `chunked` token (hex sizes, `;ext` stripped, trailers consumed); else exactly `Content-Length` bytes. Either path over 4 MiB → return `-2`.
4. **Dispatch.** Before-interceptors run head→tail; the first `false` short-circuits the handler (the 406 path) but afters of *executed* links still run. Routes match in **registration order** — segment counts equal, literals equal, `:param` captures (≤16). Unmatched GET with a static dir → `http_serve_static_file` (`/`→`index.html`; any `..` substring → `400 Invalid path` before any filesystem access; missing/dir → fall through). Still unmatched → `404 {"error":"Not Found"}`. Afters run in reverse: negotiation transcodes JSON→plain, logger prints the timing line.
5. **Send.** `http_send_response`: status line, exactly one framing header (`Content-Length` **xor** `Transfer-Encoding: chunked`), `Connection:`, custom headers (user CL/TE/Connection skipped — framing headers are authoritative), blank line, body. Chunked bodies go out in ≤1024-byte frames + `0\r\n\r\n`. Statically served responses set `status_code=0` (the "already sent" sentinel) so the thread loop doesn't send twice.
6. **Loop or close.** While `keep_alive && running`; then `close(fd)`, `untrack_client`.

**Failure handling in the loop:** oversized (`-2`) → `400 {"error":"Payload too large"}` + close; any other parse failure → silent close. Handlers never touch the fd.

## 4. Concurrency & shutdown

```mermaid
stateDiagram-v2
    [*] --> Running: http_server_init + run (accept thread)
    Running --> Draining: first SIGINT/SIGTERM<br/>(handler sets flag only)
    Draining --> Stopped: drain ≤5s · join threads · db_close · exit 0
    Draining --> ForcedExit: second signal<br/>(_exit(1) operator override)
    Stopped --> [*]
    ForcedExit --> [*]
```

- **Signal handlers set flags; threads do the work.** `on_signal` (installed via `sigaction`, no `SA_RESTART`) flips `g_stop_requested` and wakes `accept()` via `http_server_shutdown_listener()` (`shutdown()` under `listen_lock`; `http_server_stop` remains the sole closer, so the fd value cannot be reused underneath — the handler's mutex use is the documented caveat, safe because stop runs on the main thread afterwards). Client threads are counted in `active_clients` (incremented under `clients_lock` *before* `pthread_create`, decremented in the finish path with a `clients_zero` broadcast), covering even the OOM-detached fallback. Teardown is the idempotent `shutdown_app()` (mutex-guarded exactly-once, also the `atexit` safety net): `rest_app_stop` → `http_server_wait_clients` → LRU destroy (joins SWR workers) → `db_close` (WAL checkpoint). A second signal during drain `_exit(1)`s as the operator override.
- **`http_server_stop`, in order:** clear `running` → `shutdown`+ `close` the listener (wakes `accept`) → `shutdown(fd, SHUT_RD)` on every tracked client (idle readers wake with EOF; in-flight handlers keep their send side and finish their reply; the loop then advertises `Connection: close`) → condvar-wait ≤5 s for the tracked count to hit 0 → past the deadline, force `shutdown(SHUT_RDWR)`+`close` stragglers → join every thread, free tracking arrays. Idempotent; safe with zero clients.
- **Registration order is semantics.** Interceptors: request-logger, cache, content-negotiation, common-headers. The cache link sits *before* content-negotiation so its `after()` runs *after* negotiation has transcoded the body (afters run in reverse): the weak FNV-1a validator then describes the final negotiated representation, and a JSON validator never validates a text/plain one (a matching `If-None-Match` on GET/HEAD 200 converts the response to 304 with an empty body; ETag, Last-Modified, Cache-Control, and `Vary` are preserved). Cache policy by route: list `public, max-age=0, must-revalidate, stale-while-revalidate=30` (Last-Modified = collection max timestamp via `db_todo_max_timestamp()`), single todo `private, max-age=5, must-revalidate, stale-while-revalidate=15` (Last-Modified from the entity body), other `/api/` reads `no-cache`, mutations/errors `no-store`, static `public, max-age=3600` (header set on the response object; static sends bypass it — see known issues). Conditionals follow RFC 9110 §13 precedence, gated first by request directives (RFC 9111 §5.2): `Cache-Control: no-cache` / `no-store` / `max-age=0` suppress 304 entirely (full 200, validators emitted; `max-age=N>0` does not block; `max-stale` is parsed/tracked but inert at an origin). Otherwise a present `If-None-Match` (even empty/non-matching) decides alone; only its absence falls back to `If-Modified-Since` (`lm <= ims` → 304, malformed dates ignored). Separately, `only-if-cached` on `/api/` short-circuits in `cache_before` against the LRU (key `METHOD:path:negotiated-media`, HEAD via GET): HIT serves the stored 200 + `Age` + `X-Cache: HIT`, MISS answers 504 + `no-store` + `X-Cache: MISS` (RFC 9111 §5.2.1.7); cacheable todo 200s are stored on the way out (`X-Cache: MISS`, skipped for request `no-store`), and every `/api/` mutation invalidates the todo prefixes before dispatch. Executed after-hooks preserve HIT/MISS verbatim. Inside the SWR window (`age > max_age && age <= max_age+swr`) a HIT instead tags `X-Cache: STALE-REVALIDATING` and enqueues a background refresh (`todo_cache_refresh` rebuilds the envelope/entity + ETag from SQLite on a pool worker; deduped per key, bounded queue); destroy drains queued jobs and joins workers before freeing nodes, and `db.c` opens FULLMUTEX so workers + request threads share the handle safely. Routes: list, **reorder before `:id`** (so `reorder` is never captured as an id), get, create, update, delete — all registered in `main.c`.
- **Shared mutable state is minimal:** SQLite handle (FULLMUTEX — serialized; shared by request threads + LRU refresh workers), immutable route table, mutex-guarded tracking arrays, and the mutex-guarded LRU response cache + refresh pool (deep-copy snapshots; workers joined at destroy after drain+join, before `db_close`). Everything per-connection is thread-local.

## 5. Data & persistence

- Single SQLite database (`todos.db` in CWD, configurable), one handle opened FULLMUTEX + WAL (`busy_timeout=5000`, `synchronous=NORMAL`); every operation serialized by the static `g_db_lock` (public wrappers lock once, `*_locked` helpers never re-lock — insert+rowid+re-read is atomic), so request threads and SWR refresh workers cannot race or surface `SQLITE_BUSY`. `db_close` checkpoints WAL (`TRUNCATE`) before closing. Prepared statements with bound parameters everywhere — no string-built SQL, no injection surface.
- Schema/migrations in `db_init` (incl. legacy columns); CRUD, newest-first paging (`last_modified` DESC, `id` DESC tie-break), case-insensitive `LIKE` search (with `%`/`_` escaping in the Go port; C literal), transactional reorder (ranks 0/1024/…).
- Timestamps are whole seconds (`time(NULL)`); rapid writes share a second and ordering falls back to `id`.

## 6. Error taxonomy

| Failure | Surface | Path |
|---------|---------|------|
| Body > 4 MiB (CL or chunked) | `400 {"error":"Payload too large"}` + close | parser `-2` → thread loop |
| Malformed request / EOF mid-request | silent close | parser `-1` |
| Unacceptable `Accept` | `406` plain text, handler never runs | negotiation interceptor short-circuit |
| `If-None-Match` matches, or (absent INM) `lm <= If-Modified-Since` (GET/HEAD 200) | `304 Not Modified`, empty body, ETag + Last-Modified + Cache-Control + `Vary` preserved | cache after-hook precondition evaluation (INM precedence; suppressed by request `no-cache`/`no-store`/`max-age=0`) |
| `only-if-cached` on `/api/` | LRU HIT: stored `200` + `Age` + `X-Cache: HIT` (stale-in-window: `STALE-REVALIDATING` + background refresh); miss: `504` + `no-store` + `X-Cache: MISS`, handler never runs | cache before-hook short-circuit (+ worker pool) |
| Path traversal (`..`) | `400 {"error":"Invalid path"}` + close | static serving, pre-`stat` |
| Unknown route / wrong method | `404 {"error":"Not Found"}` | dispatcher fallthrough |
| Bad JSON / missing title / bad ids | `400 {"error":"…"}` | handlers |
| DB error | `500 {"error":"…"}` | handlers |
| Accept fatal error | run returns `-1`, main exits 1 | accept loop |

Every error path frees owned request/response memory (`http_request_free`/`http_response_free`); multi-resource functions use `goto cleanup`.

## 7. Build & test architecture

- **Makefile is the only build description.** Targets: `all`, `clean`, `test`, `test-unit`, `test-full`, `san`, `vg`, `perf-bin`, `stress-san`. Objects/binaries → `build/` (gitignored), with per-variant trees (`build/san|vg|perf/`) so sanitizer flags never contaminate profiling builds. External deps auto-detected (`pkg-config` → Homebrew/distro prefixes → bare `-l`); `make` alone works on Linux (glibc **and** Alpine/musl), macOS, and MSYS2/MinGW64. C23, `-Wall -Wextra -Wpedantic`, warning-free.
- **Test ladder** (§6): unit binaries per module (`test_http`, `test_rest`, `test_json`, `test_db`, `test_lru` — `LIB_OBJS` = everything except `main.c`, which is why `main.c` stays wiring-only) → quick round-trip → integration shell suite driving the real binary (empty/minimal/repetitive/large/binary/random/ corrupt inputs) → diagnostics: `server_san` (ASan/UBSan), `server_vg` (Valgrind/`leaks`), `server_perf` — three binaries, never mixed; any new warning or sanitizer hit is a regression.

## 8. Key design decisions

- **core/business split** — mechanism (`core`: sockets, routing, JSON) vs policy (`business`: todos). Dependencies flow one way; core could serve any REST API unchanged.
- **Thread-per-connection, tracked + joinable** — simplest correct model for a learning server; tracking exists so shutdown can drain. No pool, no event loop.
- **Byte-wise reads (`recv(fd,&c,1)`)** — the pipelining invariant: greedy buffered reads would swallow the next keep-alive request. Cost: one syscall per byte.
- **Chain of Responsibility** — `before()==false` short-circuits routing but afters of executed links still run (406s get logged).
- **Static escape hatch + single traversal guard** — unmatched GETs fall through to `public/`; the `..` substring check runs on the already-decoded path (catches `%2e%2e`) before any `stat`.
- **Limits as constants** — header/query/body/route caps in `http.h`/`rest.h`; the 5s/10s timeouts are shutdown infrastructure (idle threads must die inside the drain budget), not tuning knobs.
- **Ownership discipline** — heap-owned headers/query/body freed on every path including the `-2` early exit; `goto cleanup` in multi-resource functions.
- **SQLite over a file store** — atomic transactions (reorder), bound-parameter safety, `LIKE`/ordering in SQL instead of per-handler file parsing. One FULLMUTEX+WAL handle serialized by `g_db_lock` (defense in depth: FULLMUTEX alone suffices for safety; the app mutex makes compound ops atomic and would stay correct even under NOMUTEX).
- **Hand-written JSON parser** — zero deps beyond libsqlite3, explicit ownership, surrogate-pair decoding the payloads need (documented cost: numbers are `double`).
- **POSIX-first portability** — sockets/pthreads/signals only, `-D_POSIX_C_SOURCE=200809L` pins the feature set.
- **Two-level admission, no permit leaks** — global cap parks the accept loop on `clients_under_cap` (backlog queues, fds never dropped); per-route permits are held only across the handler call, queue `wait_timeout_ms` (MONOTONIC) before 429 + `Retry-After`, and `rest_app_stop` broadcasts `slot_freed` so waiters answer 503 instead of hanging teardown. `0` = unbounded at both levels. (`main.c`: 32 global; POST 8 + 250 ms queue.)
- **Mutex-guarded linear LRU + bounded SWR pool** — cap 256 with deep-copy snapshots on both put and get (no aliasing between threads); linear scan beats hashing at this size and keeps the module dependency-free. Lookup never expires by age for origin responses (mutations invalidate); inside the SWR window a HIT serves stale + enqueues a deduped background refresh (4 workers, 64-deep ring, never blocks the client). Destroy drains the queue and joins workers before freeing nodes; `db.c` is FULLMUTEX so workers and request threads share the handle safely.

[← Back to README](../README.md)
