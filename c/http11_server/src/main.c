/*
 * main.c — http11_server entry point (wiring only).
 *
 * Responsibilities: signal handling, DB + LRU initialization,
 * interceptor and route registration, and running the server loop.
 * All behavior lives in src/core/ (framework) and src/business/
 * (todo domain).
 *
 * Graceful shutdown: the handler sets the stop flag and wakes the
 * accept loop via http_server_shutdown_listener() (shutdown() under
 * listen_lock; stop() owns the close, so no fd-reuse race). The main
 * thread then runs shutdown_app()'s idempotent teardown:
 * rest_app_stop() (listener close, ≤5s drain, join client threads)
 * -> http_server_wait_clients() (in-flight counter gate, covers
 * detached fallbacks) -> cache_lru_destroy() (joins SWR workers)
 * -> db_close() (WAL checkpoint). A second signal during drain is
 * the operator override: _exit(1) immediately.
 *
 * Build: make   (see Makefile)
 */

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/select.h>
#include <unistd.h>

#include "db.h"
#include "interceptors.h"
#include "rest.h"
#include "todo_handlers.h"

static rest_app_t g_app;

/**
 * @brief Accept-loop thread entry: forwards to rest_app_start().
 * @param arg rest_app_t to serve.
 * @return NULL (pthread convention); start result is discarded here
 *         because main() observes shutdown via rest_app_stop().
 */
static void *accept_thread_main(void *arg) {
    (void)rest_app_start((rest_app_t *)arg);
    return NULL;
}

/** @brief First termination signal seen (0 = none); polled by main. */
static volatile sig_atomic_t g_stop_requested = 0;

/** @brief Guards g_shutdown_done (teardown runs exactly once). */
static pthread_mutex_t g_shutdown_lock = PTHREAD_MUTEX_INITIALIZER;

/** @brief true once shutdown_app() has claimed teardown. */
static bool g_shutdown_done = false;

/**
 * @brief Signal handler (SIGINT/SIGTERM): request graceful shutdown.
 *
 * First signal: set the stop flag and wake accept() via
 * http_server_shutdown_listener() (shutdown() under listen_lock;
 * http_server_stop remains the sole closer, so the fd value cannot
 * be reused underneath us). Second signal: _exit(1) immediately
 * (operator override — no cleanup on that path, by design).
 *
 * Caveat: listen_lock is a pthread mutex, not async-signal-safe.
 * Safe here because stop() (the only other lock holder besides
 * init) runs on the main thread *after* this handler returns and
 * the listen fd is -1-guarded under the same lock; the handler
 * never blocks indefinitely (uncontended or briefly contended).
 *
 * @param sig Signal number (SIGINT/SIGTERM).
 */
static void on_signal(int sig) {
    (void)sig;
    if (g_stop_requested) {
        _exit(1);
    }
    g_stop_requested = 1;
    http_server_shutdown_listener(&g_app.server);
}

/**
 * @brief Install SIGINT/SIGTERM handlers (no SA_RESTART: a blocking
 * accept()/select() must return promptly so main can tear down).
 * @return 0 on success; -1 on sigaction failure.
 */
static int install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) != 0) return -1;
    if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

/**
 * @brief Idempotent teardown: stop server -> destroy LRU -> close DB.
 *
 * Exactly-once via g_shutdown_lock/g_shutdown_done, so the atexit
 * safety net and the explicit call after the serve loop can never
 * double-destroy the cache or double-close SQLite (both underlying
 * teardowns are themselves idempotent, but this guard makes the
 * ordering contract explicit). Order is load-bearing: client threads
 * must finish (rest_app_stop drain+join) before SWR workers are
 * joined (cache_lru_destroy), and both before db_close() touches
 * the WAL. Must NOT be called from a signal handler.
 */
static void shutdown_app(void) {
    pthread_mutex_lock(&g_shutdown_lock);
    if (g_shutdown_done) {
        pthread_mutex_unlock(&g_shutdown_lock);
        return;
    }
    g_shutdown_done = true;
    pthread_mutex_unlock(&g_shutdown_lock);

    if (g_stop_requested) {
        printf("Shutdown requested — draining in-flight requests...\n");
        fflush(stdout);
    }

    /* 1. Stop accepting and drain client threads (≤5s, then force). */
    rest_app_stop(&g_app);
    /* 2. In-flight gate: no client thread (incl. detached fallback)
     *    may still touch the LRU/DB after this point. Timed: idle
     *    keep-alives that outlive rest_app_stop's join budget (e.g.
     *    detached threads) get force-shutdown after 5s. */
    bool drain_timed_out = false;
    size_t forced_sockets = http_server_wait_clients_timeout(&g_app.server, 5000, &drain_timed_out);
    if (drain_timed_out) {
        fprintf(stderr,
                "Drain timeout reached; force-closed %zu lingering client socket(s)\n",
                forced_sockets);
    }
    /* Free the dense client_fds registry + server sync prims
     * (idempotent; atexit re-entry no-ops via the ready flags). */
    http_server_destroy(&g_app.server);
    /* 3. Signal SWR workers, drain queue, join every worker. */
    cache_lru_destroy();
    /* 4. Checkpoint WAL and close SQLite (all DB users joined). */
    db_close();
}

