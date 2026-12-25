#include "http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* pthread_condattr_setclock() is absent from Apple SDK headers
 * (conds are CLOCK_REALTIME there); elsewhere bind conds to
 * MONOTONIC so timed drains ignore wall-clock jumps. Deadline
 * clocks below must match the cond binding per-platform. */
#if defined(__APPLE__)
#define HTTP_COND_CLOCK CLOCK_REALTIME
#define HTTP_COND_MONOTONIC 0
#else
#define HTTP_COND_CLOCK CLOCK_MONOTONIC
#define HTTP_COND_MONOTONIC 1
#endif

/**
 * @brief NULL-safe strdup (malloc + copy).
 * @param s Source string.
 * @return Owned copy, or NULL for NULL input / OOM.
 */
static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/**
 * @brief Trim leading/trailing whitespace in place.
 * @param s Mutable buffer (modified in place).
 * @return Pointer into @p s at the first non-space character.
 */
static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    return s;
}

/**
 * @brief URL-decode a string in place (`+`->space, `%XX`->byte).
 * @param s Mutable encoded buffer (compacted in place).
 *
 * Invalid `%` sequences (non-hex digits) are copied literally.
 */
static void url_decode_inplace(char *s) {
    char *dst = s;
    for (char *src = s; *src; src++) {
        if (*src == '+') {
            *dst++ = ' ';
        } else if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = { src[1], src[2], '\0' };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 2;
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

/**
 * @brief Parse a query string into req->query[] (URL-decoded).
 * @param req Request being filled (counts capped at HTTP_MAX_QUERY_PARAMS).
 * @param qs Raw query after '?', or NULL/empty for none.
 */
static void parse_query_string(http_request_t *req, const char *qs) {
    if (!qs || !*qs) return;
    char *copy = xstrdup(qs);
    if (!copy) return;

    char *save = NULL;
    for (char *pair = strtok_r(copy, "&", &save); pair && req->query_count < HTTP_MAX_QUERY_PARAMS; pair = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(pair, '=');
        if (!eq) continue;
        *eq = '\0';
        url_decode_inplace(pair);
        url_decode_inplace(eq + 1);
        req->query[req->query_count].key = xstrdup(pair);
        req->query[req->query_count].value = xstrdup(eq + 1);
        req->query_count++;
    }
    free(copy);
}

/**
 * @brief Read one line (through '\n') byte-wise from a socket.
 * @param fd Connected socket.
 * @param[out] buf Destination buffer (NUL-terminated).
 * @param cap Capacity of @p buf.
 * @return Bytes read (incl. '\n' when present); 0 only on clean EOF
 *         before any byte; -1 on error (EINTR is retried).
 */
static ssize_t read_line(int fd, char *buf, size_t cap) {
    size_t idx = 0;
    while (idx + 1 < cap) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n == 0) return (idx == 0) ? 0 : (ssize_t)idx;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        buf[idx++] = c;
        if (c == '\n') break;
    }
    buf[idx] = '\0';
    return (ssize_t)idx;
}

/**
 * @brief Read exactly @p len bytes (EINTR-safe loop).
 * @param fd Connected socket.
 * @param[out] buf Destination buffer.
 * @param len Bytes expected.
 * @return Bytes actually read (< len only on EOF), or -1 on error.
 */
static ssize_t recv_exact(int fd, char *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = recv(fd, buf + total, len - total, 0);
        if (n == 0) return (ssize_t)total;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}

/**
 * @brief Write all @p len bytes (EINTR-safe loop).
 * @param fd Connected socket.
 * @param buf Bytes to send.
 * @param len Byte count.
 * @return 0 on success; -1 on send error.
 */
static int send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

/**
 * @brief Initialize a request struct to the empty state.
 * @param[out] req Struct to zero; keep-alive defaults to true (HTTP/1.1).
 */
void http_request_init(http_request_t *req) {
    memset(req, 0, sizeof(*req));
    req->keep_alive = true;
}

/**
 * @brief Free all owned request strings/body and re-zero the struct.
 * @param req Request to release; safe on a zeroed/failed parse.
 */
void http_request_free(http_request_t *req) {
    for (size_t i = 0; i < req->header_count; i++) {
        free(req->headers[i].key);
        free(req->headers[i].value);
    }
    for (size_t i = 0; i < req->query_count; i++) {
        free(req->query[i].key);
        free(req->query[i].value);
    }
    free(req->body);
    memset(req, 0, sizeof(*req));
}

/**
 * @brief Look up a header by name (case-insensitive, first match wins).
 * @param req Parsed request.
 * @param name Header name, e.g. "Content-Type".
 * @return Owned value string (do not free), or NULL if absent.
 */
