#include "rest.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* pthread_condattr_setclock() is absent from Apple SDK headers
 * (conds are CLOCK_REALTIME there); elsewhere bind route conds to
 * MONOTONIC. Deadlines must use the matching clock per-platform. */
#if defined(__APPLE__)
#define REST_COND_CLOCK CLOCK_REALTIME
#define REST_COND_MONOTONIC 0
#else
#define REST_COND_CLOCK CLOCK_MONOTONIC
#define REST_COND_MONOTONIC 1
#endif

typedef struct {
    char type[64];
    char subtype[64];
    double q;
    int specificity; /* 3: exact, 2: type-wildcard, 1: full wildcard */
    size_t order;
} accept_entry_t;

/**
 * @brief Trim leading/trailing whitespace in place (Accept parsing).
 * @param s Mutable buffer (modified in place).
 * @return Pointer into @p s at the first non-space character.
 */
static char *trim_ascii(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

/**
 * @brief Lowercase a string in place (ASCII only).
 * @param[out] s Buffer to fold to lowercase.
 */
static void lower_ascii(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

/**
 * @brief Negotiate a response media type from an Accept header.
 * @param accept_header Raw Accept value, or NULL/empty.
 * @return Negotiated type; JSON for absent/empty/unparseable input.
 */
rest_media_type_t rest_negotiate_accept(const char *accept_header) {
    if (!accept_header || !*accept_header) return REST_MEDIA_JSON;

    char *copy = malloc(strlen(accept_header) + 1);
    if (!copy) return REST_MEDIA_JSON;
    strcpy(copy, accept_header);

    accept_entry_t entries[32];
    size_t count = 0;

    char *save = NULL;
    for (char *part = strtok_r(copy, ",", &save); part && count < 32; part = strtok_r(NULL, ",", &save)) {
        char *range = trim_ascii(part);
        if (!*range) continue;

        double q = 1.0;
        char *semi = strchr(range, ';');
        if (semi) {
            *semi = '\0';
            char *params = semi + 1;
            char *psave = NULL;
            for (char *p = strtok_r(params, ";", &psave); p; p = strtok_r(NULL, ";", &psave)) {
                char *pt = trim_ascii(p);
                if (strncasecmp(pt, "q=", 2) == 0) {
                    q = strtod(pt + 2, NULL);
                }
            }
        }
        range = trim_ascii(range);
        lower_ascii(range);

        char *slash = strchr(range, '/');
        if (!slash) continue;
        *slash = '\0';

        accept_entry_t e = {0};
        snprintf(e.type, sizeof(e.type), "%s", trim_ascii(range));
        snprintf(e.subtype, sizeof(e.subtype), "%s", trim_ascii(slash + 1));
        e.q = q;
        e.order = count;

        if (strcmp(e.type, "*") == 0 && strcmp(e.subtype, "*") == 0) e.specificity = 1;
        else if (strcmp(e.subtype, "*") == 0) e.specificity = 2;
        else e.specificity = 3;

        entries[count++] = e;
    }
    free(copy);

    if (count == 0) return REST_MEDIA_JSON;

    /* Pick highest q; tie-break by specificity, then earlier order */
    const accept_entry_t *best = NULL;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].q <= 0.0) continue;
        if (!best ||
            entries[i].q > best->q ||
            (entries[i].q == best->q && entries[i].specificity > best->specificity) ||
            (entries[i].q == best->q && entries[i].specificity == best->specificity && entries[i].order < best->order)) {
            best = &entries[i];
        }
    }

    if (!best) return REST_MEDIA_UNSUPPORTED;

    if (strcmp(best->type, "application") == 0 &&
        (strcmp(best->subtype, "json") == 0 || strcmp(best->subtype, "*") == 0)) {
        return REST_MEDIA_JSON;
    }
    if (strcmp(best->type, "text") == 0 &&
        (strcmp(best->subtype, "plain") == 0 || strcmp(best->subtype, "*") == 0)) {
        return REST_MEDIA_TEXT_PLAIN;
    }
    if (strcmp(best->type, "*") == 0 && strcmp(best->subtype, "*") == 0) {
        return REST_MEDIA_JSON;
    }
    return REST_MEDIA_UNSUPPORTED;
}

/**
 * @brief MIME string for a negotiated media type.
 * @param media Negotiated type (unknown values default to JSON).
 * @return Static MIME string with charset.
 */
const char *rest_media_mime(rest_media_type_t media) {
    switch (media) {
        case REST_MEDIA_TEXT_PLAIN: return "text/plain; charset=utf-8";
        case REST_MEDIA_JSON:
        default:                    return "application/json; charset=utf-8";
    }
}

