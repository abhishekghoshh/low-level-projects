# 3. Function Reference

[← Back to README](../README.md)

Every public function is declared in `include/http.h`, `include/rest.h`, or `src/business/db.h` (todo domain; the Makefile adds `-Isrc/business`). Handlers/interceptors live in `src/business/`; see the business section below. File-local helpers are `static`.

### `src/core/http.c` — HTTP/1.1 wire layer

| Signature | What it does internally |
| --------- | ----------------------- |
| `static char *xstrdup(const char *s)` | NULL-safe `malloc`+`memcpy`; NULL in → NULL out. |
| `static char *trim_ws(char *s)` | Advances past leading `isspace`, NUL-truncates trailing whitespace in place; returns the (possibly advanced) pointer. |
| `static void url_decode_inplace(char *s)` | Single pass: `+`→space, `%XX`→byte (only when both hex digits valid), else copy; compacts in place. |
| `static void parse_query_string(http_request_t *req, const char *qs)` | Duplicates the query, `strtok_r`s on `&`/`=`, URL-decodes key+value, appends to `req->query[]` (cap `HTTP_MAX_QUERY_PARAMS`). |
| `static ssize_t read_line(int fd, char *buf, size_t cap)` | Byte-wise `recv` until `\n`, EOF, or full; retries on `EINTR`; `0` only if EOF before any byte, `-1` on error. |
| `static ssize_t recv_exact(int fd, char *buf, size_t len)` | Loops `recv` until `len` bytes, EOF, or error (`EINTR`-safe); returns bytes actually read. |
| `static int send_all(int fd, const void *buf, size_t len)` | Loops `send` until all bytes flushed (`EINTR`-safe); `0` ok / `-1` error. |
| `void http_request_init(http_request_t *req)` | Zeroes the struct; defaults keep-alive on (HTTP/1.1 semantics). |
| `void http_request_free(http_request_t *req)` | Frees every header/query key+value and the body, then re-zeroes. Safe on a zeroed request. |
| `const char *http_request_header(const http_request_t *req, const char *name)` | Linear case-insensitive (`strcasecmp`) scan; first match wins, else `NULL`. |
| `const char *http_request_query(const http_request_t *req, const char *key)` | Same for query params (case-sensitive `strcmp`). |
| `static bool strcasestr_token_chunked(const char *hdr)` | Splits a `Transfer-Encoding` value on commas and reports whether any token equals `chunked` (case-insensitive), so `gzip, chunked` works. |
| `static int read_chunked_body(int client_fd, http_request_t *req)` | Decodes `Transfer-Encoding: chunked`: hex size line (extensions after `;` stripped) → payload → trailing CRLF, repeated; `0` chunk ends the body then trailer headers are consumed to the blank line. Accumulates into a doubling buffer, enforcing the 4 MiB cap (`-2` when exceeded). |
| `int http_parse_request(int client_fd, http_request_t *req)` | Full parse: peer IP (`getpeername`+`inet_ntop`), request line, path/query split + URL-decode, headers until blank line, keep-alive resolution, then body: **chunked wins over `Content-Length`** (`read_chunked_body`), else `Content-Length` via `recv_exact`. Returns `0` ok, `-1` parse/IO/OOM, `-2` body > 4 MiB. Caller must `http_request_free` even on failure. |
| `void http_response_init(http_response_t *res)` | Zeroes; defaults `200 OK`. |
| `void http_response_free(http_response_t *res)` | Frees headers; frees body only if `owns_body`; re-zeroes. |
| `void http_response_set_status(http_response_t *res, int code, const char *text)` | Sets code + reason phrase (empty string if `text==NULL`). |
| `void http_response_set_header(http_response_t *res, const char *name, const char *value)` | Case-insensitive replace-or-append (cap `HTTP_MAX_HEADERS`). |
| `void http_response_set_body(http_response_t *res, const char *content_type, const char *body, size_t len)` | Copies body into owned storage (freeing any previous owned body), NUL-terminates, sets `Content-Type` if given. |
| `void http_response_set_json(http_response_t *res, int status_code, const char *json)` | Maps 201/204/400/404/500 to reason phrases (else `OK`), sets JSON content type + body (`"{}"` if NULL). |
| `int http_send_headers(int client_fd, http_response_t *res, bool keep_alive)` | Header-only half of sending: status line + (`Transfer-Encoding: chunked` if `res->chunked`, else `Content-Length`) + `Connection` + custom headers (managed dupes skipped) into an 8 KiB stack buffer. Use for streaming; `http_send_response` calls it first. |
| `int http_send_response(int client_fd, http_response_t *res, bool keep_alive)` | `http_send_headers`, then the buffered body: plain `send_all`, or — when `res->chunked` — framed as ≤1024-byte `<hex>\r\n<bytes>\r\n` chunks plus the `0\r\n\r\n` terminator (`http_finish_chunked`). `0`/`-1`. |
| `int http_send_chunk(int client_fd, const void *data, size_t len)` | Streaming helper: frames one chunk (`%zx\r\n` + payload + `\r\n`) after `http_send_headers`; `len==0` is a no-op (never emit a premature terminator). |
| `int http_finish_chunked(int client_fd)` | Sends the terminating `0\r\n\r\n` chunk; call once after the last `http_send_chunk`. |
| `const char *http_guess_mime_type(const char *path)` | Extension → MIME (html/css/js/json/png/jpg|jpeg/gif/svg/ico), default `application/octet-stream`. |
| `int http_serve_static_file(int client_fd, const char *root_dir, const char *url_path, bool keep_alive)` | `/`→`/index.html`; `..`→sends `400`; missing/dir→`1` (not handled); else slurps the file and sends it with guessed MIME. `0` sent / `1` not-found / `-1` error. |
| `static void track_client(srv, th, fd)` / `untrack_client(srv, th, fd)` / `client_thread_finish(srv, th, fd)` | Join-list register (doubling arrays) / unregister (swap-remove, broadcast `drained` at zero) / epilogue: close fd → untrack → decrement+maybe-broadcast `clients_zero`. |
| `static void *client_thread(void *arg)` | Per-connection loop: parse → (`-2`→400+close, other err→close) → `on_request` callback → send (keep-alive AND `running`) → free both → `client_thread_finish` (close fd → untrack → decrement `active_clients`, broadcast at zero). Takes ownership of the ctx (frees it). |
| `int http_server_init(http_server_t *srv, int port, int backlog, http_connection_cb cb, void *user_data)` | Zeroes the server (`listen_fd=-1`), inits join mutex/`drained` + `clients_lock`/`clients_zero`/`clients_under_cap` (MONOTONIC off-Apple) + `listen_lock` (ready flags), then `socket`/`bind`/`listen` (backlog defaults to 64). Any failure `goto`-cleans up. `0`/`-1`. |
| `int http_server_run(http_server_t *srv)` | Accept loop (`EINTR` retry): `malloc` ctx → park on `clients_under_cap` while at `max_active_threads` (fd held, never dropped) → dense-register under `clients_lock` (re-checking `running`; realloc-fail closes without registering) → joinable pthread (OOM fallback: detached, still counted; create-fail rolls back via finish). |
| `void http_server_shutdown_listener(http_server_t *srv)` | Clears `running`, `shutdown()`s listen_fd under `listen_lock` (no close — `stop()` owns it). Handler wakeup; mutex caveat documented in `http.h`. |
| `void http_server_wait_clients(http_server_t *srv)` | Blocks on `clients_zero` until `active_clients == 0` (no timeout; call after stop). No-op when sync uninitialized. |
| `void http_server_set_max_threads(http_server_t *srv, size_t max_threads)` | Sets the global cap under `clients_lock` + broadcasts `clients_under_cap` (raise wakes parked accept loop). `0` = unbounded. |
| `size_t http_server_wait_clients_timeout(srv, timeout_ms, timed_out_out)` | MONOTONIC timed drain: on expiry `shutdown(SHUT_RDWR)` every registered fd (never close), unbounded second-phase wait; returns force-closed count, sets `*timed_out_out`. |
| `void http_server_stop(http_server_t *srv)` | Exactly-once claim (`stopped`): clears `running`, broadcasts `clients_under_cap`, shutdown+close listen fd under `listen_lock`, snapshot join handles (pre-wait) + `SHUT_RD` idle, timedwait ≤ budget, force-close stragglers, join live + reap-list finished threads, free arrays + `mutex`/`drained`. |
| `void http_server_destroy(http_server_t *srv)` | stop → wait_clients → free `client_fds` + destroy clients/listen syncs. Idempotent via ready flags. |