const char *http_request_header(const http_request_t *req, const char *name) {
    for (size_t i = 0; i < req->header_count; i++) {
        if (strcasecmp(req->headers[i].key, name) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}

/**
 * @brief Look up a query parameter by name (case-sensitive).
 * @param req Parsed request.
 * @param key Query key, e.g. "done".
 * @return Owned value string (do not free), or NULL if absent.
 */
const char *http_request_query(const http_request_t *req, const char *key) {
    for (size_t i = 0; i < req->query_count; i++) {
        if (strcmp(req->query[i].key, key) == 0) {
            return req->query[i].value;
        }
    }
    return NULL;
}

/**
 * @brief True iff a Transfer-Encoding value contains a `chunked` token.
 * @param hdr Raw header value, e.g. "gzip, chunked" (may be NULL).
 * @return true if any comma-separated token equals chunked (any case).
 */
static bool strcasestr_token_chunked(const char *hdr) {
    char *copy = xstrdup(hdr);
    if (!copy) return false;
    bool found = false;
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim_ws(tok);
        if (strcasecmp(t, "chunked") == 0) {
            found = true;
            break;
        }
    }
    free(copy);
    return found;
}

/**
 * @brief Decode a chunked request body into req->body.
 *
 * Per chunk: hex size line (`;ext` stripped) -> payload -> trailing
 * CRLF. A 0-size chunk ends the body; trailer headers are then
 * consumed to the blank line. Accumulates into a doubling buffer.
 *
 * @param client_fd Connected socket positioned at the first chunk.
 * @param[out] req Receives owned body + body_len on success.
 * @return 0 ok; -1 parse/I/O/OOM (buffer freed); -2 over HTTP_MAX_BODY_SIZE.
 */
static int read_chunked_body(int client_fd, http_request_t *req) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;

    for (;;) {
        char size_line[512];
        ssize_t n = read_line(client_fd, size_line, sizeof(size_line));
        if (n <= 0) { free(buf); return -1; }

        /* Strip optional chunk extensions (;...) and CRLF */
        char *semi = strchr(size_line, ';');
        if (semi) *semi = '\0';

        errno = 0;
        char *end = NULL;
        unsigned long long chunk_size = strtoull(size_line, &end, 16);
        if (errno != 0 || end == size_line) { free(buf); return -1; }

        if (chunk_size == 0) {
            /* Consume trailing headers until empty line */
            for (;;) {
                char trailer[4096];
                ssize_t tn = read_line(client_fd, trailer, sizeof(trailer));
                if (tn <= 0) { free(buf); return -1; }
                if (strcmp(trailer, "\r\n") == 0 || strcmp(trailer, "\n") == 0) break;
            }
            break;
        }

        if (len + (size_t)chunk_size > HTTP_MAX_BODY_SIZE) {
            free(buf);
            return -2;
        }

        while (len + (size_t)chunk_size + 1 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return -1; }
            buf = nb;
        }

        ssize_t got = recv_exact(client_fd, buf + len, (size_t)chunk_size);
        if (got != (ssize_t)chunk_size) { free(buf); return -1; }
        len += (size_t)chunk_size;

        /* Consume chunk CRLF */
        char crlf[4];
        ssize_t cn = read_line(client_fd, crlf, sizeof(crlf));
        if (cn <= 0) { free(buf); return -1; }
    }

    buf[len] = '\0';
    req->body = buf;
    req->body_len = len;
    return 0;
}

/**
 * @brief Parse one request (line, headers, body) from a socket.
 * @param client_fd Connected socket to read from.
 * @param[out] req Receives the parsed request.
 * @return 0 on success; -1 on parse/I/O/OOM failure; -2 if the body
 *         exceeds HTTP_MAX_BODY_SIZE. Caller must http_request_free().
 */
int http_parse_request(int client_fd, http_request_t *req) {
    http_request_init(req);

    socklen_t addr_len = sizeof(struct sockaddr_in);
    struct sockaddr_in peer;
    if (getpeername(client_fd, (struct sockaddr *)&peer, &addr_len) == 0) {
        inet_ntop(AF_INET, &peer.sin_addr, req->client_ip, sizeof(req->client_ip));
    }

    char line[4096];
    ssize_t n = read_line(client_fd, line, sizeof(line));
    if (n <= 0) return -1;

    char *method = strtok(line, " \t\r\n");
    char *target = strtok(NULL, " \t\r\n");
    char *version = strtok(NULL, " \t\r\n");
    if (!method || !target || !version) return -1;

    snprintf(req->method, sizeof(req->method), "%s", method);
    snprintf(req->raw_target, sizeof(req->raw_target), "%s", target);
    snprintf(req->version, sizeof(req->version), "%s", version);

    char *qmark = strchr(target, '?');
    if (qmark) {
        *qmark = '\0';
        parse_query_string(req, qmark + 1);
    }
    snprintf(req->path, sizeof(req->path), "%s", target);
    url_decode_inplace(req->path);

    while ((n = read_line(client_fd, line, sizeof(line))) > 0) {
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) break;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *k = trim_ws(line);
        char *v = trim_ws(colon + 1);
        if (req->header_count < HTTP_MAX_HEADERS) {
            req->headers[req->header_count].key = xstrdup(k);
            req->headers[req->header_count].value = xstrdup(v);
            req->header_count++;
        }
    }
    if (n < 0) return -1;

    const char *conn = http_request_header(req, "Connection");
    if (strcmp(req->version, "HTTP/1.0") == 0) {
        req->keep_alive = (conn && strcasecmp(conn, "keep-alive") == 0);
    } else {
        req->keep_alive = !(conn && strcasecmp(conn, "close") == 0);
    }

    const char *te = http_request_header(req, "Transfer-Encoding");
    const char *cl = http_request_header(req, "Content-Length");

    if (te && strcasestr_token_chunked(te)) {
        int crc = read_chunked_body(client_fd, req);
        if (crc != 0) return crc;
    } else if (cl) {
        size_t content_len = (size_t)strtoull(cl, NULL, 10);
        if (content_len > HTTP_MAX_BODY_SIZE) return -2;
        if (content_len > 0) {
            req->body = malloc(content_len + 1);
            if (!req->body) return -1;
            ssize_t got = recv_exact(client_fd, req->body, content_len);
            if (got != (ssize_t)content_len) return -1;
            req->body[content_len] = '\0';
            req->body_len = content_len;
        }
    }
    return 0;
}

