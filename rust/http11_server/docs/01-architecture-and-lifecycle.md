# 1. Architecture & Request Lifecycle

[← Back to README](../README.md)

HTTP/1.1 REST todo server in Rust — a **from-scratch** reimplementation of the C23 server in `../../../c/http11_server`: raw `libc` syscalls own the wire (socket/bind/listen/accept/recv/send), a hand-written parser owns HTTP framing (incl. chunked bodies in both directions), a hand-written router owns dispatch, `std::thread` owns concurrency (one thread per connection, exactly like the C pthread-per-client model), and rusqlite/serde_json own only SQLite and JSON. No web framework, no async runtime, no std networking types anywhere.

Three segments, one module per concern, mirroring the C layout:

```text
http11_server/ (Rust)
├── Cargo.toml / Cargo.lock   # rusqlite(bundled), serde, serde_json, libc
├── Makefile                  # thin Cargo wrappers
├── README.md                 # TOC only
├── docs/                     # this documentation set
├── public/                   # frontend, copied verbatim from C
├── src/
│   ├── main.rs               # WIRING ONLY: config, DB init, registration,
│   │                         #   signals, run/stop (C main.c)
│   ├── lib.rs                # library re-exports (C LIB_OBJS-except-main)
│   ├── core/
│   │   ├── mod.rs
│   │   ├── socket.rs         # OwnedFd RAII + every socket syscall
│   │   ├── http.rs           # parse/framing/MIME/static (C http.c/http.h)
│   │   ├── rest.rs           # App router + interceptor chain + negotiation
│   │   ├── server.rs         # accept loop, thread-per-conn, drain, global cap (http_server_*)
│   │   ├── lru_cache.rs      # bounded LRU + SWR pool (C lru_cache.c)
│   │   └── plain.rs          # JSON→plain transcode (C interceptors.c)
│   └── business/
│       ├── mod.rs
│       ├── db.rs             # TodoStore (C db.c)
│       ├── todo_handlers.rs  # CRUD/reorder handlers (C todo_handlers.c)
│       └── interceptors.rs   # logger/negotiation/headers (C interceptors.c)
└── tests/
    ├── raw_wire.rs           # raw libc client: literal wire-byte assertions
    └── test_http11_server.sh # curl end-to-end smoke (C test_http11_server.sh)
```

## C → Rust syscall mapping

Every framework behaviour is ported function-for-function; the table below is the syscall-level Rosetta stone.

