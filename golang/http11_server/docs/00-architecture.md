# Architecture (comprehensive)

[← Back to README](../README.md)

From-scratch HTTP/1.1 REST todo server in **Go**: the entire wire stack — TCP listener, accept loop, request parser, response framing, static files, router, interceptors — is hand-written directly on POSIX syscalls via `golang.org/x/sys/unix`. **No `net/http`, no mux, no `net` sockets anywhere** (production or tests; grep-enforced in §6). SQLite (`modernc.org/sqlite`, pure Go — no cgo, no system SQLite) and `encoding/json` are the only libraries. This is a module-for-module port of `c/http11_server`; where the port *improves* on C (over-long-line handling, the macOS accept wakeup), it is documented as a deliberate deviation. Deep dives: [01 · Architecture & Request Lifecycle](./01-architecture-and-lifecycle.md), [02 · Algorithm Walkthrough](./02-algorithm-walkthrough.md), [10 · Unix Syscalls & Design Decisions](./10-syscalls-and-design-decisions.md).

---

## 1. System overview

One process, one goroutine per connection. `main` wires flags/env, the DB, and the app (interceptors + routes registered **inside `main()`**, exactly as C `main.c` does), runs the accept loop on a goroutine, and drives graceful shutdown from `os/signal`. The kernel boundary is a single dependency: every socket call goes through `golang.org/x/sys/unix` wrappers concentrated in `internal/core/socket.go` (the full 16-syscall inventory with C twins, error/EINTR policy, and rejected alternatives is §10).

```mermaid
flowchart TB
    subgraph MAIN["cmd/server/main.go — wiring + registration"]
        CFG["flags/env · DB open"] --> REG["core.NewApp · interceptors · routes · static dir"]
        SIG["signal.NotifyContext<br/>1st → drain · 2nd → exit 1"] --> REG
    end
    subgraph CORE["internal/core — framework (C src/core + include)"]
        direction LR
        SOCK["socket.go<br/>syscall wrappers"] --> PARSE["parse.go<br/>ParseRequest"]
        PARSE --> ROUTER["router.go<br/>App.Dispatch"]
        ROUTER --> RESP["response.go · static.go<br/>framing · files"]
    end
    subgraph BIZ["Domain"]
        INT["internal/server<br/>interceptor chain"]
        HND["internal/todos<br/>CRUD handlers"]
        STO["internal/store<br/>SQLite (untouched)"]
        INT --> HND --> STO
    end
    REG --> ROUTER
    SOCK -.-> OS["kernel: socket/bind/listen/accept<br/>read/write · shutdown · close"]
    STO -.-> SQL[("SQLite<br/>todos.db")]
```

## 2. Module map