/**
 * @brief Initialize a response to `200 OK` with no headers/body.
 * @param[out] res Struct to zero and default.
 */
void http_response_init(http_response_t *res) {
    memset(res, 0, sizeof(*res));
    res->status_code = 200;
    snprintf(res->status_text, sizeof(res->status_text), "OK");
}

/**
 * @brief Free owned headers (and body iff owns_body), then re-zero.
 * @param res Response to release.
 */
void http_response_free(http_response_t *res) {
    for (size_t i = 0; i < res->header_count; i++) {
        free(res->headers[i].key);
        free(res->headers[i].value);
    }
    if (res->owns_body) free(res->body);
    memset(res, 0, sizeof(*res));
}

/**
 * @brief Set the status code and reason phrase.
 * @param res Response to update.
 * @param code Numeric status, e.g. 404.
 * @param text Reason phrase (copied; NULL -> empty string).
 */
void http_response_set_status(http_response_t *res, int code, const char *text) {
    res->status_code = code;
    snprintf(res->status_text, sizeof(res->status_text), "%s", text ? text : "");
}

/**
 * @brief Set a header, replacing any existing one (case-insensitive).
 * @param res Response to update.
 * @param name Header name (copied).
 * @param value Header value (copied).
 */
void http_response_set_header(http_response_t *res, const char *name, const char *value) {
    for (size_t i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->headers[i].key, name) == 0) {
            free(res->headers[i].value);
            res->headers[i].value = xstrdup(value);
            return;
        }
    }
    if (res->header_count < HTTP_MAX_HEADERS) {
        res->headers[res->header_count].key = xstrdup(name);
        res->headers[res->header_count].value = xstrdup(value);
        res->header_count++;
    }
}

/**
 * @brief Copy a body into owned storage and set Content-Type.
 * @param res Response to update (previous owned body is freed).
 * @param content_type MIME type to set, or NULL to leave unset.
 * @param body Bytes to copy (may be NULL when len is 0).
 * @param len Exact byte count to copy.
 */
void http_response_set_body(http_response_t *res, const char *content_type, const char *body, size_t len) {
    if (res->owns_body) free(res->body);
    res->body = malloc(len + 1);
    if (res->body && len > 0) memcpy(res->body, body, len);
    if (res->body) res->body[len] = '\0';
    res->body_len = len;
    res->owns_body = true;
    if (content_type) http_response_set_header(res, "Content-Type", content_type);
}

/**
 * @brief Set a JSON response: status phrase by code + copied body.
 * @param res Response to update.
 * @param status_code e.g. 201/400/404/500 (unknown codes use "OK").
 * @param json JSON text (NULL/empty -> "{}").
 */
void http_response_set_json(http_response_t *res, int status_code, const char *json) {
    const char *text = "OK";
    if (status_code == 201) text = "Created";
    else if (status_code == 204) text = "No Content";
    else if (status_code == 400) text = "Bad Request";
    else if (status_code == 404) text = "Not Found";
    else if (status_code == 500) text = "Internal Server Error";
    http_response_set_status(res, status_code, text);
    http_response_set_body(res, "application/json; charset=utf-8", json ? json : "{}", json ? strlen(json) : 2);
}

/**
 * @brief Send one chunked frame: `<hex>\r\n<data>\r\n`.
 * @param fd Connected socket (headers already sent).
 * @param data Payload bytes.
 * @param len Payload length (0 sends an empty frame).
 * @return 0 on success; -1 on send failure.
 */
static int send_chunk_frame(int fd, const void *data, size_t len) {
    char size_hdr[32];
    int n = snprintf(size_hdr, sizeof(size_hdr), "%zx\r\n", len);
    if (n <= 0) return -1;
    if (send_all(fd, size_hdr, (size_t)n) != 0) return -1;
    if (len > 0 && data) {
        if (send_all(fd, data, len) != 0) return -1;
    }
    return send_all(fd, "\r\n", 2);
}

/**
 * @brief Send one chunked-transfer frame (`<hex>\r\n<data>\r\n`).
 * @param client_fd Connected socket (headers must already be sent).
 * @param data Payload bytes (ignored when len is 0).
 * @param len Payload length; 0 is a no-op.
 * @return 0 on success; -1 on send failure.
 */
int http_send_chunk(int client_fd, const void *data, size_t len) {
    if (len == 0) return 0;
    return send_chunk_frame(client_fd, data, len);
}

/**
 * @brief Terminate a chunked response (`0\r\n\r\n`).
 * @param client_fd Connected socket.
 * @return 0 on success; -1 on send failure.
 */
int http_finish_chunked(int client_fd) {
    return send_all(client_fd, "0\r\n\r\n", 5);
}

/**
 * @brief Send only the status line and headers (no body framing yet).
 * @param client_fd Connected socket.
 * @param res Response carrying status/headers (body ignored).
 * @param keep_alive Advertised Connection header.
 * @return 0 on success; -1 on send failure.
 */
