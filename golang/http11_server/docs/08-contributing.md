# 7. Contributing — How to Get Started

[← Back to README](../README.md)

### 0. Set up

```sh
# install Go (see §4), then from the project root:
make            # ./build/server
make run        # http://localhost:8080
curl -s localhost:8080/api/todos   # {"items":[],...}
```

Run from the project root so `./public` and `todos.db` resolve (or pass `-static`/`-db`).

### 1. Read in this order

1. **Theory (§1–2)** — syscall lifecycle, parser invariants, dispatch.
2. **`internal/core/socket.go`** — the fd wrappers (smallest, most fundamental file; EINTR policy lives here).
3. **`internal/core/parse.go`** — request parsing incl. chunked decode.
4. **`internal/core/server.go` + `router.go`** — accept loop, tracking set, Stop/wakeup, routes/interceptors/negotiation.
5. **`internal/server/interceptors.go`** — logger/negotiation/headers + `NewApp` wiring (registration order matters).
6. **`internal/todos/handlers.go` + `json.go`** — handler patterns and lenient decoding to copy for new endpoints.
7. **`internal/store/store.go`** — bound-parameter SQL patterns.
8. **`public/app.js`** — how the frontend consumes the API.

### 2. Hard rules (enforced by review + grep)

- **No stdlib HTTP/TCP helpers anywhere** (production *or* tests): no `net/http` types, no mux, no `httptest`, no `net` sockets. Verify with the §6 grep. TCP/HTTP go through `golang.org/x/sys/unix` (`internal/core/socket.go`); `encoding/json` and the SQLite driver are the only libraries.
- EINTR-retry every blocking syscall (`accept`/`recv`/`send`) — the helpers in `socket.go` already do; use them.
- Every exported function keeps a doc comment explaining **why** (ownership, C parity, platform quirks) — this is a teaching codebase.

### 3. Make a change safely

1. Keep `gofmt -l .` empty and `go vet ./...` clean; match existing style.
2. New exported identifiers need doc comments; keep syscalls in `core/socket.go`, wire logic in `core`, cross-cutting behavior in `internal/server` interceptors, domain rules in `todos`, SQL in `store` — don't blur the C module boundaries.
3. New routes: register in `internal/server.NewApp` (literals before `:id` patterns — registration-order matching); cross-cutting behavior goes in interceptors, not handler edits.
4. New SQL: bound parameters only — never format user input into SQL.
5. **Add tests** (§6): a `*_test.go` case in the owning package (socketpair for parser work, raw-wire `unix` client for wire behavior), plus a shell-suite step if the change is user-visible; include negative cases (404/400/traversal/oversized body).
6. Re-run `go test ./...`, `go vet ./...`, `make test-full`, and (for concurrency touches) `go test -race ./...` before submitting; call out any API/output changes explicitly.

### 4. Where things live

| File | Owns | Don't put here |
| ---- | ---- | -------------- |
| `cmd/server/main.go` | wiring only: flags/env, DB open, signals, run/stop | handlers, SQL, negotiation |
| `internal/core/socket.go` | raw fd syscalls (Socket/Bind/Listen/Accept/ReadLine/…) | HTTP semantics |
| `internal/core/parse.go` | request parsing + chunked decode | routing, responses |
| `internal/core/response.go` | response building + framing | request parsing |
| `internal/core/static.go` | static files + `..` guard | routing tables |
| `internal/core/server.go` | listener, accept loop, tracking, Stop/wakeup | dispatch rules |
| `internal/core/router.go` | routes, interceptors, negotiation, static fallback | sockets |
| `internal/server/interceptors.go` | logger/negotiation/headers + `NewApp` registration | storage details |
| `internal/todos/*.go` | Todo CRUD handlers, body decode/defaults | sockets, routing tables, SQL text |
| `internal/store/store.go` | SQLite schema/migrations/CRUD/reorder | HTTP anything |
| `public/` | browser UI (`index.html`/`app.js`/`styles.css`) | server logic |

Good first tasks: add `Benchmark*` coverage (§7); a per-connection buffered reader with explicit pushback (keeping the pipelining invariant — §2/§9); `HEAD` handling on static files; range/conditional static serving; `ETag` support for `/api/todos` responses; structured logging (`log/slog` is stdlib and allowed — it is not an HTTP helper); read-only replica / WAL tuning (`-wal` DSN knob) for readers.

### 5. Submitting

Focused diffs, one concern per change; state which §6 checks you ran (and race results); flag any API JSON/status changes.

[← Back to README](../README.md)