/**
 * @brief Look up a captured path parameter by name.
 * @param ctx Routing context with captures.
 * @param name Parameter name without ':', e.g. "id".
 * @return Captured value (owned by ctx), or NULL if absent.
 */
const char *rest_path_param(const rest_context_t *ctx, const char *name) {
    for (size_t i = 0; i < ctx->path_param_count; i++) {
        if (strcmp(ctx->path_params[i].name, name) == 0) {
            return ctx->path_params[i].value;
        }
    }
    return NULL;
}

/**
 * @brief Match a route pattern against a path, capturing `:params`.
 * @param pattern Registered pattern, e.g. "/api/todos/:id".
 * @param path Concrete request path (already decoded).
 * @param[out] ctx Receives captures (count reset on entry).
 * @return true iff segment counts match and every literal matches.
 */
static bool match_route(const char *pattern, const char *path, rest_context_t *ctx) {
    ctx->path_param_count = 0;
    char p_copy[HTTP_MAX_PATH_LEN], u_copy[HTTP_MAX_PATH_LEN];
    snprintf(p_copy, sizeof(p_copy), "%s", pattern);
    snprintf(u_copy, sizeof(u_copy), "%s", path);

    char *p_tok[64], *u_tok[64];
    size_t pn = 0, un = 0;

    char *save = NULL;
    for (char *t = strtok_r(p_copy, "/", &save); t && pn < 64; t = strtok_r(NULL, "/", &save)) p_tok[pn++] = t;
    save = NULL;
    for (char *t = strtok_r(u_copy, "/", &save); t && un < 64; t = strtok_r(NULL, "/", &save)) u_tok[un++] = t;

    if (pn != un) return false;

    for (size_t i = 0; i < pn; i++) {
        if (p_tok[i][0] == ':') {
            if (ctx->path_param_count < REST_MAX_PATH_PARAMS) {
                snprintf(ctx->path_params[ctx->path_param_count].name, 64, "%s", p_tok[i] + 1);
                snprintf(ctx->path_params[ctx->path_param_count].value, 256, "%s", u_tok[i]);
                ctx->path_param_count++;
            }
        } else if (strcmp(p_tok[i], u_tok[i]) != 0) {
            return false;
        }
    }
    return true;
}

/** @brief Per-route admission outcomes (dispatch maps them to 200/429/503). */
typedef enum {
    ROUTE_ACQUIRE_OK = 0,        /**< Permit held; run the handler */
    ROUTE_ACQUIRE_TIMEOUT,       /**< Saturated past wait_timeout_ms -> 429 */
    ROUTE_ACQUIRE_SHUTTING_DOWN  /**< App stopping -> 503 */
} route_acquire_status_t;

/**
 * @brief Initialize a route's slot_freed cond to the cond clock.
 * @param[in,out] route Route whose cond to initialize.
 */
static void init_route_cond(rest_route_t *route) {
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    route->slot_cond_monotonic = false;
#if REST_COND_MONOTONIC
    if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0) {
        route->slot_cond_monotonic = true;
    }
#endif
    pthread_cond_init(&route->slot_freed, &cattr);
    pthread_condattr_destroy(&cattr);
}

/**
 * @brief Compute a condvar deadline from the route's bound clock.
 * @param route Route whose clock binding decides MONOTONIC/REALTIME.
 * @param timeout_ms Relative budget in milliseconds.
 * @param[out] out Absolute deadline (same clock as the cond).
 */
static void compute_deadline(const rest_route_t *route, unsigned int timeout_ms, struct timespec *out) {
    clockid_t clk = route->slot_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    clock_gettime(clk, out);
    out->tv_sec += (time_t)(timeout_ms / 1000U);
    out->tv_nsec += (long)((timeout_ms % 1000U) * 1000000L);
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
}

/**
 * @brief Acquire a route permit, queueing up to wait_timeout_ms.
 *
 * Unbounded routes (no sync) admit unless shutting down. Capped:
 * immediate slot -> OK; saturated + wait 0 -> TIMEOUT; saturated +
 * wait > 0 -> timedwait on slot_freed until a release, deadline,
 * or shutdown broadcast. The caller holds the permit only across
 * the handler invocation (route_release immediately after).
 *
 * @param app Owning app (shutting_down flag).
 * @param route Matched route.
 * @return ROUTE_ACQUIRE_OK / _TIMEOUT / _SHUTTING_DOWN.
 */