int http_send_headers(int client_fd, http_response_t *res, bool keep_alive) {
    char header_buf[8192];
    int offset = snprintf(header_buf, sizeof(header_buf),
        "HTTP/1.1 %d %s\r\n",
        res->status_code, res->status_text);

    if (res->chunked) {
        offset += snprintf(header_buf + offset, sizeof(header_buf) - (size_t)offset,
            "Transfer-Encoding: chunked\r\n");
    } else {
        offset += snprintf(header_buf + offset, sizeof(header_buf) - (size_t)offset,
            "Content-Length: %zu\r\n", res->body_len);
    }

    offset += snprintf(header_buf + offset, sizeof(header_buf) - (size_t)offset,
        "Connection: %s\r\n", keep_alive ? "keep-alive" : "close");

    for (size_t i = 0; i < res->header_count && offset < (int)sizeof(header_buf) - 128; i++) {
        if (strcasecmp(res->headers[i].key, "Content-Length") == 0 ||
            strcasecmp(res->headers[i].key, "Transfer-Encoding") == 0 ||
            strcasecmp(res->headers[i].key, "Connection") == 0) continue;
        offset += snprintf(header_buf + offset, sizeof(header_buf) - (size_t)offset,
            "%s: %s\r\n", res->headers[i].key, res->headers[i].value);
    }
    offset += snprintf(header_buf + offset, sizeof(header_buf) - (size_t)offset, "\r\n");

    return send_all(client_fd, header_buf, (size_t)offset);
}

/**
 * @brief Send a complete response (headers + framed buffered body).
 * @param client_fd Connected socket.
 * @param res Response to send (chunked framing iff res->chunked).
 * @param keep_alive Advertised Connection header.
 * @return 0 on success; -1 on send failure.
 */
int http_send_response(int client_fd, http_response_t *res, bool keep_alive) {
    if (http_send_headers(client_fd, res, keep_alive) != 0) return -1;

    if (res->chunked) {
        if (res->body_len > 0 && res->body) {
            /* Split buffered body into 1024-byte chunks for testing/framing */
            const size_t step = 1024;
            size_t off = 0;
            while (off < res->body_len) {
                size_t n = res->body_len - off;
                if (n > step) n = step;
                if (send_chunk_frame(client_fd, res->body + off, n) != 0) return -1;
                off += n;
            }
        }
        return http_finish_chunked(client_fd);
    }

    if (res->body_len > 0 && res->body) {
        if (send_all(client_fd, res->body, res->body_len) != 0) return -1;
    }
    return 0;
}

/**
 * @brief Guess a MIME type from a path's extension (case-insensitive).
 * @param path File path or URL path (only the suffix matters).
 * @return Static MIME string; "application/octet-stream" if unknown.
 */
const char *http_guess_mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (strcasecmp(dot, ".html") == 0) return "text/html; charset=utf-8";
    if (strcasecmp(dot, ".css") == 0)  return "text/css; charset=utf-8";
    if (strcasecmp(dot, ".js") == 0)   return "application/javascript; charset=utf-8";
    if (strcasecmp(dot, ".json") == 0) return "application/json; charset=utf-8";
    if (strcasecmp(dot, ".png") == 0)  return "image/png";
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
    if (strcasecmp(dot, ".gif") == 0)  return "image/gif";
    if (strcasecmp(dot, ".svg") == 0)  return "image/svg+xml";
    if (strcasecmp(dot, ".ico") == 0)  return "image/x-icon";
    return "application/octet-stream";
}

/**
 * @brief Serve a file from a static root directory.
 * @param client_fd Connected socket.
 * @param root_dir Static root, e.g. "./public".
 * @param url_path Decoded request path (must start with `/`).
 * @param keep_alive Advertised Connection header for the file response.
 * @return 0 sent; 1 not found / is a directory; -1 on I/O error.
 */
int http_serve_static_file(int client_fd, const char *root_dir, const char *url_path, bool keep_alive) {
    char rel[HTTP_MAX_PATH_LEN];
    if (strcmp(url_path, "/") == 0) {
        snprintf(rel, sizeof(rel), "/index.html");
    } else {
        snprintf(rel, sizeof(rel), "%s", url_path);
    }
    if (strstr(rel, "..") != NULL) {
        http_response_t res;
        http_response_init(&res);
        http_response_set_json(&res, 400, "{\"error\":\"Invalid path\"}");
        int rc = http_send_response(client_fd, &res, false);
        http_response_free(&res);
        return rc;
    }

    char full_path[HTTP_MAX_PATH_LEN * 2];
    snprintf(full_path, sizeof(full_path), "%s%s", root_dir, rel);

    struct stat st;
    if (stat(full_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        return 1; /* Not found in static dir */
    }

    int fd = open(full_path, O_RDONLY);
    if (fd < 0) return 1;

    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) { close(fd); return -1; }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n < 0) { free(buf); return -1; }
    buf[n] = '\0';

    http_response_t res;
    http_response_init(&res);
    http_response_set_body(&res, http_guess_mime_type(full_path), buf, (size_t)n);
    free(buf);

    int rc = http_send_response(client_fd, &res, keep_alive);
    http_response_free(&res);
    return rc;
}

typedef struct {
    http_server_t *srv;
    int client_fd;
    pthread_t self;
} client_ctx_t;

/**
 * @brief Configure per-connection socket timeouts for graceful drain.
 *
 * Idle keep-alive reads time out after 5s (http_parse_request returns
 * -1 and the thread exits); sends time out after 10s so a stuck peer
 * cannot pin a thread past the shutdown budget.
 *
 * @param fd Client socket to configure.
 */
