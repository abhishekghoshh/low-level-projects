//! REST router, interceptor chain, and content negotiation.
//!
//! Port of C `src/core/rest.c` + `include/rest.h`. `App` owns the
//! listening [`Server`], the static-file root, the route table
//! (matched in registration order, first method+pattern wins), and
//! the interceptor chain.
//!
//! Interceptor semantics (Chain of Responsibility, exactly as C):
//! - `before(&mut Context, &mut Response) -> bool` hooks run in
//!   registration order; returning `false` short-circuits dispatch
//!   (the response built so far is sent and the remaining befores
//!   are skipped).
//! - `after(...)` hooks run in reverse registration order over the
//!   interceptors whose `before` actually executed (including the
//!   short-circuiting one).
//!
//! Dispatch order (C `dispatch_request`):
//!
//! 1. befores; 2. first matching route — under its per-route
//!    concurrency permit (held ONLY across the handler call);
//!    saturated past `wait_timeout_ms` → `429` + `Retry-After`,
//!    shutdown race → `503` + `Retry-After: 1`;
//! 3. unmatched GET → static fallback (a served file sets
//!    `Response::sent` so the server loop suppresses its own send —
//!    C used `status_code = 0` for this);
//! 4. still unmatched → `404 {"error":"Not Found"}`; 5. afters.
//!
//! [`App::stop`] first sets the shutting-down flag and broadcasts
//! every route's `slot_freed` condvar (queued waiters answer 503
//! instead of hanging teardown — C `rest_app_stop`), then stops
//! the server.
//!
//! Handlers/interceptors are plain `fn` pointers (plus an optional
//! `user_data` word for the app state — see [`Context::state`]).

use std::any::Any;
use std::os::unix::io::RawFd;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use super::http::{self, Request, Response};
use super::server::Server;

/// Max registered routes (C `REST_MAX_ROUTES`; extras silently dropped).
pub const MAX_ROUTES: usize = 128;
/// Max registered interceptors (C `REST_MAX_INTERCEPTORS`).
pub const MAX_INTERCEPTORS: usize = 32;
/// Max `:param` captures per route (C `REST_MAX_PATH_PARAMS`).
pub const MAX_PATH_PARAMS: usize = 16;

/// Negotiated response media type (C `rest_media_type_t`).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum MediaType {
    /// `application/json` (the default).
    #[default]
    Json,
    /// `text/plain` (transcoded by the negotiation interceptor).
    TextPlain,
    /// Nothing acceptable → 406.
    Unsupported,
}

impl MediaType {
    /// MIME string for a negotiated type (C `rest_media_mime`):
    /// unknown/unsupported values default to JSON.
    pub fn mime(self) -> &'static str {
        match self {
            MediaType::TextPlain => "text/plain; charset=utf-8",
            _ => "application/json; charset=utf-8",
        }
    }

    /// True unless the negotiation failed (→ 406 short-circuit).
    pub fn is_supported(self) -> bool {
        !matches!(self, MediaType::Unsupported)
    }

    /// Stable integer code for LRU cache keys (C enum values:
    /// JSON=0, TEXT_PLAIN=1, UNSUPPORTED=2).
    pub fn code(self) -> i32 {
        match self {
            MediaType::Json => 0,
            MediaType::TextPlain => 1,
            MediaType::Unsupported => 2,
        }
    }
}

/// Parsed request `Cache-Control` directives (C
/// `req_cache_control_t`, interceptors.c): the directives gating
/// 304 suppression (`no-cache`/`no-store`, `max-age` — `has_max_age`
/// distinguishes absent from `max-age=0`, which blocks), plus
/// `only-if-cached` (short-circuits to 504 in the cache before-hook)
/// and `max-stale` (parsed/tracked; inert at an origin — see
/// [`ReqCacheControl::blocks_304`]). Lives here (framework scratch,
/// like C's `attrs[1]` pointer) so the cache interceptor can carry
/// it across hooks without `unsafe` pointer words.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ReqCacheControl {
    pub no_cache: bool,
    pub no_store: bool,
    pub only_if_cached: bool,
    pub has_max_age: bool,
    pub max_age: i64,
    pub has_max_stale: bool,
    pub max_stale: i64,
}

impl ReqCacheControl {
    /// True iff the directives forbid a 304 answer (C
    /// `req_blocks_304`): `no-cache` / `no-store` demand a fresh
    /// origin response, `max-age=0` refuses any cached age —
    /// `max-age=N>0` does NOT block (validators govern).
    pub fn blocks_304(&self) -> bool {
        self.no_cache || self.no_store || (self.has_max_age && self.max_age == 0)
    }
}