| Concern | C (`c/http11_server`) | Rust (this crate) |
|---|---|---|
| Listener setup | `socket/bind/setsockopt(SO_REUSEADDR)/listen` in `http_server_init` | `core::socket::bind_listen` (BACKLOG ≤0 → 64) |
| Accept | `accept()` + EINTR retry, pthread per client | `core::socket::accept` + `std::thread` per connection (`core::server`) |
| Ephemeral port | — (C never bound 0) | `getsockname` via `core::socket::local_port` (tests) |
| Line reading | `read_line`: byte-wise `recv(fd,&c,1,0)` | `core::socket::read_line` (identical; no over-read on keep-alive) |
| Exact reads | `recv_exact` loop | `core::socket::recv_exact` |
| Writes | `send_all` loop | `core::socket::send_all` |
| Client timeouts | `SO_RCVTIMEO=5s`/`SO_SNDTIMEO=10s` | `core::socket::set_client_timeouts` (same values) |
| Peer IP | `getpeername`+`inet_ntop` | `core::socket::peer_ip` (getpeername + manual dotted-quad; libc inet_ntop is not exposed on all platforms — byte-identical output) |
| Request parse | `http_parse_request` (http.c) | `core::http::parse_request` (step-for-step port) |
| Chunked decode | `read_chunked_body` (ext/trailers, cap → -2) | `core::http::read_chunked_body` (cap → `ParseError::Oversized`) |
| Response framing | `http_send_headers/chunk/finish_chunked/send_response` | `core::http::send_headers/send_chunk/finish_chunked/send_response` (1024-byte frames) |
| MIME/static | `http_guess_mime_type`, `http_serve_static_file` | `core::http::guess_mime_type`, `serve_static_file` (+ `StaticOutcome`) |
| Routing | `rest.c` `dispatch_request`/`match_route` | `core::rest::dispatch`/`match_route` (registration order, `:param`) |
| Interceptors | `rest_interceptor_t` list, before head→tail, after reverse | `core::rest::Interceptor` fn-pointer chain (same order semantics) |
| Negotiation | `rest_negotiate_accept`/`rest_media_mime` | `core::rest::negotiate_accept`/`media_mime` |
| Server/drain | `http_server_run/stop` (track, condvar wait ≤5s, force-close, join) | `core::server::Server::run/stop` (+ accept self-connect wake-up, §9) |
| Global cap | `http_server_set_max_threads` (accept parks, fd held) | `Server::set_max_threads` (same; wired 32 in `main`) |
| Timed drain | `http_server_wait_clients_timeout` (MONOTONIC, force shutdown) | `Server::wait_clients_timeout` (`Instant`; returns `(forced, timed_out)`) |
| Registry | dense `client_fds` (grow 64→×2, swap-remove) | `Clients.fds` (reserve 64, swap-remove; count == entries) |
| Route limits | `route_acquire` (timed queue → 429, shutdown → 503) | `Route::acquire` (permit across handler only; `slot_freed` broadcasts) |
| Validators | FNV-1a weak ETag + INM/IMS in cache link | `interceptors::{compute_etag, if_none_match_matches, parse_http_date}` (same chain/precedence) |
| Response cache | LRU 256 + SWR pool 4/64 (`lru_cache.c`) | `core::lru_cache::LruCache` (same caps, owned snapshots, zero unsafe) |
| SQLite pragmas | WAL + busy 5000 + synchronous NORMAL, checkpoint | rusqlite pragmas at open + `wal_checkpoint(TRUNCATE)` |
| JSON AST | `src/core/json.c` | `serde_json::Value` |
| Store | global `sqlite3*` + prepared stmts | `TodoStore` = `Arc<Mutex<Connection>>`, bound params |
| Static sentinel | `status_code = 0` (already sent) | `Response::sent` flag (+ `status_code=400` for the Invalid-path send) |
| Signals | handler sets `volatile sig_atomic_t`; 2nd → `_exit(1)` | `sigaction` handler sets `AtomicBool`; 2nd → `libc::_exit(1)` |
| SIGPIPE | `signal(SIGPIPE, SIG_IGN)` | `libc::signal(SIGPIPE, SIG_IGN)` |

## Request lifecycle

```mermaid
flowchart TB
    subgraph SRV["core::server (C http_server_run)"]
        direction LR
        LIS["accept() EINTR-safe"] --> THR["std::thread per connection"]
        THR --> LOOP["parse → dispatch → send<br/>while keep-alive"]
    end
    subgraph HTTP["core::http (C http.c)"]
        direction LR
        PARSE["parse_request<br/>line/headers/query/body<br/>chunked|CL decode"] --> FRM["send_response<br/>CL XOR chunked(1024B)"]
    end
    subgraph REST["core::rest (C rest.c)"]
        direction LR
        LOG["request-logger"] --> NEG["content-negotiation"]
        NEG --> HDR["common-headers"]
        HDR --> RTE["routes / static fallback / 404"]
    end
    subgraph BIZ["src/business — todo domain"]
        direction LR
        HND["todo_handlers"] --> STO["TodoStore<br/>Arc&lt;Mutex&lt;Connection&gt;&gt;"]
        STO --> SQL[("SQLite<br/>todos.db")]
    end
    LIS --> PARSE
    PARSE --> LOG
    RTE --> HND
    LOOP --> FRM
```

