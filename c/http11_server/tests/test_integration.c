/*
 * test_integration.c — Integration tests: real server over real HTTP.
 *
 * Boots build/server on a scratch port with a temp DB, then drives
 * CRUD, chunked request/response framing, content negotiation
 * (JSON/plain/406), static serving + traversal guard, and error
 * paths over loopback TCP. Exits 0 iff every check passes.
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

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
 * @brief Connect to 127.0.0.1:@p port.
 * @return Connected fd, or -1 on failure.
 */
static int connect_port(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/**
 * @brief Send all bytes (EINTR-safe).
 * @return 0 on success, -1 on error.
 */
static int send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

/**
 * @brief Case-insensitive substring search (portable strcasestr stand-in).
 * @param haystack String to search.
 * @param needle Substring to find.
 * @return Pointer to first match, or NULL.
 */
static char *xstrcasestr(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return (char *)haystack;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (needle[i] && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return (char *)p;
    }
    return NULL;
}

/**
 * @brief Read one response (headers + framed body) until close/timeout.
 * @param fd Connected socket.
 * @param[out] buf Destination buffer.
 * @param cap Capacity of @p buf.
 * @return Bytes read; buffer is NUL-terminated.
 */
static ssize_t read_response(int fd, char *buf, size_t cap) {
    size_t total = 0;
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (;;) {
        if (total + 1 >= cap) break;
        ssize_t n = recv(fd, buf + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        /* Complete when Content-Length satisfied or chunk terminator seen. */
        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) {
            char *cl = xstrcasestr(buf, "Content-Length:");
            char *te = xstrcasestr(buf, "Transfer-Encoding: chunked");
            size_t body_have = total - (size_t)(hdr_end + 4 - buf);
            if (cl) {
                long want = strtol(cl + strlen("Content-Length:"), NULL, 10);
                if (want >= 0 && body_have >= (size_t)want) break;
            } else if (te) {
                if (total >= 5 && memcmp(buf + total - 5, "0\r\n\r\n", 5) == 0) break;
                if (strstr(buf, "\r\n0\r\n\r\n")) break;
            } else {
                break;
            }
        }
    }
    buf[total] = '\0';
    return (ssize_t)total;
}

/**
 * @brief One request/response round-trip on a fresh connection.
 * @param port Server port.
 * @param raw Full request bytes.
 * @param[out] resp Response buffer.
 * @param cap Capacity of @p resp.
 * @return Bytes read, or -1 on connect/send failure.
 */
static ssize_t round_trip(int port, const char *raw, char *resp, size_t cap) {
    int fd = connect_port(port);
    if (fd < 0) return -1;
    if (send_all(fd, raw, strlen(raw)) != 0) {
        close(fd);
        return -1;
    }
    ssize_t n = read_response(fd, resp, cap);
    close(fd);
    return n;
}

/**
 * @brief Entry point: boot the server, run HTTP checks, shut it down.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    const int port = 8080; /* server binds 8080 in main.c */

    /* Boot build/server (fixed port 8080 in main.c) with a scratch DB:
     * the server resolves todos.db + ./public relative to its CWD, so
     * run it inside build/test_integration_data/ via absolute paths. */
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        chk(false, "getcwd for server boot");
        printf("test_integration: %d checks, %d failed\n", checks_run, checks_failed);
        return EXIT_FAILURE;
    }
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "mkdir -p build/test_integration_data && rm -rf build/test_integration_data/public && "
             "cp -r public build/test_integration_data/ && rm -f build/test_integration_data/todos.db && "
             "cd build/test_integration_data && %s/build/server >server.log 2>&1", cwd);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0); /* own group so shutdown kills sh + server together */
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    chk(pid > 0, "fork server child");

    /* Wait for the server to accept on its fixed port 8080. */
    bool up = false;
    for (int i = 0; i < 50 && !up; i++) {
        int probe = connect_port(8080);
        if (probe >= 0) {
            close(probe);
            up = true;
            break;
        }
        usleep(100000);
    }
    chk(up, "server boots and listens");
    if (!up) {
        printf("test_integration: %d checks, %d failed\n", checks_run, checks_failed);
        return EXIT_FAILURE;
    }

    char resp[65536];

    /* Static serving */
    ssize_t n = round_trip(port, "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                           resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK") && strstr(resp, "text/html"), "GET / serves index.html");
    n = round_trip(port, "GET /styles.css HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "text/css"), "GET /styles.css MIME");
    n = round_trip(port, "GET /../src/db.c HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "400") && strstr(resp, "Invalid path"), "traversal rejected");

    /* CRUD (Content-Length) */
    n = round_trip(port,
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: 43\r\nConnection: close\r\n\r\n"
        "{\"title\":\"integ\",\"priority\":2,\"done\":false}", resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "201") && strstr(resp, "\"integ\""), "POST creates (201)");
    n = round_trip(port, "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "\"integ\""), "GET list contains todo");
    chk(strstr(resp, "Transfer-Encoding: chunked") != NULL, "list uses chunked framing");
    n = round_trip(port, "GET /api/todos/1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200") && strstr(resp, "\"integ\""), "GET one");
    n = round_trip(port,
        "PUT /api/todos/1 HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: 13\r\nConnection: close\r\n\r\n{\"done\":true}",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "\"done\":true"), "PUT updates");
    n = round_trip(port, "DELETE /api/todos/1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "\"deleted\":true"), "DELETE removes");
    n = round_trip(port, "GET /api/todos/1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "404"), "GET deleted -> 404");

    /* Chunked request body */
    const char *cbody = "{\"title\":\"chunked-integ\",\"priority\":1}";
    char creq[1024];
    snprintf(creq, sizeof(creq),
             "POST /api/todos HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
             "Content-Type: application/json\r\nConnection: close\r\n\r\n"
             "%zx\r\n%s\r\n0\r\n\r\n", strlen(cbody), cbody);
    n = round_trip(port, creq, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "201"), "chunked POST accepted");

    /* Content negotiation */
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "text/plain") && strstr(resp, "count:"), "Accept plain transcoded");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: application/xml\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "406"), "Accept xml -> 406");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: application/json;q=0.4, text/plain;q=0.9\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "text/plain") && !strstr(resp, "application/json"), "q-values pick plain");

    /* Cache headers + ETag on the list: emitted on 200 GET */
    n = round_trip(port, "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    char *etag_hdr = xstrcasestr(resp, "ETag: ");
    chk(n > 0 && etag_hdr != NULL, "GET list emits ETag");
    char etag_val[64];
    etag_val[0] = '\0';
    if (etag_hdr) {
        const char *v = etag_hdr + strlen("ETag: ");
        size_t vl = strcspn(v, "\r\n");
        if (vl >= sizeof(etag_val)) vl = sizeof(etag_val) - 1;
        memcpy(etag_val, v, vl);
        etag_val[vl] = '\0';
    }
    chk(strncmp(etag_val, "W/\"", 3) == 0, "ETag is weak W/\"<hex>\"");
    chk(strstr(resp, "Cache-Control: public, max-age=0, must-revalidate, stale-while-revalidate=30\r\n") != NULL,
        "list Cache-Control public/0/must-revalidate/SWR=30");
    chk(xstrcasestr(resp, "Last-Modified: ") != NULL, "list emits Last-Modified");
    chk(xstrcasestr(resp, " GMT\r\n") != NULL, "Last-Modified is IMF-fixdate (GMT)");
    char lm_val[64];
    lm_val[0] = '\0';
    {
        char *lm_hdr = xstrcasestr(resp, "Last-Modified: ");
        if (lm_hdr) {
            const char *v = lm_hdr + strlen("Last-Modified: ");
            size_t vl = strcspn(v, "\r\n");
            if (vl >= sizeof(lm_val)) vl = sizeof(lm_val) - 1;
            memcpy(lm_val, v, vl);
            lm_val[vl] = '\0';
        }
    }

    char inm_req[512];
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "If-None-Match -> 304");
    chk(strstr(resp, "Content-Length: 0") != NULL, "304 has empty body");
    chk(xstrcasestr(resp, "ETag: ") != NULL, "304 preserves ETag");
    chk(xstrcasestr(resp, "Last-Modified: ") != NULL, "304 preserves Last-Modified");
    chk(strstr(resp, "Cache-Control: public, max-age=0, must-revalidate, stale-while-revalidate=30\r\n") != NULL,
        "304 preserves Cache-Control (incl. SWR)");
    chk(xstrcasestr(resp, "Vary: Accept") != NULL, "304 preserves Vary");
    chk(strstr(resp, "\"chunked-integ\"") == NULL && strstr(resp, "count:") == NULL,
        "304 carries no payload");

    /* Cross-variant isolation: JSON validator must not match text/plain */
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\n"
             "If-None-Match: %s\r\nConnection: close\r\n\r\n", etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK") && strstr(resp, "count:"),
        "JSON etag + Accept text/plain -> 200 (variant isolation)");
    char *petag_hdr = xstrcasestr(resp, "ETag: ");
    chk(petag_hdr != NULL && strncmp(petag_hdr + strlen("ETag: "), etag_val, strlen(etag_val)) != 0,
        "text/plain variant has a different ETag");

    /* Matching text/plain validator -> 304 */
    char petag_val[64];
    petag_val[0] = '\0';
    if (petag_hdr) {
        const char *v = petag_hdr + strlen("ETag: ");
        size_t vl = strcspn(v, "\r\n");
        if (vl >= sizeof(petag_val)) vl = sizeof(petag_val) - 1;
        memcpy(petag_val, v, vl);
        petag_val[vl] = '\0';
    }
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\n"
             "If-None-Match: %s\r\nConnection: close\r\n\r\n", petag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "plain etag revalidation -> 304");

    /* If-Modified-Since fallback (no If-None-Match): == LM -> 304 */
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: %s\r\nConnection: close\r\n\r\n",
             lm_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "IMS == Last-Modified -> 304");
    chk(xstrcasestr(resp, "Last-Modified: ") != NULL, "IMS 304 preserves Last-Modified");
    chk(strstr(resp, "Content-Length: 0") != NULL, "IMS 304 has empty body");

    /* Future IMS -> 304; equality/malformed/precedence edges */
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "future IMS -> 304");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: Wed, 01 Jan 1970 00:00:00 GMT\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK"), "epoch IMS (older than lm) -> 200");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: not-a-date\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK"), "malformed IMS -> ignored (200)");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: \"stale\"\r\nIf-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK"), "stale INM + future IMS -> 200 (INM wins)");

    /* Request Cache-Control suppression: matching INM + no-cache -> 200 */
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK") && xstrcasestr(resp, "ETag: ") != NULL,
        "matching INM + no-cache -> 200 with ETag");
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nCache-Control: max-age=0\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK"), "matching INM + max-age=0 -> 200");
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK"), "matching INM + no-store -> 200");
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nCache-Control: max-age=60\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "matching INM + max-age=60 -> 304");

    /* only-if-cached: LRU miss -> 504; populate -> HIT; mutate -> 504 */
    /* (the list was populated by the GETs above, but intervening
     * POSTs in CRUD invalidated it — repopulate deterministically) */
    n = round_trip(port, "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "X-Cache: MISS\r\n") != NULL, "origin list tagged X-Cache MISS");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK") && xstrcasestr(resp, "X-Cache: HIT") != NULL,
        "only-if-cached populated -> 200 HIT");
    chk(xstrcasestr(resp, "Age: ") != NULL, "HIT carries Age");
    chk(xstrcasestr(resp, "ETag: ") != NULL, "HIT carries stored ETag");
    /* Mutate: invalidates the todo prefixes; next OIC must miss */
    n = round_trip(port,
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: 36\r\nConnection: close\r\n\r\n"
        "{\"title\":\"cache-check\",\"priority\":2}", resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "201"), "POST for invalidation");
    n = round_trip(port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "504 Gateway Timeout"), "only-if-cached after POST -> 504");
    chk(strstr(resp, "Cache-Control: no-store\r\n") != NULL, "504 carries no-store");
    chk(xstrcasestr(resp, "X-Cache: MISS") != NULL, "504 carries X-Cache MISS");
    chk(xstrcasestr(resp, "ETag: ") == NULL, "504 carries no ETag");
    chk(xstrcasestr(resp, "only-if-cached") != NULL, "504 body explains");

    /* max-stale tracked but inert: matching INM still 304s.
     * (Repopulate first: the POST above invalidated + changed the
     * list, so etag_val is stale and must be recaptured.) */
    n = round_trip(port, "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    {
        char *h = xstrcasestr(resp, "ETag: ");
        if (h) {
            const char *v = h + strlen("ETag: ");
            size_t vl = strcspn(v, "\r\n");
            if (vl >= sizeof(etag_val)) vl = sizeof(etag_val) - 1;
            memcpy(etag_val, v, vl);
            etag_val[vl] = '\0';
        }
    }
    snprintf(inm_req, sizeof(inm_req),
             "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: %s\r\nCache-Control: max-stale=60\r\nConnection: close\r\n\r\n",
             etag_val);
    n = round_trip(port, inm_req, resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "304 Not Modified"), "matching INM + max-stale=60 -> 304 (inert)");

    /* Single todo: private/max-age=5 + body-derived Last-Modified */
    n = round_trip(port, "GET /api/todos/2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "Cache-Control: private, max-age=5, must-revalidate, stale-while-revalidate=15\r\n") != NULL,
        "single Cache-Control private/5/must-revalidate/SWR=15");
    chk(xstrcasestr(resp, "Last-Modified: ") != NULL, "single emits Last-Modified from body");
    /* The GET above stored the single entry: OIC now HITs it */
    n = round_trip(port,
        "GET /api/todos/2 HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n",
        resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "200 OK") && xstrcasestr(resp, "X-Cache: HIT") != NULL,
        "only-if-cached single -> 200 HIT");

    /* Mutation: no-store */
    n = round_trip(port,
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: 36\r\nConnection: close\r\n\r\n"
        "{\"title\":\"cache-check\",\"priority\":2}", resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "201") && strstr(resp, "Cache-Control: no-store\r\n") != NULL,
        "POST Cache-Control no-store");

    /* Safe-read error: no-store */
    n = round_trip(port, "GET /api/todos/999 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                   resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "404") && strstr(resp, "Cache-Control: no-store\r\n") != NULL,
        "404 Cache-Control no-store");

    /* Errors */
    n = round_trip(port,
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: 8\r\nConnection: close\r\n\r\n{notjson", resp, sizeof(resp));
    chk(n > 0 && strstr(resp, "400") && strstr(resp, "Invalid JSON"), "invalid JSON -> 400");

    /* Shutdown: signal the whole group (sh + server child). */
    kill(-pid, SIGINT);
    /* best-effort wait */
    for (int i = 0; i < 20; i++) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        usleep(100000);
    }
    kill(-pid, SIGKILL);

    printf("test_integration: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
