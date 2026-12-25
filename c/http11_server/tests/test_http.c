/*
 * test_http.c — Unit tests for src/core/http.c (wire layer).
 *
 * Covers: request/response init/free, header/query lookup, MIME
 * guessing, parsing over a socketpair (Content-Length AND chunked
 * bodies, keep-alive rules), chunked/streaming send framing, and
 * the shutdown drain (in-flight client counter + wait gate).
 * Exits 0 iff every check passes.
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "http.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void chk(bool cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/**
 * @brief Feed @p raw bytes through http_parse_request via a socketpair.
 * @param raw Complete request bytes to send.
 * @param[out] out Parsed request (caller must http_request_free it).
 * @return http_parse_request result (0 ok, -1 error, -2 too large).
 */
static int parse_raw(const char *raw, http_request_t *out) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -99;
    size_t len = strlen(raw);
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fds[0], raw + sent, len - sent, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
    int rc = http_parse_request(fds[1], out);
    close(fds[0]);
    close(fds[1]);
    return rc;
}

/**
 * @brief Drain a socketpair read end into a NUL-terminated buffer.
 * @param fd Read end (non-blocking semantics: caller half-closed writer).
 * @param[out] buf Destination buffer.
 * @param cap Capacity of @p buf.
 * @return Bytes read.
 */
