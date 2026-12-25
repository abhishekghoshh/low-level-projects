# Architecture (comprehensive)

[← Back to README](../README.md)

From-scratch HTTP/1.1 REST todo server in **Rust**: raw `libc` syscalls own the wire (`socket/bind/listen/accept/recv/send`), a hand-written parser owns HTTP framing (incl. chunked bodies in both directions), a hand-written router owns dispatch, and `std::thread` owns concurrency (one thread per connection, exactly like the C pthread-per-client model). No web framework, no async runtime, no `std::net` types anywhere — rusqlite (bundled SQLite) and serde_json own only SQL and JSON. A function-for-function port of `c/http11_server`; the syscall Rosetta stone is in [01 · Architecture & Request Lifecycle](./01-architecture-and-lifecycle.md). Deep dives: [02 · Algorithm Walkthrough](./02-algorithm-walkthrough.md), [03 · Function Reference](./03-function-reference.md).

---

## 1. System overview

Single process. The main thread installs `sigaction` handlers (first signal sets an `AtomicBool`; a second `_exit(1)`s from inside the handler), opens the store, builds the app **with interceptor + route registration right in `main()`** (C `main.c` parity), spawns the accept loop on a helper thread, and polls the stop flag every 100 ms. Each connection runs on its own tracked `std::thread`. The kernel boundary is one crate (`libc`) behind one module (`core::socket`); every `unsafe` block carries a WHY comment.

```mermaid
flowchart TB
    subgraph MAIN["src/main.rs — wiring + registration"]
        CFG["env/argv config · DB open"] --> REG["App::new · interceptors · routes · static dir"]
        SIG["sigaction handlers<br/>1st → AtomicBool · 2nd → _exit(1)"] --> REG
    end
    subgraph CORE["src/core — framework (C src/core + include)"]
        direction LR
        SOCK["socket.rs<br/>OwnedFd + syscalls"] --> HTTP["http.rs<br/>parse · frame · static"]
        HTTP --> REST["rest.rs<br/>dispatch · negotiate · route limits"]
        REST --> SRV["server.rs<br/>accept · cap · drain"]
        LRU["lru_cache.rs<br/>bounded LRU + SWR pool"]
    end
    subgraph BIZ["src/business — todo domain"]
        INT["interceptors.rs<br/>logger · cache · negotiation · headers"]
        HND["todo_handlers.rs<br/>CRUD handlers"]
        DB["db.rs · TodoStore<br/>Arc&lt;Mutex&lt;Connection&gt;&gt;"]
        INT --> HND --> DB
        INT --> LRU
    end
    REG --> REST
    SOCK -.-> OS["kernel: libc socket syscalls"]
    DB -.-> SQL[("SQLite<br/>todos.db")]
```

## 2. Module map

