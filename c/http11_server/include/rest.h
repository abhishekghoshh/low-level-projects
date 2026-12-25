#ifndef REST_H
#define REST_H

#include <pthread.h>

#include "http.h"

#define REST_MAX_ROUTES       128 /* Max registered routes */
#define REST_MAX_INTERCEPTORS 32  /* Max interceptors in the chain */
#define REST_MAX_PATH_PARAMS  16  /* Max `:param` captures per route */

/** @brief One captured `:param` segment from a matched route. */
typedef struct {
    char name[64];  /**< Parameter name without the leading ':' */
    char value[256]; /**< Matched path segment (URL-decoded upstream) */
} rest_path_param_t;

/** @brief Media types a client can negotiate via the Accept header. */
typedef enum {
    REST_MEDIA_JSON = 0,        /**< application/json (the default) */
    REST_MEDIA_TEXT_PLAIN,      /**< text/plain (transcoded by interceptors) */
    REST_MEDIA_UNSUPPORTED      /**< Nothing acceptable → 406 */
} rest_media_type_t;

/**
 * @brief Per-request routing context passed to handlers/interceptors.
 *
 * `accept_media` is negotiated by dispatch (default JSON) and may be
 * overwritten by the negotiation interceptor. `attrs` is scratch space
 * for interceptors (e.g. the logger's start timestamp in attrs[0]);
 * ownership stays with whoever stores the pointer.
 */
typedef struct {
    http_request_t *http;                       /**< Borrowed parsed request */
    rest_path_param_t path_params[REST_MAX_PATH_PARAMS]; /**< Captured `:param` segments */
    size_t path_param_count;                    /**< Valid entries in `path_params` */
    rest_media_type_t accept_media;             /**< Negotiated response type */
    void *attrs[16]; /* Per-request context attributes for interceptors */
} rest_context_t;

/**
 * @brief Negotiate a response media type from an Accept header.
 *
 * Parses comma-separated media ranges with optional `;q=` weights:
 * highest q wins (excl. q<=0), ties break by specificity (exact >
 * type-wildcard > full-wildcard) then earlier order.
 * application/json, application-wildcard, and full-wildcard map to
 * JSON; text/plain and text-wildcard map to plain text; anything
 * else is unsupported.
 *
 * @param accept_header Raw Accept value, or NULL/empty.
 * @return Negotiated type; JSON for absent/empty/unparseable input.
 */
rest_media_type_t rest_negotiate_accept(const char *accept_header);

/**
 * @brief MIME string for a negotiated media type.
 * @param media Negotiated type (unknown values default to JSON).
 * @return Static MIME string with charset.
 */
const char *rest_media_mime(rest_media_type_t media);

/**
 * @brief Look up a captured path parameter by name.
 * @param ctx Routing context with captures.
 * @param name Parameter name without ':', e.g. "id".
 * @return Captured value (owned by ctx), or NULL if absent.
 */
const char *rest_path_param(const rest_context_t *ctx, const char *name);

/**
 * @brief Route handler signature.
 * @param ctx Request context (path params, query, body).
 * @param[out] res Response to populate.
 * @param user_data Opaque pointer registered with the route.
 */
typedef void (*rest_handler_fn)(rest_context_t *ctx, http_response_t *res, void *user_data);

/* Chain of Responsibility interceptor:
 * before() returns true to continue the chain, false to short-circuit and send response.
 * after() executes in reverse registration order after routing/handler. */

/**
 * @brief One link in the interceptor chain (singly linked list).
 *
 * `before` may veto dispatch by returning false (response still sent,
 * `after` hooks of executed links still run). `after` hooks run in
 * reverse registration order. Either hook may be NULL.
 */
typedef struct rest_interceptor {
    const char *name;          /**< Label for logs/debugging (borrowed) */
    bool (*before)(rest_context_t *ctx, http_response_t *res, void *user_data);
    void (*after)(rest_context_t *ctx, http_response_t *res, void *user_data);
    void *user_data;           /**< Passed to both hooks */
    struct rest_interceptor *next; /**< Next link, or NULL at the tail */
} rest_interceptor_t;

/**
 * @brief One registered route + its per-API concurrency limiter.
 *
 * Admission (dispatch): `max_concurrency` handlers may run at once
 * (0 = unbounded, no sync initialized). Saturated requests queue
 * on `slot_freed` up to `wait_timeout_ms` (0 = immediate 429);
 * timeout yields 429 + Retry-After, shutdown yields 503. The
 * permit is held ONLY across the handler call — never across
 * interceptors, sends, or shutdown waits (lock-order rule).
 */
typedef struct {
    char method[HTTP_MAX_METHOD_LEN];  /**< e.g. "GET" (exact match) */
    char pattern[HTTP_MAX_PATH_LEN];   /**< e.g. "/api/todos/:id" */
    rest_handler_fn handler;           /**< Invoked on match */
    void *user_data;                   /**< Forwarded to handler */

    size_t max_concurrency;            /**< Handler cap (0 = unbounded) */
    unsigned int wait_timeout_ms;      /**< Queue wait before 429 (0 = immediate) */
    size_t active_requests;            /**< Handlers currently admitted */
    pthread_mutex_t lock;              /**< Guards active_requests */
    pthread_cond_t slot_freed;         /**< Signalled on release / shutdown */
    bool slot_cond_monotonic;          /**< true iff slot_freed uses MONOTONIC */
    bool lock_ready;                   /**< true iff lock/cond initialized */
} rest_route_t;