static ssize_t drain(int fd, char *buf, size_t cap) {
    size_t total = 0;
    for (;;) {
        if (total + 1 >= cap) break;
        ssize_t n = recv(fd, buf + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    return (ssize_t)total;
}

/** @brief Slow-handler gate: handler blocks here until released. */
static pthread_mutex_t g_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_gate_cond = PTHREAD_COND_INITIALIZER;
static bool g_gate_open = false;
static bool g_handler_done = false;

/**
 * @brief Slow test handler: blocks until the gate opens, then replies.
 * @param client_fd Unused.
 * @param req Unused.
 * @param[out] res Receives 200 "slow-ok".
 * @param user_data Unused.
 */
static void slow_handler(int client_fd, http_request_t *req, http_response_t *res, void *user_data) {
    (void)client_fd; (void)req; (void)user_data;
    pthread_mutex_lock(&g_gate_lock);
    while (!g_gate_open) pthread_cond_wait(&g_gate_cond, &g_gate_lock);
    pthread_mutex_unlock(&g_gate_lock);
    http_response_set_body(res, "text/plain", "slow-ok", 7);
    pthread_mutex_lock(&g_gate_lock);
    g_handler_done = true;
    pthread_cond_broadcast(&g_gate_cond);
    pthread_mutex_unlock(&g_gate_lock);
}

/** @brief Observer thread arg: stop outcome recorded for main to check. */
typedef struct {
    http_server_t *srv;
    bool wait_returned;   /**< true once wait_clients returned */
    bool handler_done_at_return; /**< g_handler_done sampled at return */
} wait_observer_t;

/**
 * @brief Observer: stop listener, then wait for clients to drain.
 * @param arg wait_observer_t*.
 * @return NULL.
 */
static void *wait_observer_main(void *arg) {
    wait_observer_t *o = (wait_observer_t *)arg;
    http_server_stop(o->srv);
    http_server_wait_clients(o->srv);
    pthread_mutex_lock(&g_gate_lock);
    o->handler_done_at_return = g_handler_done;
    pthread_mutex_unlock(&g_gate_lock);
    o->wait_returned = true;
    return NULL;
}

/**
 * @brief Entry point: run all HTTP checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    /* Init/free + lookups */
    http_request_t req;
    http_request_init(&req);
    chk(req.keep_alive && req.header_count == 0 && req.body == NULL, "request init defaults");
    http_request_free(&req);
    http_request_free(&req); /* double-free safety on zeroed struct */

    http_response_t res;
    http_response_init(&res);
    chk(res.status_code == 200, "response init default 200");
    http_response_set_header(&res, "X-Test", "one");
    http_response_set_header(&res, "x-test", "two"); /* replaces, case-insensitive */
    chk(res.header_count == 1, "set_header replaces case-insensitively");
    http_response_set_body(&res, "text/plain", "hello", 5);
    chk(res.body_len == 5 && memcmp(res.body, "hello", 5) == 0, "set_body copies");
    http_response_free(&res);

    /* MIME guessing */
    chk(strcmp(http_guess_mime_type("a.html"), "text/html; charset=utf-8") == 0, "mime html");
    chk(strcmp(http_guess_mime_type("a.CSS"), "text/css; charset=utf-8") == 0, "mime css (case)");
    chk(strcmp(http_guess_mime_type("a.unknown"), "application/octet-stream") == 0, "mime default");

    /* Content-Length parse with query string */
    int rc = parse_raw(
        "POST /api/todos?done=true&x=1 HTTP/1.1\r\n"
        "Host: example\r\nContent-Length: 5\r\n\r\nhello", &req);
    chk(rc == 0, "parse Content-Length request");
    chk(strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/todos") == 0, "method+path parsed");
    chk(req.body_len == 5 && req.body && memcmp(req.body, "hello", 5) == 0, "body bytes exact");
    chk(strcmp(http_request_query(&req, "done"), "true") == 0, "query param parsed");
    chk(http_request_header(&req, "HOST") && strcmp(http_request_header(&req, "HOST"), "example") == 0,
        "header lookup case-insensitive");
    chk(req.keep_alive, "HTTP/1.1 default keep-alive");
    http_request_free(&req);

    /* HTTP/1.0 without keep-alive header -> close */
    rc = parse_raw("GET / HTTP/1.0\r\n\r\n", &req);
    chk(rc == 0 && !req.keep_alive, "HTTP/1.0 defaults to close");
    http_request_free(&req);

    /* Chunked body with extension + trailer */
    rc = parse_raw(
        "POST /api/todos HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5;ext=1\r\nhello\r\n"
        "6\r\n world\r\n"
        "0\r\nX-Trailer: yes\r\n\r\n", &req);
    chk(rc == 0, "parse chunked request");
    chk(req.body_len == 11 && req.body && memcmp(req.body, "hello world", 11) == 0,
        "chunked body reassembled");
    http_request_free(&req);

    /* Chunked token among others (gzip, chunked) */
    rc = parse_raw(
        "POST / HTTP/1.1\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"
        "3\r\nabc\r\n0\r\n\r\n", &req);
    chk(rc == 0 && req.body_len == 3, "chunked token in list");
    http_request_free(&req);

    /* Oversized Content-Length -> -2 without reading a huge body */
    rc = parse_raw("POST / HTTP/1.1\r\nContent-Length: 99999999\r\n\r\n[]", &req);
    chk(rc == -2, "oversized Content-Length -> -2");
    http_request_free(&req);

    /* Malformed request line -> -1 */
    rc = parse_raw("GARBAGE\r\n\r\n", &req);
    chk(rc == -1, "malformed request line -> -1");
    http_request_free(&req);

    /* Buffered chunked send framing */
    int fds[2];
    chk(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for send");
    http_response_init(&res);
    http_response_set_body(&res, "text/plain", "hello chunked world", 19);
    res.chunked = true;
    int src = http_send_response(fds[0], &res, false);
    http_response_free(&res);
    shutdown(fds[0], SHUT_WR);
    char wire[4096];
    drain(fds[1], wire, sizeof(wire));
    close(fds[0]);
    close(fds[1]);
    chk(src == 0, "chunked send succeeds");
    chk(strstr(wire, "Transfer-Encoding: chunked") != NULL, "chunked header present");
    chk(strstr(wire, "Content-Length") == NULL, "no Content-Length when chunked");
    chk(strstr(wire, "13\r\nhello chunked world\r\n0\r\n\r\n") != NULL, "chunk framing + terminator");

    /* Streaming API: headers-only + manual chunks (no premature terminator) */
    chk(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for streaming");
    http_response_init(&res);
    http_response_set_status(&res, 200, "OK");
    http_response_set_header(&res, "Content-Type", "application/json");
    res.chunked = true;
    int hrc = http_send_headers(fds[0], &res, true);
    int crc1 = http_send_chunk(fds[0], "{\"a\":", 5);
    int crc2 = http_send_chunk(fds[0], "1}", 2);
    int frc = http_finish_chunked(fds[0]);
    http_response_free(&res);
    shutdown(fds[0], SHUT_WR);
    drain(fds[1], wire, sizeof(wire));
    close(fds[0]);
    close(fds[1]);
    chk(hrc == 0 && crc1 == 0 && crc2 == 0 && frc == 0, "streaming sends succeed");
    chk(strstr(wire, "5\r\n{\"a\":\r\n2\r\n1}\r\n0\r\n\r\n") != NULL, "streamed chunk sequence");

    /* Shutdown drain: wait_clients blocks until the slow handler finishes */
    {
        http_server_t srv;
        const int port = 18099;
        chk(http_server_init(&srv, port, 16, slow_handler, NULL) == 0, "drain: server init");
        chk(srv.clients_sync_ready && srv.listen_lock_ready, "drain: sync ready flags");

        pthread_t accept_th;
        chk(pthread_create(&accept_th, NULL, (void *(*)(void *))http_server_run, &srv) == 0,
            "drain: accept thread spawned");

        /* Connect and send a request that parks in slow_handler. */
        int cfd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        chk(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0, "drain: client connected");
        const char *rq = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        ssize_t w = send(cfd, rq, strlen(rq), 0);
        chk(w == (ssize_t)strlen(rq), "drain: request sent");
        usleep(200000); /* let the handler park on the gate */

        /* Observer: stop + wait; must NOT return while handler parked. */
        wait_observer_t obs = {.srv = &srv, .wait_returned = false,
                               .handler_done_at_return = false};
        pthread_t obs_th;
        chk(pthread_create(&obs_th, NULL, wait_observer_main, &obs) == 0,
            "drain: observer spawned");
        usleep(300000);
        chk(!obs.wait_returned, "drain: wait blocked while handler parked");

        /* Release the handler; the parked request completes, then wait returns. */
        pthread_mutex_lock(&g_gate_lock);
        g_gate_open = true;
        pthread_cond_broadcast(&g_gate_cond);
        pthread_mutex_unlock(&g_gate_lock);
        pthread_join(obs_th, NULL);
        chk(obs.wait_returned && obs.handler_done_at_return,
            "drain: wait returned only after handler finished");

        char cbuf[4096];
        struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ssize_t cn = drain(cfd, cbuf, sizeof(cbuf));
        chk(cn > 0 && strstr(cbuf, "200") != NULL && strstr(cbuf, "slow-ok") != NULL,
            "drain: in-flight response completed");
        close(cfd);
        pthread_join(accept_th, NULL);
        chk(!srv.running, "drain: server stopped");
        /* wait_clients after stop is a no-op return; listener wakeup safe */
        http_server_wait_clients(&srv);
        http_server_shutdown_listener(&srv);
        chk(srv.listen_fd == -1, "drain: listener closed by stop");
    }

    printf("test_http: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