| Module | Files | Responsibility | Key entry points |
|--------|-------|----------------|------------------|
| Wiring | `src/main.rs` | env/argv config (`PORT`/`TODOS_DB`/`PUBLIC_DIR`, `--port`/`--db`/`--public`, positional port), `SIGPIPE` ignore, `sigaction` flag handlers, DB init, LRU init + SWR pool, **interceptor + route registration in `main()`**, accept-thread spawn, 100 ms stop poll, exactly-once `shutdown_app` teardown (stop → timed drain → destroy server → destroy LRU → WAL checkpoint) | `main()`, `on_signal()`, `parse_config()`, `install_signal_handlers()`, `shutdown_app()` |
| FD layer | `src/core/socket.rs` | `OwnedFd` RAII (closes on drop — incl. panic paths) + every socket syscall, EINTR-retried: `bind_listen`, `accept`, `local_port` (`getsockname`, ephemeral ports for tests), `read_line` (byte-wise `recv(1)`), `recv_exact`, `send_all`, `set_client_timeouts` (5s/10s), `peer_ip` (`getpeername` + hand-rolled dotted-quad — `inet_ntop` is not exposed on all platforms), `shutdown_fd`/`try_shutdown_fd` | `bind_listen`, `accept`, `read_line`, `recv_exact`, `send_all` |
| Wire types | `src/core/http.rs` | `Request`/`Response` (+ `sent` flag = C `status_code=0` sentinel), `ParseError` (`Oversized` = C `-2`), header/query lookups, URL decode, chunked token detection | `parse_request`, `send_headers/send_chunk/finish_chunked/send_response`, `guess_mime_type`, `serve_static_file` |
| Router | `src/core/rest.rs` | `App` (server + state `Arc<dyn Any>` + routes + interceptors + static dir + `shutting_down`), registration-order `:param` matching (`match_route`, ≤16 params), interceptor chain (befores head→tail, afters reverse over *executed*), per-route concurrency admission (timed queue → 429, shutdown → 503), static fallback / 404, `Accept` negotiation, typed `CacheMeta`/`ReqCacheControl` scratch | `App::new/add_route/add_route_with_limit/add_route_with_policy/add_interceptor/set_static_dir/set_state/set_max_threads`, `dispatch`, `negotiate_accept`, `media_mime` |
| Server | `src/core/server.rs` | Accept loop, thread-per-connection, dense `client_fds` registry (grow 64→×2) + join/reap tracking, global thread cap (accept-loop parking), timed drain (MONOTONIC, force-shutdown never close), force-close stragglers, join | `Server::new/run/stop`, `set_max_threads`, `wait_clients[_timeout]`, `destroy`, `ConnectionCallback` |
| Response cache | `src/core/lru_cache.rs` | Thread-safe bounded LRU (cap 256, mutex+condvar, deep-copy snapshots) of todo 200s keyed `METHOD:path:media`; `only-if-cached` HIT/MISS + mutation prefix invalidation; bounded SWR refresh pool (4 workers, 64-deep ring, per-key dedup) rebuilding stale entries off-thread | `LruCache::new/put/get/invalidate_prefix`, `enable_refresh_pool`, `schedule_refresh`, `destroy` |
| Transcoder | `src/core/plain.rs` | JSON→plain-text used by negotiation (C `json_to_plain_text`) | `json_to_plain_text`, `format_due` |
| Domain (chain) | `src/business/interceptors.rs` | request-logger (stamps `Instant` in `attrs[0]`), cache (route-aware `Cache-Control`, `Last-Modified` IMF-fixdate, FNV-1a weak ETag + `If-None-Match`/`If-Modified-Since` → 304, LRU-backed `only-if-cached`, SWR + `todo_cache_refresh`), content-negotiation (`/api/` only; 406 short-circuit), common-headers (`X-Framework`) | `log_before/after`, `cache_before/after`, `todo_cache_refresh`, `content_negotiation_before/after`, `headers_before` |
| Domain (handlers) | `src/business/todo_handlers.rs` | Todo CRUD/reorder on `&Context`/`&mut Response`; chunked list | `list_todos`, `get_todo`, `create_todo`, `update_todo`, `reorder_todos`, `delete_todo` |
| Domain (store) | `src/business/db.rs` | `TodoStore` = `Arc<Mutex<Connection>>`, WAL + busy-timeout + synchronous=NORMAL pragmas, bound-param SQL, paging/order, transactional reorder, collection max timestamp, WAL checkpoint on close | `TodoStore::open/from_connection/max_timestamp/checkpoint_wal`, `Todo/TodoFilter/TodoPage` |
| Surface | `src/lib.rs` | Library re-exports (`TodoStore`, handlers, `negotiate_accept`, `MediaType`, cache types) — everything except `main.rs` wiring, C `LIB_OBJS` parity for tests | — |

**Registration order is semantics** (in `main()`): interceptors request-logger → **cache** → content-negotiation → common-headers (cache before negotiation so its `after()` runs *after* transcoding — the validator describes the final representation); routes `GET /api/todos`, **`PUT /api/todos/reorder` before `:id`**, get, create, update, delete; static dir `./public` (configurable); global cap 32; per-route caps list 16, reorder 8, single-GET 32, POST 8 + 250 ms queue, PUT/DELETE `:id` 8.

## 3. Request lifecycle (one connection)