static route_acquire_status_t route_acquire(rest_app_t *app, rest_route_t *route) {
    if (!route->lock_ready || route->max_concurrency == 0) {
        return app->shutting_down ? ROUTE_ACQUIRE_SHUTTING_DOWN : ROUTE_ACQUIRE_OK;
    }

    pthread_mutex_lock(&route->lock);
    if (app->shutting_down) {
        pthread_mutex_unlock(&route->lock);
        return ROUTE_ACQUIRE_SHUTTING_DOWN;
    }

    if (route->active_requests >= route->max_concurrency && route->wait_timeout_ms == 0) {
        pthread_mutex_unlock(&route->lock);
        return ROUTE_ACQUIRE_TIMEOUT;
    }

    struct timespec deadline;
    bool has_deadline = false;
    if (route->active_requests >= route->max_concurrency && route->wait_timeout_ms > 0) {
        compute_deadline(route, route->wait_timeout_ms, &deadline);
        has_deadline = true;
    }

    while (!app->shutting_down && route->active_requests >= route->max_concurrency) {
        if (!has_deadline) {
            pthread_mutex_unlock(&route->lock);
            return ROUTE_ACQUIRE_TIMEOUT;
        }
        int rc = pthread_cond_timedwait(&route->slot_freed, &route->lock, &deadline);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&route->lock);
            return ROUTE_ACQUIRE_TIMEOUT;
        }
    }

    if (app->shutting_down) {
        pthread_mutex_unlock(&route->lock);
        return ROUTE_ACQUIRE_SHUTTING_DOWN;
    }

    route->active_requests++;
    pthread_mutex_unlock(&route->lock);
    return ROUTE_ACQUIRE_OK;
}

/**
 * @brief Release one route permit and wake one queued waiter.
 * @param route Route whose permit is returned (no-op if uncapped).
 */
static void route_release(rest_route_t *route) {
    if (!route->lock_ready || route->max_concurrency == 0) return;
    pthread_mutex_lock(&route->lock);
    if (route->active_requests > 0) route->active_requests--;
    pthread_cond_signal(&route->slot_freed);
    pthread_mutex_unlock(&route->lock);
}

/**
 * @brief http_connection_cb: interceptors -> route/static -> reverse afters.
 * @param client_fd Connection socket (for static sends).
 * @param req Parsed request (borrowed).
 * @param[out] res Response to populate (status_code 0 = already sent statically).
 * @param user_data rest_app_t owning this dispatch.
 */
static void dispatch_request(int client_fd, http_request_t *req, http_response_t *res, void *user_data) {
    rest_app_t *app = user_data;
    rest_context_t ctx = {0};
    ctx.http = req;
    ctx.accept_media = REST_MEDIA_JSON;

    /* 1. Before-interceptors (Chain of Responsibility: head -> tail) */
    rest_interceptor_t *executed[REST_MAX_INTERCEPTORS];
    size_t exec_count = 0;
    bool proceed = true;

    for (rest_interceptor_t *ic = app->interceptor_head; ic && exec_count < REST_MAX_INTERCEPTORS; ic = ic->next) {
        executed[exec_count++] = ic;
        if (ic->before && !ic->before(&ctx, res, ic->user_data)) {
            proceed = false;
            break;
        }
    }

    /* 2. Route matching or static file fallback */
    if (proceed) {
        bool matched = false;
        for (size_t i = 0; i < app->route_count; i++) {
            if (strcmp(app->routes[i].method, req->method) == 0 &&
                match_route(app->routes[i].pattern, req->path, &ctx)) {
                /* Permit held ONLY across the handler (lock-order rule);
                 * saturated queue -> 429, shutdown race -> 503. */
                route_acquire_status_t acq = route_acquire(app, &app->routes[i]);
                if (acq == ROUTE_ACQUIRE_TIMEOUT) {
                    char retry[16];
                    unsigned int retry_sec = (app->routes[i].wait_timeout_ms + 999U) / 1000U;
                    if (retry_sec == 0) retry_sec = 1;
                    snprintf(retry, sizeof(retry), "%u", retry_sec);
                    http_response_set_header(res, "Retry-After", retry);
                    http_response_set_json(res, 429, "{\"error\":\"Too Many Requests for endpoint\"}");
                    http_response_set_status(res, 429, "Too Many Requests");
                } else if (acq == ROUTE_ACQUIRE_SHUTTING_DOWN) {
                    http_response_set_header(res, "Retry-After", "1");
                    http_response_set_json(res, 503, "{\"error\":\"Server shutting down\"}");
                    http_response_set_status(res, 503, "Service Unavailable");
                } else {
                    app->routes[i].handler(&ctx, res, app->routes[i].user_data);
                    route_release(&app->routes[i]);
                }
                matched = true;
                break;
            }
        }

        if (!matched && strcmp(req->method, "GET") == 0 && app->static_dir[0] != '\0') {
            int s = http_serve_static_file(client_fd, app->static_dir, req->path, req->keep_alive);
            if (s == 0) {
                /* Already sent; set empty response so caller doesn't double-send */
                res->status_code = 0;
                matched = true;
            }
        }

        if (!matched) {
            http_response_set_json(res, 404, "{\"error\":\"Not Found\"}");
        }
    }

    /* 3. After-interceptors (reverse order) */
    for (size_t i = exec_count; i > 0; i--) {
        rest_interceptor_t *ic = executed[i - 1];
        if (ic->after) ic->after(&ctx, res, ic->user_data);
    }
}

