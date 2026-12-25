// Command server is the http11_server entry point (the Go equivalent
// of C src/main.c): flags/env, DB init, LRU cache + SWR pool init,
// interceptor+route registration (done right here in main, exactly as
// C main.c does), signal handling, run/shutdown. No handler or store
// logic lives here.
//
// The HTTP/TCP stack is internal/core, built directly on
// golang.org/x/sys/unix syscalls (socket/bind/listen/accept/recv/send).
// Only os/signal + os.Exit come from the stdlib "for free" here, plus
// encoding/json and the SQLite driver elsewhere — no stdlib HTTP.
//
// Graceful shutdown mirrors C shutdown_app() exactly, in order:
// exactly-once claim -> rest_app_stop (broadcast route waiters ->
// listener close -> drain ≤5s -> join) -> timed client drain (5s;
// force-closed count logged on timeout) -> http_server_destroy
// (free the dense registry) -> cache_lru_destroy (drain+join SWR
// workers) -> db_close (WAL checkpoint). First SIGINT/SIGTERM starts
// it; a second signal during drain exits 1 immediately (the C
// _exit(1) operator override, via os.Exit(1)).
//
// Defaults match C: port 8080, todos.db and ./public in the CWD;
// 32 global threads; list 16, reorder 8, single-GET 32, POST 8
// (+250ms queue), PUT/DELETE :id 8.
package main

import (
	"flag"
	"fmt"
	"log"
	"os"
	"os/signal"
	"sync/atomic"
	"syscall"

	"http11_server/internal/core"
	"http11_server/internal/server"
	"http11_server/internal/store"
	"http11_server/internal/todos"
)

// shutdownDone claims shutdown_app exactly once (C g_shutdown_done
// under g_shutdown_lock): the signal path, the serve-loop path, and
// the deferred safety net can never double-destroy the cache or
// double-close SQLite.
var shutdownDone atomic.Bool

// shutdownApp is the idempotent teardown (C shutdown_app), main-
// goroutine only — never from a signal handler. Order is load-
// bearing: app.Stop joins client goroutines before the SWR workers
// are joined (cache Destroy), and both before db Close touches the
// WAL. The timed drain is the second line for goroutines that
// outlived Stop's join budget (detached in C; here: goroutines still
// registered when Stop's 5s force-shutdown pass ran — Stop already
// force-shutdowns once, so this normally finds zero).
func shutdownApp(app *core.App, cache *server.CacheInterceptor, st *store.Store, requested bool) {
	if !shutdownDone.CompareAndSwap(false, true) {
		return
	}
	if requested {
		fmt.Println("Shutdown requested — draining in-flight requests...")
	}

	/* 1. Stop accepting and drain client goroutines (≤5s, then force).
	 *    rest_app_stop also broadcasts route waiters to 503. */
	app.Stop()
	/* 2. Timed in-flight gate: no goroutine may still touch the
	 *    LRU/DB after this point. */
	forced, timedOut := app.Server().WaitClientsTimeout(5000)
	if timedOut {
		fmt.Fprintf(os.Stderr,
			"Drain timeout reached; force-closed %d lingering client socket(s)\n", forced)
	}
	/* Free the dense client_fds registry + server sync prims
	 * (idempotent; the deferred safety net re-entry no-ops). */
	app.Server().Destroy()
	/* 3. Signal SWR workers, drain queue, join every worker. */
	cache.Destroy()
	/* 4. Checkpoint WAL and close SQLite (all DB users joined). */
	if err := st.Close(); err != nil {
		log.Printf("db close: %v", err)
	}
}

