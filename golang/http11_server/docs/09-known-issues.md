# Known Issues

[← Back to README](../README.md)

## Deviations from the C server (intentional, documented)

- **HEAD on API routes:** C required an exact method match (a `HEAD` request 404s in C too — routes are method-exact there as here). `HEAD /` static likewise falls to 404 (only `GET` reaches the static fallback). Identical to C; noted because the previous stdlib-mux Go port served `HEAD` automatically.
- **Trailing-slash routes:** C `match_route` uses `strtok_r("/")`, which collapses empty segments — so `GET /api/todos/` **matches** `GET /api/todos` in C. The stdlib-mux port returned 404 there; this faithful port restores C behavior (list returned). If you need strict-slash 404s, that's a deliberate non-C addition — change `splitSegments` in `router.go`.
- **Static-file logging:** the C logger prints status `0` for static hits (its `status_code == 0` sentinel leaks into the log line). Here `res.Sent` static responses keep `StatusCode 200`, so the log prints `200`. Cosmetic only; wire behavior unaffected.
- **Over-long lines:** C `read_line` stops at its fixed buffer cap (4096 request/header, 512 chunk-size) *without consuming the rest of the line*, desynchronizing the stream on pathological input. Go's `ReadLine` keeps consuming to the real `'\n'` (8192-byte store cap, remainder drained unstored) — identical for every well-formed request, saner for malformed ones. See `socket.go`.
- **Search escaping:** the C server built `"%"+term+"%"` without escaping, so `%`/`_` in the query acted as LIKE wildcards. The Go port escapes them (`escapeLike`) — strictly safer.
- **Body-too-large mapping:** C rejected oversized bodies pre-handler (`-2` → `400 Payload too large` + close). Go does the same in the parser (`ErrOversized`). One platform caveat below.
- **Timestamps:** `last_modified_timestamp` is whole seconds in both (C `time(NULL)`; Go `time.Now().Unix()`) — rapid successive writes share a second, and ordering tie-breaks on `id DESC` as in C.

## Platform caveats (read before debugging "hangs" or "truncated 400s")

- **Accept wakeup on shutdown (macOS/BSD):** `shutdown()` on a *listening* socket does not reliably wake a thread blocked in `accept()` on macOS (Linux returns `EINVAL` promptly). Our `Stop` therefore also **self-connects** to `127.0.0.1:<bound port>` after closing the listener, guaranteeing a pending connection for `accept()` to return; `Run` then sees `running == false` and exits (the wakeup fd is closed unhandled). If you remove `wakeAccept`, macOS `Stop` will hang in tests — §6's wire tests assert the prompt return. (Alternative considered: non-blocking `accept` + `poll()` loop — the self-connect is simpler and portable.)
- **RST on oversized-body close (macOS):** when the parser rejects a >4 MiB body it answers `400` and closes *without reading the uploaded payload*. `close()` with unread bytes in the receive buffer sends RST on some stacks (observed on macOS), which can discard the queued 400 body tail before the client reads it — status line arrives, body may truncate. Linux usually delivers it. This matches C (same close-with-unread-data), so it is faithful; clients must not rely on reading the full body in this case. The wire test asserts the status line exactly and the body only when it arrives. A drain-before-close fix would change C parity (and let a slow uploader pin the goroutine) — deliberately not done.
- **SIGPIPE:** C installs `SIGPIPE, SIG_IGN`. Go needs nothing: the runtime raises `SIGPIPE` only for writes to stdout/stderr (fds 1/2); socket `send`s return `EPIPE` as errors, handled by `SendAll`'s callers (connection teardown).

## Testing-visible gotchas (not server bugs)

- **Byte-wise test clients are slow but honest.** Wire tests use 1-byte `Read`s for headers; a 4 MiB oversized test takes ~seconds of loop iterations. That's the cost of raw-socket tests — fine.
- **LIKE case-insensitivity is driver/default-dependent.** SQLite's `LIKE` is ASCII-case-insensitive by default (both libsqlite3 and modernc), which the search relies on. `PRAGMA case_sensitive_like=ON` (never set here) would break `?search=` case folding.

## Other known limitations

- **Relative paths:** defaults (`todos.db`, `public/`) resolve against the CWD — run from the project root, or pass `-db`/`-static` (env `DB_PATH`/`STATIC_DIR`). Port via `-port` (env `PORT`).
- **Single connection by design:** `MaxOpenConns(1)` mirrors the C single handle — correct for this workload, but a throughput ceiling under heavy parallel load. WAL mode + more connections is the scaling path (see §8 good-first-tasks); reorder's transaction semantics must be re-audited if the cap is raised.
- **JSON field tolerance:** `encoding/json` into `RawMessage` map + lenient accessors — unknown fields are ignored (C parity), type mismatches fall back to defaults, but *syntactically* invalid JSON or a non-object body is a hard `400` (also C parity). Duplicate keys: last wins (Go map decode) vs C first-match — unobservable for the frontend's payloads.
- **Numbers:** ids/timestamps decode via `json.Number` (exact int64), so the C `double` precision ceiling for huge integers is gone; fractional priorities truncate like C.
- **Startup logging:** request lines go to stderr via `log.Printf` (unbuffered, timestamp-prefixed by the stdlib logger — slightly noisier than the C `[ip] …` format, which is preserved verbatim after the timestamp).
- **Shutdown is graceful but bounded:** first `SIGINT`/`SIGTERM` drains in-flight requests for up to 5s, then force-closes; a second signal exits `1` immediately. Slow clients are bounded by the 5s read / 10s write timeouts.
- **Unix-only:** `golang.org/x/sys/unix` syscalls (Linux/macOS/BSD). Windows needs a Winsock backend — out of scope, as with the C POSIX original.
