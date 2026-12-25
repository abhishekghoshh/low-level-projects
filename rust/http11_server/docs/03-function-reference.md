# 3. Function Reference

[← Back to README](../README.md)

Every function in this crate by file, then a Library glossary: every crate/stdlib/libc function used — what it does and where. Signatures are the real ones; internals summarised. (Doc comments in the source are the authoritative copy — `cargo doc` renders them.)

## src/core/socket.rs — raw fds & syscalls (C socket parts of http.c)

| Function | Signature / behaviour |
|---|---|
| `OwnedFd::from_raw_fd(fd)` | **unsafe**: takes ownership of a `socket()`/`accept()` fd; `Drop` closes exactly once. Caller must guarantee validity + exclusive ownership. All call sites take fresh fds. |
| `OwnedFd::as_raw_fd()` | Borrow the fd number for libc calls / tracking. |
| `OwnedFd::into_raw_fd()` | Release without closing (listener fd into `Server`; client fds into client threads). |
| `bind_listen(port, backlog) -> io::Result<OwnedFd>` | `socket(AF_INET,SOCK_STREAM,0)` → `setsockopt(SO_REUSEADDR,1)` → `bind(sockaddr_in{AF_INET, INADDR_ANY(htonl 0), htons(port)})` → `listen(backlog≤0→64)`. `port=0` = ephemeral. On error the `OwnedFd` drop closes (C parity). |
| `accept(listen_fd) -> io::Result<OwnedFd>` | Block in `accept(fd,NULL,NULL)`; EINTR → retry; other errors propagate. |
| `local_port(fd) -> io::Result<u16>` | `getsockname` + `ntohs(sin_port)` — learns the ephemeral port for tests. |
| `set_client_timeouts(fd)` | `SO_RCVTIMEO=5s`, `SO_SNDTIMEO=10s` via `timeval` (C values; failures ignored). |
| `read_line(fd, cap)` | **Byte-wise** `recv(fd,&c,1,0)` to `'\n'` (EINTR-retried): never over-reads a pipelined next request. `Ok(None)` = clean EOF before any byte; partial-then-EOF returns the partial line. |
| `recv_exact(fd, len)` | Loop `recv` until `len` bytes or EOF (short read returned; caller decides). EINTR-retried. |
| `send_all(fd, data)` | Loop `send` over partial writes; EINTR-retried; 0-with-len>0 → BrokenPipe. SIGPIPE is ignored process-wide (main), so dead peers yield EPIPE. |
| `peer_ip(fd) -> String` | `getpeername` → `sin_addr` bytes → dotted quad (manual; see §9 for why not `inet_ntop`). `""` on failure (C zero-init parity). |
| `shutdown_fd(fd, how)` | `shutdown(fd, SHUT_RD/SHUT_RDWR)`; errors ignored (fd may already be closing — C tolerates identically). |
| `try_shutdown_fd(fd, how) -> io::Result<()>` | Reporting variant for the timed drain's force-count (C counts `ENOTCONN` as forced). |

Every `unsafe` block in this file documents WHY (valid fd, live sized buffers, NUL-space, exclusive ownership) at the call site.

## src/core/http.rs — wire parse/framing (C http.c/http.h)

Constants mirroring `http.h`: `MAX_HEADERS=64`, `MAX_QUERY_PARAMS=32`, `MAX_METHOD_LEN=16`, `MAX_PATH_LEN=1024`, `MAX_BODY_SIZE=4MiB`, `SHUTDOWN_DRAIN_SECONDS=5`.