```mermaid
sequenceDiagram
    participant C as Client
    participant T as connection thread
    participant D as dispatch (rest)
    participant S as TodoStore (SQLite)
    C->>T: GET /api/todos?done=false HTTP/1.1
    T->>T: set_client_timeouts (5s/10s)<br/>parse_request — byte-wise lines, exact body
    T->>D: dispatch(req, res)
    D->>D: logger stamp → negotiation (Vary/406) → X-Framework
    D->>S: list_page(filter) (bound params, mutex)
    S-->>D: TodoPage (rank ASC, modified DESC, id DESC)
    D->>D: afters reverse: transcode if plain · log "[ip] METHOD path -> status (N us)"
    D-->>T: Response (chunked=true for list)
    T-->>C: send_response — CL xor chunked ≤1024 B frames
    Note over T,C: loop while keep-alive && running, else drop fd (close)
```

1. **Accept + spawn.** `accept()` EINTR-retried; each connection becomes one `std::thread`, tracked by fd + `JoinHandle`; the dense `client_fds` registry count is incremented BEFORE spawn (rolled back on failure), parking on `clients_under_cap` while at the global cap (fd held, never dropped).
2. **Timeouts, then parse loop.** 5s recv (idle threads exit) / 10s send (stuck peers can't pin a thread past drain). Lines are read **byte-wise** (`recv(fd,&c,1)`) so a pipelined next keep-alive request is never over-read; body is read exactly — chunked wins over `Content-Length` (hex sizes, `;ext` stripped, trailers consumed). Oversized → `ParseError::Oversized` → `400 Payload too large` + close; other parse errors → silent close.
3. **Dispatch.** Befores head→tail; first `false` short-circuits (406 or an `only-if-cached` HIT/504 — handler never runs, afters of executed links still run). Routes match registration order, `:param` ≤16; the handler runs under its route's concurrency permit (saturated → queue → 429 + `Retry-After`; shutdown → 503). Unmatched GET → static fallback (`/`→`index.html`; `..` incl. `%2e%2e` → `400 Invalid path` on the wire; sets `Response::sent` so the loop skips its own send). Else `404 {"error":"Not Found"}`.
4. **Handle + send.** Handlers call `TodoStore`; the list handler sets `chunked=true`. Afters in reverse: negotiation transcoding happens in-place (chunked plain lists *stay* chunked), then the cache after-hook tags/stores/revalidates the final representation, then the logger prints. `send_response` emits status line, one framing header, `Connection:`, custom headers (user CL/TE/Connection skipped), body in ≤1024-byte frames + terminator when chunked.

## 4. Concurrency & shutdown

```mermaid
stateDiagram-v2
    [*] --> Serving: App::new (bind/listen) + accept thread
    Serving --> Draining: 1st SIGINT/SIGTERM<br/>(handler sets AtomicBool)
    Draining --> Exited: stop_shared ≤5s → join → drop store → exit 0
    Draining --> ForcedExit: 2nd signal<br/>(libc::_exit(1) in handler)
    Exited --> [*]
    ForcedExit --> [*]
```

- **Thread-per-connection, tracked.** Mirrors C pthread-per-client. Two mutex+condvar tables: the join list (`(fd, JoinHandle)` slots + a reap list for threads finished before stop — stop snapshots live handles up front, C's pre-wait rule) and the dense `client_fds` registry (the exact live count; counted BEFORE spawn so waits never observe a spurious zero).
- **Two-level admission, no permit leaks.** Global cap (32 in `main`) parks the accept loop on `clients_under_cap` (backlog queues, fds never dropped; raising wakes it, stop wakes it). Per-route permits are held only across the handler call; queue `wait_timeout_ms` (MONOTONIC `Instant` deadlines) before 429 + `Retry-After`, and `stop` broadcasts `slot_freed` so waiters answer 503 instead of hanging teardown. `0` = unbounded at both levels.
- **`stop`, in order:** claim exactly-once → broadcast `clients_under_cap` → clear `running` → `shutdown(SHUT_RDWR)` + `close` listener **plus self-connect wakeup** (macOS does not wake blocked `accept()` on listener shutdown — verified by test; the pending connection is accepted and discarded, `run` sees `!running` and exits) → `shutdown(SHUT_RD)` every tracked fd (idle readers wake EOF; in-flight handlers keep their send side) → condvar-wait ≤5 s → force `shutdown(SHUT_RDWR)`+close stragglers → join snapshot ∪ reap list. Idempotent. Main then runs the timed drain (`wait_clients_timeout`, forced count logged), `destroy`, LRU-pool destroy (joins SWR workers), WAL checkpoint, prints `Shutdown complete.`, exits 0.
- **Signals are flag-only in the handler** (`AtomicBool` store + `_exit(1)` on the second — both async-signal-safe). `SA_RESTART` is deliberately OFF so blocking syscalls wake with `EINTR`, which the loops retry explicitly. `SIGPIPE` is ignored so a dead peer yields `EPIPE` from `send`, not process death.
- **`OwnedFd` RAII** is the Rust answer to C's manual `close` discipline: every fd is owned exactly once and closed on drop — including panic/unwind paths C had to audit by hand. `unsafe` is confined to syscall call sites, each with a WHY comment (fd validity, buffer liveness, `sigaction` layout), plus the logger's documented `Box<Instant>` pointer word. The LRU/pool module is zero-`unsafe`.
- **State sharing:** `TodoStore` behind `Mutex` (single connection, C parity — request threads + SWR workers); immutable route/interceptor tables after `main()` registration; the process-wide `AppState` bundle (store + LRU cache) shared via the context state slot; per-request `Context` scratch (`attrs` pointer word for the logger, typed `cache_meta` for the cache link — C's `attrs[1]` without the pointer round-trip, §9).

## 5. Data & persistence

rusqlite with the bundled SQLite; every query uses bound parameters. Opened with C's pragmas exactly (`journal_mode=WAL`, `busy_timeout=5000`, `synchronous=NORMAL`); every operation holds the single `Mutex<Connection>` for its whole critical section (compound create/update use short sections + re-read, never nested), so request threads and SWR refresh workers cannot race; `db_close`'s WAL checkpoint is `checkpoint_wal()` (`wal_checkpoint(TRUNCATE)`) at shutdown. `TodoStore::from_connection` lets tests run against an in-memory DB. Ordering: manual rank ASC (unranked last), `last_modified` DESC, `id` DESC. Reorder is transactional with cross-section flips — semantics identical to C `db.c` (and to Go, by port parity).

## 6. Error taxonomy

| Failure | Surface | Path |
|---------|---------|------|
| Body > 4 MiB (CL or chunked) | `400 {"error":"Payload too large"}` + close | `ParseError::Oversized` |
| Malformed request / EOF / timeout | silent close | `ParseError` other variants |
| Unacceptable `Accept` | `406` plain text, handler not called | negotiation `before=false` |
| `If-None-Match` matches, or (absent INM) `lm <= If-Modified-Since` (GET/HEAD 200) | `304 Not Modified`, empty non-chunked body, ETag + Last-Modified + Cache-Control + `Vary` preserved | cache after-hook precondition evaluation (INM precedence; suppressed by request `no-cache`/`no-store`/`max-age=0`) |
| `only-if-cached` on `/api/` | LRU HIT: stored `200` + `Age` + `X-Cache: HIT` (stale-in-window: `STALE-REVALIDATING` + background refresh); miss: `504` + `no-store` + `X-Cache: MISS`, handler never runs | cache before-hook short-circuit (+ SWR pool) |
| Route permit queue timeout | `429 {"error":"Too Many Requests for endpoint"}` + `Retry-After` (ceil seconds, min 1) | `Route::acquire` timeout |
| Route permit during shutdown | `503 {"error":"Server shutting down"}` + `Retry-After: 1` | `App::stop` broadcast |
| Path traversal (`..`, incl. `%2e%2e`) | `400 {"error":"Invalid path"}` | `serve_static_file` (`StaticOutcome`) |
| Unknown route / wrong method | `404 {"error":"Not Found"}` | dispatch fallthrough |
| Bad JSON / missing title / bad ids | `400 {"error":"…"}` | `parse_json_object` → handlers |
| DB error | `500 {"error":"…"}` | handlers |

Errors are values end-to-end (`io::Result`, `ParseError`); partial outputs are removed on failure; corrupt input is a clean rejection, never a panic. Limits mirror C exactly (64 headers, 4 MiB body, 5s/10s timeouts, 1024-byte frames) — see [01](01-architecture-and-lifecycle.md).

## 7. Build & test architecture

- **Cargo** (`Cargo.toml`): deps are exactly `rusqlite` (bundled), `serde`, `serde_json`, `libc` — no framework, no async runtime, no dev-dependency test framework. `Makefile` wraps `cargo build/test` targets (`build`/`test`/`test-full`/ `test-drain`/`test-queue`/`clippy`/`fmt`).
- **Library/binary split:** `src/lib.rs` exposes everything except `main.rs` wiring, so integration tests (`tests/raw_wire.rs`) drive the real server over raw libc sockets (socket/connect/ send/recv client, literal wire-byte assertions: status lines, chunked framing + terminator, keep-alive reuse, HTTP/1.0 close, malformed close, oversized → 400, chunked POST, traversal → 400, static, 404, full CRUD + reorder, cache validators/304/ only-if-cached/SWR, route queue 200/429/503, global cap). Unit tests live in-module (`#[cfg(test)]`) per module, mirroring C's one-binary-per-module.
- **Gates:** `cargo build` (0 warnings), `cargo test` (73 tests: 54 lib + 1 bin + 18 raw-wire), `cargo clippy -- -D warnings`, `cargo fmt --check`, shell smoke (`tests/test_http11_server.sh`, incl. cache Test 5 parity + SIGTERM exit 0), and the §6 grep proving zero axum/tokio/hyper/`std::net` identifiers. TSan has no stable equivalent (`-Z sanitizer` is nightly) — `cargo test` is the harness here; see §7 of [10 · Features](./10-features.md).

## 8. Key design decisions

- **Thread-per-connection, tracked** — C pthread model ported faithfully; tracking exists for drain, not for a pool. `OwnedFd` RAII replaces C's hand-audited `close` on every path (the one structural improvement over a literal port).
- **Byte-wise line reads** — the pipelining invariant; the parser holds no buffer state (`read_line(fd, cap)` mirrors C exactly).
- **Registration in `main()`** — interceptors + routes wired exactly as C `main.c`; helpers supply fn pointers only (`HandlerFn`, `InterceptorBeforeFn`/`AfterFn` — closures over `Arc` state where needed, no `user_data` void* threading).
- **C limits preserved verbatim** — 64 headers, 4 MiB body → `400 Payload too large` before dispatch, 5s/10s timeouts, 1024-byte chunk frames, ≤16 path params, `..` substring guard as the sole traversal check.
- **Self-connect accept wakeup** — the macOS `accept()`-on-shutdown hang solved in 15 lines and pinned by a test (§9); Linux needs neither but is unharmed.
- **Registration order is semantics** — interceptors: logger, cache, negotiation, headers. The cache link sits *before* negotiation so its `after()` runs *after* transcoding (afters run in reverse): the weak FNV-1a validator then describes the final negotiated representation, and a JSON validator never validates a text/plain one. Conditionals follow RFC 9110 §13 precedence, gated first by request directives (RFC 9111 §5.2). Separately, `only-if-cached` on `/api/` short-circuits in `cache_before` against the LRU; cacheable todo 200s are stored on the way out (`X-Cache: MISS`); every `/api/` mutation invalidates the todo prefixes before dispatch. Inside the SWR window a HIT tags `STALE-REVALIDATING` and enqueues a deduped background refresh (`todo_cache_refresh` rebuilds the envelope/entity + ETag from SQLite on a pool worker).
- **Mutex-guarded linear LRU + bounded SWR pool** — cap 256 with owned snapshots on both put and get (no aliasing between threads); linear scan beats hashing at this size and keeps the module dependency-free. Lookup never expires by age for origin responses (mutations invalidate); inside the SWR window a HIT serves stale + enqueues a deduped background refresh (4 workers, 64-deep ring, never blocks the client). Destroy drains the queue and joins workers before freeing nodes; the store is `Mutex`-serialized so workers and request threads share it safely.
- **POSIX-only by design** — `libc` syscalls, `std::thread`, no async; Windows would need a Winsock `socket.rs` backend (out of scope, as with C).

[← Back to README](../README.md)