func main() {
	port := flag.Int("port", 8080, "TCP port to listen on (env PORT overrides; default 8080)")
	dbPath := flag.String("db", "todos.db", "SQLite database path (default todos.db in CWD)")
	staticDir := flag.String("static", "public", "static file root (default ./public)")
	flag.Parse()

	// Env overrides (idiomatic deployment knobs; env wins over flag default).
	if v := os.Getenv("PORT"); v != "" {
		var p int
		if _, err := fmt.Sscanf(v, "%d", &p); err == nil && p > 0 {
			*port = p
		}
	}
	if v := os.Getenv("DB_PATH"); v != "" {
		*dbPath = v
	}
	if v := os.Getenv("STATIC_DIR"); v != "" {
		*staticDir = v
	}

	st, err := store.Open(*dbPath)
	if err != nil {
		log.Fatalf("Failed to initialize SQLite database: %v", err)
	}

	// LRU response cache (cap 256) + SWR refresh pool (best-effort:
	// pool failure only warns — only-if-cached still serves HIT/MISS;
	// it just cannot revalidate stale entries). The process-wide
	// instance is bound to the store, as C's db.c globals are ambient.
	cache := server.NewCacheInterceptor(core.NewCache(core.DefaultCacheCapacity), st)
	if !cache.EnablePool() {
		fmt.Fprintln(os.Stderr, "Warning: SWR refresh pool unavailable")
	}

	// Build the app and register interceptors + routes right here in
	// main, exactly as C src/main.c does (rest_app_add_interceptor /
	// rest_app_add_route calls). Registration order matters everywhere
	// below: interceptors run befores head->tail / afters in reverse,
	// and routes match in registration order (first win).
	app, err := core.NewApp(*port)
	if err != nil {
		cache.Destroy()
		log.Fatalf("Failed to initialize server: %v", err)
	}
	// Safety net: any exit path that bypasses the explicit teardown
	// below still shuts down exactly once (guarded). Deferred after
	// the flags are parsed; requested=false (no signal was observed).
	defer shutdownApp(app, cache, st, false)

	/* Interceptors (Chain of Responsibility). Order matters for
	 * after-hooks, which run in REVERSE registration order: cache is
	 * registered before content-negotiation so its after() runs
	 * after negotiation has transcoded the body (JSON -> text/plain),
	 * hashing the final representation. Final after() order:
	 * common-headers (none) -> content-negotiation -> cache -> logger. */
	app.AddInterceptor(core.Interceptor{Name: "request-logger",
		Before: server.LogBefore, After: server.LogAfter})
	app.AddInterceptor(cache.CacheLink())
	app.AddInterceptor(core.Interceptor{Name: "content-negotiation",
		Before: server.ContentNegotiationBefore, After: server.ContentNegotiationAfter})
	app.AddInterceptor(core.Interceptor{Name: "common-headers",
		Before: server.HeadersBefore})

	/* REST API routes (with per-API concurrency caps; 0 = unbounded).
	 * Order preserved: reorder MUST precede :id so it is never
	 * captured as an id. Saturated POSTs queue up to 250ms -> 429. */
	app.SetMaxThreads(32) // app-wide client-thread cap
	h := &todos.Handler{Store: st}
	app.AddRouteWithLimit("GET", "/api/todos", h.List, 16)
	app.AddRouteWithLimit("PUT", "/api/todos/reorder", h.Reorder, 8) /* before :id */
	app.AddRouteWithLimit("GET", "/api/todos/:id", h.Get, 32)
	app.AddRouteWithPolicy("POST", "/api/todos", h.Create, 8, 250)
	app.AddRouteWithLimit("PUT", "/api/todos/:id", h.Update, 8)
	app.AddRouteWithLimit("DELETE", "/api/todos/:id", h.Delete, 8)

	// Static-file fallback root for unmatched GETs (C "./public";
	// traversal guard is core.ServeStaticFile's ".." check).
	app.SetStaticDir(*staticDir)

	// First SIGINT/SIGTERM -> graceful shutdown (C on_signal sets
	// the flag + wakes accept; Go's signal channel is the flag).
	// A second signal during drain -> immediate exit 1 (C _exit(1)
	// override): the raw channel counts signals while main is
	// blocked in shutdownApp.
	sigCh := make(chan os.Signal, 2)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	go func() {
		<-sigCh // first signal
		<-sigCh // second signal: operator override
		os.Exit(1)
	}()

	errCh := make(chan error, 1)
	go func() {
		fmt.Printf("Server listening on http://localhost:%d\n", *port)
		errCh <- app.Run()
	}()

	select {
	case <-sigCh:
		shutdownApp(app, cache, st, true)
		// shutdownApp's deferred twin no-ops (exactly-once claim).
		fmt.Println("Shutdown complete.")
		return
	case err := <-errCh:
		if err != nil {
			shutdownApp(app, cache, st, false)
			log.Fatalf("server error: %v", err)
		}
		// Run returned cleanly without a signal (shouldn't happen in
		// production; keeps the wiring total).
		shutdownApp(app, cache, st, false)
		fmt.Println("Shutdown complete.")
		return
	}
}