| Function | Behaviour |
|---|---|
| `Request::new()` | Empty request, `keep_alive=true` (C init). |
| `Request::header(name)` | Case-insensitive, first match (C `http_request_header`). |
| `Request::query(key)` | Case-sensitive, first match (C `http_request_query`). |
| `Response::new()` | `200 OK`, empty (C `http_response_init`). |
| `Response::set_status(code,text)` | Set code+phrase (C `http_response_set_status`). |
| `Response::set_header(name,value)` | Replace case-insensitively; silently dropped past 64 (C parity). |
| `Response::set_body(ct, bytes)` | Copy body; set Content-Type if given (C `http_response_set_body`). |
| `Response::set_json(code, json)` | Phrase table (201 Created/204 No Content/400/404/500, else OK) + `application/json; charset=utf-8`; empty json → `"{}"` (C). |
| `trim_ws(s)` | ASCII trim both ends (C `trim_ws`). |
| `url_decode(s)` | `+`→space, `%XX`→byte; invalid `%` literal (C `url_decode_inplace`). |
| `parse_query_string(qs)` | `&`/`=` split (no-`=` skipped), decoded, ≤32 (C `parse_query_string`). |
| `has_chunked_token(hdr)` | Comma-token `chunked` test, CI (C `strcasestr_token_chunked`). |
| `read_chunked_body(fd)` | Hex size (`;ext` stripped) → payload → CRLF; 0-chunk → trailers to blank line; cumulative >4MiB → `Oversized` at the size line. |
| `parse_request(fd) -> Result<Request,ParseError>` | Step port (§2.6): peer IP, request line tokens (method ≤15B, target ≤1023B), path/query decode+split, headers to blank line, keep-alive rules, chunked-wins body decode. `Failed` ≡ C -1, `Oversized` ≡ C -2. |
| `send_headers(fd,res,ka)` | Status line + `Content-Length` XOR `Transfer-Encoding: chunked` + `Connection: keep-alive\|close` + user headers *minus* CL/TE/Connection (C `http_send_headers`). One buffer, one `send_all`. |
| `send_chunk(fd,data)` | `<hex>\r\n<data>\r\n`; empty data = NO-OP (C contract). |
| `finish_chunked(fd)` | `0\r\n\r\n`. |
| `send_response(fd,res,ka)` | Headers; chunked → body in ≤1024B frames + terminator; else CL+body (C `http_send_response`). |
| `guess_mime_type(path)` | C table incl. `.mjs`, `.txt` (§2.7 note). |
| `serve_static_file(fd,root,url,ka) -> StaticOutcome` | `/`→index; `..`→400 sent+close (`InvalidPath`); missing/dir→`NotFound`; else bytes+mime→`Sent`; IO→`IoError`. |