/// Per-request cache metadata carried from the cache before-hook
/// to its after-hook (C `cache_meta_t` in `attrs[1]`).
///
/// `last_modified` is the collection max timestamp snapshotted for
/// GET/HEAD `/api/todos`; `has_last_modified` is false on an empty
/// table or non-list path. `swr_sec` is the route's
/// stale-while-revalidate window (30 list / 15 single / 0). `req_cc`
/// holds the parsed request directives. `served_from_lru` marks an
/// `only-if-cached` HIT so the after-hook preserves it verbatim.
#[derive(Debug, Clone, Copy, Default)]
pub struct CacheMeta {
    pub last_modified: i64,
    pub has_last_modified: bool,
    pub swr_sec: i64,
    pub served_from_lru: bool,
    pub req_cc: ReqCacheControl,
}

/// One captured `:param` segment from a matched route.
#[derive(Debug, Clone)]
pub struct PathParam {
    pub name: String,
    pub value: String,
}

/// Per-request routing context passed to handlers/interceptors.
///
/// `attrs` is interceptor scratch space (`Vec<usize>` words; the
/// logger stores its `Instant` as a raw pointer word — see
/// `business::interceptors`). `cache_meta` is the typed analogue
/// of C's `attrs[1]` pointer (the mechanism is identical — scratch
/// carried from a hook's before to its after — but safe Rust
/// avoids the pointer round-trip; see docs/09). `state` carries
/// the shared app (todo store) so handlers keep the exact
/// `fn(&Context, &mut Response)` shape; it is an `Any` box-erased
/// `Arc<TodoStore>` installed by `dispatch`.
pub struct Context {
    pub request: Request,
    pub path_params: Vec<PathParam>,
    pub accept_media: MediaType,
    pub attrs: Vec<usize>,
    pub cache_meta: Option<CacheMeta>,
    pub state: Option<Arc<dyn Any + Send + Sync>>,
}

impl Context {
    /// Fresh context for a parsed request (media defaults to JSON).
    pub fn new(request: Request) -> Context {
        Context {
            request,
            path_params: Vec::new(),
            accept_media: MediaType::Json,
            attrs: Vec::new(),
            cache_meta: None,
            state: None,
        }
    }

    /// Look up a captured path parameter by name (C `rest_path_param`).
    pub fn path_param(&self, name: &str) -> Option<&str> {
        self.path_params
            .iter()
            .find(|p| p.name == name)
            .map(|p| p.value.as_str())
    }

    /// Typed view of the shared app state (store), if installed.
    pub fn state_as<T: Any>(&self) -> Option<&T> {
        self.state.as_ref().and_then(|s| s.downcast_ref::<T>())
    }
}

/// Route handler signature (C `rest_handler_fn` minus `user_data`,
/// which rides on the `Context` instead).
pub type HandlerFn = fn(&Context, &mut Response);

/// Interceptor before-hook: return false to short-circuit dispatch.
pub type InterceptorBeforeFn = fn(&mut Context, &mut Response) -> bool;
/// Interceptor after-hook: runs (reverse order) over executed links.
pub type InterceptorAfterFn = fn(&mut Context, &mut Response);

/// Per-route concurrency limiter state (C `rest_route_t`'s
/// `active_requests` + `lock` + `slot_freed`).
struct LimiterState {
    active: usize,
}

/// Per-route admission outcome (C `route_acquire_status_t`).
enum AcquireStatus {
    Ok,
    Timeout,
    ShuttingDown,
}

/// One registered route: method + pattern + handler + optional
/// concurrency cap (C `rest_route_t`).
pub struct Route {
    pub method: String,
    pub pattern: String,
    pub handler: HandlerFn,
    /// Handler cap (0 = unbounded, no sync — C `max_concurrency`).
    pub max_concurrency: usize,
    /// Queue wait before 429 in ms (0 = immediate, C
    /// `wait_timeout_ms`).
    pub wait_timeout_ms: u64,
    /// Limiter sync (present iff `max_concurrency > 0`, C
    /// `lock_ready`). Shared via `Arc` so dispatch clones can be
    /// handed to the accept thread while `App` keeps its own.
    limiter: Option<Arc<(Mutex<LimiterState>, Condvar)>>,
}

impl Route {
    /// Build a route with its cap policy (initializes limiter sync
    /// when capped, like C `rest_app_add_route_with_policy`).
    pub fn new(
        method: &str,
        pattern: &str,
        handler: HandlerFn,
        max_concurrency: usize,
        wait_timeout_ms: u64,
    ) -> Route {
        let limiter = if max_concurrency > 0 {
            Some(Arc::new((
                Mutex::new(LimiterState { active: 0 }),
                Condvar::new(),
            )))
        } else {
            None
        };
        Route {
            method: method.to_string(),
            pattern: pattern.to_string(),
            handler,
            max_concurrency,
            wait_timeout_ms,
            limiter,
        }
    }