static void set_client_timeouts(int fd) {
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = 10;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/**
 * @brief Register a client thread/fd pair for shutdown tracking.
 *
 * @param srv Owning server.
 * @param th  Joinable thread id just created.
 * @param fd  Client fd handed to that thread.
 * @return true if registered; false on OOM (caller must still handle the thread).
 */
static bool track_client(http_server_t *srv, pthread_t th, int fd) {
    pthread_mutex_lock(&srv->mutex);
    if (srv->thread_count == srv->thread_capacity) {
        size_t want = srv->thread_capacity ? srv->thread_capacity * 2 : 16;
        pthread_t *nt = realloc(srv->threads, want * sizeof(*nt));
        int *nf = realloc(srv->active_fds, want * sizeof(*nf));
        if (!nt || !nf) {
            pthread_mutex_unlock(&srv->mutex);
            return false;
        }
        srv->threads = nt;
        srv->active_fds = nf;
        srv->thread_capacity = want;
    }
    srv->threads[srv->thread_count] = th;
    srv->active_fds[srv->thread_count] = fd;
    srv->thread_count++;
    pthread_mutex_unlock(&srv->mutex);
    return true;
}

/**
 * @brief Remove a finished client thread from the tracking arrays.
 * @param srv Owning server.
 * @param th  Thread id of the exiting client thread.
 * @param fd  Its client fd (already closed by the thread).
 */
static void untrack_client(http_server_t *srv, pthread_t th, int fd) {
    pthread_mutex_lock(&srv->mutex);
    for (size_t i = 0; i < srv->thread_count; i++) {
        if (srv->active_fds[i] == fd &&
            (pthread_equal(srv->threads[i], th) || th == (pthread_t)0)) {
            pthread_t done_th = srv->threads[i];
            size_t last = srv->thread_count - 1;
            srv->threads[i] = srv->threads[last];
            srv->active_fds[i] = srv->active_fds[last];
            srv->thread_count--;
            /* Retain the handle for stop() to join: dropping it here
             * leaks finished-but-unjoined threads (TSan thread leak;
             * handles accumulate until process exit). Skipped once
             * stop() claimed teardown: its pre-wait snapshot already
             * holds this handle (joining twice would abort). */
            if (!srv->stopped && srv->finished_count == srv->finished_capacity) {
                size_t want = srv->finished_capacity ? srv->finished_capacity * 2 : 16;
                pthread_t *nf = realloc(srv->finished, want * sizeof(*nf));
                if (nf) {
                    srv->finished = nf;
                    srv->finished_capacity = want;
                }
            }
            if (!srv->stopped && srv->finished_count < srv->finished_capacity) {
                srv->finished[srv->finished_count++] = done_th;
            }
            break;
        }
    }
    if (srv->thread_count == 0) {
        pthread_cond_broadcast(&srv->drained);
    }
    pthread_mutex_unlock(&srv->mutex);
}

/**
 * @brief Register a live client socket (caller holds clients_lock).
 *
 * Dense-array append at index active_clients, growing client_fds
 * exponentially (64→128→…) when full. On realloc failure nothing
 * is registered (fixed -1) and the caller closes the fd — no slot
 * leak, counter unchanged.
 *
 * @param srv Owning server.
 * @param fd Client socket fd.
 * @return 0 on success; -1 on allocation failure.
 */
static int register_client_locked(http_server_t *srv, int fd) {
    if (srv->active_clients == srv->client_fds_cap) {
        size_t new_cap = (srv->client_fds_cap == 0) ? 64 : srv->client_fds_cap * 2;
        int *grown = realloc(srv->client_fds, new_cap * sizeof(int));
        if (!grown) return -1;
        srv->client_fds = grown;
        srv->client_fds_cap = new_cap;
    }
    srv->client_fds[srv->active_clients++] = fd;
    return 0;
}

/**
 * @brief Find a socket's registry index (caller holds clients_lock).
 * @param srv Owning server.
 * @param fd Socket fd to locate.
 * @return Index in [0, active_clients), or (size_t)-1 when absent.
 */
static size_t find_client_slot_locked(http_server_t *srv, int fd) {
    for (size_t i = 0; i < srv->active_clients; i++) {
        if (srv->client_fds[i] == fd) return i;
    }
    return (size_t)-1;
}

/**
 * @brief Client-thread epilogue: close fd, untrack, deregister.
 *
 * Order: fds close+untrack first (fd number may be reused at once),
 * then under clients_lock the dense slot is swap-removed (last
 * entry overwrites) and the counter drops with a broadcast at
 * zero — waiters never observe zero while this thread holds
 * resources. Also the create-failure rollback (th==0: untrack no-ops).
 *
 * @param srv Owning server.
 * @param th  This thread's id (for untrack matching; 0 on rollback).
 * @param fd  Client fd to close (ownership transferred here).
 */
static void client_thread_finish(http_server_t *srv, pthread_t th, int fd) {
    close(fd);
    untrack_client(srv, th, fd);
    if (srv->clients_sync_ready) {
        pthread_mutex_lock(&srv->clients_lock);
        size_t idx = find_client_slot_locked(srv, fd);
        if (idx != (size_t)-1) {
            srv->client_fds[idx] = srv->client_fds[srv->active_clients - 1];
            srv->active_clients--;
        }
        if (srv->active_clients == 0) {
            pthread_cond_broadcast(&srv->clients_zero);
        }
        /* A slot just freed: wake a cap-parked accept loop. */
        pthread_cond_signal(&srv->clients_under_cap);
        pthread_mutex_unlock(&srv->clients_lock);
    }
}

/**
 * @brief Per-connection thread: parse -> callback -> send loop.
 *
 * Loops while keep-alive holds; a -2 parse (oversized body) gets a
 * 400 + close, any other parse failure just closes. Always frees the
 * ctx and closes the fd on exit. Takes ownership of @p arg.
 *
 * @param arg client_ctx_t (server + fd), freed here.
 * @return Always NULL (pthread convention).
 */
static void *client_thread(void *arg) {
    client_ctx_t *ctx = arg;
    http_server_t *srv = ctx->srv;
    int fd = ctx->client_fd;
    pthread_t self = ctx->self;
    free(ctx);
    set_client_timeouts(fd);

    while (srv->running) {
        http_request_t req;
        int prc = http_parse_request(fd, &req);
        if (prc == -2) {
            http_response_t res;
            http_response_init(&res);
            http_response_set_json(&res, 400, "{\"error\":\"Payload too large\"}");
            http_send_response(fd, &res, false);
            http_response_free(&res);
            http_request_free(&req);
            break;
        }
        if (prc != 0) {
            http_request_free(&req);
            break;
        }

        http_response_t res;
        http_response_init(&res);
        if (srv->on_request) {
            srv->on_request(fd, &req, &res, srv->user_data);
        }
        /* During shutdown, answer but do not keep the connection open. */
        bool ka = req.keep_alive && srv->running;
        http_send_response(fd, &res, ka);
        http_response_free(&res);
        http_request_free(&req);
        if (!ka) break;
    }

    client_thread_finish(srv, self, fd);
    return NULL;
}

/**
 * @brief Create the listening socket (socket/bind/listen).
 * @param[out] srv Server struct to initialize.
 * @param port TCP port to bind (INADDR_ANY).
 * @param backlog listen() queue length (<=0 -> 64).
 * @param cb Per-request callback (may be NULL).
 * @param user_data Opaque pointer forwarded to cb.
 * @return 0 on success; -1 on failure (listen fd closed).
 */
int http_server_init(http_server_t *srv, int port, int backlog, http_connection_cb cb, void *user_data) {
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = -1; /* -1 = none; set under listen_lock on success */
    srv->port = port;
    srv->backlog = backlog > 0 ? backlog : 64;
    srv->on_request = cb;
    srv->user_data = user_data;
    pthread_mutex_init(&srv->mutex, NULL);
    /* drained bound to HTTP_COND_CLOCK: stop()'s timedwait deadline
     * uses the same clock (MONOTONIC off-Apple; REALTIME on Apple). */
    {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
#if HTTP_COND_MONOTONIC
        pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
#endif
        pthread_cond_init(&srv->drained, &cattr);
        pthread_condattr_destroy(&cattr);
    }

    /* client_fds/client_fds_cap/active_clients stay zeroed (memset
     * above): the dense registry grows on first registration. */
    if (pthread_mutex_init(&srv->clients_lock, NULL) != 0) goto fail_sync;
    /* MONOTONIC cond clock (off-Apple): timed drains must not jump
     * with wall time. On Apple the cond stays REALTIME and deadlines
     * below use CLOCK_REALTIME to match. Both clients conds share it. */
    {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
#if HTTP_COND_MONOTONIC
        pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
#endif
        int crc = pthread_cond_init(&srv->clients_zero, &cattr);
        int crc2 = (crc == 0) ? pthread_cond_init(&srv->clients_under_cap, &cattr) : -1;
        pthread_condattr_destroy(&cattr);
        if (crc != 0 || crc2 != 0) {
            if (crc == 0) pthread_cond_destroy(&srv->clients_zero);
            pthread_mutex_destroy(&srv->clients_lock);
            goto fail_sync;
        }
    }
    srv->clients_sync_ready = true;

    if (pthread_mutex_init(&srv->listen_lock, NULL) != 0) {
        http_server_wait_clients(srv); /* no-op: zero clients yet */
        pthread_cond_destroy(&srv->clients_under_cap);
        pthread_cond_destroy(&srv->clients_zero);
        pthread_mutex_destroy(&srv->clients_lock);
        srv->clients_sync_ready = false;
        goto fail_sync;
    }
    srv->listen_lock_ready = true;

    srv->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv->listen_fd < 0) goto fail;

    int opt = 1;
    setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
    if (listen(srv->listen_fd, srv->backlog) < 0) goto fail;
    return 0;

fail:
    http_server_stop(srv);
    if (srv->listen_lock_ready) {
        pthread_mutex_destroy(&srv->listen_lock);
        srv->listen_lock_ready = false;
    }
    if (srv->clients_sync_ready) {
        pthread_cond_destroy(&srv->clients_under_cap);
        pthread_cond_destroy(&srv->clients_zero);
        pthread_mutex_destroy(&srv->clients_lock);
        srv->clients_sync_ready = false;
    }
    return -1;

fail_sync:
    pthread_mutex_destroy(&srv->mutex);
    pthread_cond_destroy(&srv->drained);
    return -1;
}