### `src/core/rest.c` — routing + interceptors

| Signature | What it does internally |
| --------- | ----------------------- |
| `const char *rest_path_param(const rest_context_t *ctx, const char *name)` | Linear scan of captured params; `NULL` if absent. |
| `static bool match_route(const char *pattern, const char *path, rest_context_t *ctx)` | Tokenizes pattern+path on `/` (`strtok_r`, ≤64 segments); unequal counts → no match; `:name` segments capture into `path_params[]` (cap 16), literals must `strcmp`-equal. |
| `static void dispatch_request(int client_fd, http_request_t *req, http_response_t *res, void *user_data)` | The `on_request` callback: run `before` chain (head→tail, record executed; a `false` short-circuits routing), route-match (first wins) → per-route admission (`route_acquire`: timed queue → handler under permit → `route_release`; timeout → 429 + `Retry-After`, shutdown → 503) or GET-static fallback (`status_code=0` sentinel) or `404` JSON, then `after` chain in reverse. |
| `static route_acquire_status_t route_acquire(app, route)` / `route_release(route)` / `init_route_cond(route)` / `compute_deadline(route, ms, out)` | Permit acquire: immediate / `timedwait` queue (MONOTONIC off-Apple) / shutdown reject. Release decrements + signals. Cond init + deadline math matching the cond clock. |
| `void rest_app_init(rest_app_t *app, int port)` | Zeroes the app; `http_server_init(..., 128, dispatch_request, app)`. |
| `void rest_app_set_static_dir(rest_app_t *app, const char *dir)` | Copies the static root (`""` disables the fallback). |
| `void rest_app_add_route(rest_app_t *app, const char *method, const char *pattern, rest_handler_fn handler, void *user_data)` | Unbounded route (delegates to policy with 0/0). Appends to the fixed table (cap `REST_MAX_ROUTES`). |
| `void rest_app_add_route_with_limit(..., max_concurrency)` / `..._with_policy(..., max_concurrency, wait_timeout_ms)` | Capped routes: inits per-route mutex + `slot_freed` cond (MONOTONIC off-Apple) when cap > 0. Limit = policy with 0 wait. |
| `void rest_app_set_max_threads(rest_app_t *app, size_t max_threads)` | Forwards to `http_server_set_max_threads(&app->server, …)`. |
| `void rest_app_add_interceptor(rest_app_t *app, const char *name, before, after, void *user_data)` | `calloc`s a node, appends at the tail (registration order == execution order for `before`). |
| `rest_media_type_t rest_negotiate_accept(const char *accept_header)` | Parses `Accept` into ≤32 ranges with `q=` weights: picks highest q (ties → specificity, then order), `q<=0` excluded; maps `application/json`/`application/*`/`*/*`→JSON, `text/plain`/`text/*`→plain, else `UNSUPPORTED`; absent/empty/unparseable → JSON. |
| `const char *rest_media_mime(rest_media_type_t media)` | MIME string for a negotiated type (`text/plain; charset=utf-8` or JSON, the default for unknown values). |
| `int rest_app_start(rest_app_t *app)` | Delegates to `http_server_run`. |
| `void rest_app_stop(rest_app_t *app)` | Sets `shutting_down`, broadcasts every route `slot_freed` (waiters → 503), then `http_server_stop`. |

