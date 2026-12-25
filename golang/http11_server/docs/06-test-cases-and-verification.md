# 6. Test Cases & Verification Script

[← Back to README](../README.md)

Automated ladder: `go vet` → `go test ./...` (unit + raw-wire integration — clients are hand-written `unix.Socket/Connect/Send/Recv` code, never a stdlib HTTP client) → `make test` (build smoke) → `make test-full` (real binary + curl) → `go test -race ./...` (§7). All pass; run them in order before submitting. (50 test functions across core/server/todos/store — verified by `grep -rn 'func Test' --include='*_test.go' . | wc -l`.)

```mermaid
flowchart LR
    U["Go tests<br/>go test ./...<br/>unit + raw-wire"] --> Q["Quick check<br/>make test"]
    Q --> I["Shell suite<br/>make test-full<br/>real binary + curl, :8080"]
    I --> R["go test -race ./...<br/>(§7 diagnostics)"]
    R -- "all green?" --> OK["safe to submit"]
    U -- "no" --> FIX["fix · smallest failing<br/>package first"]
    FIX --> U
```

### How to Run the Tests

```sh
gofmt -l .            # must print nothing
go vet ./...          # must be clean
go test ./...         # core · todos · server · store (raw sockets only)
go test -race ./...   # same suite under the race detector (§7)
make test             # build/server exists and is executable
make test-full        # tests/test_http11_server.sh: static · CRUD · chunked · negotiation · errors · reorder
PORT=18080 make test-full   # alternate port if 8080 is taken
# Banned-identifier proof (must print nothing):
grep -rnE 'net/http|NewServeMux|ListenAndServe|httptest' --include='*.go' .
# Syscall inventory proof (every unix.* call site — see §10.2):
grep -rn 'unix\.' --include='*.go' internal/core/socket.go internal/core/server.go | wc -l   # 35 lines today
```

The `[ip] METHOD path -> status (µs)` log lines Go tests print are **expected** — judge by `ok`/`FAIL` and exit code.

### Manual verification (quick smoke, do all of these)

```sh
make clean && make                 # build/server created
make run                           # in another terminal:
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -d '{"title":"t1","description":"d","priority":1}'     # expect 201 + id
curl -s localhost:8080/api/todos                         # expect envelope {"items":[...],...}
curl -s localhost:8080/api/todos/1                       # expect the todo
curl -s -X PUT localhost:8080/api/todos/1 -H 'Content-Type: application/json' \
  -d '{"done":true}'                                     # expect done:true
curl -s -X DELETE localhost:8080/api/todos/1             # expect {"deleted":true}
curl -s -w ' [%{http_code}]\n' localhost:8080/api/todos/1  # expect 404
curl -s -o /dev/null -w '%{http_code} %{content_type}\n' localhost:8080/  # 200 text/html
curl -s --path-as-is 'http://localhost:8080/../src/business/db.c'  # expect {"error":"Invalid path"} [400]
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -d '{}'                                                # expect 400 title required
curl -s -i -N localhost:8080/api/todos | head -5         # expect Transfer-Encoding: chunked, no Content-Length
```

Expected server log lines per request: `[127.0.0.1] POST /api/todos -> 201 (N us)` (times vary). Logs go to stderr via `log.Printf` (unbuffered).

## Test ladder (run in this order)

| Level | Command | What it proves | Time |
| ----- | ------- | -------------- | ---- |
| 1. Unit + integration (Go) | `go test ./...` | Parser (socketpair), negotiation table, router/interceptors, framing, store, handlers, raw-wire CRUD/chunked/keep-alive/static/negotiation/shutdown | seconds |
| 2. Quick | `make test` | Binary builds and is executable | seconds |
| 3. Shell suite | `make test-full` | Real server on real HTTP traffic (CRUD + static + chunked + negotiation + reorder + errors) | seconds |
| 4. Diagnostics | `go test -race ./...` (+ §7 pprof/bench) | Data-race freedom under concurrent load | seconds–minutes |

## Level 1 — Go tests (`go test ./...`)

Go convention: `*_test.go` files beside the code they test. Coverage mirrors — and where C had no analog, extends — the C suites. **No test uses a stdlib HTTP client or server**: parse tests feed raw bytes over `unix.Socketpair`; wire tests start `core.Server` on `127.0.0.1:0` and speak literal HTTP bytes through a hand-written `unix.Socket/Connect/Write/Read` client, asserting literal response bytes.

| Package | Tests cover |
| ------- | ----------- |
| `internal/core` (parse) | Request-line/header/query parsing, URL decode (`%XX`, `+`, invalid `%` literal), keep-alive matrix (1.0/1.1 × close/keep-alive), Content-Length bodies, chunked decode incl. extensions + trailers + chunked-wins-over-CL, oversized CL/chunked → `ErrOversized`, malformed → `ErrParse`, header/query caps, no-over-read pipelining |
| `internal/core` (router) | `NegotiateAccept` full table (q-values, wildcards, specificity/order tie-breaks, q=0, garbage→JSON — ported from the deleted `internal/negotiate` suite) + `MediaType.MIME`; `matchRoute` (params, caps, strtok trailing-slash parity); registration-order win (reorder before `:id`); interceptor order + short-circuit afters; `SendResponse` framing (CL xor chunked, user CL skipped, 1024-byte frames); `ServeStaticFile` (index, css MIME, missing/dir sentinel, `..`→400+close); `GuessMimeType` table; `SetJSON` status-text map |
| `internal/core` (wire) | Raw TCP: status line + Content-Length, chunked list framing, keep-alive second request same conn, HTTP/1.0 close, malformed closes silently, oversized CL → 400 Payload too large, chunked POST, static `/`→index bytes, `..`/`%2e%2e`→400, unknown→404 JSON, graceful Stop wakes accept + refuses new conns |
| `internal/todos` | Create defaults + type-mismatch tolerance, error table (invalid/non-object/empty title), oversized direct-handler → 400, partial update + explicit `due_at:0` clear, 404-before-parse ordering, unicode/surrogate decoding, list chunked flag |
| `internal/server` | Full raw-wire stack: CRUD + envelope + `X-Framework`/`Vary`; pagination/search/done; reorder persistence + reopen; error table (400/404, wrong-method JSON 404); negotiation JSON/plain/406 (handler-not-called) + static-unaffected; static MIME + traversal (raw paths incl. `%2e%2e`); chunked POST ext+trailers + oversized-chunked status line; `JSONToPlain` shape table |
| `internal/store` | CRUD lifecycle, not-found, pagination math + newest-first/id-DESC ties, case-insensitive search (title+description), done filter, literal-`%` escaping, reorder ranks + cross-section flips, legacy-schema migration + idempotent reopen (unchanged from the stdlib port — store was never HTTP-coupled) |

Run one package alone:

```sh
go test ./internal/core/ -run TestWire -v
go test ./internal/server/ -run TestChunkedWire -v -count=3   # RST-timing sensitive; see §9
```

## Level 3 — Shell suite (`make test-full`)

`tests/test_http11_server.sh` boots `./build/server` on `$PORT` (default 8080) with a scratch DB + copied `public/`, then: static serving, CRUD round-trip, chunked POST + chunked list response headers, negotiation (JSON/plain/q-values/406/`Vary`), error paths (invalid JSON, empty title, `--path-as-is` traversal → 400), reorder persistence. Ends with `ALL TESTS PASSED!`. curl is an external client here (allowed) — the server under test is the from-scratch binary.