| Package | Files | Responsibility | Key entry points |
|---------|-------|----------------|------------------|
| Wiring | `cmd/server/main.go` | flags/env, DB open, signal handling, **interceptor + route registration in `main()`**, run/stop | `main()` |
| Framework (syscalls) | `internal/core/socket.go` | Every `x/sys/unix` call: `Socket/SetReuseAddr/Bind/Listen/Accept/ReadLine/RecvExact/SendAll/SetClientTimeouts/PeerIP/PortOf`; EINTR policy; `unix.Read`≡`recv(...,0)` / `unix.Write`≡`send(...,0)` wrappers | see §10.2–10.3 |
| Framework (types) | `internal/core/types.go` | `Request`/`Response`/`KV`, C-identical caps (64 headers, 32 query, 16 method, 1024 path, 4 MiB body) | `NewRequest`, `HeaderValue`, `QueryValue` |
| Framework (parse) | `internal/core/parse.go` | `ParseRequest`: request line, `${'?'}` split, URL decode, headers, keep-alive resolution, chunked decode (ext/trailers) vs `Content-Length`; `ErrOversized` (C `-2`) / `ErrParse` (C `-1`) | `ParseRequest` |
| Framework (response) | `internal/core/response.go` | `SetJSON` status map, header replace-on-set, `SendHeaders` (CL **xor** chunked, user CL/TE/Connection skipped), ≤1024 B chunk frames, MIME table | `SendResponse`, `GuessMimeType` |
| Framework (static) | `internal/core/static.go` | `/`→`index.html`; `..` substring → `400 Invalid path` + close; missing/dir → `StaticNotFound` sentinel | `ServeStaticFile` |
| Framework (server) | `internal/core/server.go` | Listener lifecycle, accept loop, dense `clientFds` registry + `activeClients` counter, global cap (`SetMaxThreads`, accept-loop parking), keep-alive loop, `Stop` drain (pre-wait join snapshot + reap list) + self-connect wakeup, `WaitClients[Timeout]`, `Destroy` | `NewServer`, `Run`, `Stop`, `Destroy`, `SetMaxThreads` |
| Framework (cache) | `internal/core/lru_cache.go` | Thread-safe bounded LRU (cap 256, deep-copy snapshots, MRU promotion) + SWR refresh pool (bounded ring, per-key dedup, drain+join on destroy) | `NewLRUCache`, `Put/Get/InvalidatePrefix`, `EnableRefreshPool`, `ScheduleRefresh` |
| Framework (router) | `internal/core/router.go` | `App`/`Route`/`Interceptor`/`Context`; registration-order `:param` matching (≤16); per-route admission (cap + timed queue → 429, shutdown → 503); `Sent` flag = C `status_code=0`; `NegotiateAccept` ported from C `rest.c` | `NewApp`, `AddRoute[WithLimit\|WithPolicy]`, `AddInterceptor`, `Dispatch` |
| Domain (chain) | `internal/server/{interceptors,cache}.go` | Logger / cache (ETag, Cache-Control, Last-Modified, LRU, SWR refresh callback) / content-negotiation / common-headers links + JSON→plain transcoder. Supplies links only — registration lives in `main.go` | `CacheBefore/After`, `TodoCacheRefresh`, `LogBefore/After`, `ContentNegotiationBefore/After`, `HeadersBefore`, `JSONToPlain` |
| Domain (handlers) | `internal/todos/{handlers,json,reader}.go` | Todo CRUD on `core.Context`/`core.Response`; lenient JSON decode; chunked list | `Handler.List/Get/Create/Update/Reorder/Delete` |
| Data | `internal/store/store.go` | SQLite CRUD/paging/reorder, bound params, single connection (`MaxOpenConns(1)`, C parity). **Untouched by the core port** — handlers pass `context.Background()` | `Open`, `Create/Get/ListPage/Update/Delete/Reorder` |

**Registration order is semantics** (wired in `main()`): interceptors request-logger → cache → content-negotiation → common-headers (cache before negotiation so its after-hook hashes/stores the final body); routes `GET /api/todos`, **`PUT /api/todos/reorder` before `:id`**, get, create, update, delete — with caps: 32 global threads; list 16, reorder 8, single-GET 32, POST 8 (+250 ms queue), PUT/DELETE `:id` 8.

## 3. Request lifecycle (one connection)

```mermaid
sequenceDiagram
    participant C as Client
    participant G as serveConn goroutine
    participant A as App.Dispatch
    participant S as store (SQLite)
    C->>G: request bytes (pipelined keep-alive OK)
    G->>G: ParseRequest — byte-wise ReadLine (no over-read)<br/>headers · keep-alive resolve · body (chunked | CL, ≤4 MiB)
    G->>A: Dispatch(req, res)
    A->>A: befores: logger stamp → negotiation (406 short-circuit) → X-Framework
    A->>S: handler store call (bound params)
    S-->>A: todo / envelope
    A->>A: afters (reverse): transcode if plain · "[ip] METHOD path -> status (µs)"
    A-->>G: res (or res.Sent for static)
    G-->>C: SendResponse — CL xor chunked (≤1024 B frames)
    Note over G,C: loop while KeepAlive && running, else close
```

