# 9. Known Issues & Deviations from the C Server

[← Back to README](../README.md)

Every intentional behavioural delta from `../../../c/http11_server`, with rationale. Anything NOT listed here is intended to match. (The previous framework-based port's deltas — 413 oversize, Content-Length plain lists, unreachable 5s socket timeouts, Hyper's header casing, 405 route misses — are **gone**: this from-scratch port matches C on all of them. The `Payload too large` 400, socket timeouts, and chunked-plain framing are back. The cache layer (weak ETag, route-aware Cache-Control/Last-Modified, LRU + SWR pool, request directives, global/per-route admission) is ported behaviour-for- behaviour in `business::interceptors` + `core::lru_cache`.)

## Accept wake-up on stop (shutdown portability)

1. **`shutdown(listen_fd)` may not wake `accept()`** — POSIX leaves it unspecified; Linux wakes it (EINVAL), **macOS does not reliably**. `Server::stop` therefore ALSO performs a **self-connect**: a throwaway `socket/connect(127.0.0.1:bound_port)` whose pending connection makes `accept()` return; the loop sees `running == false`, reaps the connection, and exits. Redundant safety: the loop also re-checks `running` before each accept. Verified: `graceful_shutdown_closes_port` + shell-smoke SIGTERM runs on macOS pass without hangs. (Alternative considered: non-blocking listen fd + `poll`/`select` nap like C main — the self-connect keeps the blocking-accept shape identical to C.)

## Sentinel & static-serve details

2. **Static-served responses:** C marked them `status_code = 0`, which (a) made the logger print `-> 0` and (b) ended the connection (the client loop could not continue). Rust uses `Response::sent`: the logger prints the real status (200), after-hooks no-op on the transcode AND on the cache policy (the static branch's `public, max-age=3600` is set on the response OBJECT only — the direct static send bypasses after-hooks, exactly C's wire behaviour), and a keep-alive file serve *continues* the loop (byte-wise reads never over-consumed). The Invalid-path 400 still closes (`Connection: close` on the wire, loop breaks) — C parity where it matters, strictly-better hygiene elsewhere.
3. **Static files read whole into memory** (C did the same with `malloc(st_size)`). A huge file under `public/` would be buffered; acceptable for this frontend-sized tree, noted for honesty.

## Cache-key & scratch-slot shape notes (Rust idiom, C semantics)

4. **Typed `CacheMeta` instead of C's `attrs[1]` pointer.** C carried the cache interceptor's per-request metadata as a heap pointer in `ctx->attrs[1]` (freed by `cache_after`). Rust carries the identical data (collection max timestamp, SWR window, parsed request directives, served-from-LRU flag) in a typed `Context::cache_meta` slot — same before→after lifetime, no pointer round-trip and no new `unsafe`. The logger's `attrs[0]` `Instant` keeps the C-shaped pointer word (documented `unsafe` in `interceptors.rs`; reclaimed exactly once in `log_after`).
5. **Per-app cache bundle instead of C's process-wide `g_lru`.** C's LRU is one global instance (lazy-init safety net for tests). Rust installs an `Arc<LruCache>` per app inside the shared `AppState` (resolved from the context state slot) with a process-wide fallback when no state is installed — same lazy semantics, no globals to hand-manage. Cache keys do not include the query string (C parity: `/api/todos?page=…` variants share the bare-path entry).

## String/encoding edges

6. **Lossy UTF-8 in headers/paths:** C kept raw bytes in `char` buffers; Rust decodes lines lossily (U+FFFD for invalid bytes). Observable only for non-UTF-8 header values/paths (e.g. a Latin-1 title in a header); bodies stay raw `Vec<u8>` (JSON parsing is serde's). Frontend unaffected.
7. **Unbounded text fields:** C truncated titles/descriptions to 255/1023-byte buffers. Rust stores full `String`s (still capped indirectly by the 4 MiB body limit). Frontend behaviour unchanged for realistic inputs.
8. **Search terms escape `LIKE` wildcards.** Rust escapes `\ % _` in the search term (literal match). C bound the raw term, so `search=%` matched everything in C; in Rust it matches titles containing a literal `%`. Stricter and safer; noted because it is observable. (Inherited from the previous Rust port; kept.)
9. **`due_at` formatting timezone:** plain-text `due_at` uses `libc::localtime_r`'s UTC offset (`tm_gmtoff` on macOS/Linux/ FreeBSD, 0/UTC elsewhere) — same source as C's `localtime_r`, so formatting matches wherever the offset is available.
10. **Peer IP formatting:** the `libc` crate does not expose `inet_ntop` on every platform (incl. macOS here), so the dotted quad is formatted from the `sin_addr` bytes — byte-identical output to `inet_ntop(AF_INET,…)`; empty string on failure like C.

## Threading/drain details

11. **Finished-thread handles are retained in a reap list and joined by stop** (C `finished[]` parity — a thread cannot join itself). Stop snapshots live handles up front; a thread finishing during the wait moves its handle to the reap list only if its slot was not already snapshot — each handle lives in exactly one list (snapshot XOR reap list), so it is joined exactly once.
12. **Force-close past the drain deadline** closes a straggler's fd number while its thread may still hold the `OwnedFd` (whose drop later `close()`s again — harmless EBADF; C had the same double- close shape in `http_server_stop`). The timed drain (`wait_clients_timeout`) itself is C-exact: `shutdown(SHUT_RDWR)` only, never `close()`, then waits for threads to unwind.
13. **Second signal usually exits 0, not 1** — same race as C in practice: graceful drain completes in milliseconds, so a human double-signal lands after exit 0 already won. The handler still `_exit(1)`s correctly if a *stuck* drain is interrupted.

## Inherited limitations (same as C, kept deliberately)

- Single serialized SQLite connection (mutex): correct under concurrency, but write throughput is single-file bound.
- No TLS, no auth, no pagination cursors — parity with C scope.
- `todos.db`/public paths are CWD-relative by default (env/flags override); the test harness sets them explicitly.
- Thread-per-connection: a connection flood spawns OS threads (C parity; the frontend is single-user). The global cap (32) bounds it in `main` wiring, as in C.
