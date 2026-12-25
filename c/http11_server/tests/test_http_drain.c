/*
 * test_http_drain.c — Drain/registry tests for src/core/http.c.
 *
 * Covers: dynamic client_fds growth past the initial 64 slots
 * (80 concurrent loopback clients), dense swap-remove on mixed
 * short/long-lived clients, clean timed drain (timed_out=false,
 * forced=0), and drain-timeout force-shutdown (timed_out=true,
 * forced == lingering count, peer sees EOF, counter back to 0
 * after http_server_destroy). Prints PASS lines; exits non-zero
 * on the first failed check. Run via `make test-drain` (ASan) or
 * `make tsan` (TSan, halt_on_error).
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

#include "http.h"

/** @brief Burst-worker config (one thread, many loopback conns). */
typedef struct {
    int port;
    int count;
    int hold_ms;
    bool send_close_header;
} client_burst_arg_t;

/**
 * @brief Open one loopback TCP connection to @p port.
 * @param port Server port.
 * @return Connected fd, or -1 on failure.
 */
static int connect_loopback(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/**
 * @brief Burst worker: open count conns, optionally request+read each,
 *        hold, then close all (exercises growth + dense removal).
 * @param arg client_burst_arg_t*.
 * @return NULL.
 */
static void *burst_worker(void *arg) {
    client_burst_arg_t *cfg = (client_burst_arg_t *)arg;
    int *fds = calloc((size_t)cfg->count, sizeof(int));
    assert(fds != NULL);

    for (int i = 0; i < cfg->count; i++) {
        fds[i] = connect_loopback(cfg->port);
        assert(fds[i] >= 0);

        if (cfg->send_close_header) {
            const char *req =
                "GET /health HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "Connection: close\r\n\r\n";
            ssize_t sent = send(fds[i], req, strlen(req), 0);
            assert(sent == (ssize_t)strlen(req));

            char buf[256];
            ssize_t n = recv(fds[i], buf, sizeof(buf) - 1, 0);
            assert(n > 0);
        }
    }

    if (cfg->hold_ms > 0) {
        usleep((useconds_t)cfg->hold_ms * 1000U);
    }

    for (int i = 0; i < cfg->count; i++) {
        close(fds[i]);
    }
    free(fds);
    return NULL;
}

/**
 * @brief Dummy handler: always 200 {"status":"ok"}.
 * @param client_fd Unused.
 * @param req Unused.
 * @param[out] res Receives the 200 JSON.
 * @param user_data Unused.
 */
static void dummy_on_request(int client_fd,
                             http_request_t *req,
                             http_response_t *res,
                             void *user_data) {
    (void)client_fd;
    (void)req;
    (void)user_data;
    http_response_set_json(res, 200, "{\"status\":\"ok\"}");
}

/**
 * @brief Server thread shim: run the accept loop.
 * @param arg http_server_t*.
 * @return NULL.
 */
static void *server_thread_main(void *arg) {
    http_server_t *srv = (http_server_t *)arg;
    (void)http_server_run(srv);
    return NULL;
}

/**
 * @brief Poll until active_clients>=expected_min and cap has grown past 64.
 * @param srv Server under test.
 * @param expected_min Minimum live clients to observe.
 * @param timeout_ms Poll budget.
 */
static void wait_for_active_clients(http_server_t *srv, size_t expected_min, unsigned int timeout_ms) {
    unsigned int elapsed = 0;
    while (elapsed < timeout_ms) {
        pthread_mutex_lock(&srv->clients_lock);
        size_t n = srv->active_clients;
        size_t cap = srv->client_fds_cap;
        pthread_mutex_unlock(&srv->clients_lock);

        if (n >= expected_min && cap > 64) return;
        usleep(10 * 1000);
        elapsed += 10;
    }
    fprintf(stderr, "Timed out waiting for active_clients >= %zu with grown cap\n", expected_min);
    abort();
}

/**
 * @brief Growth + dense removal + clean timed drain.
 */
static void test_growth_removal_and_clean_drain(void) {
    const int port = 18081;
    http_server_t srv;
    assert(http_server_init(&srv, port, 256, dummy_on_request, NULL) == 0);

    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, server_thread_main, &srv) == 0);

    /* 80 IDLE connections (no request): threads park in recv, so
     * registrations pile up past the initial 64-slot growth step.
     * (Request+close connections churn too fast to ever reach 20.) */
    client_burst_arg_t burst = {
        .port = port,
        .count = 80,
        .hold_ms = 2000,
        .send_close_header = false
    };
    pthread_t client_th;
    assert(pthread_create(&client_th, NULL, burst_worker, &burst) == 0);

    /* Scheduler/backlog may batch accepts: assert only the floor. */
    wait_for_active_clients(&srv, 20, 5000);

    /* Quick side client: non-tail (dense swap-remove) exercise. */
    int quick_fd = connect_loopback(port);
    assert(quick_fd >= 0);
    const char *qreq = "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    assert(send(quick_fd, qreq, strlen(qreq), 0) == (ssize_t)strlen(qreq));
    char qbuf[256];
    assert(recv(quick_fd, qbuf, sizeof(qbuf) - 1, 0) > 0);
    close(quick_fd);

    pthread_join(client_th, NULL);

    http_server_shutdown_listener(&srv);
    bool timed_out = true;
    size_t forced = http_server_wait_clients_timeout(&srv, 2000, &timed_out);

    assert(timed_out == false);
    assert(forced == 0);
    pthread_mutex_lock(&srv.clients_lock);
    size_t remaining = srv.active_clients;
    size_t cap = srv.client_fds_cap;
    pthread_mutex_unlock(&srv.clients_lock);
    assert(remaining == 0);
    assert(cap >= 128);

    http_server_destroy(&srv);
    pthread_join(srv_th, NULL);
    printf("[PASS] test_growth_removal_and_clean_drain (cap=%zu)\n", cap);
}