    /// Acquire a handler permit (C `route_acquire`): immediate slot
    /// → Ok; saturated + wait 0 → Timeout; saturated + wait > 0 →
    /// condvar wait up to `wait_timeout_ms` (MONOTONIC `Instant`
    /// deadline) until a release or the shutdown broadcast. The
    /// caller holds the permit ONLY across the handler call.
    fn acquire(&self, shutting_down: &AtomicBool) -> AcquireStatus {
        if self.limiter.is_none() || self.max_concurrency == 0 {
            return if shutting_down.load(Ordering::SeqCst) {
                AcquireStatus::ShuttingDown
            } else {
                AcquireStatus::Ok
            };
        }
        let (lock, slot_freed) = &**self.limiter.as_ref().unwrap();
        let mut st = lock.lock().unwrap();
        if shutting_down.load(Ordering::SeqCst) {
            return AcquireStatus::ShuttingDown;
        }
        if st.active >= self.max_concurrency && self.wait_timeout_ms == 0 {
            return AcquireStatus::Timeout;
        }
        let deadline = if st.active >= self.max_concurrency && self.wait_timeout_ms > 0 {
            Some(Instant::now() + Duration::from_millis(self.wait_timeout_ms))
        } else {
            None
        };
        while !shutting_down.load(Ordering::SeqCst) && st.active >= self.max_concurrency {
            let Some(deadline) = deadline else {
                return AcquireStatus::Timeout;
            };
            let now = Instant::now();
            if now >= deadline {
                return AcquireStatus::Timeout;
            }
            let (guard, _timeout) = slot_freed.wait_timeout(st, deadline - now).unwrap();
            st = guard;
        }
        if shutting_down.load(Ordering::SeqCst) {
            return AcquireStatus::ShuttingDown;
        }
        st.active += 1;
        AcquireStatus::Ok
    }

    /// Release one permit and wake one queued waiter (C
    /// `route_release`). No-op when unbounded.
    fn release(&self) {
        if let Some(limiter) = &self.limiter {
            let (lock, slot_freed) = &**limiter;
            let mut st = lock.lock().unwrap();
            if st.active > 0 {
                st.active -= 1;
            }
            drop(st);
            slot_freed.notify_one();
        }
    }

    /// Wake every queued waiter (shutdown broadcast, C
    /// `rest_app_stop`'s per-route `slot_freed` broadcast).
    fn broadcast_shutdown(&self) {
        if let Some(limiter) = &self.limiter {
            let (lock, slot_freed) = &**limiter;
            let _st = lock.lock().unwrap();
            slot_freed.notify_all();
        }
    }
}

/// One link in the interceptor chain.
pub struct Interceptor {
    pub name: &'static str,
    pub before: Option<InterceptorBeforeFn>,
    pub after: Option<InterceptorAfterFn>,
}

/// REST application: server + static root + routes + interceptors.
///
/// Routes/interceptors/state are set at build time (before serving)
/// and frozen afterwards — `start_shared`/`stop_shared` then let the
/// accept thread and the main thread share one `Arc<App>` (C passed
/// a `rest_app_t*` to both threads; this is the safe-Rust analogue).
pub struct App {
    server: Server,
    static_dir: Mutex<PathBuf>,
    routes: Vec<Route>,
    interceptors: Vec<Interceptor>,
    /// Shared app state handed to every `Context` (the todo store).
    state: Option<Arc<dyn Any + Send + Sync>>,
    /// Shutdown flag (C `shutting_down`): set by `stop` BEFORE the
    /// per-route broadcasts so queued waiters answer 503.
    shutting_down: Arc<AtomicBool>,
}

impl App {
    /// Initialize an app and its server with the dispatch callback;
    /// backlog fixed at 128 like C `rest_app_init`.
    pub fn new(port: u16) -> App {
        App {
            server: Server::new(port, 128),
            static_dir: Mutex::new(PathBuf::new()),
            routes: Vec::new(),
            interceptors: Vec::new(),
            state: None,
            shutting_down: Arc::new(AtomicBool::new(false)),
        }
    }

    /// The actual bound port (ephemeral when constructed with 0).
    pub fn port(&self) -> u16 {
        self.server.port()
    }

    /// Set the static-file fallback root ("" / empty disables it).
    pub fn set_static_dir(&mut self, dir: impl Into<PathBuf>) {
        *self.static_dir.lock().unwrap() = dir.into();
    }

    /// Install the shared state exposed to handlers via `Context`
    /// (in practice `Arc<TodoStore>`, downcast with `state_as`).
    pub fn set_state(&mut self, state: Arc<dyn Any + Send + Sync>) {
        self.state = Some(state);
    }

    /// Borrow the installed shared-state slot (main's teardown
    /// recovers the `Arc<AppState>` it installed, downcasting the
    /// `Any` — the exact bundle the hooks used).
    pub fn state_any(&self) -> Option<Arc<dyn Any + Send + Sync>> {
        self.state.clone()
    }

