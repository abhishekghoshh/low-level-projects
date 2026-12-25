# 1. Architecture & Request Lifecycle

[← Back to README](../README.md)

HTTP/1.1 REST todo server in Go (a faithful port of `c/http11_server`): the entire wire stack — TCP listener, accept loop, request parser, response framing, static files, router, interceptors — is built directly on POSIX syscalls via `golang.org/x/sys/unix`. There is **no stdlib HTTP server, mux, or TCP listener anywhere in the tree** (grep proof in §6). SQLite (`modernc.org/sqlite`, pure Go — no cgo) and `encoding/json` are the only libraries; everything else is ours.

Four layers, one package per concern. `internal/core` is the framework (C `src/core/` + `include/`), `internal/server` is the wiring segment (C `src/business/interceptors.c` + `main.c` registration), `internal/todos` owns the domain handlers (C `todo_handlers.c`), `internal/store` owns persistence (C `db.c`); `cmd/server/main.go` only wires them together.

```mermaid
flowchart TB
    subgraph SYS["OS syscalls — golang.org/x/sys/unix"]
        direction LR
        SOCK["socket(AF_INET, SOCK_STREAM)"] --> BIND["setsockopt SO_REUSEADDR<br/>bind · listen(backlog)"]
        BIND --> ACC["accept (EINTR-retried)<br/>one goroutine per conn"]
        ACC --> IO["recv (byte-wise ReadLine)<br/>send (SendAll loop)"]
        IO --> TIMEO["SO_RCVTIMEO 5s · SO_SNDTIMEO 10s<br/>getpeername · shutdown · close"]
    end
    subgraph CORE["internal/core — framework (C src/core)"]
        direction LR
        PARSE["ParseRequest<br/>line · headers · chunked/CL body"] --> ROUTEL["App.Dispatch<br/>interceptors · routes · static"]
        ROUTEL --> SEND["SendResponse<br/>Content-Length XOR chunked"]
    end
    subgraph BIZ["internal/server + internal/todos — domain"]
        direction LR
        LOG["request-logger<br/>[ip] METHOD path -&gt; status (µs)"] --> NEG["content-negotiation<br/>Accept -&gt; Vary / 406 / plain"]
        NEG --> HDR["common-headers<br/>X-Framework"]
        HDR --> HND["todos.Handler CRUD"]
    end
    subgraph DATA["internal/store — persistence"]
        STO["store.Store<br/>database/sql, bound params"] --> SQL[("SQLite<br/>todos.db")]
    end
    ACC --> PARSE
    SEND --> IO
    HND --> STO
```

Syscall sequence for the whole server lifecycle:

```mermaid
sequenceDiagram
    participant OS as Kernel (BSD sockets)
    participant S as core.Server.Run
    participant G as connection goroutine
    participant A as core.App.Dispatch
    participant H as todos.Handler / store
    S->>OS: socket(AF_INET, SOCK_STREAM)
    S->>OS: setsockopt(SO_REUSEADDR) · bind(INADDR_ANY:port) · listen(128)
    OS-->>S: listening fd (getsockname -> bound port)
    loop accept loop
        S->>OS: accept() (EINTR retry)
        S->>G: goroutine(fd) + track fd
        G->>OS: setsockopt(RCVTIMEO 5s, SNDTIMEO 10s)
        loop keep-alive
            G->>OS: recv(1) per byte (ReadLine, no over-read)
            G->>G: tokenize · decode · headers · keep-alive resolve
            G->>OS: recv_exact(CL) XOR chunked decode (cap 4MiB)
            G->>A: Dispatch(req, res)
            A->>H: handler (store, JSON)
            H-->>A: res (status/body/chunked flag)
            G->>OS: send(headers) · send(body or chunks+terminator)
        end
        G->>OS: close(fd) · untrack
    end
    Note over S,OS: Stop: shutdown+close listener, self-connect wakeup,<br/>shutdown(SHUT_RD) clients, drain ≤5s,<br/>force SHUT_RDWR stragglers
```

Request lifecycle for one connection — one goroutine per connection, keep-alive looped by hand:

