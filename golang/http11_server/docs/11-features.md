# 11. Features

[← Back to README](../README.md)

Complete feature inventory of the Go port — feature-identical to `c/http11_server` (see `c/http11_server/docs/10-features.md` for the reference list). Module mapping and per-function detail live in [Architecture](00-architecture.md) and [03 · Function Reference](./03-function-reference.md); raw-syscall inventory in [10 · Unix Syscalls](./10-syscalls-and-design-decisions.md).

## Core HTTP/1.1 server (`internal/core`)

- Raw-syscall TCP server (`golang.org/x/sys/unix` only — no `net`, `net/http`, listeners, or muxes): `socket`/`SO_REUSEADDR`/`bind`/ `listen`/`accept`, byte-wise request parsing, case-insensitive headers, query decoding (`+`, `%XX`), keep-alive rules, `Content-Length` **and** chunked (inbound decode with extensions/ trailers; outbound ≤1024 B frames, no conflicting `Content-Length`), 4 MiB body cap.
- Response builders + streaming chunk API; static hosting with MIME inference (html/css/js/json/png/jpg/jpeg/gif/svg/ico) and `..` traversal rejection.
- Global admission cap `SetMaxThreads` (0 = unbounded, configured 32 in `cmd/server/main.go`): accept loop parks holding the fd (never dropped), broadcast on free/raise/stop.
- Dynamic dense socket registry (grows 64→128→…, swap-remove, count == entries) with `WaitClients` / `WaitClientsTimeout` (monotonic deadlines via Go's `time.Now`, force `shutdown(SHUT_RDWR)` — never close — returning forced count + timed_out flag) and idempotent `Destroy` (bounded lazy-init/destroy exactly-once claim).

## REST framework (`internal/core/router.go`)

- Registration-order routing with `:param` capture (≤16), ≤128 routes, static fallback for unmatched GETs, then `404` JSON.
- Chain-of-Responsibility interceptors: `Before` in order (false short-circuits), `After` in reverse over executed links.
- Per-route concurrency: `max_concurrency` (0 = unbounded) with `wait_timeout_ms` queueing on `slotFreed` (monotonic deadlines); permit held only across the handler; timeout → `429` + `Retry-After`, shutdown → `503` + `Retry-After: 1`; `Stop` broadcasts waiters. Registration: `AddRoute` (unbounded), `AddRouteWithLimit` (immediate 429), `AddRouteWithPolicy` (cap + queue wait), `SetMaxThreads` (app-wide cap forwarding).

## Interceptors & caching (`internal/server`)

Registration order (in `cmd/server/main.go`): logger → cache → content-negotiation → common-headers; afters therefore run common-headers → negotiation → cache → logger.

- **Logger:** µs timing, `[ip] METHOD path -> status (µs)` (final status).
- **Negotiation** (`/api/` only): q-weight/specificity `Accept` parsing, `Vary: Accept`, `406` short-circuit, JSON→text/plain transcoding.
- **Cache/validators:** weak ETag via seeded FNV-1a 64 chained body→Content-Type→Vary→Last-Modified; `If-None-Match` (weak, `*`, lists) precedence over `If-Modified-Since` (IMF-fixdate parse, malformed ignored, `lm <= ims` → 304); 304 preserves ETag/Last-Modified/Cache-Control/Vary with empty body.
- Route policy: list `public, max-age=0, must-revalidate, stale-while-revalidate=30`; single `private, max-age=5, must-revalidate, stale-while-revalidate=15`; other `/api/` reads `no-cache`; mutations/≥400 `no-store`.
- Request directives: `no-cache`/`no-store`/`max-age=0` suppress 304; `max-age>0` non-blocking; `max-stale` tracked inert; `only-if-cached` → LRU HIT (+`Age`, `X-Cache: HIT` / `STALE-REVALIDATING` in-window) or `504` + `no-store` + `X-Cache: MISS`.

## LRU cache & SWR pool (`internal/core/lru_cache.go`)

- Bounded (256) mutex-guarded LRU, deep-copy snapshots keyed `METHOD:path:media` (HEAD→GET), MRU promotion, tail eviction.
- Stores cacheable todo 200s (skipped for request `no-store`), tagged `X-Cache: MISS`; mutation prefix invalidation (`GET:/api/todos*`, `HEAD:/api/todos*`) pre-dispatch.
- Background pool: bounded ring (64) + 4 workers, per-key `refreshing` dedup, non-blocking schedule, callback off-lock, drain+join on destroy. Refresh rebuilds byte-identical snapshots (envelope/single, transcode, identical ETag chain). Lookup never expires by age.

## Persistence & TODO app (`internal/store`, `internal/todos`, `public/`)

- SQLite (modernc pure-Go, single connection): WAL + `busy_timeout=5000` + `synchronous=NORMAL` pragmas, serialized access, WAL checkpoint on close; schema/columns identical to C (`due_at`, `sort_order` included); migrations on init.
- API: `GET /api/todos` (paginated envelope, `?search/done/page/per_page`, manual-rank ordering, chunked), `PUT /api/todos/reorder` (transactional), `GET/POST/PUT/DELETE /api/todos[/:id]`.
- Caps in `main.go`: 32 global; list 16, reorder 8, single-GET 32, POST 8 (+250 ms queue), PUT/DELETE `:id` 8.
- Frontend (`public/`, byte-identical to C): Materialize UI with create, instant+server search, pagination, complete/reopen, edit modal, delete, mouse/touch drag-and-drop reorder persisted via `PUT /api/todos/reorder`.

## Shutdown & testing

- Signals: flag/`NotifyContext` only in handlers; second signal `_exit(1)`; exactly-once teardown (stop → timed drain with forced-count log → destroy server → destroy LRU/pool → DB WAL checkpoint/close).
- `make test` (smoke), `make test-unit` (`go test ./...`), `make test-race` (`go test -race ./...`), `make test-full` (shell E2E incl. cache block), `make vet`, `make fmt`, `make clean` (removes binary + `todos.db*` WAL/SHM). Raw-wire tests use `x/sys/unix` only (no `httptest`).
