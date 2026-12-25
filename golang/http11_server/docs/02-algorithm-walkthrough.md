# 2. Algorithm Walkthrough

[← Back to README](../README.md)

### Serving one request end-to-end (POST /api/todos)

One goroutine per connection (`core.Server.serveConn`); the steps below run inside it. Socket calls are `golang.org/x/sys/unix` wrappers in `internal/core/socket.go` (no `net` package anywhere). For the complete syscall inventory and the reasoning behind each wrapper (EINTR policy, `Read`≡`recv(...,0)`, timeouts, the self-connect accept-wakeup), see [§10. Unix Syscalls & Design Decisions](10-syscalls-and-design-decisions.md).

1. **Accept + track:** `Run` blocks in `unix.Accept` (EINTR retried). On success it registers the client fd in the tracking set (mutex-guarded map + `WaitGroup`) and spawns `serveConn`, which first applies `SO_RCVTIMEO 5s` / `SO_SNDTIMEO 10s`.
2. **Parse the request line:** `ParseRequest` fills `ClientIP` via `getpeername`, then `ReadLine` — `recv(fd,&c,1,0)` per byte until `'\n'`. Byte-wise reads are deliberate: a buffered reader would over-read into the *next* pipelined keep-alive request and lose bytes. Three whitespace tokens (method/target/version, C-buffer truncated); target split at the first `?` (query pairs decoded, path URL-decoded: `%XX`→byte, `+`→space, invalid `%` literal).
3. **Parse headers:** lines to the blank line; colon split; key and value whitespace-trimmed; stored up to 64 (extras consumed and dropped, as C). Lines without `:` skipped.
4. **Resolve keep-alive + body:** HTTP/1.0 keeps alive only with `Connection: keep-alive`; HTTP/1.1+ unless `Connection: close` (exact, case-insensitive). Body: if `Transfer-Encoding` contains a `chunked` token, decode chunked framing (hex size lines, `;ext` stripped, payload + trailing CRLF per chunk, trailers to blank line after the 0-chunk); else read exactly `Content-Length` bytes. Either path caps at 4 MiB → `ErrOversized` (C `-2`).
5. **Dispatch:** `App.dispatchInternal` builds a `Context` (`AcceptMedia` default JSON). Before-interceptors run head→tail; the first `false` short-circuits (406 path: handler never runs, afters of executed links still run). Otherwise routes match in registration order — segment counts equal, literals equal, `:param` captures (≤16). Unmatched GET with a static dir → `ServeStaticFile` (see below); still unmatched → `404 {"error":"Not Found"}`. Afters run in reverse: negotiation transcodes JSON→plain if negotiated, logger prints `[ip] METHOD path -> status (µs)`.
6. **Handle:** `todos.Handler.Create` decodes `ctx.Request.Body` (already de-chunked, size-capped by the parser) as a JSON object (`400 Invalid JSON body`), extracts fields leniently (defaults `done=false, priority=2, due_at=0`), validates title (`400 title is required`), calls `store.Create` (`context.Background()`, bound params, `Now().Unix()`), responds `201` + todo JSON via `res.SetJSON`.
7. **Send:** `serveConn` computes `keepAlive = req.KeepAlive && running` and calls `SendResponse` (unless `res.Sent` — static already sent): `HTTP/1.1 <code> <text>`, exactly one framing header (`Content-Length: N` xor `Transfer-Encoding: chunked`), `Connection: keep-alive|close`, custom headers (skipping any user CL/TE/Connection), blank line, then body (chunked: ≤1024- byte frames + terminator). Loop while keep-alive, else close.

### Negotiation (C `rest_negotiate_accept` → `core.NegotiateAccept`)

Split `Accept` on commas; per range strip `;params`, parse `q=` (default 1.0; unparseable keeps 1.0 — C `strtod` fallback); lowercase `type/subtype`; specificity exact(3) > type-wildcard(2) > full-wildcard(1). Pick highest q (q≤0 excluded), tie-break specificity then earlier order. `application/json|*` and `*/*` → JSON; `text/plain|*` → plain; else Unsupported (406). No parseable ranges → JSON (C default); ranges present but all q≤0 → Unsupported.

### Static fallback (C `http_serve_static_file` → `core.ServeStaticFile`)

`/` → `/index.html`. Any `".."` substring → `400` `{"error":"Invalid path"}` + `Connection: close`, sent immediately (this is the *only* traversal guard; it runs on the already-decoded path, so `%2e%2e` forms are caught — byte-identical to C). Missing or directory → `StaticNotFound` sentinel → dispatcher 404. Else read the file, guess MIME by extension, send. The router sets `res.Sent` so the server loop suppresses its own send (C's `status_code = 0`).

### Graceful shutdown (C `http_server_stop` → `core.Server.Stop`)

`main` observes `signal.NotifyContext` cancellation (any SIGINT/SIGTERM; a second signal `os.Exit(1)`s). `Stop`: clear `running`; `shutdown(SHUT_RDWR)`+`close` the listener and **self-connect** to `127.0.0.1:<bound port>` — on macOS/BSD, `shutdown()` on a listening socket does not reliably wake a blocked `accept()`, so the pending self-connection guarantees `accept` returns and `Run` observes `running == false` (see §9); Linux wakes via `EINVAL` and the self-connect is harmless belt-and-suspenders. Then `shutdown(SHUT_RD)` every tracked client fd (idle `recv`s wake with EOF; in-flight responses keep their send side), wait on the `WaitGroup` ≤5s (`ShutdownDrainSeconds`), force `shutdown(SHUT_RDWR)` stragglers, close the DB, exit 0.

### Why byte-wise `ReadLine`? (the pipelining invariant)

Keep-alive connections carry back-to-back requests. Any buffered reader that `recv`s more than one line at a time would swallow the head of the next request into a buffer no later reader can see. `recv(fd,&c,1)` stops exactly at each `'\n'`, leaving pipelined bytes in the kernel buffer for the next `ParseRequest` — precisely C's design, and the reason the parser has no internal buffer state at all. (Side effect: one syscall per byte. Fine for a teaching server; a production rewrite would keep one persistent buffer per connection plus explicit pushback. See §7.)
