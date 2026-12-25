/*
 * test_route_queue_timeout.c — Per-route queue-wait tests (rest.c).
 *
 * Covers rest_app_add_route_with_policy admission over loopback:
 * queued admission on release (200 after <wait_timeout), timeout
 * fallback (429 + Retry-After), and shutdown wakeup (queued waiter
 * gets 503, rest_app_stop does not hang). Prints PASS lines;
 * exits non-zero on the first failed check. Run via
 * `make test-queue` (ASan) — also exercised by `make tsan` path
 * conventions in the Makefile (separate binary).
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "rest.h"

/** @brief Gated handler state (manual barrier or timed hold). */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t entered;
    pthread_cond_t release;
    bool is_entered;
    bool should_release;
    int hold_ms;
    int invocations;
} gate_t;

/**
 * @brief Initialize a gate (hold_ms < 0 = manual barrier mode).
 * @param[in,out] g Gate to initialize.
 * @param hold_ms Timed hold in ms, or -1 for manual release.
 */
static void gate_init(gate_t *g, int hold_ms) {
    memset(g, 0, sizeof(*g));
    g->hold_ms = hold_ms;
    pthread_mutex_init(&g->lock, NULL);
    pthread_cond_init(&g->entered, NULL);
    pthread_cond_init(&g->release, NULL);
}

/**
 * @brief Destroy a gate's sync primitives.
 * @param[in,out] g Gate to destroy.
 */
static void gate_destroy(gate_t *g) {
    pthread_cond_destroy(&g->release);
    pthread_cond_destroy(&g->entered);
    pthread_mutex_destroy(&g->lock);
}

/**
 * @brief Gated handler: counts invocations, holds per gate config.
 * @param ctx Unused.
 * @param[out] res Receives 200 {"ok":true}.
 * @param user_data gate_t*.
 */
static void handler_gated(rest_context_t *ctx, http_response_t *res, void *user_data) {
    (void)ctx;
    gate_t *g = (gate_t *)user_data;

    pthread_mutex_lock(&g->lock);
    g->invocations++;
    if (g->hold_ms < 0) {
        /* Manual barrier mode: signal entry, wait until test releases */
        g->is_entered = true;
        pthread_cond_broadcast(&g->entered);
        while (!g->should_release) {
            pthread_cond_wait(&g->release, &g->lock);
        }
        pthread_mutex_unlock(&g->lock);
    } else {
        int hold_ms = g->hold_ms;
        pthread_mutex_unlock(&g->lock);
        if (hold_ms > 0) {
            usleep((useconds_t)hold_ms * 1000U);
        }
    }

    http_response_set_json(res, 200, "{\"ok\":true}");
}

/** @brief One HTTP call outcome (written by its worker thread only). */
typedef struct {
    int port;
    const char *path;
    int status_code;
    bool has_retry_after;
} http_call_t;

/**
 * @brief Worker: one loopback GET, record status + Retry-After presence.
 * @param arg http_call_t*.
 * @return NULL.
 */
static void *send_get_worker(void *arg) {
    http_call_t *call = (http_call_t *)arg;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)call->port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\n"
                        "Host: localhost\r\n"
                        "Connection: close\r\n\r\n",
                        call->path);
    assert(send(fd, req, (size_t)rlen, 0) == rlen);

    char buf[4096];
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    close(fd);

    int status = 0;
    /* Shutdown race: stop() may force-close before the 503 lands;
     * an empty read records 0 (asserted against in that scenario). */
    if (sscanf(buf, "HTTP/1.1 %d", &status) != 1) status = 0;
    call->status_code = status;
    call->has_retry_after = (strstr(buf, "Retry-After:") != NULL ||
                             strstr(buf, "retry-after:") != NULL);
    return NULL;
}

/** @brief App-runner thread arg. */
typedef struct {
    rest_app_t *app;
} app_thread_arg_t;

/**
 * @brief Server thread shim: run the app accept loop.
 * @param arg app_thread_arg_t*.
 * @return NULL.
 */
static void *app_runner(void *arg) {
    app_thread_arg_t *t = (app_thread_arg_t *)arg;
    (void)rest_app_start(t->app);
    return NULL;
}

/**
 * @brief Block until the gated handler has been entered.
 * @param g Gate to wait on.
 */