    /// Register a route (appended; matched in registration order,
    /// first method+pattern wins). Silently dropped beyond
    /// [`MAX_ROUTES`], like C.
    pub fn add_route(&mut self, method: &str, pattern: &str, handler: HandlerFn) {
        self.add_route_with_policy(method, pattern, handler, 0, 0);
    }

    /// Register a capped route with immediate 429 on saturation
    /// (C `rest_app_add_route_with_limit`).
    pub fn add_route_with_limit(
        &mut self,
        method: &str,
        pattern: &str,
        handler: HandlerFn,
        max_concurrency: usize,
    ) {
        self.add_route_with_policy(method, pattern, handler, max_concurrency, 0);
    }

    /// Register a route with a concurrency cap + bounded queue
    /// wait before 429 (C `rest_app_add_route_with_policy`):
    /// saturated requests wait up to `wait_timeout_ms`
    /// (MONOTONIC) on the route's condvar; the permit is held
    /// ONLY across the handler call.
    pub fn add_route_with_policy(
        &mut self,
        method: &str,
        pattern: &str,
        handler: HandlerFn,
        max_concurrency: usize,
        wait_timeout_ms: u64,
    ) {
        if self.routes.len() >= MAX_ROUTES {
            return;
        }
        self.routes.push(Route::new(
            method,
            pattern,
            handler,
            max_concurrency,
            wait_timeout_ms,
        ));
    }

    /// Set the application-wide active-thread cap (0 = unbounded;
    /// C `rest_app_set_max_threads`, forwards to the server):
    /// the accept loop parks at the cap (backlog queues, fds
    /// never dropped). Wired in `main()` (32, C parity).
    pub fn set_max_threads(&self, max_threads: usize) {
        self.server.set_max_threads(max_threads);
    }

    /// Live client count (diagnostics/tests; C `active_clients`).
    pub fn active_clients(&self) -> usize {
        self.server.active_clients()
    }

    /// Append an interceptor to the chain (owned by the app).
    pub fn add_interceptor(
        &mut self,
        name: &'static str,
        before: Option<InterceptorBeforeFn>,
        after: Option<InterceptorAfterFn>,
    ) {
        if self.interceptors.len() >= MAX_INTERCEPTORS {
            return;
        }
        self.interceptors.push(Interceptor {
            name,
            before,
            after,
        });
    }

    /// Start serving on THIS thread: blocks in the accept loop until
    /// stopped (C `rest_app_start`). Takes `&mut self` for the
    /// classic single-threaded call shape; `main` uses
    /// `start_shared` (accept thread + main-thread stop).
    pub fn start(&mut self) -> std::io::Result<()> {
        let static_dir = self.static_dir.lock().unwrap().clone();
        let state = self.state.clone();
        let routes = std::mem::take(&mut self.routes);
        let interceptors = std::mem::take(&mut self.interceptors);
        let shutting_down = Arc::clone(&self.shutting_down);
        self.server
            .run(move |fd: RawFd, req: &Request, res: &mut Response| {
                dispatch(DispatchArgs {
                    fd,
                    req,
                    res,
                    static_dir: &static_dir,
                    routes: &routes,
                    interceptors: &interceptors,
                    state: &state,
                    shutting_down: &shutting_down,
                });
            })
    }

    /// Gracefully stop (C `rest_app_stop`): set `shutting_down`
    /// and broadcast every route's `slot_freed` (queued waiters
    /// answer 503), then stop the underlying server. Permits in
    /// flight finish their handlers.
    pub fn stop(&self) {
        self.shutting_down.store(true, Ordering::SeqCst);
        for route in &self.routes {
            route.broadcast_shutdown();
        }
        self.server.stop();
    }

    /// Shared-ownership start (accept thread): clones the route and
    /// interceptor tables (cheap fn-pointer copies) into the
    /// callback, so `Arc<App>` can be sent to the accept thread while
    /// the main thread keeps a clone for `stop_shared` — the safe
    /// analogue of C passing one `rest_app_t*` to two threads.
    pub fn start_shared(self: &Arc<App>) -> std::io::Result<()> {
        let static_dir = self.static_dir.lock().unwrap().clone();
        let state = self.state.clone();
        let owned_routes: Vec<Route> = self
            .routes
            .iter()
            .map(|r| Route {
                method: r.method.clone(),
                pattern: r.pattern.clone(),
                handler: r.handler,
                max_concurrency: r.max_concurrency,
                wait_timeout_ms: r.wait_timeout_ms,
                // Share the SAME limiter (Arc clone): acquire in
                // dispatch and broadcast in stop must race on one
                // state, exactly like C's single rest_route_t.
                limiter: r.limiter.clone(),
            })
            .collect();
        let owned_interceptors: Vec<Interceptor> = self
            .interceptors
            .iter()
            .map(|ic| Interceptor {
                name: ic.name,
                before: ic.before,
                after: ic.after,
            })
            .collect();
        let shutting_down = Arc::clone(&self.shutting_down);
        self.server
            .run(move |fd: RawFd, req: &Request, res: &mut Response| {
                dispatch(DispatchArgs {
                    fd,
                    req,
                    res,
                    static_dir: &static_dir,
                    routes: &owned_routes,
                    interceptors: &owned_interceptors,
                    state: &state,
                    shutting_down: &shutting_down,
                });
            })
    }

