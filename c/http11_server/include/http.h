#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>
#include <stdbool.h>
#include <pthread.h>

#define HTTP_MAX_HEADERS     64   /* Max headers stored per request/response */
#define HTTP_MAX_QUERY_PARAMS 32  /* Max query-string pairs stored */
#define HTTP_MAX_METHOD_LEN  16   /* Bytes incl. NUL for the method token */
#define HTTP_MAX_PATH_LEN    1024 /* Bytes incl. NUL for path / target */
#define HTTP_MAX_BODY_SIZE   (4 * 1024 * 1024) /* Request body cap; larger -> -2/413-style 400 */

/** @brief One owned key/value pair (header or query parameter). */
typedef struct {
    char *key;   /**< Owned header/query name (freed by *_free). */
    char *value; /**< Owned header/query value (freed by *_free). */
} http_kv_t;

/**
 * @brief Fully parsed HTTP request.
 *
 * Owned strings in `headers`/`query` and the `body` buffer are freed
 * by http_request_free(). `raw_target` keeps the undecoded target;
 * `path` is the URL-decoded, query-stripped path used for routing.
 */
typedef struct {
    char method[HTTP_MAX_METHOD_LEN];      /**< e.g. "GET", "POST" */
    char raw_target[HTTP_MAX_PATH_LEN];    /**< Request target exactly as sent */
    char path[HTTP_MAX_PATH_LEN];          /**< Decoded path, no query string */
    char version[16];                      /**< e.g. "HTTP/1.1" */

    http_kv_t headers[HTTP_MAX_HEADERS];   /**< Parsed headers (owned strings) */
    size_t header_count;                   /**< Valid entries in `headers` */

    http_kv_t query[HTTP_MAX_QUERY_PARAMS]; /**< Parsed query pairs (owned) */
    size_t query_count;                    /**< Valid entries in `query` */

    char *body;      /**< Owned body buffer (NUL-terminated copy), or NULL */
    size_t body_len; /**< Exact body length in bytes */

    bool keep_alive;       /**< Connection reusable after this request */
    char client_ip[64];    /**< Peer IPv4 string ("127.0.0.1"), "" if unknown */
} http_request_t;

/**
 * @brief HTTP response under construction.
 *
 * `body` is owned iff `owns_body` is true. `chunked` switches
 * http_send_response from Content-Length framing to RFC 7230/9112
 * chunked framing (streaming via http_send_chunk/http_finish_chunked).
 */
typedef struct {
    int status_code;         /**< e.g. 200, 404, 406 */
    char status_text[64];    /**< Reason phrase, emitted after the code */

    http_kv_t headers[HTTP_MAX_HEADERS]; /**< Custom headers (owned strings) */
    size_t header_count;                 /**< Valid entries in `headers` */

    char *body;       /**< Owned body when owns_body, else borrowed pointer */
    size_t body_len;  /**< Exact body length in bytes */
    bool owns_body;   /**< true: http_response_free() frees `body` */
    bool chunked;     /**< true: Transfer-Encoding chunked framing instead of Content-Length */
} http_response_t;

/**
 * @brief Per-request callback invoked by the server thread.
 * @param client_fd Connection socket (for streaming/static sends).
 * @param req Parsed request (valid until the callback returns).
 * @param[out] res Response to populate/send.
 * @param user_data Opaque context pointer from http_server_init().
 */
typedef void (*http_connection_cb)(int client_fd, http_request_t *req, http_response_t *res, void *user_data);

/**
 * @brief Bound for graceful client draining during shutdown.
 *
 * http_server_stop() waits until tracked client threads finish, up to
 * this many seconds total. Idle keep-alive/name sockets are usually
 * released quickly when their receive timeout is reached; a request
 * already being handled is allowed to complete within the budget.
 * Any stragglers are force-closed only after the deadline.
 */
#define HTTP_SHUTDOWN_DRAIN_SECONDS 5

/**
 * @brief Listening-socket server state.
 *
 * `running` is polled by the accept loop and client threads; clear it
 * (via http_server_stop) to shut down. Client sockets are tracked in
 * `active_fds` so stop can wake idle threads and drain in-flight work.
 */