/**
 * @brief Initialize an app and its server with the dispatch callback.
 * @param[out] app App struct to zero-initialize.
 * @param port TCP port to bind (backlog fixed at 128).
 */
void rest_app_init(rest_app_t *app, int port) {
    memset(app, 0, sizeof(*app));
    http_server_init(&app->server, port, 128, dispatch_request, app);
}

/**
 * @brief Set the static-file fallback root for unmatched GET requests.
 * @param app Application to configure.
 * @param dir Root path, e.g. "./public" (NULL/"" disables the fallback).
 */
void rest_app_set_static_dir(rest_app_t *app, const char *dir) {
    snprintf(app->static_dir, sizeof(app->static_dir), "%s", dir ? dir : "");
}

/**
 * @brief Register a route (appended; matched in registration order).
 * @param app Application to extend.
 * @param method Exact method string, e.g. "GET".
 * @param pattern Path pattern; `:name` segments capture parameters.
 * @param handler Handler invoked on match.
 * @param user_data Opaque pointer forwarded to the handler.
 */
void rest_app_add_route_with_policy(rest_app_t *app, const char *method, const char *pattern,
                                    rest_handler_fn handler, void *user_data,
                                    size_t max_concurrency, unsigned int wait_timeout_ms) {
    if (app->route_count >= REST_MAX_ROUTES) return;
    rest_route_t *r = &app->routes[app->route_count];
    memset(r, 0, sizeof(*r));
    snprintf(r->method, HTTP_MAX_METHOD_LEN, "%s", method);
    snprintf(r->pattern, HTTP_MAX_PATH_LEN, "%s", pattern);
    r->handler = handler;
    r->user_data = user_data;
    r->max_concurrency = max_concurrency;
    r->wait_timeout_ms = wait_timeout_ms;

    if (max_concurrency > 0) {
        if (pthread_mutex_init(&r->lock, NULL) == 0) {
            init_route_cond(r);
            r->lock_ready = true;
        }
    }
    app->route_count++;
}

void rest_app_add_route_with_limit(rest_app_t *app, const char *method, const char *pattern,
                                   rest_handler_fn handler, void *user_data,
                                   size_t max_concurrency) {
    rest_app_add_route_with_policy(app, method, pattern, handler, user_data, max_concurrency, 0);
}

void rest_app_add_route(rest_app_t *app, const char *method, const char *pattern, rest_handler_fn handler, void *user_data) {
    rest_app_add_route_with_policy(app, method, pattern, handler, user_data, 0, 0);
}

/**
 * @brief Set the application-wide active-thread cap (0 = unbounded).
 * @param app Application to configure.
 * @param max_threads Maximum concurrent client threads (0 = none).
 */
void rest_app_set_max_threads(rest_app_t *app, size_t max_threads) {
    http_server_set_max_threads(&app->server, max_threads);
}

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
                              void *user_data) {
    rest_interceptor_t *node = calloc(1, sizeof(*node));
    if (!node) return;
    node->name = name;
    node->before = before;
    node->after = after;
    node->user_data = user_data;

    if (!app->interceptor_head) {
        app->interceptor_head = node;
    } else {
        rest_interceptor_t *cur = app->interceptor_head;
        while (cur->next) cur = cur->next;
        cur->next = node;
    }
    app->interceptor_count++;
}

/**
 * @brief Start serving (blocks in the accept loop until stopped).
 * @param app Initialized application.
 * @return http_server_run() result (0 clean stop, -1 fatal accept error).
 */
int rest_app_start(rest_app_t *app) {
    return http_server_run(&app->server);
}

/**
 * @brief Stop the underlying server (see http_server_stop).
 * @param app Application to stop.
 */
void rest_app_stop(rest_app_t *app) {
    /* Wake queued route waiters first (they answer 503), then stop
     * the listener/drain. Permits in flight finish their handlers. */
    app->shutting_down = true;
    for (size_t i = 0; i < app->route_count; i++) {
        rest_route_t *r = &app->routes[i];
        if (r->lock_ready) {
            pthread_mutex_lock(&r->lock);
            pthread_cond_broadcast(&r->slot_freed);
            pthread_mutex_unlock(&r->lock);
        }
    }
    http_server_stop(&app->server);
}