/**
 * @brief Set the application-wide active-thread cap (0 = unbounded).
 * @param srv Server from http_server_init() (NULL-safe).
 * @param max_threads Maximum concurrent client threads (0 = none).
 */
void http_server_set_max_threads(http_server_t *srv, size_t max_threads) {
    if (!srv) return;
    if (srv->clients_sync_ready) pthread_mutex_lock(&srv->clients_lock);
    srv->max_active_threads = max_threads;
    if (srv->clients_sync_ready) {
        pthread_cond_broadcast(&srv->clients_under_cap);
        pthread_mutex_unlock(&srv->clients_lock);
    }
}

/**
 * @brief Accept loop: one joinable, tracked thread per connection.
 *
 * Admission: when max_active_threads > 0 and active_clients is at
 * the cap, the loop parks on clients_under_cap (the just-accepted
 * fd stays open in the backlog path — never dropped). Threads are
 * joined by http_server_stop() during graceful drain.
 * @param srv Running server from http_server_init().
 * @return 0 on clean stop (http_server_stop); -1 on fatal accept error.
 */
int http_server_run(http_server_t *srv) {
    srv->running = true;
    while (srv->running) {
        int client_fd = accept(srv->listen_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        client_ctx_t *ctx = malloc(sizeof(*ctx));
        if (!ctx) { close(client_fd); continue; }
        ctx->srv = srv;
        ctx->client_fd = client_fd;

        /* Count BEFORE create (under clients_lock, re-checking
         * running): a concurrent wait_clients() can never observe
         * zero while this thread is about to start. Global cap:
         * park here (fd held open, backlog absorbs the queue)
         * until a slot frees, the cap is raised, or stop fires. */
        pthread_mutex_lock(&srv->clients_lock);
        while (srv->running &&
               srv->max_active_threads > 0 &&
               srv->active_clients >= srv->max_active_threads) {
            pthread_cond_wait(&srv->clients_under_cap, &srv->clients_lock);
        }
        if (!srv->running || register_client_locked(srv, client_fd) != 0) {
            bool stopping = !srv->running;
            pthread_mutex_unlock(&srv->clients_lock);
            free(ctx);
            close(client_fd); /* never registered: finisher would double-close */
            if (stopping) break;
            continue; /* realloc failure: drop this one connection */
        }
        pthread_mutex_unlock(&srv->clients_lock);

        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, ctx) != 0) {
            /* Roll back through the same epilogue (frees slot +
             * counter + fd exactly once; untrack with th=0 no-ops). */
            free(ctx);
            client_thread_finish(srv, (pthread_t)0, client_fd);
            continue;
        }
        ctx->self = th; /* Thread may read this before assignment on a lost
                           * race; untrack_client also matches on fd alone
                           * when pthread_equal fails, so it stays correct. */
        if (!track_client(srv, th, client_fd)) {
            /* OOM tracking: detach so the thread still owns its ctx/fd. */
            pthread_detach(th);
        }
    }
    return srv->running ? -1 : 0;
}