`Response.sent`: set by dispatch when static already wrote the response (C's `status_code=0` sentinel, plus `status_code=400` on the Invalid-path branch so the client loop closes after it).

## src/core/rest.rs — router/interceptors/negotiation (C rest.c/rest.h)

| Item | Behaviour |
|---|---|
| `App::new(port)` | `Server::new(port, 128)` (C backlog 128) + empty tables + `shutting_down` flag. |
| `App::port()` | `Server::port()` (getsockname; ephemeral-aware). |
| `App::set_static_dir(dir)` | Static fallback root; empty disables. |
| `App::set_state(Arc<dyn Any>)` | Shared store handed to every `Context` (C `user_data` analogue). |
| `App::state_any()` | Clone of the installed state slot (main's teardown downcast). |
| `App::add_route(method,pattern,handler)` | Unbounded route (delegates to policy 0/0). Append (≤128, extras dropped); first match wins. |
| `App::add_route_with_limit(method,pattern,handler,cap)` / `add_route_with_policy(...,cap,wait_ms)` | Capped routes: builds the limiter mutex+condvar when cap > 0 (C `lock_ready`); limit = policy with 0 wait. |
| `App::set_max_threads(n)` | Forwards to `Server::set_max_threads` (C `rest_app_set_max_threads`). |
| `App::add_interceptor(name,before,after)` | Append (≤32). |
| `App::start(&mut self)` | Blocking `Server::run` with cloned tables (single-thread shape). |
| `App::start_shared(Arc<App>)` / `stop_shared(Arc<App>)` | Accept-thread / main-thread pair used by `main` (Arc analogue of C's shared `rest_app_t*`); route clones SHARE the limiter `Arc` (one state, like C's single `rest_route_t`). |
| `App::stop()` / `stop_shared()` | C `rest_app_stop`: set `shutting_down`, broadcast every route's `slot_freed` (waiters → 503), then `Server::stop`. |
| `App::wait_clients_timeout(ms)` / `destroy_server()` | C `http_server_wait_clients_timeout` / `http_server_destroy` via the App (main teardown order). |
| `match_route(pattern,path,ctx)` | Segment-wise `/`-split (empties dropped, strtok parity); equal counts; `:param` capture ≤16; literals exact (§2). |
| `Route::acquire(&AtomicBool)` / `release()` / `broadcast_shutdown()` | C `route_acquire`/`route_release`: immediate / timed-queue (MONOTONIC `Instant`) / shutdown-reject; release decrements + signals one waiter; broadcast wakes all (shutdown). |
| `dispatch(DispatchArgs)` | C `dispatch_request`: befores head→tail (false short-circuits) → route (permit held only across handler; timeout → 429 + `Retry-After` ceil/min 1, shutdown → 503) / static / 404 → afters reverse over executed (§1 lifecycle). |
| `negotiate_accept(Option<&str>)` | §2.1 rules exactly. |
| `media_mime(MediaType)` / `MediaType::mime()` / `MediaType::code()` | `text/plain; charset=utf-8` / `application/json; charset=utf-8` (unsupported→JSON string, C); `code()` = C enum values for LRU keys (0/1/2). |

`Context { request, path_params, accept_media, attrs: Vec<usize>, cache_meta: Option<CacheMeta>, state }` — C `rest_context_t`. `attrs[0]` carries the logger's `Box<Instant>` pointer word; `cache_meta` is the typed C `attrs[1]` (see interceptors). `ReqCacheControl::blocks_304()` = C `req_blocks_304`.

## src/core/server.rs — accept/drain (C http_server_*)

| Function | Behaviour |
|---|---|
| `Server::new(port,backlog)` | `bind_listen` (≤0→64); bind failure remembered as fd −1, surfaced by `run`. Dense registry reserved 64 (C first growth step). |
| `Server::port()` | `getsockname` via `local_port`; falls back to requested. |
| `Server::set_max_threads(n)` | C `http_server_set_max_threads`: set cap under lock + broadcast `clients_under_cap` (raise wakes parked accept). `0` = unbounded. |
| `Server::active_clients()` | Live dense-registry count (C `active_clients`). |
| `Server::run<F>(cb)` | Accept loop: EINTR-retry; `running` gate; park at cap (fd held, never dropped); dense-register BEFORE spawn (rollback on failure); thread-per-connection tracked (handle+fd under lock); spawn failure closes fd + deregisters (C). |
| `Server::shutdown_listener()` | C wakeup: clear `running`, broadcast under-cap, `shutdown()` listen fd (stop owns close), self-connect wake-up. |
| `Server::wait_clients()` | Block on `clients_zero` until registry empty (all callers post-stop). |
| `Server::wait_clients_timeout(ms) -> (forced, timed_out)` | MONOTONIC timed drain: expiry `shutdown(SHUT_RDWR)` every registered fd (never close; `ENOTCONN` counts), unbounded second-phase wait; returns forced count + flag (C). |
| `Server::stop()` | §1 shutdown sequence (exactly-once claim → broadcast → listener shutdown/close → self-connect → pre-wait join snapshot + `SHUT_RD` wake → condvar ≤5s on registry → force-close → join snapshot ∪ reap list). Idempotent (stop mutex + `stopped` flag). |
| `Server::destroy()` | stop → `wait_clients` → clear registry (RAII frees sync on drop). Idempotent. |
| `self_connection_wakeup(port)` | Throwaway `socket/connect(127.0.0.1:port)` to wake `accept()` (§9). |
| `client_thread(ctx)` | Timeouts; loop parse→dispatch→send; Oversized→400+close; other parse err→close; `res.sent` suppresses send (400-static breaks, file-static continues on keep-alive); always close+finish. |
| `client_thread_finish(shared,fd)` | C epilogue: untrack slot → reap list (unless stop's snapshot took it — each handle in exactly one list) → dense swap-remove + `clients_zero` broadcast at zero + `clients_under_cap` signal (slot freed). |

## src/core/lru_cache.rs — bounded LRU + SWR pool (C lru_cache.c)

| Function | Behaviour |
|---|---|
| `LruCache::new(capacity)` | Empty cache; capacity 0 clamps to 1 (C parity). |
| `LruCache::put(key, &EntrySnapshot)` | MRU insert/replace (owned clone in); tail eviction when full. |
| `LruCache::get(key) -> Option<EntrySnapshot>` | MRU promote + owned clone out; `None` on miss. |
| `LruCache::invalidate_prefix(prefix)` | Drop every key with the prefix (mutation invalidation). |
| `LruCache::enable_refresh_pool(workers, queue_cap, RefreshFn) -> bool` | Ring (0→64) + `std::thread` workers; false on 0 workers / double-enable / partial spawn (started subset signalled+joined). |
| `LruCache::schedule_refresh(key) -> bool` | Non-blocking dedup enqueue: false when no pool/shutting-down/unknown/already-refreshing/queue-full (C). |
| `refresh_worker_main(cache)` | Dequeue → callback WITHOUT lock → `put` fresh → clear `refreshing`; exits only shutdown+empty (drain). |
| `LruCache::destroy()` | Broadcast shutdown, join workers (queued jobs drain first), free queue+nodes. Quiescent only. |
| `now_unix_seconds()` | Unix seconds for `stored_at` (C `time(NULL)`). |

`EntrySnapshot` mirrors `lru_entry_snapshot_t` (owned `Option<String>` headers + `Vec<u8>` body + `stored_at`/ `max_age_sec`/`swr_sec`); zero `unsafe` in this module.

## src/core/plain.rs — transcoding (C interceptors.c)

| Function | Behaviour |
|---|---|
| `json_to_plain_text(json)` | Error/list/entity/bare-array rendering; verbatim fallback (§2.2). |
| `list_line(item)` | `- [#id] title (done=…, priority=…)\n`. |
| `format_due(due)` | `YYYY-MM-DD HH:MM` local or `N/A`. |
| `civil_from_days(z)` | Hinnant civil-from-days (no chrono dep). |
| `local_utc_offset_seconds(t)` | `libc::localtime_r`+`tm_gmtoff` (macOS/Linux/FreeBSD), else 0. |

## src/business/ (C src/business/)

| Function | C counterpart |
|---|---|
| `TodoStore::{open,from_connection}` | `db_init`: schema + idempotent migrations (duplicate-column tolerated). |
| `TodoStore::create/get/list_page/update/delete/reorder` | `db_todo_*` — unchanged logic/SQL from the previous port (§2.3/2.4). |
| `TodoStore::max_timestamp()` | `db_todo_max_timestamp`: `COALESCE(MAX(last_modified_timestamp), 0)` (list Last-Modified). |
| `TodoStore::checkpoint_wal()` | `db_close` checkpoint: `PRAGMA wal_checkpoint(TRUNCATE)` (best-effort). |
| `TodoStore::journal_mode()` | Diagnostic `PRAGMA journal_mode` readback. |
| `todo_handlers::list_todos(ctx,res)` | `handle_list_todos`: filter→envelope, `chunked=true`, 500 on DB error. |
| `get_todo/create_todo/update_todo/reorder_todos/delete_todo` | `handle_*`: identical JSON/status/errors (§2.5). |
| `parse_json_object/envelope/json_error/ListQuery::from_request` | `json_parse`+check / envelope snprintf / `{"error":…}` / query reads. |
| `interceptors::log_before/log_after` | `log_before/log_after`: Instant stamp in `attrs[0]` (Box pointer word, reclaimed once in after); `[ip] METHOD path -> status (N us)`. |
| `interceptors::cache_before(ctx,res) -> bool` | `cache_before`: parse request CC into meta; mutation-invalidate `GET:/api/todos*`+`HEAD:/api/todos*`; `only-if-cached` LRU short-circuit (HIT stored 200 + `Age` + `X-Cache: HIT`/`STALE-REVALIDATING`+schedule, MISS 504 + `no-store`); list max-timestamp+SWR30 / single SWR15 snapshot. |
| `interceptors::cache_after(ctx,res)` | `cache_after`: route policy (list public/max-age=0/SWR30, single private/5/15, other `/api/` no-cache, mutations+≥400 no-store, static object-only public/3600); LM (meta/body); seeded FNV-1a chain body→CT→Vary→LM ETag; LRU store + `X-Cache: MISS` (skip request no-store); INM-precedence 304 (empty non-chunked, validators preserved) gated by `blocks_304`. |
| `interceptors::fnv1a_64` / `compute_etag` | `fnv1a_64` / the cache_after chain: seeded continuation, `W/"<16 hex>"`. |
| `interceptors::normalize_etag_token` / `if_none_match_matches` | `normalize_etag_token` / `if_none_match_matches`: weak compare, `*`, quote-aware comma lists. |
| `interceptors::format_http_date` / `parse_http_date` | `format_http_date` / `parse_http_date`+`portable_timegm`: IMF-fixdate out; Sunday-name-agnostic in (GMT/UTC, ranges validated, malformed → `None`). |
| `interceptors::parse_req_cache_control` | `parse_req_cache_control`: flags + max-age/max-stale (quoted/spaced/CI; bad numbers ignored). |
| `interceptors::todo_cache_refresh(store,key)` | `todo_cache_refresh`: byte-identical rebuild (envelope/single, plain transcode, ETag chain) for pool workers. |
| `interceptors::content_negotiation_before/after` | `content_negotiation_*`: `/api/` only; 406 (+Vary) short-circuit; after transcodes when plain (no-op if `res.sent`). |
| `interceptors::headers_before` | `headers_before`: `X-Framework: FromScratchC-REST/1.0`. |
| `interceptors::is_api_path` / `is_single_todo_get_path` / `build_cache_key` | `strncmp(path,"/api/",5)` / single-segment test / `METHOD:path:media` (HEAD→GET, fresh negotiation). |
| `interceptors::AppState::{new,enable_pool}` | `cache_lru_init`+`cache_lru_enable_pool` (+ lazy per-process fallback `cache_lru()` analogue). |

## src/main.rs — wiring (C main.c)

| Function | Behaviour |
|---|---|
| `parse_config()` | `PORT`/`TODOS_DB`/`PUBLIC_DIR` env or `--port/--db/--public`/positional port; defaults 8080/`todos.db`/`./public`. |
| `shutdown_app(app,state,done)` | C `shutdown_app`: exactly-once claim (atomic), then stop → timed drain (log forced) → destroy server → LRU destroy → WAL checkpoint. |
| `main()` wiring | Interceptors logger→cache→negotiation→headers; global cap 32; routes list16/reorder8/single32/POST8+250ms/PUT-DELETE8 (reorder before `:id`). |
| `on_signal(sig)` | `extern "C"` handler: 1st signal sets `STOP_REQUESTED`; 2nd `_exit(1)` (async-signal-safe only). |
| `install_signal_handlers()` | `signal(SIGPIPE,SIG_IGN)`; `sigaction` SIGINT/SIGTERM (no SA_RESTART — EINTR paths are retried explicitly). |
| `main()` | Handlers→config→DB→AppState(LRU+pool)→app→`Server listening on http://localhost:8080`→accept thread→100 ms poll→`shutdown_app`→join→`Shutdown complete.`→exit 0. |

## Library glossary

### libc (the only syscall surface)
- `socket/bind/listen/accept` — listener + connections (`socket.rs`).
- `setsockopt(SO_REUSEADDR)` — quick restart after crash (`bind_listen`).
- `setsockopt(SO_RCVTIMEO/SO_SNDTIMEO, timeval)` — 5s/10s client timeouts.
- `recv/send` — all connection I/O (byte-wise lines, exact bodies, framed responses).
- `getsockname/ntohs` — ephemeral port learning (tests).
- `getpeername` — client IP (dotted-quad formatted by hand; `inet_ntop` unexposed in some libc builds).
- `shutdown(SHUT_RD/SHUT_RDWR)` — drain wake-ups + listener teardown.
- `close` — `OwnedFd` drop + stop-time takes (exactly-once discipline).
- `connect` — self-connect accept wake-up (server) + test client.
- `socketpair` — unit tests (parse/framing without a listener).
- `signal/sigaction/sigemptyset` — SIGPIPE ignore + SIGINT/SIGTERM flag handlers (main).
- `_exit` — second-signal override (main handler).
- `localtime_r`, `tm::tm_gmtoff` — plain-text `due_at` local formatting.
- `htons/htonl` — network byte order for ports/addresses.

### rusqlite 0.44 (`bundled`), serde / serde_json 1.0
- As before: `Connection::open/open_in_memory`, `execute_batch` (schema+migrations), bound-param `execute`, `prepare`+`query_row/query_map`, tx for reorder; `Serialize` on `Todo/TodoPage`; `Value` accessors + `Map::contains_key` for `due_at` presence; `from_slice::<Value>` = `json_parse`.

### std
- `std::thread` (one per connection + accept + 4 SWR workers), `Arc/Mutex/Condvar` (tracking/registry/limiter/LRU — C's mutex+condvar), `AtomicBool` (run/stop/shutdown flags), `Instant` (logger µs + MONOTONIC deadlines), `Path/PathBuf`, `env::args/var`, `process::exit`.
- No other networking surface is used: grep proof in §6.