1. `core.Server.Run` accepts (EINTR-retried `accept()`), tracks the fd in a mutex-guarded set, and spawns `serveConn`. `serveConn` sets `SO_RCVTIMEO 5s` / `SO_SNDTIMEO 10s` (C `set_client_timeouts`), so idle keep-alive goroutines time out and exit.
2. **Parse** (`core.ParseRequest`, C `http_parse_request`): request line read byte-wise (`recv(fd,&c,1)` → `ReadLine`) so pipelined keep-alive bytes are never swallowed; three tokens; target split at `?` (query parsed + URL-decoded, path decoded); headers to the blank line (trimmed, colon-split, capped at 64); keep-alive resolved (1.0: only explicit `keep-alive`; else unless `close`); body read exactly (chunked wins over Content-Length; both capped at 4 MiB → `ErrOversized`, the C `-2` path).
3. **Dispatch** (`core.App.dispatchInternal`, C `dispatch_request`): before-interceptors head→tail (`false` short-circuits — the 406 path), then route match in **registration order** (segment-wise; `:param` captures ≤16) or static fallback (unmatched GET → `ServeStaticFile`, whose `..` substring check answers `400 Invalid path` before any filesystem access), else `404 {"error":"Not Found"}`; then afters over executed links in reverse (negotiation transcode, logger line).
4. **Send** (`core.SendResponse`, C `http_send_response`): status line, then exactly one framing header (`Content-Length` **xor** `Transfer-Encoding: chunked`), `Connection:`, custom headers (user CL/TE/Connection skipped), blank line, body — chunked bodies in ≤1024-byte frames + `0\r\n\r\n`. Statically-served responses set `res.Sent` (the Go equivalent of C's `status_code == 0` sentinel) so the server loop does not send twice.
5. **Shutdown** (`core.Server.Stop`, C `http_server_stop`): clear `running`, `shutdown`+`close` the listener **and self-connect to wake a blocked `accept()`** (macOS/BSD `shutdown` on a listener does not reliably wake `accept` — see §9), `shutdown(SHUT_RD)` every tracked client (idle readers wake, in-flight writers keep their send side), wait ≤5s for goroutines, force `shutdown(SHUT_RDWR)` stragglers. `main()` drives this from `signal.NotifyContext`; a second signal exits 1.

Module map (arrows = "imports/calls"):

```mermaid
flowchart TB
    MAIN["cmd/server/main.go<br/>wiring only (flags · signals · run)"] --> SRVPKG["internal/server<br/>App + interceptors"]
    MAIN --> STO2["internal/store<br/>SQLite CRUD"]
    SRVPKG --> CORE["internal/core<br/>router/server/parser"]
    SRVPKG --> TODOS["internal/todos<br/>handlers"]
    TODOS --> CORE
    TODOS --> STO2
    CORE --> UNIX["golang.org/x/sys/unix<br/>syscalls only"]
    STO2 -.-> DRV["modernc.org/sqlite driver"]
```

| C module | Go module | Owns |
| -------- | --------- | ---- |
| `include/http.h` + `include/rest.h` | `internal/core/types.go` + `router.go` | Request/Response/KV, caps, media types, Context |
| `src/core/http.c` (socket calls) | `internal/core/socket.go` | fd wrappers: Socket/Bind/Listen/Accept/ReadLine/RecvExact/SendAll/timeouts/PeerIP/PortOf |
| `src/core/http.c` (parse) | `internal/core/parse.go` | ParseRequest, chunked decode, URL decode, CL parse |
| `src/core/http.c` (response) | `internal/core/response.go` | NewResponse/SetStatus/SetHeader/SetBody/SetJSON/SendHeaders/SendChunk/FinishChunked/SendResponse/GuessMimeType |
| `src/core/http.c` (static) | `internal/core/static.go` | ServeStaticFile (`/`→index, `..`→400, sentinels) |
| `src/core/http.c` (server) | `internal/core/server.go` | NewServer/Run/serveConn/Stop, tracking set, accept wakeup |
| `src/core/rest.c` | `internal/core/router.go` | App/Route/Interceptor/Context, matchRoute, NegotiateAccept |
| `src/business/interceptors.{c,h}` | `internal/server/interceptors.go` | logger / negotiation / common-headers (+ NewApp wiring) |
| `src/business/todo_handlers.{c,h}` | `internal/todos/handlers.go` + `json.go` + `reader.go` | CRUD handlers on core types |
| `src/business/db.{c,h}` | `internal/store/store.go` | SQLite (unchanged port; handlers pass `context.Background()`) |
| `src/main.c` | `cmd/server/main.go` | flags/env, DB open, signal-driven graceful stop |

For the complete per-syscall inventory (every `x/sys/unix` call, its C twin, its error/EINTR policy) and the full record of design decisions — including rejected alternatives — see [§10. Unix Syscalls & Design Decisions](10-syscalls-and-design-decisions.md).