/**
 * @brief Wake the accept loop without closing the listener.
 *
 * Clears `running` and shutdown()s listen_fd under listen_lock, so
 * a concurrent http_server_stop() close cannot race the fd value.
 * Signal-handler caveat: shutdown() is async-signal-safe, but
 * listen_lock is a pthread mutex (not) — in-tree use is handler-only
 * wakeup while stop() (main thread) is the sole closer; see main.c.
 *
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_shutdown_listener(http_server_t *srv) {
    if (!srv) return;
    srv->running = false;
    if (srv->listen_lock_ready) pthread_mutex_lock(&srv->listen_lock);
    if (srv->listen_fd >= 0) {
        (void)shutdown(srv->listen_fd, SHUT_RDWR);
    }
    if (srv->listen_lock_ready) pthread_mutex_unlock(&srv->listen_lock);
}

/**
 * @brief Block until every in-flight client thread has finished.
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_wait_clients(http_server_t *srv) {
    if (!srv || !srv->clients_sync_ready) return;
    pthread_mutex_lock(&srv->clients_lock);
    while (srv->active_clients > 0) {
        pthread_cond_wait(&srv->clients_zero, &srv->clients_lock);
    }
    pthread_mutex_unlock(&srv->clients_lock);
}

/**
 * @brief Force-close every registered lingering socket (lock held).
 *
 * shutdown(SHUT_RDWR) only — never close(): each client_thread
 * unwinds its recv/send loop and performs the sole close+decrement
 * in client_thread_finish. A socket already shut down by its peer
 * (ENOTCONN) still counts: the slot was lingering at the deadline.
 *
 * @param srv Owning server (clients_lock held).
 * @return Number of sockets successfully shut down.
 */
static size_t force_shutdown_active_sockets_locked(http_server_t *srv) {
    size_t forced = 0;
    for (size_t i = 0; i < srv->active_clients; i++) {
        int fd = srv->client_fds[i];
        if (fd >= 0) {
            if (shutdown(fd, SHUT_RDWR) == 0 || errno == ENOTCONN) {
                forced++;
            }
        }
    }
    return forced;
}

/**
 * @brief Timed drain: wait up to timeout_ms, then force-close lingerers.
 * @param srv Server from http_server_init() (NULL-safe).
 * @param timeout_ms Drain budget in milliseconds (0 = immediate check).
 * @param[out] timed_out_out Optional deadline-expired flag.
 * @return Number of lingering sockets force-closed (0 = clean drain).
 */
size_t http_server_wait_clients_timeout(http_server_t *srv,
                                        unsigned int timeout_ms,
                                        bool *timed_out_out) {
    if (timed_out_out) *timed_out_out = false;
    if (!srv || !srv->clients_sync_ready) return 0;

    struct timespec deadline;
    clock_gettime(HTTP_COND_CLOCK, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)((timeout_ms % 1000U) * 1000000L);
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&srv->clients_lock);
    bool timed_out = false;
    while (srv->active_clients > 0) {
        int rc = pthread_cond_timedwait(&srv->clients_zero, &srv->clients_lock, &deadline);
        if (rc == ETIMEDOUT) {
            timed_out = true;
            break;
        }
    }

    size_t forced_count = 0;
    if (timed_out && srv->active_clients > 0) {
        forced_count = force_shutdown_active_sockets_locked(srv);
        /* Unbounded second phase: every registered socket was shut
         * down above; wait for threads to unwind + deregister. */
        while (srv->active_clients > 0) {
            pthread_cond_wait(&srv->clients_zero, &srv->clients_lock);
        }
    }
    pthread_mutex_unlock(&srv->clients_lock);

    if (timed_out_out) *timed_out_out = timed_out;
    return forced_count;
}