/**
 * @brief Program entry point: wire and run the todo server.
 *
 * Initializes SQLite (`todos.db` in the CWD, WAL/FULLMUTEX under
 * g_db_lock), the LRU response cache + SWR refresh pool (best-
 * effort: pool failure only warns), registers the logging, cache,
 * content-negotiation, and common-headers interceptors plus the
 * six `/api/todos` routes, serves `./public` statically on port
 * 8080. On SIGINT/SIGTERM: shutdown_app() drains and tears down in
 * order, exits 0. A second signal during drain exits 1 immediately.
 *
 * @return 0 on clean shutdown; 1 if initialization fails.
 */
int main(void) {
    if (install_signal_handlers() != 0) {
        fprintf(stderr, "Failed to install signal handlers\n");
        return 1;
    }

    if (db_init("todos.db") != 0) {
        fprintf(stderr, "Failed to initialize SQLite database\n");
        return 1;
    }

    if (cache_lru_init() != 0) {
        fprintf(stderr, "Failed to initialize response cache\n");
        db_close();
        return 1;
    }
    /* SWR refresh pool is best-effort: without it, only-if-cached
     * still serves HIT/MISS; it just cannot revalidate stale entries. */
    if (cache_lru_enable_pool() != 0) {
        fprintf(stderr, "Warning: SWR refresh pool unavailable\n");
    }

    rest_app_init(&g_app, 8080);
    rest_app_set_static_dir(&g_app, "./public");

    /* Interceptors (Chain of Responsibility). Order matters for
     * after-hooks, which run in REVERSE registration order: cache is
     * registered before content-negotiation so its after() runs
     * after negotiation has transcoded the body (JSON -> text/plain),
     * hashing the final representation. Final after() order:
     * common-headers (none) -> content-negotiation -> cache -> logger. */
    rest_app_add_interceptor(&g_app, "request-logger", log_before, log_after, NULL);
    rest_app_add_interceptor(&g_app, "cache", cache_before, cache_after, NULL);
    rest_app_add_interceptor(&g_app, "content-negotiation",
                             content_negotiation_before, content_negotiation_after, NULL);
    rest_app_add_interceptor(&g_app, "common-headers", headers_before, NULL, NULL);

    /* REST API Routes (with per-API concurrency caps; 0 = unbounded).
     * Order preserved: reorder MUST precede :id so it is never
     * captured as an id. Saturated POSTs queue up to 250ms -> 429. */
    rest_app_set_max_threads(&g_app, 32); /* app-wide client-thread cap */
    rest_app_add_route_with_limit(&g_app, "GET",    "/api/todos",          handle_list_todos,   NULL, 16);
    rest_app_add_route_with_limit(&g_app, "PUT",    "/api/todos/reorder",  handle_reorder_todos, NULL, 8); /* before :id */
    rest_app_add_route_with_limit(&g_app, "GET",    "/api/todos/:id",      handle_get_todo,     NULL, 32);
    rest_app_add_route_with_policy(&g_app, "POST",   "/api/todos",         handle_create_todo,  NULL, 8, 250);
    rest_app_add_route_with_limit(&g_app, "PUT",    "/api/todos/:id",      handle_update_todo,  NULL, 8);
    rest_app_add_route_with_limit(&g_app, "DELETE", "/api/todos/:id",      handle_delete_todo, NULL, 8);

    /* Safety net: any exit path that bypasses the explicit teardown
     * below still stops the server exactly once (guarded). */
    atexit(shutdown_app);

    printf("Server listening on http://localhost:8080\n");
    fflush(stdout);

    /* Run the (blocking) accept loop on a helper thread so the main
     * thread can poll the stop flag with a short sleep. On signal,
     * shutdown_app() stops the server (closing the listener, draining
     * client threads, joining them), destroys the LRU (joining SWR
     * workers), and closes the DB; join() then reaps the accept thread. */
    pthread_t accept_thread;
    if (pthread_create(&accept_thread, NULL, accept_thread_main, &g_app) != 0) {
        fprintf(stderr, "Failed to start server thread\n");
        shutdown_app();
        return 1;
    }

    while (!g_stop_requested) {
        /* Brief sleep keeps signals responsive without busy-spinning;
         * EINTR simply re-checks the flag. */
        struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
        select(0, NULL, NULL, NULL, &tv);
    }

    shutdown_app();
    pthread_join(accept_thread, NULL);

    printf("Shutdown complete.\n");
    return 0;
}