/**
 * @brief REST application: HTTP server + routes + interceptor chain.
 *
 * Routes match in registration order (first method+pattern wins).
 * Unmatched GETs fall back to `static_dir` files, then to a 404 JSON.
 * `shutting_down` (set by rest_app_stop) wakes queued route waiters
 * with 503s so teardown never hangs behind saturated routes.
 */
typedef struct {
    http_server_t server;      /**< Underlying listening server */
    char static_dir[512];      /**< Static root ("" disables fallback) */
    volatile bool shutting_down; /**< true once rest_app_stop() began */

    rest_route_t routes[REST_MAX_ROUTES];
    size_t route_count;                    /**< Valid entries in `routes` */

    rest_interceptor_t *interceptor_head;  /**< Chain head (first registered) */
    size_t interceptor_count;              /**< Registered interceptors */
} rest_app_t;

/**
 * @brief Initialize an app and its server with the dispatch callback.
 * @param[out] app App struct to zero-initialize.
 * @param port TCP port to bind (backlog fixed at 128).
 */
void rest_app_init(rest_app_t *app, int port);

/**
 * @brief Set the static-file fallback root for unmatched GET requests.
 * @param app Application to configure.
 * @param dir Root path, e.g. "./public" (NULL/"" disables the fallback).
 */
void rest_app_set_static_dir(rest_app_t *app, const char *dir);

/**
 * @brief Register a route (appended; matched in registration order).
 * @param app Application to extend.
 * @param method Exact method string, e.g. "GET".
 * @param pattern Path pattern; `:name` segments capture parameters.
 * @param handler Handler invoked on match.
 * @param user_data Opaque pointer forwarded to the handler.
 *
 * Silently dropped once REST_MAX_ROUTES routes are registered.
 */
void rest_app_add_route(rest_app_t *app, const char *method, const char *pattern, rest_handler_fn handler, void *user_data);

/**
 * @brief Set the application-wide active-thread cap (0 = unbounded).
 *
 * Forwards to http_server_set_max_threads(): the accept loop parks
 * at the cap (backlog queues connections) until a slot frees.
 * @param app Application to configure.
 * @param max_threads Maximum concurrent client threads (0 = none).
 */
void rest_app_set_max_threads(rest_app_t *app, size_t max_threads);

/**
 * @brief Register a route with a per-API concurrency cap (immediate 429).
 * @param app Application to extend.
 * @param method Exact method string, e.g. "POST".
 * @param pattern Path pattern; `:name` segments capture parameters.
 * @param handler Handler invoked on admission.
 * @param user_data Opaque pointer forwarded to the handler.
 * @param max_concurrency Simultaneous handlers allowed (0 = unbounded).
 */
void rest_app_add_route_with_limit(rest_app_t *app, const char *method, const char *pattern,
                                   rest_handler_fn handler, void *user_data,
                                   size_t max_concurrency);

/**
 * @brief Register a route with a cap + bounded queue wait before 429.
 *
 * Saturated requests wait on slot_freed up to @p wait_timeout_ms
 * (0 = immediate 429); shutdown during the wait yields 503.
 * @param app Application to extend.
 * @param method Exact method string, e.g. "POST".
 * @param pattern Path pattern; `:name` segments capture parameters.
 * @param handler Handler invoked on admission.
 * @param user_data Opaque pointer forwarded to the handler.
 * @param max_concurrency Simultaneous handlers allowed (0 = unbounded).
 * @param wait_timeout_ms Max queue wait in ms before 429 (0 = immediate).
 */
void rest_app_add_route_with_policy(rest_app_t *app, const char *method, const char *pattern,
                                    rest_handler_fn handler, void *user_data,
                                    size_t max_concurrency, unsigned int wait_timeout_ms);

/**
 * @brief Append an interceptor to the chain (owned by the app).
 * @param app Application to extend.
 * @param name Label for the interceptor (borrowed pointer).
 * @param before Pre-routing hook (true=continue, false=short-circuit), or NULL.
 * @param after Post-routing hook (reverse order), or NULL.
 * @param user_data Opaque pointer forwarded to both hooks.
 */
void rest_app_add_interceptor(rest_app_t *app, const char *name,
                              bool (*before)(rest_context_t *, http_response_t *, void *),
                              void (*after)(rest_context_t *, http_response_t *, void *),
                              void *user_data);

/**
 * @brief Start serving (blocks in the accept loop until stopped).
 * @param app Initialized application.
 * @return http_server_run() result (0 clean stop, -1 fatal accept error).
 */
int rest_app_start(rest_app_t *app);

/**
 * @brief Gracefully stop the underlying server (see http_server_stop).
 *
 * Closes the listener, drains in-flight client threads within the
 * shutdown budget, joins them, then returns. Call from normal code
 * (never directly from a signal handler).
 *
 * @param app Application to stop.
 */
void rest_app_stop(rest_app_t *app);

#endif