### `src/core/lru_cache.c` — thread-safe bounded LRU response cache (`include/lru_cache.h`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `int lru_cache_init(lru_cache_t *cache, size_t capacity)` | Zeroes the cache, clamps capacity `0`→`1`, `pthread_mutex_init` + both queue conds. `0`/`-1`. |
| `void lru_cache_destroy(lru_cache_t *cache)` | Sets `shutting_down`, broadcasts both conds, joins every worker (queued jobs drain first), frees queued keys + queue + handles + every node, zeroes state, destroys conds + mutex. Call only when client threads are quiescent (after drain+join). |
| `int lru_cache_enable_refresh_pool(cache, workers, queue_cap, fn, ud)` | Allocates the ring + handle array, stores the callback, spawns workers; partial create failure signals + joins the started subset. `-1` on bad args/OOM. |
| `bool lru_cache_schedule_refresh(cache, key)` | Non-blocking dedup enqueue: `false` when no pool/shutting-down/unknown key/already refreshing/queue full; else copies the key, sets `refreshing`, signals `queue_not_empty`. |
| `static void *refresh_worker_main(arg)` | Loop: wait `queue_not_empty` (exit only when shutdown+drained) → dequeue key (signal `queue_not_full`) → run callback WITHOUT the lock → `lru_cache_put` fresh snapshot → clear `refreshing` under lock → free key. |
| `void lru_cache_put(cache, key, entry)` | Under lock: existing key → deep-copy replace + promote to head; full cache → evict tail (LRU) first; new key → alloc node, deep-copy key + snapshot, push front. OOM silently drops the put. |
| `bool lru_cache_get(cache, key, out)` | Under lock: linear search; hit → deep-copy into `out` (caller frees) + promote to head; miss/OOM → `false` (`out` untouched on miss). |
| `void lru_cache_invalidate_prefix(cache, prefix)` | Under lock: walks the list, detaches+frees every node whose key starts with `prefix` (mutation invalidation). |
| `void lru_cache_snapshot_free(snap)` | Frees all snapshot fields and zeroes the struct (NULL-safe). |
| `static char *dup_str(s)` / `static void free_snapshot_fields(d)` / `static int copy_snapshot_fields(dst, src)` | NULL-tolerant strdup; field-free+zero; deep copy with goto-fail cleanup (partial copies never leak). |
| `static void detach_node(c, n)` / `static void push_front(c, n)` / `static lru_node_t *find_node_locked(c, key)` | Doubly-linked-list unlink/link-at-head with head/tail maintenance; linear key search (lock held). |

### `src/business/db.c` — SQLite todo store (business)