1. **Accept + track.** `Run` blocks in EINTR-retried `accept()`, registers the fd in the mutex-guarded set, `wg.Add(1)`, spawns `serveConn` (post-accept `!running` gate closes shutdown-race connections unhandled).
2. **Timeouts.** `SO_RCVTIMEO=5s` / `SO_SNDTIMEO=10s` — idle goroutines self-reap; a stuck peer can't outlive the drain budget.
3. **Parse.** Byte-wise `recv(1)` lines (the pipelining invariant — buffered readers would swallow the next keep-alive request into a buffer no later reader can see). Target split at `?`; path + query URL-decoded (`%XX`, `+`→space, invalid `%` literal). Headers to blank line, ≤64 stored (extras consumed). Keep-alive: 1.0 only with explicit `keep-alive`; else unless `close`. Body: chunked (token match) wins over Content-Length; both capped at 4 MiB → `ErrOversized`.
4. **Dispatch.** Befores head→tail; first `false` short-circuits (406 — handler never runs, afters of executed links still run). Routes match in registration order, `:param` ≤16. Unmatched GET → `ServeStaticFile` (`..` → 400 before any `stat`; `/` → `index.html`); sets `res.Sent`. Else `404 {"error":"Not Found"}`. Afters reverse: transcode, log.
5. **Send.** `SendResponse` unless `res.Sent`: status line, one framing header, `Connection:`, custom headers (skipping user CL/TE/Connection), body — chunked in ≤1024-byte frames + terminator.
6. **Loop or close.** `ka = req.KeepAlive && running`; `untrack` deletes from the set then closes (single close site).

**Failure handling:** oversized → `400 Payload too large` + close (C `-2`); any other parse error → silent close. During shutdown a connection answers one last request but advertises `close`.

## 4. Concurrency & shutdown

```mermaid
stateDiagram-v2
    [*] --> Serving: NewServer (socket/bind/listen) + Run
    Serving --> Draining: 1st SIGINT/SIGTERM<br/>(NotifyContext cancels)
    Draining --> Exited: Stop ≤5s → DB close → exit 0
    Draining --> ForcedExit: 2nd signal<br/>(os.Exit(1))
    Exited --> [*]
    ForcedExit --> [*]
```

- **C → Go mapping:** pthread-per-client → goroutine-per-connection; `track_client` arrays → mutex-guarded `map[int]struct{}` + `sync.WaitGroup`; condvar drain → `wg.Wait()` watcher + `select` on `time.After(budget)`; `pthread_join` → `<-done`.
- **`Stop`, in order:** clear `running` → `shutdown(SHUT_RDWR)` + `close` listener **and self-connect** (`wakeAccept` — macOS/BSD `shutdown` on a listener does not reliably wake `accept()`; Linux wakeup via `EINVAL`, self-connect is belt-and-suspenders) → `shutdown(SHUT_RD)` every tracked client (idle `recv`s wake EOF; in-flight writers keep their send side) → wait ≤5 s (`SetDrainOverrideSec` shrinks it in tests, C `drain_deadline_sec` parity) → force `shutdown(SHUT_RDWR)` stragglers → join. The bound port is cached atomically at bind time (`getsockname`) precisely so `Port()`/`wakeAccept` stay race-free after the listener closes — the race detector caught a real listener-fd race during the port (fixed by capturing `lfd` under mutex in `Run`).
- **Signals:** `signal.NotifyContext` owns the first signal; a raw `signal.Notify` channel counts the second → `os.Exit(1)` (C `_exit(1)` override). `Stop` is idempotent, safe with zero clients, and must not be called from a signal handler.
- **Shared state:** tracked-fd set (mutex), `running`/`bound` atomics, single `*sql.DB` connection. Per-connection state is goroutine-local.

## 5. Data & persistence