static void wait_until_entered(gate_t *g) {
    pthread_mutex_lock(&g->lock);
    while (!g->is_entered) {
        pthread_cond_wait(&g->entered, &g->lock);
    }
    pthread_mutex_unlock(&g->lock);
}

/**
 * @brief Release a manually-gated handler.
 * @param g Gate to release.
 */
static void release_gate(gate_t *g) {
    pthread_mutex_lock(&g->lock);
    g->should_release = true;
    pthread_cond_broadcast(&g->release);
    pthread_mutex_unlock(&g->lock);
}

/**
 * @brief Delayed-release helper: frees a parked handler so stop() drains.
 * @param arg gate_t* to release after 200ms.
 * @return NULL.
 */
static void *delayed_release_main(void *arg) {
    gate_t *g = (gate_t *)arg;
    usleep(200 * 1000);
    release_gate(g);
    return NULL;
}

/**
 * @brief Queued request admitted on release within wait_timeout (200).
 */
static void test_queued_request_admitted_on_release(void) {
    const int port = 18091;
    rest_app_t app;
    rest_app_init(&app, port);

    gate_t gate;
    gate_init(&gate, -1); /* Manual release after 120ms */

    rest_app_add_route_with_policy(&app, "GET", "/work", handler_gated, &gate, 1, 500);

    app_thread_arg_t tcfg = { .app = &app };
    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, app_runner, &tcfg) == 0);

    http_call_t c1 = { .port = port, .path = "/work" };
    http_call_t c2 = { .port = port, .path = "/work" };
    pthread_t t1, t2;

    assert(pthread_create(&t1, NULL, send_get_worker, &c1) == 0);
    wait_until_entered(&gate);

    assert(pthread_create(&t2, NULL, send_get_worker, &c2) == 0);
    usleep(120 * 1000); /* Hold slot longer than a short timeout, shorter than 500ms */
    release_gate(&gate);

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    assert(c1.status_code == 200);
    assert(c2.status_code == 200);
    pthread_mutex_lock(&gate.lock);
    int inv = gate.invocations;
    pthread_mutex_unlock(&gate.lock);
    assert(inv == 2);

    rest_app_stop(&app);
    http_server_wait_clients(&app.server);
    http_server_destroy(&app.server);
    pthread_join(srv_th, NULL);
    gate_destroy(&gate);

    printf("[PASS] test_queued_request_admitted_on_release\n");
}

/**
 * @brief Waiter exceeding wait_timeout gets 429 + Retry-After.
 */
static void test_queued_request_times_out_with_429(void) {
    const int port = 18092;
    rest_app_t app;
    rest_app_init(&app, port);

    gate_t gate;
    gate_init(&gate, -1);

    /* max_concurrency = 1, wait_timeout_ms = 80 -> second request must return 429 */
    rest_app_add_route_with_policy(&app, "GET", "/work", handler_gated, &gate, 1, 80);

    app_thread_arg_t tcfg = { .app = &app };
    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, app_runner, &tcfg) == 0);

    http_call_t c1 = { .port = port, .path = "/work" };
    http_call_t c2 = { .port = port, .path = "/work" };
    pthread_t t1, t2;

    assert(pthread_create(&t1, NULL, send_get_worker, &c1) == 0);
    wait_until_entered(&gate);

    assert(pthread_create(&t2, NULL, send_get_worker, &c2) == 0);
    usleep(200 * 1000); /* Exceeds 80ms wait_timeout_ms while c1 still holds slot */
    release_gate(&gate);

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    assert(c1.status_code == 200);
    assert(c2.status_code == 429);
    assert(c2.has_retry_after == true);
    pthread_mutex_lock(&gate.lock);
    int inv = gate.invocations;
    pthread_mutex_unlock(&gate.lock);
    assert(inv == 1);

    rest_app_stop(&app);
    http_server_wait_clients(&app.server);
    http_server_destroy(&app.server);
    pthread_join(srv_th, NULL);
    gate_destroy(&gate);

    printf("[PASS] test_queued_request_times_out_with_429\n");
}

/**
 * @brief Shutdown wakes a queued waiter with 503 (stop must not hang).
 */