typedef struct {
    int port;                 /**< Bound TCP port */
    int backlog;              /**< listen() backlog (defaults to 64) */
    int listen_fd;            /**< Listening socket, or -1 after stop */
    volatile bool running;    /**< Accept/client loops run while true */
    http_connection_cb on_request; /**< Per-request handler callback */
    void *user_data;          /**< Passed through to on_request */

    /* Graceful-shutdown bookkeeping (http.c private; do not mutate). */
    pthread_mutex_t mutex;    /**< Guards the fields below */
    pthread_cond_t drained;   /**< Signalled when thread_count hits 0 */
    bool stopped;             /**< true once http_server_stop() claimed teardown */
    pthread_t *threads;       /**< Joinable client threads (reaped by stop) */
    int *active_fds;          /**< Parallel client fds for wake-ups */
    size_t thread_count;      /**< Live tracked client threads (join list) */
    size_t thread_capacity;   /**< Allocated array capacity */
    pthread_t *finished;      /**< Handles finished pre-stop, joined by stop */
    size_t finished_count;    /**< Entries in finished[] */
    size_t finished_capacity; /**< Allocated finished[] capacity */
    int drain_deadline_sec;   /**< Drain budget override for tests (0=default) */

    /* In-flight client counter (shutdown_app drain gate).
     * Incremented under clients_lock BEFORE pthread_create (rolled
     * back on failure — no lost wakeup), decremented by the client
     * thread's finish path, which broadcasts clients_zero at 0.
     * active_clients == thread_count in the normal path; the counter
     * additionally covers the OOM-detached fallback thread, which
     * has no join handle. http_server_wait_clients() blocks until 0. */
    pthread_mutex_t clients_lock;   /**< Guards active_clients + client_fds */
    pthread_cond_t clients_zero;    /**< Signalled when active_clients hits 0 (MONOTONIC) */
    pthread_cond_t clients_under_cap; /**< Signalled when a thread slot frees / cap raised */
    size_t active_clients;          /**< Live client threads == dense fd count */
    size_t max_active_threads;      /**< Global thread cap (0 = unbounded) */
    int *client_fds;                /**< Dense live-socket registry [0, active_clients) */
    size_t client_fds_cap;          /**< Allocated registry capacity (grows ×2 from 64) */
    bool clients_sync_ready;        /**< true iff clients_lock/conds initialized */

    /* Serializes listen_fd shutdown() vs close() (handler wakeup
     * vs stop teardown): whoever holds listen_lock owns the fd
     * value; stop() sets it to -1 under the same lock. */
    pthread_mutex_t listen_lock;    /**< Guards listen_fd */
    bool listen_lock_ready;         /**< true iff listen_lock initialized */
} http_server_t;

/* Request helpers */

/**
 * @brief Initialize a request struct to the empty state.
 * @param[out] req Struct to zero; keep-alive defaults to true (HTTP/1.1).
 */
void http_request_init(http_request_t *req);

/**
 * @brief Free all owned request strings/body and re-zero the struct.
 * @param req Request to release; safe on a zeroed/failed parse.
 */
void http_request_free(http_request_t *req);

/**
 * @brief Look up a header by name (case-insensitive, first match wins).
 * @param req Parsed request.
 * @param name Header name, e.g. "Content-Type".
 * @return Owned value string (do not free), or NULL if absent.
 */
const char *http_request_header(const http_request_t *req, const char *name);

/**
 * @brief Look up a query parameter by name (case-sensitive).
 * @param req Parsed request.
 * @param key Query key, e.g. "done".
 * @return Owned value string (do not free), or NULL if absent.
 */
const char *http_request_query(const http_request_t *req, const char *key);

/**
 * @brief Parse one request (line, headers, body) from a socket.
 *
 * Reads the request line, splits path/query (URL-decoding both),
 * collects headers to the blank line, resolves keep-alive, then reads
 * the body: chunked framing wins over Content-Length when
 * Transfer-Encoding contains a `chunked` token, else exactly
 * Content-Length bytes. The caller must http_request_free() the
 * request on every path, including failure.
 *
 * @param client_fd Connected socket to read from.
 * @param[out] req Receives the parsed request.
 * @return 0 on success; -1 on parse/I/O/OOM failure; -2 if the body
 *         exceeds HTTP_MAX_BODY_SIZE.
 */
int http_parse_request(int client_fd, http_request_t *req);

/* Response helpers */

/**
 * @brief Initialize a response to `200 OK` with no headers/body.
 * @param[out] res Struct to zero and default.
 */
void http_response_init(http_response_t *res);

/**
 * @brief Free owned headers (and body iff owns_body), then re-zero.
 * @param res Response to release.
 */
void http_response_free(http_response_t *res);

/**
 * @brief Set the status code and reason phrase.
 * @param res Response to update.
 * @param code Numeric status, e.g. 404.
 * @param text Reason phrase (copied; NULL → empty string).
 */
void http_response_set_status(http_response_t *res, int code, const char *text);