1. `bind_listen` creates the listener; the accept thread blocks in `accept()` (EINTR-retried). Each connection becomes one `std::thread`, tracked by fd+JoinHandle for shutdown.
2. The client thread sets 5s/10s socket timeouts, then loops: `parse_request` reads the request *byte-wise* for lines (never over-reading a pipelined next request), then the body exactly (chunked wins over Content-Length). Oversized → `400 Payload too large` + close; other parse errors → silent close.
3. `dispatch` runs interceptors: **request-logger** (stamps start) → **cache** (parse request directives; `only-if-cached` HIT/504 short-circuit; mutation invalidation) → **content-negotiation** (`/api/` only: negotiate, 406-short-circuit, `Vary: Accept`) → **common-headers** (`X-Framework`) → routing (handler under its route permit: queue → 429, shutdown → 503).
4. Routing matches in registration order — `/api/todos/reorder` (PUT) is registered **before** `/api/todos/:id`. Unmatched GETs fall back to static files (`public/`, `/` → `index.html`); a `..` path gets the C `400 Invalid path` on the wire; anything else is `404 {"error":"Not Found"}`.
5. Handlers call `TodoStore` (prepared/bound SQL, one mutex). The list handler sets `chunked=true`, so `send_response` frames it in ≤1024-byte chunks + terminator (no Content-Length); everything else is Content-Length framed.
6. After-hooks run in reverse over executed interceptors: negotiation transcoding happens in-place (chunked plain lists *stay* chunked — closer to C than the old framework port, §9), then the cache link applies route policy + validators + 304 + LRU store on the final representation, then the logger prints `[ip] METHOD path -> status (N us)`.

```mermaid
sequenceDiagram
    participant C as Client / browser
    participant T as client thread
    participant D as dispatch (rest)
    participant S as TodoStore (SQLite)
    C->>T: GET /api/todos?done=false HTTP/1.1
    T->>T: parse_request (byte-wise lines, exact body)
    T->>D: logger stamp → negotiation (Vary/406) → X-Framework
    D->>S: list_page(filter)
    S-->>D: TodoPage (rank ASC, modified DESC, id DESC)
    D-->>T: 200 envelope, res.chunked = true
    T-->>C: HTTP/1.1 200, Transfer-Encoding: chunked (1024B frames, no Content-Length)
    Note over D: after-hooks reverse: transcode (if plain), log "[ip] METHOD path -> status (N us)"
```

## Graceful shutdown

1. SIGINT/SIGTERM handler sets an `AtomicBool` (async-signal-safe); the main thread polls it every 100 ms (C's `select` nap) and calls `App::stop()`. A second signal `_exit(1)`s from inside the handler.
2. `App::stop` sets `shutting_down` and broadcasts every route's `slot_freed` (queued waiters answer 503), then `Server::stop`: claim exactly-once; broadcast under-cap; clear `running`; `shutdown(SHUT_RDWR)`+`close` the listener; **self-connect** to wake blocked `accept()` (macOS does not wake accept on shutdown — see §9); pre-wait join snapshot + `shutdown(SHUT_RD)` every tracked client fd (idle readers wake, in-flight handlers keep their write side); condvar-wait up to 5 s for the registry to empty; force `shutdown(SHUT_RDWR)`+`close` stragglers; join snapshot ∪ reap list. Idempotent.
3. Main runs the timed drain (`wait_clients_timeout` 5 s, forced count logged), destroys the server registry, destroys the LRU (joins SWR workers), checkpoints WAL, joins the accept thread, prints `Shutdown complete.`, exits 0.

## Why this layout

Identical fault lines to C — *wire* (`socket`/`http`), *framework* (`rest`/`server`), *domain* (`business`), *wiring* (`main.rs`) — so each syscall, parse rule, and route has one home, and the library target keeps everything except wiring testable without a process (`LIB_OBJS` parity). The banned-identifier gate (§6) proves no framework/async/stdlib-networking crept back in.
