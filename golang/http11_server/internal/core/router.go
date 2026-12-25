package core

import (
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// This file is the REST router: the Go translation of C src/core/rest.c
// (routes, Chain-of-Responsibility interceptors, static fallback, and
// rest_negotiate_accept). The C negotiation code lives HERE (not in a
// separate package) so the Go tree mirrors the C tree module-for-module;
// the old internal/negotiate package is deleted to avoid duplication.

// Router limits (C include/rest.h).
const (
	// MaxRoutes caps registered routes (C REST_MAX_ROUTES); extras are
	// silently dropped, as in C rest_app_add_route.
	MaxRoutes = 128
	// MaxInterceptors caps the chain (C REST_MAX_INTERCEPTORS).
	MaxInterceptors = 32
	// MaxPathParams caps `:param` captures per route (C
	// REST_MAX_PATH_PARAMS).
	MaxPathParams = 16
)

// MediaType is a negotiated response media type (C rest_media_type_t).
type MediaType int

const (
	// MediaJSON is application/json (the default).
	MediaJSON MediaType = iota
	// MediaTextPlain is text/plain (transcoded by interceptors).
	MediaTextPlain
	// MediaUnsupported means nothing acceptable matched -> 406.
	MediaUnsupported
)

// MIME returns the Content-Type string for a negotiated type (C
// rest_media_mime; unknown values default to JSON).
func (m MediaType) MIME() string {
	if m == MediaTextPlain {
		return "text/plain; charset=utf-8"
	}
	return "application/json; charset=utf-8"
}

// PathParam is one captured `:param` segment (C rest_path_param_t).
type PathParam struct {
	Name  string // without the leading ':'
	Value string // matched path segment (already URL-decoded)
}

// Context is the per-request routing context (C rest_context_t).
//
// Attrs is interceptor scratch space (the logger stores its start time
// in Attrs[0], as C used attrs[0]). Ownership stays with whoever
// stores the pointer — Go equivalent of C's void* attrs[16].
type Context struct {
	Request     *Request // parsed request (valid during dispatch)
	PathParams  []PathParam
	AcceptMedia MediaType // negotiated (default JSON; negotiation interceptor may set)
	Attrs       [16]any   // interceptor scratch space
}

// PathParam returns the captured value for name (without ':'), and
// false when absent (C rest_path_param).
func (c *Context) PathParam(name string) (string, bool) {
	for _, p := range c.PathParams {
		if p.Name == name {
			return p.Value, true
		}
	}
	return "", false
}

// Handler is a route handler (C rest_handler_fn without user_data —
// closures capture domain state instead).
type Handler func(ctx *Context, res *Response)

// Route is one registered route (C anonymous routes[] entry).
type Route struct {
	Method  string // exact method match, e.g. "GET"
	Pattern string // e.g. "/api/todos/:id"; ":name" segments capture
	Handler Handler

	// Per-route concurrency admission (C rest_route_t limiter): at
	// most MaxConcurrency handlers run at once (0 = unbounded,
	// gate == nil). Saturated requests queue up to WaitTimeoutMs
	// (0 = immediate 429); a queued waiter woken by app shutdown
	// gets 503. The permit is held ONLY across the handler call —
	// never across interceptors, sends, or shutdown waits.
	MaxConcurrency int
	WaitTimeoutMs  int

	gate *routeGate // non-nil iff MaxConcurrency > 0
}

// routeGate is one route's admission limiter (C rest_route_t's
// lock + slot_freed cond + active_requests counter). Go maps the
// condvar queue to a mutex + broadcast channel: slotCh is closed
// (and replaced) on every release/shutdown broadcast, so any number
// of waiters wake and re-check under the mutex — the condvar
// broadcast semantics of C's pthread_cond_broadcast, with the
// deadline taken from the monotonic time.Now() clock (Go timers are
// monotonic-based, like C's CLOCK_MONOTONIC cond binding).
type routeGate struct {
	mu     sync.Mutex
	active int
	slotCh chan struct{} // closed+replaced to broadcast "slot may be free"
	done   chan struct{} // closed by App.Stop to wake waiters with 503
}

// newRouteGate builds a limiter for cap>0 routes (C's conditional
// mutex/cond init in rest_app_add_route_with_policy).
func newRouteGate() *routeGate {
	return &routeGate{slotCh: make(chan struct{}), done: make(chan struct{})}
}

// broadcastLocked wakes every queued waiter (caller holds g.mu).
func (g *routeGate) broadcastLocked() {
	close(g.slotCh)
	g.slotCh = make(chan struct{})
}

// acquireStatus is a route_acquire outcome (C route_acquire_status_t).
type acquireStatus int

const (
	acquireOK           acquireStatus = iota // permit held; run the handler
	acquireTimeout                           // saturated past wait_timeout_ms -> 429
	acquireShuttingDown                      // app stopping -> 503
)

// acquire tries to take one handler permit for route r (C
// route_acquire): unbounded routes admit unless the app is shutting
// down; capped routes admit immediately into a free slot, answer
// acquireTimeout at once when saturated with a 0 wait, and otherwise
// queue (monotonic deadline) until a release, the deadline, or
// shutdown. On acquireOK the caller MUST call release exactly once.
func (a *App) acquire(r *Route) acquireStatus {
	if r.gate == nil || r.MaxConcurrency <= 0 {
		if a.shuttingDown.Load() {
			return acquireShuttingDown
		}
		return acquireOK
	}
	g := r.gate
	g.mu.Lock()
	if a.shuttingDown.Load() {
		g.mu.Unlock()
		return acquireShuttingDown
	}
	if g.active >= r.MaxConcurrency && r.WaitTimeoutMs <= 0 {
		g.mu.Unlock()
		return acquireTimeout
	}
	var deadline time.Time
	if g.active >= r.MaxConcurrency && r.WaitTimeoutMs > 0 {
		deadline = time.Now().Add(time.Duration(r.WaitTimeoutMs) * time.Millisecond)
	}
	for {
		if a.shuttingDown.Load() {
			g.mu.Unlock()
			return acquireShuttingDown
		}
		if g.active < r.MaxConcurrency {
			g.active++
			g.mu.Unlock()
			return acquireOK
		}
		if deadline.IsZero() {
			g.mu.Unlock()
			return acquireTimeout
		}
		ch := g.slotCh
		remaining := time.Until(deadline)
		g.mu.Unlock()
		if remaining <= 0 {
			return acquireTimeout
		}
		timer := time.NewTimer(remaining)
		select {
		case <-ch: // a slot may have freed (or stop broadcast)
			timer.Stop()
		case <-g.done: // App.Stop: answer 503, never hang teardown
			timer.Stop()
			return acquireShuttingDown
		case <-timer.C:
			return acquireTimeout
		}
		g.mu.Lock()
	}
}

// release returns one route permit and wakes queued waiters (C
// route_release: decrement + cond signal). No-op for uncapped routes.
func (r *Route) release() {
	if r.gate == nil || r.MaxConcurrency <= 0 {
		return
	}
	g := r.gate
	g.mu.Lock()
	if g.active > 0 {
		g.active--
	}
	g.broadcastLocked()
	g.mu.Unlock()
}

// Interceptor is one Chain-of-Responsibility link (C
// rest_interceptor_t). Before returns false to short-circuit (response
// still sent; afters of executed links still run). Either hook may be
// nil — a nil Before always continues, a nil After is skipped.
type Interceptor struct {
	Name   string
	Before func(ctx *Context, res *Response) bool
	After  func(ctx *Context, res *Response)
}

// App is the REST application: server + routes + interceptors + static
// root (C rest_app_t). Routes match in registration order (first
// method+pattern wins). Unmatched GETs fall back to StaticDir files,
// then to 404 JSON. shuttingDown is set by Stop (C rest_app_stop)
// to wake queued route waiters with 503s.
type App struct {
	server       *Server
	staticDir    string
	routes       []Route
	interceptors []Interceptor
	shuttingDown atomic.Bool
	stopOnce     sync.Once
}

// NewApp creates an App whose Server binds port (backlog fixed at 128,
// as C rest_app_init). The returned App is not serving until Run.
func NewApp(port int) (*App, error) {
	app := &App{}
	srv, err := NewServer(port, 128, func(fd int, req *Request, res *Response) {
		app.dispatchInternal(fd, req, res)
	})
	if err != nil {
		return nil, err
	}
	app.server = srv
	return app, nil
}

// NewAppWithServer builds an App around an existing Server (tests that
// need a custom drain budget or handler composition). The server's
// handler is replaced by the App's dispatch.
func NewAppWithServer(srv *Server) *App {
	app := &App{server: srv}
	srv.onReq = func(fd int, req *Request, res *Response) {
		app.dispatchInternal(fd, req, res)
	}
	return app
}

// Server returns the underlying listening server (tests: Port(),
// SetDrainOverrideSec).
func (a *App) Server() *Server { return a.server }

// Port returns the bound port (getsockname-cached; port 0 supported).
func (a *App) Port() int { return a.server.Port() }

// ListenAddr returns "127.0.0.1:<port>" for raw-socket test clients.
func (a *App) ListenAddr() string { return a.server.ListenAddr() }

// SetStaticDir sets the static-file fallback root for unmatched GET
// requests (C rest_app_set_static_dir). "" disables the fallback.
func (a *App) SetStaticDir(dir string) { a.staticDir = dir }

// AddRoute registers an unbounded route (appended; matched in
// registration order — C rest_app_add_route). Silently dropped
// beyond MaxRoutes, as in C.
func (a *App) AddRoute(method, pattern string, h Handler) {
	a.AddRouteWithPolicy(method, pattern, h, 0, 0)
}

// AddRouteWithLimit registers a route with a per-API concurrency cap
// and an immediate 429 when saturated (C
// rest_app_add_route_with_limit): maxConcurrency simultaneous
// handlers allowed (0 = unbounded).
func (a *App) AddRouteWithLimit(method, pattern string, h Handler, maxConcurrency int) {
	a.AddRouteWithPolicy(method, pattern, h, maxConcurrency, 0)
}

// AddRouteWithPolicy registers a route with a cap + bounded queue
// wait before 429 (C rest_app_add_route_with_policy): saturated
// requests wait up to waitTimeoutMs (0 = immediate 429); shutdown
// during the wait yields 503. The permit is held only across the
// handler call. Silently dropped beyond MaxRoutes, as in C.
func (a *App) AddRouteWithPolicy(method, pattern string, h Handler, maxConcurrency, waitTimeoutMs int) {
	if len(a.routes) >= MaxRoutes {
		return
	}
	r := Route{Method: method, Pattern: pattern, Handler: h,
		MaxConcurrency: maxConcurrency, WaitTimeoutMs: waitTimeoutMs}
	if maxConcurrency > 0 {
		r.gate = newRouteGate()
	}
	a.routes = append(a.routes, r)
}

// SetMaxThreads sets the application-wide active-thread cap
// (C rest_app_set_max_threads -> http_server_set_max_threads):
// the accept loop parks at the cap (backlog queues connections).
// 0 = unbounded. Thread-safe; raising the cap wakes a parked
// accept loop immediately.
func (a *App) SetMaxThreads(maxThreads int) {
	a.server.SetMaxThreads(maxThreads)
}

// AddInterceptor appends an interceptor to the chain (C
// rest_app_add_interceptor). Befores run head->tail; afters run in
// reverse over executed links only.
func (a *App) AddInterceptor(ic Interceptor) {
	if len(a.interceptors) >= MaxInterceptors {
		return
	}
	a.interceptors = append(a.interceptors, ic)
}

// Run starts serving (blocks in the accept loop until Stop — C
// rest_app_start).
func (a *App) Run() error { return a.server.Run() }

// Stop gracefully stops the app (C rest_app_stop): set
// shutting_down, broadcast every route gate (queued waiters answer
// 503 + Retry-After: 1 instead of hanging teardown), then stop the
// underlying server (listener close, drain, join). Exactly-once via
// stopOnce (C's server-side stopped claim).
func (a *App) Stop() {
	a.stopOnce.Do(func() {
		a.shuttingDown.Store(true)
		for i := range a.routes {
			if g := a.routes[i].gate; g != nil {
				g.mu.Lock()
				close(g.done)
				g.broadcastLocked()
				g.mu.Unlock()
			}
		}
	})
	a.server.Stop()
}

// Dispatch runs routing+interceptors without a socket (unit tests for
// matching/order/negotiation). Static fallback is skipped (no fd).
func (a *App) Dispatch(req *Request, res *Response) {
	a.dispatchInternal(-1, req, res)
}

// dispatchInternal is the shared C dispatch_request body; fd<0 means
// "no socket" (tests) and disables the static fallback.
func (a *App) dispatchInternal(fd int, req *Request, res *Response) {
	ctx := &Context{Request: req, AcceptMedia: MediaJSON}

	// 1. Before-interceptors (head -> tail). Executed links are
	// remembered so their afters still run when one short-circuits.
	executed := make([]Interceptor, 0, len(a.interceptors))
	proceed := true
	for _, ic := range a.interceptors {
		executed = append(executed, ic)
		if ic.Before != nil && !ic.Before(ctx, res) {
			proceed = false
			break
		}
	}

	// 2. Route matching or static fallback.
	if proceed {
		matched := false
		for i := range a.routes {
			r := &a.routes[i]
			if r.Method != req.Method {
				continue
			}
			params, ok := matchRoute(r.Pattern, req.Path)
			if !ok {
				continue
			}
			ctx.PathParams = params
			// Permit held ONLY across the handler (C lock-order
			// rule); saturated queue -> 429, shutdown race -> 503.
			switch a.acquire(r) {
			case acquireTimeout:
				retrySec := (r.WaitTimeoutMs + 999) / 1000
				if retrySec < 1 {
					retrySec = 1
				}
				res.SetHeader("Retry-After", itoa(retrySec))
				res.SetJSON(429, `{"error":"Too Many Requests for endpoint"}`)
				res.SetStatus(429, "Too Many Requests")
			case acquireShuttingDown:
				res.SetHeader("Retry-After", "1")
				res.SetJSON(503, `{"error":"Server shutting down"}`)
				res.SetStatus(503, "Service Unavailable")
			default:
				r.Handler(ctx, res)
				r.release()
			}
			matched = true
			break
		}
		if !matched && req.Method == "GET" && a.staticDir != "" && fd >= 0 {
			s := ServeStaticFile(fd, a.staticDir, req.Path, req.KeepAlive)
			if s == StaticSent {
				// Already sent; Sent suppresses the server's normal
				// send (Go equivalent of C's status_code=0 sentinel).
				res.Sent = true
				matched = true
			}
		}
		if !matched {
			res.SetJSON(404, `{"error":"Not Found"}`)
		}
	}

	// 3. After-interceptors (reverse order over executed links).
	for i := len(executed) - 1; i >= 0; i-- {
		if executed[i].After != nil {
			executed[i].After(ctx, res)
		}
	}
}

// matchRoute matches a pattern against a path, capturing `:params`
// (C match_route): segment-wise split on '/', segment counts must
// match, `:name` captures (≤MaxPathParams), literals must be equal.
// Empty segments are dropped (C strtok_r("/") semantics: leading,
// trailing, and repeated slashes collapse — so "/api/todos/" has the
// same segments as "/api/todos" and MATCHES the list route... see the
// server test note: C behaves this way too, since match_route uses
// strtok_r; the old Go mux returned 404 for the trailing-slash form,
// a known deviation that is FIXED by this faithful port).
func matchRoute(pattern, path string) ([]PathParam, bool) {
	pSegs := splitSegments(pattern)
	uSegs := splitSegments(path)
	if len(pSegs) != len(uSegs) {
		return nil, false
	}
	var params []PathParam
	for i := range pSegs {
		p := pSegs[i]
		if strings.HasPrefix(p, ":") {
			if len(params) < MaxPathParams {
				params = append(params, PathParam{Name: p[1:], Value: uSegs[i]})
			}
		} else if p != uSegs[i] {
			return nil, false
		}
	}
	return params, true
}

// splitSegments splits on '/' dropping empties (C strtok_r(copy, "/")).
func splitSegments(s string) []string {
	parts := strings.Split(s, "/")
	out := parts[:0]
	for _, p := range parts {
		if p != "" {
			out = append(out, p)
		}
	}
	return out
}

// --- Accept negotiation (C rest_negotiate_accept, rest.c) ---

type acceptEntry struct {
	typ         string
	subtype     string
	q           float64
	specificity int // 3 exact, 2 type-wildcard, 1 full wildcard
	order       int
}

// NegotiateAccept negotiates a response media type from an Accept
// header (C rest_negotiate_accept): comma-separated media ranges with
// optional `;q=` weights; highest q wins (excl. q<=0), ties break by
// specificity (exact > type-wildcard > full-wildcard) then earlier
// order. application/json, application/*, */* -> JSON; text/plain,
// text/* -> plain; anything else unsupported. Absent/empty/garbage
// defaults to JSON (no parseable ranges -> JSON; ranges present but
// all q<=0 -> Unsupported).
func NegotiateAccept(acceptHeader string) MediaType {
	if strings.TrimSpace(acceptHeader) == "" {
		return MediaJSON
	}
	var entries []acceptEntry
	for _, part := range strings.Split(acceptHeader, ",") {
		if len(entries) >= 32 {
			break
		}
		rng := strings.TrimSpace(part)
		if rng == "" {
			continue
		}
		q := 1.0
		if semi := strings.Index(rng, ";"); semi >= 0 {
			params := rng[semi+1:]
			rng = rng[:semi]
			for _, p := range strings.Split(params, ";") {
				p = strings.TrimSpace(p)
				if len(p) >= 2 && strings.EqualFold(p[:2], "q=") {
					// C strtod fallback: unparseable q keeps 1.0.
					if v, err := strconv.ParseFloat(strings.TrimSpace(p[2:]), 64); err == nil {
						q = v
					}
				}
			}
		}
		rng = strings.ToLower(strings.TrimSpace(rng))
		slash := strings.Index(rng, "/")
		if slash < 0 {
			continue
		}
		e := acceptEntry{
			typ:     strings.TrimSpace(rng[:slash]),
			subtype: strings.TrimSpace(rng[slash+1:]),
			q:       q,
			order:   len(entries),
		}
		switch {
		case e.typ == "*" && e.subtype == "*":
			e.specificity = 1
		case e.subtype == "*":
			e.specificity = 2
		default:
			e.specificity = 3
		}
		entries = append(entries, e)
	}
	if len(entries) == 0 {
		return MediaJSON
	}
	var best *acceptEntry
	for i := range entries {
		e := &entries[i]
		if e.q <= 0 {
			continue
		}
		if best == nil ||
			e.q > best.q ||
			(e.q == best.q && e.specificity > best.specificity) ||
			(e.q == best.q && e.specificity == best.specificity && e.order < best.order) {
			best = e
		}
	}
	if best == nil {
		return MediaUnsupported
	}
	switch {
	case best.typ == "application" && (best.subtype == "json" || best.subtype == "*"):
		return MediaJSON
	case best.typ == "text" && (best.subtype == "plain" || best.subtype == "*"):
		return MediaTextPlain
	case best.typ == "*" && best.subtype == "*":
		return MediaJSON
	}
	return MediaUnsupported
}