/**
 * @brief Set a header, replacing any existing one (case-insensitive).
 * @param res Response to update.
 * @param name Header name (copied).
 * @param value Header value (copied).
 *
 * No-op beyond the HTTP_MAX_HEADERS cap when the table is full.
 */
void http_response_set_header(http_response_t *res, const char *name, const char *value);

/**
 * @brief Copy a body into owned storage and set Content-Type.
 * @param res Response to update (previous owned body is freed).
 * @param content_type MIME type to set, or NULL to leave unset.
 * @param body Bytes to copy (may be NULL when len is 0).
 * @param len Exact byte count to copy.
 */
void http_response_set_body(http_response_t *res, const char *content_type, const char *body, size_t len);

/**
 * @brief Set a JSON response: status phrase by code + copied body.
 * @param res Response to update.
 * @param status_code e.g. 201/400/404/500 (unknown codes use "OK").
 * @param json JSON text (NULL/empty → "{}").
 */
void http_response_set_json(http_response_t *res, int status_code, const char *json);

/**
 * @brief Send a complete response (headers + framed buffered body).
 *
 * With `res->chunked`, emits Transfer-Encoding: chunked immediately
 * followed by the buffered body in ≤1024-byte chunks and the
 * terminating chunk. Otherwise emits Content-Length + raw body.
 *
 * @param client_fd Connected socket.
 * @param res Response to send.
 * @param keep_alive Advertised Connection header (also loop control).
 * @return 0 on success; -1 on send failure.
 */
int http_send_response(int client_fd, http_response_t *res, bool keep_alive);

/**
 * @brief Send only the status line and headers (no body framing yet).
 *
 * Streaming counterpart to http_send_response: call this first (with
 * `res->chunked == true`), then http_send_chunk() per piece, then
 * http_finish_chunked() once — http_send_response must NOT be used
 * for streaming because it terminates chunked bodies itself.
 *
 * @param client_fd Connected socket.
 * @param res Response carrying status/headers (body ignored).
 * @param keep_alive Advertised Connection header.
 * @return 0 on success; -1 on send failure.
 */
int http_send_headers(int client_fd, http_response_t *res, bool keep_alive);

/**
 * @brief Send one chunked-transfer frame (`<hex>\r\n<data>\r\n`).
 * @param client_fd Connected socket (headers must already be sent).
 * @param data Payload bytes (ignored when len is 0).
 * @param len Payload length; 0 is a no-op (never a premature terminator).
 * @return 0 on success; -1 on send failure.
 */
int http_send_chunk(int client_fd, const void *data, size_t len);

/**
 * @brief Terminate a chunked response (`0\r\n\r\n`).
 * @param client_fd Connected socket.
 * @return 0 on success; -1 on send failure.
 */
int http_finish_chunked(int client_fd);

/* Static file serving */

/**
 * @brief Guess a MIME type from a path's extension (case-insensitive).
 * @param path File path or URL path (only the suffix matters).
 * @return Static MIME string; "application/octet-stream" if unknown.
 */
const char *http_guess_mime_type(const char *path);

/**
 * @brief Serve a file from a static root directory.
 *
 * Maps `/` to `/index.html`; any `..` in the path is rejected with a
 * 400 JSON response. Missing paths and directories are not errors
 * here — they return 1 so the dispatcher can fall through to 404.
 *
 * @param client_fd Connected socket.
 * @param root_dir Static root, e.g. "./public" (no trailing slash needed).
 * @param url_path Decoded request path (must start with `/`).
 * @param keep_alive Advertised Connection header for the file response.
 * @return 0 sent; 1 not found / is a directory; -1 on I/O error.
 */
int http_serve_static_file(int client_fd, const char *root_dir, const char *url_path, bool keep_alive);

/* Server lifecycle */

/**
 * @brief Create the listening socket (socket/bind/listen).
 * @param[out] srv Server struct to initialize.
 * @param port TCP port to bind (INADDR_ANY).
 * @param backlog listen() queue length (≤0 → 64).
 * @param cb Per-request callback (may be NULL → default empty 200s).
 * @param user_data Opaque pointer forwarded to cb.
 * @return 0 on success; -1 on failure (listen fd closed).
 */
int http_server_init(http_server_t *srv, int port, int backlog, http_connection_cb cb, void *user_data);

/**
 * @brief Set the application-wide active-thread cap (0 = unbounded).
 *
 * Thread-safe and callable before/while serving: raising the cap
 * (or clearing it to 0) broadcasts clients_under_cap so a parked
 * accept loop admits queued connections immediately; lowering it
 * only affects future admits (live threads are never killed).
 * Admission is blocking in the accept loop (backlog absorbs the
 * queue) — see http_server_run().
 *
 * @param srv Server from http_server_init() (NULL-safe).
 * @param max_threads Maximum concurrent client threads (0 = none).
 */