/**
 * @brief Gracefully stop: close listener, drain clients, join threads.
 *
 * Steps: (1) clear `running` and shut down the listen fd (wakes the
 * accept loop); (2) shutdown() every tracked client fd so idle
 * keep-alive threads wake immediately while in-flight handlers keep
 * their sockets for sending; (3) wait up to the drain budget for
 * thread_count to reach 0; (4) force-close stragglers past the
 * deadline; (5) join every tracked thread and free the arrays.
 * Idempotent, and safe when no client ever connected.
 *
 * @param srv Server to stop.
 */
void http_server_stop(http_server_t *srv) {
    if (!srv) return;
    /* Exactly-once claim: repeat calls (destroy after stop, atexit
     * net) must not re-destroy mutex/drained. */
    pthread_mutex_lock(&srv->mutex);
    if (srv->stopped) {
        pthread_mutex_unlock(&srv->mutex);
        return;
    }
    srv->stopped = true;
    pthread_mutex_unlock(&srv->mutex);
    srv->running = false;
    /* Wake a cap-parked accept loop so it observes !running. */
    if (srv->clients_sync_ready) {
        pthread_mutex_lock(&srv->clients_lock);
        pthread_cond_broadcast(&srv->clients_under_cap);
        pthread_mutex_unlock(&srv->clients_lock);
    }
    /* Own the fd under listen_lock: a handler-side shutdown_listener
     * wakeup cannot observe a half-closed/reused value. */
    if (srv->listen_lock_ready) pthread_mutex_lock(&srv->listen_lock);
    if (srv->listen_fd >= 0) {
        int lfd = srv->listen_fd;
        srv->listen_fd = -1;
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
    if (srv->listen_lock_ready) pthread_mutex_unlock(&srv->listen_lock);

    int budget = srv->drain_deadline_sec > 0 ? srv->drain_deadline_sec
                                             : HTTP_SHUTDOWN_DRAIN_SECONDS;

    /* Wake idle clients; in-flight handlers still own their fds.
     * Snapshot join handles FIRST (under the same lock hold): threads
     * that finish during the wait untrack themselves, and a post-wait
     * snapshot would lose their handles (never joined = TSan leak). */
    pthread_mutex_lock(&srv->mutex);
    size_t n = srv->thread_count;
    pthread_t *join_list = NULL;
    if (n > 0) {
        join_list = malloc(n * sizeof(*join_list));
        if (join_list) {
            memcpy(join_list, srv->threads, n * sizeof(*join_list));
        }
    }
    for (size_t i = 0; i < srv->thread_count; i++) {
        shutdown(srv->active_fds[i], SHUT_RD);
    }
    struct timespec deadline;
    clock_gettime(HTTP_COND_CLOCK, &deadline); /* drained cond bound to same clock (init) */
    deadline.tv_sec += budget;
    while (srv->thread_count > 0) {
        if (pthread_cond_timedwait(&srv->drained, &srv->mutex, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    /* Past the deadline: force-close whatever remains. */
    if (srv->thread_count > 0) {
        for (size_t i = 0; i < srv->thread_count; i++) {
            shutdown(srv->active_fds[i], SHUT_RDWR);
            close(srv->active_fds[i]);
        }
    }
    pthread_mutex_unlock(&srv->mutex);

    for (size_t i = 0; i < n; i++) {
        if (join_list) pthread_join(join_list[i], NULL);
    }
    free(join_list);

    /* Join threads that finished (and untracked) before stop ran. */
    pthread_mutex_lock(&srv->mutex);
    size_t fn = srv->finished_count;
    pthread_t *fin_list = srv->finished;
    srv->finished = NULL;
    srv->finished_count = 0;
    srv->finished_capacity = 0;
    pthread_mutex_unlock(&srv->mutex);
    for (size_t i = 0; i < fn; i++) {
        pthread_join(fin_list[i], NULL);
    }
    free(fin_list);

    pthread_mutex_lock(&srv->mutex);
    free(srv->threads);
    free(srv->active_fds);
    srv->threads = NULL;
    srv->active_fds = NULL;
    srv->thread_count = 0;
    srv->thread_capacity = 0;
    pthread_mutex_unlock(&srv->mutex);
    pthread_mutex_destroy(&srv->mutex);
    pthread_cond_destroy(&srv->drained);
}

/**
 * @brief Final teardown: stop, drain, then free registry + sync prims.
 *
 * stop() first (joins tracked threads; its mutex/drained destroys
 * are safe to repeat — guarded by NULL/zero checks below via the
 * ready flags + thread_count==0 re-entry), then wait_clients()
 * (detached fallbacks), then free client_fds under clients_lock
 * and destroy both new syncs. Idempotent: ready flags clear on
 * first destroy, so the atexit path's second call no-ops.
 *
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_destroy(http_server_t *srv) {
    if (!srv) return;
    http_server_stop(srv);
    http_server_wait_clients(srv);

    if (srv->clients_sync_ready) {
        pthread_mutex_lock(&srv->clients_lock);
        free(srv->client_fds);
        srv->client_fds = NULL;
        srv->client_fds_cap = 0;
        pthread_mutex_unlock(&srv->clients_lock);

        pthread_cond_destroy(&srv->clients_under_cap);
        pthread_cond_destroy(&srv->clients_zero);
        pthread_mutex_destroy(&srv->clients_lock);
        srv->clients_sync_ready = false;
    }

    if (srv->listen_lock_ready) {
        pthread_mutex_destroy(&srv->listen_lock);
        srv->listen_lock_ready = false;
    }
}