    /// Shared-ownership stop (main thread), mirrors `stop`.
    pub fn stop_shared(self: &Arc<App>) {
        self.stop();
    }

    /// Timed client drain (C `http_server_wait_clients_timeout`
    /// via `App`): after `stop`, wait up to `timeout_ms` for the
    /// registry to empty, force-shutting lingering sockets on
    /// expiry (never close — threads unwind + deregister).
    /// Returns `(forced_count, timed_out)`.
    pub fn wait_clients_timeout(&self, timeout_ms: u64) -> (usize, bool) {
        self.server.wait_clients_timeout(timeout_ms)
    }

    /// Final server teardown (C `http_server_destroy` via `App`):
    /// stop → timed-drain readiness → registry freed.
    pub fn destroy_server(&self) {
        self.server.destroy();
    }
}

/// Match a route pattern against a path, capturing `:params`.
///
/// Segment-wise (C `match_route`): both sides split on `/` with empty
/// segments dropped (so `//` and trailing `/` collapse, exactly like
/// `strtok_r(..., "/")`); segment counts must be equal; a pattern
/// segment starting with `:` captures the path segment (≤
/// [`MAX_PATH_PARAMS`]); other segments must match literally.
pub fn match_route(pattern: &str, path: &str, ctx: &mut Context) -> bool {
    ctx.path_params.clear();
    let p_segs: Vec<&str> = pattern.split('/').filter(|s| !s.is_empty()).collect();
    let u_segs: Vec<&str> = path.split('/').filter(|s| !s.is_empty()).collect();
    if p_segs.len() != u_segs.len() {
        return false;
    }
    for (p, u) in p_segs.iter().zip(u_segs.iter()) {
        if let Some(name) = p.strip_prefix(':') {
            if ctx.path_params.len() < MAX_PATH_PARAMS {
                ctx.path_params.push(PathParam {
                    name: name.to_string(),
                    value: u.to_string(),
                });
            }
        } else if p != u {
            return false;
        }
    }
    true
}

/// The dispatch callback (C `dispatch_request`): interceptors →
/// route/static/404 → reverse afters.
///
/// `res.sent` is the static-served marker: after-hooks must no-op
/// when it is set (they guard on it), and the server loop suppresses
/// its own send. Note the deliberate deviation from C: C's
/// `status_code = 0` sentinel also made the log after-hook print
/// `-> 0`; here the logger guards on `sent` and prints the *actual*
/// status it knows (200 for a served file) — see interceptors.
/// Dispatch inputs (C `dispatch_request`'s register-width args:
/// fd, req, res, app). Bundled so the signature stays lint-clean
/// without suppressing `too_many_arguments`.
struct DispatchArgs<'a> {
    fd: RawFd,
    req: &'a Request,
    res: &'a mut Response,
    static_dir: &'a std::path::Path,
    routes: &'a [Route],
    interceptors: &'a [Interceptor],
    state: &'a Option<Arc<dyn Any + Send + Sync>>,
    shutting_down: &'a AtomicBool,
}