void http_server_set_max_threads(http_server_t *srv, size_t max_threads);

/**
 * @brief Accept loop: one joinable tracked thread per connection.
 *
 * Each accepted fd increments active_clients (under clients_lock)
 * BEFORE its thread is created (rolled back on create failure), so
 * a concurrent wait can never observe zero while a thread is about
 * to start. Threads are joinable and tracked for http_server_stop's
 * drain+join (OOM fallback: detached, still counted). Each client
 * thread loops parse → callback → send while keep-alive holds,
 * then closes its fd and decrements the counter. Blocks until
 * http_server_stop()/http_server_shutdown_listener() clears
 * `running` (or a fatal accept error).
 *
 * @param srv Running server from http_server_init().
 * @return 0 on clean stop; -1 on fatal accept failure.
 */
int http_server_run(http_server_t *srv);

/**
 * @brief Wake the accept loop without closing the listener.
 *
 * Sets `running=false` and shutdown()s listen_fd under listen_lock
 * (stop() owns the subsequent close). Async-signal considerations:
 * shutdown() is async-signal-safe on POSIX, but listen_lock is a
 * pthread mutex (NOT async-signal-safe) — callers in signal
 * handlers must accept that caveat or guarantee stop() cannot hold
 * the lock concurrently; the in-tree caller does the latter by
 * only invoking this from the handler for the wakeup.
 *
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_shutdown_listener(http_server_t *srv);

/**
 * @brief Block until every in-flight client thread has finished.
 *
 * Waits on clients_zero until active_clients == 0. No timeout —
 * callers must first stop accepting and wake idle clients
 * (http_server_stop does both, then joins). Used by shutdown_app()
 * as the explicit drain gate before LRU/DB teardown (detached
 * fallback threads have no join handle, but are counted here).
 * No-op when tracking was never initialized.
 *
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_wait_clients(http_server_t *srv);

/**
 * @brief Timed drain: wait up to timeout_ms, then force-close lingerers.
 *
 * Waits on clients_zero (MONOTONIC clock, immune to wall jumps)
 * until active_clients == 0 or the deadline expires. On timeout,
 * shutdown(fd, SHUT_RDWR) is called on every registered slot
 * (never close() — each client_thread unwinds and performs the
 * sole close+decrement in its finish path), then waits unbounded
 * for the survivors to unwind. Callers must first stop accepting
 * (http_server_stop does; its own 5s join drain usually finishes
 * first — this is the second line for detached/stuck threads).
 *
 * @param srv Server from http_server_init() (NULL-safe).
 * @param timeout_ms Drain budget in milliseconds (0 = immediate check).
 * @param[out] timed_out_out Optional: set true iff the deadline expired
 *             (even with 0 registered slots, e.g. registry overflow).
 * @return Number of lingering sockets force-closed (0 = clean drain).
 */
size_t http_server_wait_clients_timeout(http_server_t *srv,
                                        unsigned int timeout_ms,
                                        bool *timed_out_out);

/**
 * @brief Gracefully stop: close listener, drain clients, join threads.
 *
 * Order: clear `running`, shut down + close the listen fd under
 * listen_lock (waking accept()), wake idle client threads via
 * shutdown() on their sockets, then wait up to
 * HTTP_SHUTDOWN_DRAIN_SECONDS (or `drain_deadline_sec` when set by
 * tests) for in-flight requests to finish, join every client
 * thread, and free the tracking arrays. Safe to call more than once
 * and only after http_server_init() has succeeded at least once.
 * Does not destroy clients_lock/listen_lock (wait_clients() and
 * shutdown_listener() may still be called afterwards).
 * Must NOT be called from a signal handler (not async-signal-safe):
 * signal handlers should only set a flag / signal a self-pipe (see
 * main.c), and normal code calls this.
 *
 * @param srv Server to stop.
 */
void http_server_stop(http_server_t *srv);

/**
 * @brief Final teardown: stop, drain, then free registry + sync prims.
 *
 * Runs http_server_stop(), then http_server_wait_clients(), then
 * frees client_fds and destroys clients_lock/clients_zero/
 * listen_lock — in that order, so no thread can touch freed sync
 * state. Idempotent (second calls no-op via the ready flags), so
 * shutdown_app()'s atexit path may call it after timed drain too.
 * Call after wait_clients_timeout(); never from a signal handler.
 *
 * @param srv Server from http_server_init() (NULL-safe).
 */
void http_server_destroy(http_server_t *srv);

#endif