static void test_queued_request_shutdown_503(void) {
    const int port = 18093;
    rest_app_t app;
    rest_app_init(&app, port);

    gate_t gate;
    gate_init(&gate, -1);

    /* Long wait: only shutdown can free the waiter quickly. */
    rest_app_add_route_with_policy(&app, "GET", "/work", handler_gated, &gate, 1, 30000);

    app_thread_arg_t tcfg = { .app = &app };
    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, app_runner, &tcfg) == 0);

    http_call_t c1 = { .port = port, .path = "/work" };
    http_call_t c2 = { .port = port, .path = "/work" };
    pthread_t t1, t2;

    assert(pthread_create(&t1, NULL, send_get_worker, &c1) == 0);
    wait_until_entered(&gate);

    assert(pthread_create(&t2, NULL, send_get_worker, &c2) == 0);
    usleep(150 * 1000); /* c2 queued behind c1's permit */

    /* Stop wakes c2 with 503, but stop() also joins c1's thread —
     * release c1 from a helper thread so stop can drain it. */
    pthread_t rel_th;
    assert(pthread_create(&rel_th, NULL, delayed_release_main, &gate) == 0);
    rest_app_stop(&app);
    pthread_join(rel_th, NULL);

    pthread_join(t2, NULL);
    pthread_join(t1, NULL);

    /* Either the 503 landed, or stop()'s SHUT_RD force-closed the
     * queued socket first (status 0 = closed without a response).
     * Both prove the waiter did not hang teardown. */
    assert(c2.status_code == 503 || c2.status_code == 0);
    if (c2.status_code == 503) assert(c2.has_retry_after == true);
    assert(c1.status_code == 200);

    http_server_wait_clients(&app.server);
    http_server_destroy(&app.server);
    pthread_join(srv_th, NULL);
    gate_destroy(&gate);

    printf("[PASS] test_queued_request_shutdown_503\n");
}

/**
 * @brief Strict 503-on-stop: long wait leaves shutdown the only exit.
 *
 * c2 queues with wait_timeout_ms=5000 (well past the observation
 * window); rest_app_stop broadcasts slot_freed, route_acquire sees
 * shutting_down and returns 503. A delayed-release helper frees c1
 * so stop()'s join can complete (stop joins client threads).
 */
static void test_queued_waiter_wakes_with_503_on_stop(void) {
    const int port = 18094;
    rest_app_t app;
    rest_app_init(&app, port);

    gate_t gate;
    gate_init(&gate, -1);

    /* Long wait timeout ensures rest_app_stop() wakes c2 rather than ETIMEDOUT */
    rest_app_add_route_with_policy(&app, "GET", "/work", handler_gated, &gate, 1, 5000);

    app_thread_arg_t tcfg = { .app = &app };
    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, app_runner, &tcfg) == 0);

    http_call_t c1 = { .port = port, .path = "/work" };
    http_call_t c2 = { .port = port, .path = "/work" };
    pthread_t t1, t2;

    assert(pthread_create(&t1, NULL, send_get_worker, &c1) == 0);
    wait_until_entered(&gate);

    assert(pthread_create(&t2, NULL, send_get_worker, &c2) == 0);
    usleep(80 * 1000); /* Allow c2 to connect, dispatch, and park in pthread_cond_timedwait */

    /* Stop the app while c1 still holds the sole concurrency slot.
     * rest_app_stop joins c1's thread, so release it from a helper. */
    pthread_t rel_th;
    assert(pthread_create(&rel_th, NULL, delayed_release_main, &gate) == 0);
    rest_app_stop(&app);
    pthread_join(rel_th, NULL);

    pthread_join(t2, NULL);
    /* Strict: the 503 must actually land (not a force-close race). */
    assert(c2.status_code == 503);
    assert(c2.has_retry_after == true);
    pthread_mutex_lock(&gate.lock);
    int inv = gate.invocations;
    pthread_mutex_unlock(&gate.lock);
    assert(inv == 1);

    /* Unblock c1 so its worker can finish and drain cleanly */
    release_gate(&gate);
    pthread_join(t1, NULL);
    assert(c1.status_code == 200);

    http_server_wait_clients(&app.server);
    http_server_destroy(&app.server);
    pthread_join(srv_th, NULL);
    gate_destroy(&gate);

    printf("[PASS] test_queued_waiter_wakes_with_503_on_stop\n");
}

/**
 * @brief Entry point: run all queue scenarios.
 * @return 0 always (assert aborts on failure).
 */
int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_queued_request_admitted_on_release();
    test_queued_request_times_out_with_429();
    test_queued_request_shutdown_503();
    test_queued_waiter_wakes_with_503_on_stop();
    printf("All route queue timeout tests passed.\n");
    return 0;
}