fn dispatch(args: DispatchArgs) {
    let DispatchArgs {
        fd,
        req,
        res,
        static_dir,
        routes,
        interceptors,
        state,
        shutting_down,
    } = args;
    let mut ctx = Context::new(req.clone());
    ctx.state = state.clone();

    // 1. Before-interceptors (head → tail); false short-circuits.
    let mut executed: Vec<usize> = Vec::new();
    let mut proceed = true;
    for (i, ic) in interceptors.iter().enumerate() {
        executed.push(i);
        if let Some(before) = ic.before
            && !before(&mut ctx, res)
        {
            proceed = false;
            break;
        }
    }

    // 2. Route matching or static fallback.
    if proceed {
        let mut matched = false;
        for route in routes {
            if route.method == ctx.request.method
                && match_route(&route.pattern, &ctx.request.path.clone(), &mut ctx)
            {
                // Permit held ONLY across the handler (lock-order
                // rule); saturated queue -> 429 + Retry-After
                // (ceil seconds, min 1), shutdown race -> 503.
                match route.acquire(shutting_down) {
                    AcquireStatus::Timeout => {
                        let retry_sec = route.wait_timeout_ms.div_ceil(1000).max(1);
                        res.set_header("Retry-After", &retry_sec.to_string());
                        res.set_json(429, "{\"error\":\"Too Many Requests for endpoint\"}");
                        res.set_status(429, "Too Many Requests");
                    }
                    AcquireStatus::ShuttingDown => {
                        res.set_header("Retry-After", "1");
                        res.set_json(503, "{\"error\":\"Server shutting down\"}");
                        res.set_status(503, "Service Unavailable");
                    }
                    AcquireStatus::Ok => {
                        (route.handler)(&ctx, res);
                        route.release();
                    }
                }
                matched = true;
                break;
            }
        }
        if !matched && ctx.request.method == "GET" && !static_dir.as_os_str().is_empty() {
            match http::serve_static_file(fd, static_dir, &ctx.request.path, ctx.request.keep_alive)
            {
                http::StaticOutcome::Sent => {
                    res.sent = true;
                    matched = true;
                }
                http::StaticOutcome::InvalidPath => {
                    // 400 already on the wire with Connection: close.
                    res.sent = true;
                    res.status_code = 400;
                    res.status_text = "Bad Request".to_string();
                    matched = true;
                }
                http::StaticOutcome::NotFound => {}
                http::StaticOutcome::IoError(_) => {
                    res.set_json(500, "{\"error\":\"Internal Server Error\"}");
                    matched = true;
                }
            }
        }
        if !matched {
            res.set_json(404, "{\"error\":\"Not Found\"}");
        }
    }

    // 3. After-interceptors (reverse order over executed links).
    for &i in executed.iter().rev() {
        if let Some(after) = interceptors[i].after {
            after(&mut ctx, res);
        }
    }
}

/// Negotiate a response media type from an `Accept` header value.
///
/// Port of `rest_negotiate_accept` (see module docs in docs/02 for
/// the full rules). Absent/empty/unparseable → JSON; highest q>0
/// wins; ties by specificity (exact > type/* > */*) then order.
pub fn negotiate_accept(accept_header: Option<&str>) -> MediaType {
    let header = match accept_header {
        Some(h) if !h.is_empty() => h,
        _ => return MediaType::Json,
    };
    #[derive(Debug)]
    struct Entry {
        ty: String,
        subtype: String,
        q: f64,
        specificity: u8,
        order: usize,
    }
    let mut entries: Vec<Entry> = Vec::new();
    for part in header.split(',') {
        if entries.len() >= 32 {
            break; // C caps at 32 entries
        }
        let part_trimmed = part.trim();
        if part_trimmed.is_empty() {
            continue;
        }
        let (range_raw, params_raw) = match part_trimmed.find(';') {
            Some(semi) => (&part_trimmed[..semi], &part_trimmed[semi + 1..]),
            None => (part_trimmed, ""),
        };
        let mut q = 1.0f64;
        if !params_raw.is_empty() {
            for param in params_raw.split(';') {
                let p = param.trim();
                if p.len() >= 2 && p[..2].eq_ignore_ascii_case("q=") {
                    q = p[2..].trim().parse::<f64>().unwrap_or(0.0);
                }
            }
        }
        let range = range_raw.trim().to_ascii_lowercase();
        let Some(slash) = range.find('/') else {
            continue; // garbage range without '/' skipped (C)
        };
        let ty = range[..slash].trim().to_string();
        let subtype = range[slash + 1..].trim().to_string();
        let specificity = if ty == "*" && subtype == "*" {
            1
        } else if subtype == "*" {
            2
        } else {
            3
        };
        let order = entries.len();
        entries.push(Entry {
            ty,
            subtype,
            q,
            specificity,
            order,
        });
    }
    if entries.is_empty() {
        return MediaType::Json;
    }
    let mut best: Option<&Entry> = None;
    for e in &entries {
        if e.q <= 0.0 {
            continue;
        }
        let better = match best {
            None => true,
            Some(b) => {
                e.q > b.q
                    || (e.q == b.q && e.specificity > b.specificity)
                    || (e.q == b.q && e.specificity == b.specificity && e.order < b.order)
            }
        };
        if better {
            best = Some(e);
        }
    }
    let Some(best) = best else {
        return MediaType::Unsupported;
    };
    if best.ty == "application" && (best.subtype == "json" || best.subtype == "*") {
        MediaType::Json
    } else if best.ty == "text" && (best.subtype == "plain" || best.subtype == "*") {
        MediaType::TextPlain
    } else if best.ty == "*" && best.subtype == "*" {
        MediaType::Json
    } else {
        MediaType::Unsupported
    }
}

