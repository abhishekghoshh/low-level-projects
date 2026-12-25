# 10. Features

[← Back to README](../README.md)

Complete feature inventory of `rust/http11_server` as implemented — a feature-identical port of `c/http11_server` (verified against the C code; see that tree's `docs/10-features.md` for the reference wording). For signatures and internals see [03 · Function Reference](./03-function-reference.md); for the module map and request lifecycle see [Architecture](00-architecture.md).

## Core HTTP/1.1 server (`src/core/http.rs`, `src/core/socket.rs`, `src/core/server.rs`)

### Connection handling & parsing

- Hand-written TCP server (raw `libc` `socket`/`bind`/`listen`/ `accept` in `core::socket` only — no `std::net` anywhere), accept loop on a helper thread, one **joinable, tracked `std::thread` per connection**. Per-connection `SO_RCVTIMEO=5s` / `SO_SNDTIMEO=10s` timeouts bound idle/stuck peers.
- Byte-wise request parsing (never over-reads, so pipelined keep-alive bytes stay buffered): request line, case-insensitive headers (≤64 stored), query-string decoding (`+`→space, `%XX`), keep-alive resolution (HTTP/1.1 default-on, HTTP/1.0 default-off).
- Request bodies via `Content-Length` **or** chunked decode; 4 MiB cap (`400 Payload too large`). Limits are constants in `core::http` (`MAX_HEADERS`, `MAX_QUERY_PARAMS`, `MAX_BODY_SIZE`, …), mirroring `http.h`.

### Chunked transfer coding (inbound & outbound)

- Decodes `Transfer-Encoding: chunked` requests: hex chunk sizes, `;extensions` stripped/counted, trailing CRLF, zero-length terminator, trailer headers consumed.
- Chunked responses via `Response.chunked` + `send_chunk`/`finish_chunked` streaming API, emitted in ≤1024 B frames with **no** conflicting `Content-Length` (framing header is exclusive). Plain responses use exactly `Content-Length` + raw body.

### Response construction & framing

- Status line + header builders (`set_status`/`set_header`/ `set_body`/`set_json`), case-insensitive replace-or-append header table (≤64). `send_headers` skips user-supplied CL/TE/Connection (managed framing wins, C parity).

### Static file hosting

- Serves files from a configured root (`/`→`index.html`); any `..` substring in the decoded path → `400 Invalid path` before filesystem access; missing paths/directories fall through to the dispatcher 404. MIME inference for `.html`, `.css`, `.js`, `.json`, `.png`, `.jpg`/`.jpeg`, `.gif`, `.svg`, `.ico` (plus `.mjs`/`.txt` as in the earlier port). Whole-file slurp; no `Range` support. Direct static sends bypass after-hooks on the wire (C parity — see [Known Issues](./09-known-issues.md)).

### Global thread cap (admission control)

- `max_active_threads` (0 = unbounded) via `Server::set_max_threads` / `App::set_max_threads`: the accept loop parks on `clients_under_cap` while at cap (accepted fd held open, listening backlog absorbs the queue — connections are never dropped), waking when a thread finishes, the cap is raised, or stop fires. Lowering the cap affects only future admits; live threads are untouched. Wired at **32** in `main()`.

### Dynamic socket registry & graceful drain

- Dense `client_fds` registry (grows 64→128→…) tracking **every** live client socket under the clients mutex; the live count equals the exact entry count (swap-remove on finish).
- `Server::shutdown_listener()`: listener wakeup (clears running, signals `shutdown()` on the listen fd; stop remains the sole closer) plus a self-connect wake-up for macOS `accept()` (§9).
- `Server::wait_clients()`: unbounded in-flight gate.
- `Server::wait_clients_timeout(timeout_ms) -> (forced, timed_out)`: MONOTONIC (`Instant`) timed drain returning the force-closed count; on expiry `shutdown(fd, SHUT_RDWR)` on every registered socket — never `close()` — so each thread unwinds and performs the sole close+deregister in its finish path, then waits unbounded for survivors.
- `Server::stop()`: exactly-once claim, listener close, idle wakeup, budget-bounded timed drain, pre-wait join snapshot (plus reap-list for threads finished before stop), force-close stragglers, joins all.
- `Server::destroy()`: stop → drain → free registry; idempotent.

## REST framework (`src/core/rest.rs`)

### Routing & request context

- Registration-order routing (first method+pattern wins), `:param` segment capture (≤16 params), ≤128 routes; unmatched GETs fall back to static files, then `404 {"error":"Not Found"}`.
- `Context` exposes the parsed `Request`, path params, negotiated `accept_media`, interceptor scratch (`attrs` words plus the typed `cache_meta` slot — C's `attrs[1]`, see §9), and the shared `state` (`Arc<AppState>`). Static sends use the `Response.sent` flag (C's `status_code=0` sentinel, §9).

### Interceptor chain (Chain of Responsibility)

- `before()` hooks run in registration order; a `false` return short-circuits routing. `after()` hooks run in **reverse** order over executed links only. Either hook may be `None`. ≤32 interceptors.

### Per-API concurrency limits & queueing

- Per-route `max_concurrency` cap (0 = unbounded) with a permit held **only across the handler call** — never across interceptors, sends, or shutdown waits.
- Configurable `wait_timeout_ms` queue wait on `slot_freed` (MONOTONIC `Instant` deadlines): saturated requests wait, then `429 Too Many Requests` + `Retry-After` (ceil seconds, min 1) on timeout (0 wait = immediate 429); `App::stop` sets `shutting_down` and broadcasts every route's `slot_freed`, so queued waiters wake with `503 Service Unavailable` + `Retry-After: 1` instead of hanging teardown.
- Registration: `App::add_route` (unbounded), `App::add_route_with_limit` (immediate 429), `App::add_route_with_policy` (cap + queue wait), `App::set_max_threads` (app-wide cap forwarding).

## JSON handling (`serde_json`)

- `serde_json` is the JSON mechanism (C hand-wrote an AST parser; §9 notes the shape parity). Numbers are exact (`i64`/`f64` via serde), duplicate keys keep the last (C kept the first via `json_object_get` — unobservable for this API's payloads).

## Interceptors, caching & content negotiation (`src/business/interceptors.rs`)

Registration order in `main.rs`: logger → cache → content-negotiation → common-headers. Afters therefore run common-headers → content-negotiation → cache → logger, so ETag hashing and LRU storage always see the **final transcoded** body, and the logger reports the final status (including 304/429/503 conversions).

### Request timing & logging

- Per-request start timestamp in `attrs[0]`; prints `[ip] METHOD path -> status (µs)` (μs via `Instant`).

### Content negotiation (`/api/` only)

- `Accept` parsing with `q=` weights, specificity (exact > type-wildcard > full-wildcard) and order tie-breaks.
- `Vary: Accept` set on supported types; unsupported (`406`) short-circuits before dispatch.
- JSON→`text/plain` transcoding of error objects, entities, and lists when plain text is negotiated (other shapes copied verbatim; `src/core/plain.rs`).

### Validator & Cache-Control (cache interceptor)

- Weak ETag `W/"<16 hex>"`: seeded FNV-1a 64 chained over body → Content-Type → Vary → Last-Modified; emitted on GET/HEAD 200s only. Known-answer vectors pinned in unit tests.
- Conditional evaluation (RFC 9110 §13): present `If-None-Match` (weak comparison, `*` wildcard, quoted comma lists — even empty) decides alone; absent it, `If-Modified-Since` (IMF-fixdate parse via manual UTC conversion — no TZ mutation, malformed dates ignored) with `lm <= ims` at 1-second resolution → `304`. 304s clear the body (and chunked framing, so `Content-Length: 0`) and preserve ETag, Last-Modified, Cache-Control, and Vary.
- Route-aware responses: list `public, max-age=0, must-revalidate, stale-while-revalidate=30`; single `private, max-age=5, must-revalidate, stale-while-revalidate=15`; other `/api/` reads `no-cache`; mutations and ≥400 errors `no-store`. (The static branch's `public, max-age=3600` is set on the response object only — direct static sends bypass it; see [Known Issues](./09-known-issues.md).)
- Request directives (RFC 9111 §5.2): `no-cache` / `no-store` / `max-age=0` suppress 304 entirely (full 200, validators still emitted); `max-age=N>0` parsed but non-blocking; `max-stale` parsed/tracked but inert at an origin. Quoted/spaced/ case-insensitive forms accepted.
- `only-if-cached` (`/api/` only): LRU HIT serves the stored 200 with `Age` + `X-Cache: HIT` (or `STALE-REVALIDATING` in-window, below); MISS answers `504 Gateway Timeout` + `no-store` + `X-Cache: MISS`, handler never runs. Cacheable todo 200s are stored on the way out (skipped for request `no-store`) and tagged `X-Cache: MISS`.

## LRU cache & SWR worker pool (`src/core/lru_cache.rs`)

- Bounded (cap 256), mutex-guarded LRU with deep-copy snapshots keyed `METHOD:path:media` (HEAD normalized to GET; media is the negotiated representation). Get/put promote; put evicts the LRU tail when full; linear scan (no hashing dependency).
- Snapshot: Content-Type, Cache-Control, ETag, Last-Modified, Vary, body, `stored_at`, `max_age_sec`, `swr_sec`. Lookup never expires by age — eviction is capacity-only or mutation invalidation.
- `invalidate_prefix()`: every `/api/` POST/PUT/PATCH/DELETE drops `GET:/api/todos*` + `HEAD:/api/todos*` before dispatch.
- Background pool (4 workers / 64-deep ring, `std::thread` + `Mutex`/`Condvar`): `schedule_refresh()` is non-blocking and deduped per node (`refreshing` flag); workers run the callback off-lock, `put` the fresh snapshot, then clear the flag. `destroy()` broadcasts, drains queued jobs, joins workers, then frees nodes. Triggered only on `only-if-cached` HITs inside `(max_age, max_age+swr]` (`X-Cache: STALE-REVALIDATING`, stale copy served immediately).
- Refresh callback (`todo_cache_refresh`): rebuilds byte-identical origin snapshots from SQLite (paginated envelope / single entity, text/plain transcoding, same ETag chain) on worker threads. Zero `unsafe` in this module.

## SQLite persistence & TODO app (`src/business/db.rs`, `todo_handlers.rs`, `public/`)

### Thread-safe store

- One connection behind `Arc<Mutex<Connection>>` (serialized — the race-safe equivalent of C's FULLMUTEX + `g_db_lock`): `PRAGMA journal_mode=WAL`, `busy_timeout=5000`, `synchronous=NORMAL` at open; compound create/update stay atomic (short critical sections, re-read under a fresh lock — never nested). `checkpoint_wal()` runs `PRAGMA wal_checkpoint(TRUNCATE)` at shutdown. Prepared statements with bound params only.
- Schema/migrations at open (incl. legacy `due_at`/`sort_order`).

### TODO CRUD API

Schema: `id, done, title, description, priority, due_at, sort_order, last_modified_timestamp`. Registration order is preserved in `main.rs` (reorder before `:id` so it is never captured as an id):

| Route | Behavior |
| --- | --- |
| `GET /api/todos` | Paginated envelope `{items,total,page,per_page,total_pages}`; `?search=` (case-insensitive LIKE), `?done=`, `?page=`, `?per_page=` (0 = all); manual-rank then `last_modified` DESC; chunked response |
| `PUT /api/todos/reorder` | Transactional drag-order persist (ranks 0/1024/… per done-group) |
| `GET /api/todos/:id` | Single entity or `404` |
| `POST /api/todos` | Create (`201`); JSON/title validation (`400`) |
| `PUT /api/todos/:id` | Partial overlay of present fields only |
| `DELETE /api/todos/:id` | Delete (`{"deleted":true}`) or `404` |

Configured caps in `main.rs`: 32 global threads; list 16, reorder 8, single-GET 32, POST 8 (+250 ms queue), PUT/DELETE `:id` 8. `TodoStore::max_timestamp()` drives the list `Last-Modified`.

### Frontend (`public/`)

Byte-identical to `c/http11_server/public/` (verified with `diff -r`): Materialize (CDN) single-page UI — create with title/description/priority/due-date, instant client search + debounced server `?search=`, pagination (10/page), complete/reopen toggle, edit modal, delete, and mouse + touch drag-and-drop reorder/move between sections persisted via `PUT /api/todos/reorder`.

## Shutdown (`src/main.rs`, `src/core/server.rs`)

- `sigaction` handlers (no `SA_RESTART`): first SIGINT/SIGTERM sets the `AtomicBool` stop flag (async-signal-safe; no listener shutdown from the handler — main wakes accept via stop's close+self-connect); a second signal during drain `_exit(1)`s (operator override).
- Exactly-once `shutdown_app()` (atomic-claim guard): `stop` → timed client drain (5 s, forced count logged) → `destroy_server` → LRU destroy (joins SWR workers) → WAL checkpoint + close. Signal handlers never touch allocators, mutexes, or SQLite.

## Build & test (`Makefile`, `tests/`)

Build targets (Rust idioms; stable toolchain only):

| Target | What it does |
| --- | --- |
| `make` | `cargo build --release` → `target/release/server` |
| `make test` | `cargo test` (lib unit + bin unit + raw-wire integration) |
| `make test-full` | Release build + shell E2E (`tests/test_http11_server.sh`, incl. the cache Test 5 + SIGTERM) |
| `make test-drain` | Drain/registry + global-cap unit harness (`core::server` tests) |
| `make test-queue` | Per-route queue harness (queued 200, 429 timeout, 503-on-stop) |
| `make clippy` | `cargo clippy --all-targets -- -D warnings` |
| `make fmt` / `make fmt-check` | `cargo fmt` / `--check` |
| `make clean` | `cargo clean` + `todos.db*` |

**TSan note:** the C tree's `make tsan` has no stable-Rust equivalent — `-Z sanitizer=thread` is nightly-only and must not break the stable build. `cargo test` (debug overflow checks + the concurrency assertions in the drain/queue/LRU suites) is the ASan-style harness here; see [07](./07-memory-and-performance-diagnostics.md).

Test coverage highlights: wire parsing (Content-Length + chunked, keep-alive rules), negotiation (q-values/wildcards/tie-breaks), cache policy + ETag/IMS/suppression unit tests (incl. FNV-1a known-answer vectors), DB CRUD/pagination/reorder + 8-thread contention hammer, LRU growth/eviction/pool dedup, drain growth/dense-removal/force-close, route queue admission/429/503, global-cap parking, and full CRUD + negotiation + cache + error shell scenarios against the real server.

[← Back to README](../README.md)