/**
 * @brief Drain-timeout force-shutdown of idle lingering sockets.
 */
static void test_drain_timeout_force_shutdown(void) {
    const int port = 18082;
    http_server_t srv;
    assert(http_server_init(&srv, port, 128, dummy_on_request, NULL) == 0);

    pthread_t srv_th;
    assert(pthread_create(&srv_th, NULL, server_thread_main, &srv) == 0);

    const int linger_count = 6;
    int linger_fds[6];
    for (int i = 0; i < linger_count; i++) {
        linger_fds[i] = connect_loopback(port);
        assert(linger_fds[i] >= 0);
    }

    /* Give accept() + client_thread spawn a moment to register all sockets */
    unsigned int waited = 0;
    while (waited < 1000) {
        pthread_mutex_lock(&srv.clients_lock);
        size_t n = srv.active_clients;
        pthread_mutex_unlock(&srv.clients_lock);
        if (n == (size_t)linger_count) break;
        usleep(10 * 1000);
        waited += 10;
    }
    pthread_mutex_lock(&srv.clients_lock);
    size_t registered = srv.active_clients;
    pthread_mutex_unlock(&srv.clients_lock);
    assert(registered == (size_t)linger_count);

    http_server_shutdown_listener(&srv);

    bool timed_out = false;
    size_t forced = http_server_wait_clients_timeout(&srv, 150, &timed_out);

    assert(timed_out == true);
    assert(forced == (size_t)linger_count);
    pthread_mutex_lock(&srv.clients_lock);
    size_t remaining = srv.active_clients;
    pthread_mutex_unlock(&srv.clients_lock);
    assert(remaining == 0);

    for (int i = 0; i < linger_count; i++) {
        char byte = 0;
        ssize_t r = recv(linger_fds[i], &byte, 1, 0);
        assert(r <= 0); /* Peer shut down */
        close(linger_fds[i]);
    }

    http_server_destroy(&srv);
    pthread_join(srv_th, NULL);
    printf("[PASS] test_drain_timeout_force_shutdown (forced=%zu)\n", forced);
}

/**
 * @brief Entry point: run both drain scenarios.
 * @return 0 always (assert aborts on failure).
 */
int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_growth_removal_and_clean_drain();
    test_drain_timeout_force_shutdown();
    printf("All HTTP drain tests passed.\n");
    return 0;
}