/// MIME string for a negotiated media type (C `rest_media_mime`).
pub fn media_mime(media: MediaType) -> &'static str {
    media.mime()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ctx_for(path: &str) -> Context {
        let mut r = Request::new();
        r.path = path.to_string();
        r.method = "GET".to_string();
        Context::new(r)
    }

    #[test]
    fn router_matches_params_and_counts() {
        let mut c = ctx_for("/api/todos/42");
        assert!(match_route("/api/todos/:id", "/api/todos/42", &mut c));
        assert_eq!(c.path_param("id"), Some("42"));
        // Segment-count mismatch.
        let mut c = ctx_for("/api/todos");
        assert!(!match_route("/api/todos/:id", "/api/todos", &mut c));
        let mut c = ctx_for("/api/todos/42/extra");
        assert!(!match_route(
            "/api/todos/:id",
            "/api/todos/42/extra",
            &mut c
        ));
        // Literal mismatch.
        let mut c = ctx_for("/api/other/42");
        assert!(!match_route("/api/todos/:id", "/api/other/42", &mut c));
        // Trailing slash / double slash collapse like strtok("/").
        let mut c = ctx_for("/api/todos/42/");
        assert!(match_route("/api/todos/:id", "/api/todos/42/", &mut c));
        assert_eq!(c.path_param("id"), Some("42"));
        // Root pattern.
        let mut c = ctx_for("/");
        assert!(match_route("/", "/", &mut c));
        assert!(!match_route("/api/todos", "/", &mut c));
        // Multiple params.
        let mut c = ctx_for("/a/1/b/2");
        assert!(match_route("/a/:x/b/:y", "/a/1/b/2", &mut c));
        assert_eq!(c.path_param("x"), Some("1"));
        assert_eq!(c.path_param("y"), Some("2"));
        assert_eq!(c.path_param("z"), None);
    }

    #[test]
    fn negotiate_table() {
        use MediaType::*;
        assert_eq!(negotiate_accept(None), Json);
        assert_eq!(negotiate_accept(Some("")), Json);
        assert_eq!(negotiate_accept(Some("   ")), Json);
        assert_eq!(negotiate_accept(Some("garbage")), Json);
        assert_eq!(negotiate_accept(Some(";;;, ,")), Json);
        assert_eq!(negotiate_accept(Some("application/json")), Json);
        assert_eq!(negotiate_accept(Some("text/plain")), TextPlain);
        assert_eq!(negotiate_accept(Some("*/*")), Json);
        assert_eq!(negotiate_accept(Some("application/*")), Json);
        assert_eq!(negotiate_accept(Some("text/*")), TextPlain);
        assert_eq!(negotiate_accept(Some("TEXT/PLAIN")), TextPlain);
        assert_eq!(negotiate_accept(Some("application/xml")), Unsupported);
        assert_eq!(negotiate_accept(Some("text/html")), Unsupported);
        // q-values.
        assert_eq!(
            negotiate_accept(Some("application/json;q=0.4, text/plain;q=0.9")),
            TextPlain
        );
        assert_eq!(
            negotiate_accept(Some("text/plain;q=0.4, application/json;q=0.9")),
            Json
        );
        // Ties: specificity then order.
        assert_eq!(
            negotiate_accept(Some("text/*;q=0.5, application/json;q=0.5")),
            Json
        );
        assert_eq!(
            negotiate_accept(Some("*/*;q=0.5, text/plain;q=0.5")),
            TextPlain
        );
        assert_eq!(
            negotiate_accept(Some("text/plain, application/json")),
            TextPlain
        );
        assert_eq!(negotiate_accept(Some("application/json, text/plain")), Json);
        // q=0 excluded; all-zero unsupported.
        assert_eq!(
            negotiate_accept(Some("application/json;q=0, text/plain;q=0.5")),
            TextPlain
        );
        assert_eq!(
            negotiate_accept(Some("application/json;q=0, text/plain;q=0")),
            Unsupported
        );
        assert_eq!(negotiate_accept(Some("*/*;q=0")), Unsupported);
        // Unsupported high-q beats supported low-q.
        assert_eq!(
            negotiate_accept(Some("application/xml;q=1, application/json;q=0.1")),
            Unsupported
        );
        // Extra params / spacing / uppercase Q.
        assert_eq!(
            negotiate_accept(Some(
                "text/plain; charset=utf-8; q=0.8 , application/json;q=0.1"
            )),
            TextPlain
        );
        assert_eq!(negotiate_accept(Some("text/plain;Q=0.9")), TextPlain);
        assert_eq!(media_mime(Json), "application/json; charset=utf-8");
        assert_eq!(media_mime(TextPlain), "text/plain; charset=utf-8");
        assert_eq!(media_mime(Unsupported), "application/json; charset=utf-8");
    }

    // Interceptor-order probe: records into a thread-local log.
    thread_local! {
        static LOG: std::cell::RefCell<Vec<String>> = const { std::cell::RefCell::new(Vec::new()) };
    }

    fn probe_before_a(_ctx: &mut Context, _res: &mut Response) -> bool {
        LOG.with(|l| l.borrow_mut().push("before-a".into()));
        true
    }
    fn probe_after_a(_ctx: &mut Context, _res: &mut Response) {
        LOG.with(|l| l.borrow_mut().push("after-a".into()));
    }
    fn probe_before_b(_ctx: &mut Context, _res: &mut Response) -> bool {
        LOG.with(|l| l.borrow_mut().push("before-b".into()));
        true
    }
    fn probe_after_b(_ctx: &mut Context, _res: &mut Response) {
        LOG.with(|l| l.borrow_mut().push("after-b".into()));
    }
    fn probe_handler(_ctx: &Context, res: &mut Response) {
        LOG.with(|l| l.borrow_mut().push("handler".into()));
        res.set_json(200, "{}");
    }
    fn probe_short(_ctx: &mut Context, res: &mut Response) -> bool {
        LOG.with(|l| l.borrow_mut().push("before-short".into()));
        res.set_json(299, "{\"error\":\"stop\"}");
        false
    }

    #[test]
    fn interceptor_order_before_forward_after_reverse() {
        LOG.with(|l| l.borrow_mut().clear());
        let mut app = App::new(0);
        app.add_interceptor("a", Some(probe_before_a), Some(probe_after_a));
        app.add_interceptor("b", Some(probe_before_b), Some(probe_after_b));
        app.add_route("GET", "/probe", probe_handler);
        // Dispatch in-process via the same code path the server uses:
        let (_w, _r) = socketpair();
        let mut req = Request::new();
        req.method = "GET".into();
        req.path = "/probe".into();
        let mut res = Response::new();
        dispatch(DispatchArgs {
            fd: _w.as_raw_fd(),
            req: &req,
            res: &mut res,
            static_dir: &PathBuf::new(),
            routes: &app.routes,
            interceptors: &app.interceptors,
            state: &app.state,
            shutting_down: &app.shutting_down,
        });
        let got = LOG.with(|l| l.borrow().clone());
        assert_eq!(
            got,
            vec!["before-a", "before-b", "handler", "after-b", "after-a"]
        );
        assert_eq!(res.status_code, 200);
    }

    #[test]
    fn interceptor_short_circuit_skips_handler_but_runs_executed_afters() {
        LOG.with(|l| l.borrow_mut().clear());
        let mut app = App::new(0);
        app.add_interceptor("a", Some(probe_before_a), Some(probe_after_a));
        app.add_interceptor("s", Some(probe_short), Some(probe_after_b));
        app.add_interceptor("never", Some(probe_before_b), Some(probe_after_b));
        app.add_route("GET", "/probe", probe_handler);
        let (_w, _r) = socketpair();
        let mut req = Request::new();
        req.method = "GET".into();
        req.path = "/probe".into();
        let mut res = Response::new();
        dispatch(DispatchArgs {
            fd: _w.as_raw_fd(),
            req: &req,
            res: &mut res,
            static_dir: &PathBuf::new(),
            routes: &app.routes,
            interceptors: &app.interceptors,
            state: &app.state,
            shutting_down: &app.shutting_down,
        });
        let got = LOG.with(|l| l.borrow().clone());
        // before-b (third interceptor) never ran; afters of a + short ran reversed.
        assert_eq!(got, vec!["before-a", "before-short", "after-b", "after-a"]);
        assert_eq!(res.status_code, 299);
    }

    #[test]
    fn unmatched_route_is_404_json() {
        let mut app = App::new(0);
        app.add_route("GET", "/probe", probe_handler);
        let (_w, _r) = socketpair();
        let mut req = Request::new();
        req.method = "GET".into();
        req.path = "/nope".into();
        let mut res = Response::new();
        dispatch(DispatchArgs {
            fd: _w.as_raw_fd(),
            req: &req,
            res: &mut res,
            static_dir: &PathBuf::new(),
            routes: &app.routes,
            interceptors: &app.interceptors,
            state: &app.state,
            shutting_down: &app.shutting_down,
        });
        assert_eq!(res.status_code, 404);
        assert_eq!(res.body, b"{\"error\":\"Not Found\"}".to_vec());
    }

    /// socketpair() helper for dispatch tests (static fallback unused).
    fn socketpair() -> (crate::core::socket::OwnedFd, crate::core::socket::OwnedFd) {
        let mut fds = [0; 2];
        let rc = unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_STREAM, 0, fds.as_mut_ptr()) };
        assert_eq!(rc, 0);
        (
            unsafe { crate::core::socket::OwnedFd::from_raw_fd(fds[0]) },
            unsafe { crate::core::socket::OwnedFd::from_raw_fd(fds[1]) },
        )
    }
}