Single SQLite connection (`MaxOpenConns(1)` — C single-handle parity, a known throughput ceiling in §9), bound-parameter CRUD, newest-first paging with `id DESC` tie-break, transactional reorder. The store API was deliberately **not** re-shaped for the core port: handlers call it with `context.Background()` (C handlers had no cancellation plumbing either). Limits are protocol constants traced to C `#define`s — changing one breaks wire tests by design.

## 6. Error taxonomy

| Failure | Surface | Path |
|---------|---------|------|
| Body > 4 MiB (CL or chunked) | `400 {"error":"Payload too large"}` + close (body tail may RST-truncate on macOS — §9) | `ErrOversized` → `serveConn` |
| Malformed request / EOF / timeout | silent close | `ErrParse` (wrapped errno reachable via `Unwrap`) |
| Unacceptable `Accept` | `406` plain text, handler not called | negotiation `Before=false` |
| Path traversal (`..`, incl. `%2e%2e`) | `400 {"error":"Invalid path"}` + close | `ServeStaticFile` pre-`stat` |
| Unknown route / wrong method | `404 {"error":"Not Found"}` | dispatch fallthrough |
| Bad JSON / missing title / bad ids | `400 {"error":"…"}` | handlers |
| DB error | `500 {"error":"…"}` | handlers |
| Fatal accept error | `Run` returns error → `main` exits 1 | accept loop |

## 7. Build & test architecture

- **Makefile** wraps `go build/test/vet` with `CGO_ENABLED=0` (static binary — no cgo, no system SQLite). `make test-unit` = `go test ./...`; `make test-race` for the detector; `make test-full` = `tests/test_http11_server.sh` (real binary + curl). Direct deps only: `golang.org/x/sys` (syscalls) + `modernc.org/sqlite` (§10.1).
- **No stdlib HTTP client or server in tests either:** parser tests feed raw bytes over `unix.Socketpair`; wire tests start `core.Server` on `127.0.0.1:0` (ephemeral port via `getsockname`) and speak literal HTTP through hand-written `unix.Socket/Connect/ Write/Read` clients, asserting literal response bytes. 50 test functions across core/server/todos/store (verified in §6).
- **Diagnostics (§7 of the numbered docs):** race detector → benchmarks + `pprof` → `GODEBUG` runtime checks; never profile a `-race` build. Watch `ReadLine` syscall count (byte-wise by design), negotiation, and SQLite.

## 8. Key design decisions (summary — full record in §10.8–10.9)

- **No stdlib HTTP/TCP helpers anywhere** (D1) — grep-enforced; the only databases/JSON libraries allowed are `modernc.org/sqlite` and `encoding/json`.
- **Blocking fds + goroutine-per-connection** (D2) — no event loop, no `O_NONBLOCK`; C model mapped 1:1.
- **Byte-wise `ReadLine`** (D3) — the pipelining invariant; zero parser buffer state. Over-long lines drain to `'\n'` (D5, deliberate deviation from C's fixed-buffer desync).
- **`unix.Read`/`unix.Write` as `recv`/`send` flags=0** — portable across `x/sys/unix` build tags; specified identical on streams. SIGPIPE needs no handling (runtime raises it only on fds 1/2).
- **Registration in `main()`** — interceptors + routes wired exactly as C `main.c`; `internal/server` supplies links only.
- **Sole `..` traversal guard** in static serving (D11) — no second router-level guard; behavior byte-identical to C by design.
- **Self-connect accept wakeup** — the one place the port improves on a literal C translation (macOS `accept` hang); verified by wire tests asserting prompt `Stop` return.
- **IPv4/Unix-only** (D13) — `x/sys/unix`, `AF_INET`; Windows needs a Winsock backend (out of scope, as with C).
- **Store untouched** (D14) — single connection, `context.Background()` at handler call sites; throughput ceiling documented in §9.

[← Back to README](../README.md)