| Signature | What it does internally |
| --------- | ----------------------- |
| `static void json_escape(const char *src, char *dst, size_t cap)` | Escapes `"`, `\`, `\n`, `\r`, `\t` with a 6-byte safety margin so a truncated output is never mid-escape. |
| `void todo_to_json(const todo_t *t, char *buf, size_t cap)` | Escapes title/description into stack buffers, `snprintf`s the full JSON object. |
| `int db_init(const char *path)` | Under `g_db_lock`: `sqlite3_open_v2(FULLMUTEX)` + pragmas (`journal_mode=WAL`, `busy_timeout=5000`, `synchronous=NORMAL` via `exec_pragma_locked`) + `CREATE TABLE IF NOT EXISTS todos(…)` + legacy-column migrations; every failure path closes + unlocks. `0`/`-1`. |
| `void db_close(void)` | Under lock: `sqlite3_wal_checkpoint_v2(TRUNCATE)` then close + NULL (idempotent). Callers quiesce request threads AND refresh workers first (main: drain+join, then `cache_lru_destroy()`, then this). |
| `int db_todo_create(const todo_t *in, todo_t *out)` | One `g_db_lock` scope: prepared `INSERT` (bound params + `time(NULL)`), `sqlite3_last_insert_rowid`, re-read via `todo_get_locked` — atomic against other writers. |
| `int db_todo_get(int64_t id, todo_t *out)` | Locking wrapper over `todo_get_locked`: prepared `SELECT … WHERE id=?`; `0`/`1`/`-1`, always finalizes. |
| `char *db_todo_list_json(void)` | Streams `ORDER BY id DESC` rows into a doubling `realloc` buffer as a JSON array; caller frees; `NULL` on error (statement + buffer freed). |
| `int db_todo_update(int64_t id, const todo_t *in, todo_t *out)` | Prepared `UPDATE`; `sqlite3_changes()==0` → `1`; else re-reads and returns `0`. |
| `int db_todo_delete(int64_t id)` | Prepared `DELETE` under `g_db_lock`; `0` deleted / `1` no such row / `-1` error (`sqlite3_changes` read inside the lock). |
| `static int exec_pragma_locked(sql)` / `static int todo_get_locked(id, out)` / `static int todo_list_page_locked(filt, page)` | Lock-held helpers (pragma exec with logged failure; single-row fetch; full COUNT+slice list build). Public wrappers lock once and delegate — never re-lock (non-recursive mutex). |

### `src/core/json.c` — recursive-descent JSON parser (`src/core/json.h`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `json_value_t *json_parse(const char *src, size_t len)` | Parses one complete JSON value (whitespace-skipping recursive descent over `{}`/`[]`/`""`/numbers/`true`/`false`/`null`); trailing garbage or any nested error frees the partial tree and returns `NULL`. Strings decode standard escapes plus `\uXXXX` with high/low surrogate pairing into UTF-8. |
| `void json_free(json_value_t *val)` | Recursively frees strings, array items, and object key/value pairs; NULL-safe. |
| `const json_value_t *json_object_get(const json_value_t *obj, const char *key)` | First matching pair in an object (case-sensitive), else `NULL`. |
| `const char *json_get_string/json_get_bool/json_get_int(obj, key, fallback)` | Typed accessors: return the field only when its JSON type matches, otherwise the fallback. |

Parser internals (`parser_t{p,end,error}`): `skip_ws`, `parse_hex4`, `append_utf8` (1–4 byte encoder with doubling growth), `parse_string_raw` (rejects raw control chars < 0x20 and bad escapes), `parse_number` (JSON grammar: `-`? digits (`.` digits)? exponent?, then `strtod`), mutually recursive `parse_value`/`parse_array`/`parse_object` (each frees its partial tree on error).

### `src/business/{todo_handlers,interceptors}.c` — todo domain logic

| Signature | What it does internally |
| --------- | ----------------------- |
| `static bool log_before(...)` / `static void log_after(...)` | Interceptor 1: `malloc`+`gettimeofday` into `attrs[0]`; after: compute µs delta, `free`, print `[ip] METHOD path -> status (µs)`. Note: a short-circuiting earlier interceptor can leave `attrs[0]` unset — `log_after` NULL-guards. |
| `static bool cache_before(...)` / `static void cache_after(...)` (+ file-local `fnv1a_64`, `find_response_header`, `normalize_etag_token`, `if_none_match_matches`, `format_http_date`, `parse_http_date`, `portable_timegm`, `month_from_abbr`, `is_leap_year`, `parse_req_cache_control`, `req_blocks_304`, `trim_cc_token`, `apply_not_modified`, `is_single_todo_get_path`) | Interceptor registered before content-negotiation, so its `after()` runs *after* negotiation transcoded the body (afters run in reverse). `before` snapshots the collection max timestamp (`db_todo_max_timestamp()`) into `attrs[1]` for `/api/todos` GET/HEAD. `after` frees that meta on every path and applies the route policy: static GET/HEAD 200 → `public, max-age=3600` (never sent for direct static sends); `/api/` mutations and ≥400 safe reads → `no-store`; list → `public, max-age=0, must-revalidate, stale-while-revalidate=30`; single todo → `private, max-age=5, must-revalidate, stale-while-revalidate=15` (RFC 5861 windows from the meta); other `/api/` 200 → `no-cache`. `Last-Modified` (IMF-fixdate via `gmtime_r`/`strftime`) comes from the meta (list) or the body's `last_modified_timestamp` (single JSON). Seeded FNV-1a 64 over body → `Content-Type` → `Vary` → `Last-Modified` becomes `ETag: W/"<16 hex>"` on GET/HEAD 200s only; a matching `If-None-Match` (weak comparison, `*`, comma lists) converts to `304` with an empty non-chunked body, ETag/Last-Modified/Cache-Control/`Vary` preserved. Preconditions (RFC 9110 §13 + RFC 9111 §5.2): `cache_before` also parses request `Cache-Control` (`parse_req_cache_control` → `req_cache_control_t` in the meta); `no-cache`/`no-store`/`max-age=0` (`req_blocks_304`) suppress 304 entirely while `max-age=N>0` does not block; `only-if-cached` on `/api/` short-circuits in `cache_before` against the LRU — HIT serves the stored 200 + `Age` + `X-Cache: HIT`, MISS answers 504 + `no-store` + `X-Cache: MISS` (executed afters preserve both); cacheable todo 200s are stored (`X-Cache: MISS`, skipped for request `no-store`) and `/api/` mutations invalidate todo prefixes before dispatch; `max-stale` is parsed/tracked but inert at an origin. Present INM (even empty) then decides alone; absent INM falls back to `If-Modified-Since` — `parse_http_date` (sscanf IMF-fixdate + manual `portable_timegm`, no TZ mutation) with `lm <= ims` → 304 via `apply_not_modified`; malformed dates ignored. |
| `static bool content_negotiation_before/after(...)` + `json_to_plain_text` | Interceptor (registered between logger and headers): `/api/` only — negotiates `Accept`, `406` short-circuits the chain, else sets `Vary: Accept`; `after()` transcodes JSON entities/errors/lists to plain text when plain was negotiated. Static assets bypass it entirely. |
| `static bool headers_before(...)` | Interceptor (registered last): sets `X-Framework: FromScratchC-REST/1.0`. |
| `bool todo_cache_refresh(key, out, user_data)` (+ `cache_lru_enable_pool`) | Worker callback (off-lock, FULLMUTEX DB): parses `METHOD:path:media`, rebuilds the exact origin snapshot (list envelope via `db_todo_list_page` + envelope format, single via `todo_to_json`; transcoded for text/plain; ETag chained body→CT→Vary→LM like `cache_after`). `cache_lru_enable_pool` starts 4 workers / 64-deep ring (non-fatal in main). |
| `static void handle_list_todos(...)` | `db_todo_list_json` → `200` with `res->chunked = true` (outgoing chunked framing; verify with `curl -i -N`), or `500` on NULL. (`?done=` is read but currently pass-through — frontend filters.) Frees the JSON. |
| `static void handle_get_todo(...)` | `:id` → `strtoll` → `db_todo_get`: `404`/`500`/`200`+JSON. |
| `static void handle_create_todo(...)` | `json_parse` → non-object/absent → `400 Invalid JSON body`; typed fields (defaults `done=false`, `priority=2`); empty title → `400`; `db_todo_create` → `500` on error else `201`+JSON. Tree freed on every path. |
| `static void handle_update_todo(...)` | Gets existing (`404` if none), `json_parse` → `400` if invalid; overlays only fields present with matching types (explicit `""` description clears it), `db_todo_update` → `200`/`500`. |
| `static void handle_delete_todo(...)` | `db_todo_delete`: `404`/`500`/`200 {"deleted":true}`. |

### `src/main.c` — wiring only

| Signature | What it does internally |
| --------- | ----------------------- |
| `static void on_signal(int sig)` | First signal: sets `g_stop_requested` + `http_server_shutdown_listener()` wakeup (stop owns close); second: `_exit(1)` operator override. Mutex caveat documented in `http.h`/`main.c`. |
| `static int install_signal_handlers(void)` | `sigaction` for `SIGINT`+`SIGTERM` (`sa_flags=0`, no `SA_RESTART` so blocking calls wake promptly) + `SIGPIPE` ignore. |
| `static void shutdown_app(void)` | Exactly-once teardown (`g_shutdown_lock`/`g_shutdown_done`): `rest_app_stop` → `http_server_wait_clients` (in-flight gate) → `cache_lru_destroy` (joins SWR workers) → `db_close` (WAL checkpoint). Also the `atexit` safety net. Main-thread only. |
| `static void *accept_thread_main(void *arg)` | Forwards to `rest_app_start()` on the helper thread so main can poll the stop flag. |
| `int main(void)` | `install_signal_handlers()`; `db_init("todos.db")` (FULLMUTEX+WAL); `cache_lru_init()` (cap 256) + `cache_lru_enable_pool()` (4 workers/64 ring, non-fatal warning on failure); app on port **8080**, static `./public`; registers interceptors; `rest_app_set_max_threads(32)` + capped routes (list 16, single/reorder/writes 8–32, POST 8 + 250 ms queue); `atexit(shutdown_app)`; accept loop on a helper thread, main polls the flag; on signal: `shutdown_app()` (stop → timed drain → destroy → LRU → WAL close), joins accept thread, exits 0. Wiring only. |

### Library & imported-function glossary

Every function this codebase *calls* (vs. defines) is listed below by the header it comes from. "Used in" names the module(s) that call it; signatures are abbreviated — see the header for the full declaration. Project-internal helpers (`static`) are at the end.

#### `<string.h>` / `<strings.h>` — memory & strings

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `memset(p, c, n)` | Fills `n` bytes at `p` with byte `c` — used to zero structs (`http_request_init`, parser nodes) and reset `todo_t`. | http, rest, json, db |
| `memcpy(dst, src, n)` | Copies `n` bytes src→dst (`xstrdup`, bodies, chunk payloads). Caller guarantees sizes fit. | http, json, db |
| `strlen(s)` | Length of a NUL-terminated string. | everywhere |
| `strcmp(a, b)` | Lexicographic compare; 0 iff equal. Header names here use `strcasecmp`, but route literals/query keys are case-sensitive. | http, rest, db, interceptors |
| `strncmp(a, b, n)` | `strcmp` capped at `n` bytes (e.g. `q=` prefix, `"true"`/`"false"` literals). | rest, json |
| `strcasecmp(a, b)` | Case-insensitive `strcmp` — HTTP header names and MIME comparisons are case-insensitive per RFC. | http, rest |
| `strncasecmp(a, b, n)` | Case-insensitive compare capped at `n` (the `q=` parameter check). | rest |
| `strchr(s, c)` / `strrchr` | First/last occurrence of byte `c` (colon in headers, `?`/`=` in targets, `.` for MIME). | http, rest |
| `strstr(hay, needle)` | Substring search (`"\r\n\r\n"` header end, `"duplicate column"` migration probe). | http, db |
| `strtok` / `strtok_r(s, delim, &save)` | Splits a mutable buffer on delimiter runs (request line, query, chunk sizes). `_r` variant keeps re-entrant state in `save` instead of a global — required because threads share the process. | http, rest |
| `strcpy(dst, src)` | Unbounded copy — used once, on a fresh `malloc(strlen+1)` buffer in Accept parsing. Prefer `snprintf` elsewhere. | rest |
| `strncat(dst, src, n)` | Bounded append (builds the list `WHERE` clause without overflow). | db |
| `strdup` (via `xstrdup`) | Our wrapper: malloc+copy with NULL tolerance (the code never calls libc `strdup` directly, to keep one checked allocation path). | http |

#### `<stdio.h>` — formatted I/O & console output

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `printf` / `fprintf(stderr, …)` | Formatted output to stdout/stderr (server banner, request log, error lines). Return values are ignored (logging is best-effort). | http, main, interceptors |
| `snprintf(buf, cap, fmt, …)` | Bounded formatting — the workhorse for building header blocks, JSON, and SQL strings without overflow. Returns would-be length (callers advance offsets). | everywhere |
| `fflush(stream)` | Pushes buffered stdio output (banner/log lines) so redirected logs appear promptly. | main |

#### `<stdlib.h>` — allocation & conversion

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `malloc(n)` / `calloc(n,sz)` | Heap allocation; `calloc` zeroes (predictably NULL-initialized structs/nodes). Callers check for NULL and degrade to `400`/`500`/`-1`. | everywhere |
| `realloc(p, n)` | Grow/shrink a buffer (chunked bodies, JSON arrays/strings, thread tracking). Callers use a temp pointer so failure doesn't leak the old block. | http, json, db |
| `free(p)` | Releases heap memory; NULL-safe. Paired with every `malloc`/`calloc`/`realloc` on all paths (see conventions). | everywhere |
| `atoi(s)` / `strtol` / `strtoll` / `strtoull` / `strtod` | String→number (query `page`/`per_page`, JSON numbers). `strtod` validates via `endptr` + `errno`; `strtoull` parses hex chunk sizes. | http, json, handlers |
| `_exit(code)` | Immediate process exit from a signal handler (stdiо buffers bypassed deliberately — used only for the second-signal override in `main.c`). | main |

#### `<ctype.h>` — character classes

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `isspace(c)` / `isdigit(c)` / `isxdigit(c)` | Class tests (whitespace trim, JSON digits, `%XX` validation). Always passed `unsigned char` to avoid negative-index UB. | http, json, rest |
| `tolower(c)` | ASCII case fold (`lower_ascii`, negotiation lower-casing). | rest |

#### `<sys/socket.h>` + `<arpa/inet.h>` + `<unistd.h>` + `<fcntl.h>` — networking & file I/O

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `socket(domain, type, proto)` | Creates an endpoint (`AF_INET`/`SOCK_STREAM` listener). | http |
| `setsockopt(fd, level, name, val, len)` | Socket option (here `SOL_SOCKET`/`SO_REUSEADDR` so restarts don't hit TIME_WAIT; `SO_RCVTIMEO`/`SO_SNDTIMEO` in `set_client_timeouts`). | http |
| `bind(fd, addr, len)` | Attaches the listener to `INADDR_ANY:port`. | http |
| `listen(fd, backlog)` | Marks the socket passive with a pending-connection queue. | http |
| `accept(fd, …)` | Blocks for the next client; returns a new connected fd. `EINTR` (signal) is retried; shutdown wakes it via `shutdown()` on the listen fd. | http |
| `getpeername(fd, …)` + `inet_ntop(AF_INET, …)` | Peer address for logging (`client_ip`). `inet_ntop` renders binary→text safely. | http |
| `htons(port)` | Host→network byte order (ports are big-endian on the wire). | http |
| `send(fd, buf, len, flags)` | Best-effort write; may send fewer bytes than requested — hence `send_all` loops. | http |
| `recv(fd, buf, len, flags)` | Reads available bytes; `0` = orderly EOF, `-1` = error/timeout. `read_line`/`recv_exact` loop over it. | http |
| `shutdown(fd, how)` | Half-close: `SHUT_RD` wakes a blocked `recv` without killing in-flight sends (used to wake idle clients at stop); `SHUT_RDWR` tears down fully (listener, forced drain expiry). | http (stop/drain) |
| `close(fd)` | Releases an fd. Each client thread closes its own fd exactly once. | http |
| `read(fd, buf, n)` / `open(path, O_RDONLY)` | Static-file slurp (`http_serve_static_file`); `open` failure = "not found" fall-through. | http |
| `stat(path, &st)` | File metadata (size + is-directory test) before serving. | http |

#### `<pthread.h>` — threads, mutexes, condition variables

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `pthread_create(&th, NULL, fn, arg)` | Spawns a thread running `fn(arg)`. Client threads are joinable and tracked (`track_client`); the accept loop runs on its own thread from `main`. | http, main |
| `pthread_join(th, NULL)` | Blocks until `th` exits (drain waits; main joins the accept thread). | http, main |
| `pthread_detach(th)` | Only the OOM-tracking fallback: if fd/thread registration fails, the thread is detached so it still owns its ctx/fd without leaking a joinable handle. | http |
| `pthread_equal(a, b)` | Portable thread-id comparison (ids are opaque; never `==` directly). | http (untrack) |
| `pthread_mutex_init/lock/unlock/destroy` | Mutual exclusion guarding the tracked thread/fd arrays and `thread_count`. Lock is held only for short array edits, never across I/O. | http |
| `pthread_cond_init/broadcast/timedwait/destroy` | Condition variable signalling "thread_count == 0" (`drained`): `untrack_client` broadcasts on drain; `http_server_stop` waits with a deadline (`pthread_cond_timedwait` returns `ETIMEDOUT`). | http |

#### `<signal.h>` / `<sys/time.h>` / `<time.h>` / `<sys/select.h>` — signals, clocks, sleeping

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `signal(signum, handler)` | Installs a handler. Only `SIGINT`/`SIGTERM` (flag-setters) and `SIG_IGN` for `SIGPIPE` are used — handlers never call shutdown/IO directly. | main |
| `select(0, NULL, NULL, NULL, &tv)` | Portable sleep-with-signal-wake: blocks up to 100ms (an immediate return on signal is fine — the flag is re-checked). | main |
| `gettimeofday(&tv, NULL)` | Microsecond clock for the request-timing interceptor (`log_before`/`log_after`). | interceptors |
| `clock_gettime(CLOCK_REALTIME, &ts)` | Wall-clock deadline for the drain `pthread_cond_timedwait`. | http |
| `time(NULL)` | Whole-seconds unix time stamped on writes (`last_modified_timestamp`, `due_at` defaults). | db |
| `localtime_r(&t, &tm)` + `strftime(...)` | Thread-safe broken-down time + formatting for plain-text `due_at` rendering. `_r` suffix = re-entrant (no static buffer). | interceptors |

#### `<sqlite3.h>` — SQLite C API (all SQL is prepared statements)

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `sqlite3_open(path, &db)` / `sqlite3_close(db)` | Open/create `todos.db`; close on shutdown. | db |
| `sqlite3_exec(db, sql, cb, arg, &err)` | Runs DDL/control SQL (schema create, migrations, `BEGIN`/`COMMIT`/`ROLLBACK`); error string freed via `sqlite3_free`. | db |
| `sqlite3_prepare_v2(db, sql, -1, &stmt, NULL)` | Compiles SQL with `?` placeholders into a reusable statement. | db |
| `sqlite3_bind_int/int64/text(stmt, i, v, …)` | Binds typed values by 1-based index (`SQLITE_TRANSIENT` = copy now). This is the injection defense: user data never becomes SQL text. | db |
| `sqlite3_step(stmt)` | Advances the statement: `SQLITE_ROW` (a result row), `SQLITE_DONE` (write finished), else error. | db |
| `sqlite3_column_int/int64/text(stmt, col)` | Reads the current row's 0-based columns (NULL-safe text handling in callers). | db |
| `sqlite3_reset(stmt)` + `sqlite3_clear_bindings(stmt)` | Rewinds a prepared statement for the next bind set (reorder's per-id update loop). | db |
| `sqlite3_finalize(stmt)` | Releases a statement; called on **every** path, success or error. | db |
| `sqlite3_changes(db)` | Rows affected by the last INSERT/UPDATE/DELETE — distinguishes "0 rows" (not-found → `1`) from real errors. | db |
| `sqlite3_last_insert_rowid(db)` | Id of the just-inserted row (create then re-read via `db_todo_get`). | db |
| `sqlite3_free(p)` | Frees SQLite-owned error strings from `sqlite3_exec`. | db |

#### Project-internal helpers worth knowing (all `static`)

| Helper | What it does | Why it exists |
| ------ | ------------ | ------------- |
| `xstrdup` (http.c) | NULL-safe strdup via malloc+memcpy. | One checked allocation path for owned strings. |
| `trim_ws` / `trim_ascii` (http.c / rest.c) | Strip leading/trailing whitespace in place. | Header/Accept parsing produces padded tokens. |
| `lower_ascii` (rest.c) | In-place ASCII lowercase. | Media ranges compare case-insensitively. |
| `set_client_timeouts(fd)` (http.c) | 5s recv / 10s send timeouts via `SO_RCVTIMEO`/`SO_SNDTIMEO`. | Guarantees idle clients can't pin threads forever (graceful drain). |
| `track_client` / `untrack_client` (http.c) | Register/unregister (thread, fd) pairs under `srv->mutex`; broadcast `drained` at zero. | Lets `http_server_stop` wake/join exactly the live threads. |
| `read_line` / `recv_exact` / `send_all` (http.c) | EINTR-safe line/exact/all I/O loops over `recv`/`send`. | Sockets short-read/short-write routinely; callers want whole units. |
| `send_chunk_frame` (http.c) | One `<hex>\r\n<data>\r\n` frame via `send_all`. | Single framing primitive for buffered + streaming chunked sends. |
| `skip_ws` / `parse_hex4` / `append_utf8` / `parse_*` (json.c) | Recursive-descent cursor helpers (whitespace, `\uXXXX`, UTF-8 encode, value dispatch). | Parser internals; see json table above. |
| `json_escape` (db.c) | JSON string escaping with a truncation-safe margin. | `todo_to_json` output must never break JSON structure. |
| `json_to_plain_text` (interceptors.c) | AST→plain-text for entities/lists/errors. | Content-negotiation transcoding without string surgery. |
| `accept_thread_main` (main.c) | `void*`-signature shim around `rest_app_start`. | `pthread_create` needs a `void*(*)(void*)`. |

### Data structures

| Type | Role |
| ---- | ---- |
| `http_kv_t` | One header/query pair (owned `key`/`value` strings). |
| `http_request_t` | Parsed request: method/target/path/version, ≤64 headers, ≤32 query params, owned body (≤4 MiB), keep-alive flag, client IP. |
| `http_response_t` | Status + ≤64 headers + body with `owns_body` ownership flag. |
| `http_server_t` | Listen socket state + `on_request` callback + `user_data` + volatile `running`. |
| `rest_context_t` | Per-request routing context: request ptr, captured path params (≤16), `attrs[16]` scratch for interceptors. |
| `rest_interceptor_t` | Chain node: name, `before`/`after` hooks, user_data, `next`. |
| `rest_app_t` | Server + static dir + fixed route table (≤128) + interceptor list. |
| `todo_t` | Stored row: id, done, title[256], description[1024], priority 1–3, unix timestamp. |
| `lru_cache_t` / `lru_node_t` / `lru_entry_snapshot_t` | Mutex-guarded bounded LRU (cap 256): doubly-linked nodes (head=MRU) holding deep-copied response snapshots (headers + body + stored_at/max-age/SWR). |

### Cross-cutting conventions

- **Errors:** parse/IO/DB failures return negative/`1`-not-found codes; HTTP layer still replies `400`/`404`/`500` JSON where a connection exists. Nothing aborts on client input.
- **Memory:** every allocation has a matching free on all paths (request/response frees, static-file buffer, thread ctx, interceptor nodes live for process lifetime, `db_todo_list_json` transfers ownership to the caller).
- **SQL:** prepared statements only; timestamps are `time(NULL)` seconds.
- **Limits are compile-time:** headers 64, query 32, path 1024 B, body 4 MiB, routes 128, interceptors 32 — excess is dropped/rejected, never overflowed (all copies are `snprintf`/`strncpy`-bounded; header-assembly buffer is 8 KiB with a 128 B reserve).

[← Back to README](../README.md)
