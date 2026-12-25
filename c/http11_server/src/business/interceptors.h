#ifndef INTERCEPTORS_H
#define INTERCEPTORS_H

#include "lru_cache.h"
#include "rest.h"

/**
 * @brief Process-wide LRU response cache (instance in interceptors.c).
 *
 * main() calls cache_lru_init() before serving and
 * cache_lru_destroy() after drain+join; cache_lru() lazily inits
 * as a safety net (unit tests link LIB_OBJS without main.o).
 * @return Pointer to the initialized cache (capacity 256).
 */
lru_cache_t *cache_lru(void);

/**
 * @brief Initialize the process-wide LRU cache (idempotent).
 * @return 0 on success (or already initialized); else mutex error.
 */
int cache_lru_init(void);

/** @brief Destroy the process-wide LRU cache (quiescent only). */
void cache_lru_destroy(void);

/**
 * @brief SWR refresh callback: rebuild a todo snapshot from SQLite.
 *
 * Runs on LRU worker threads (concurrently with request threads;
 * db.c is FULLMUTEX). Parses `METHOD:path:media`, rebuilds the
 * exact origin body (list envelope / single entity, transcoded for
 * text/plain), recomputes the FNV-1a ETag over the same inputs as
 * cache_after, and fills @p out_entry (owned). False on any failure
 * (stale entry stays served).
 *
 * @param key LRU cache key (`GET:/api/todos:1`, etc.).
 * @param[out] out_entry Fresh snapshot (owned fields) on success.
 * @param user_data Unused (NULL).
 * @return true iff a usable snapshot was built.
 */
bool todo_cache_refresh(const char *key, lru_entry_snapshot_t *out_entry, void *user_data);

/**
 * @brief Start the SWR refresh pool on the process-wide cache.
 *
 * Enables 4 workers / 64-deep queue with todo_cache_refresh().
 * Called by main() right after cache_lru_init(); failure is
 * non-fatal (only-if-cached still serves HIT/MISS without refresh).
 * @return 0 on success; -1 if the pool could not start.
 */
int cache_lru_enable_pool(void);

/**
 * @brief Application interceptors (Chain of Responsibility).
 *
 * Registered by main.c via rest_app_add_interceptor(). `before` hooks
 * run in registration order; `after` hooks run in reverse. Each pair
 * is declared here so main.c contains wiring only.
 */

/**
 * @brief Logging before-hook: stamp the request start time.
 * @param ctx Request context; start time stored in attrs[0].
 * @param res Unused.
 * @param user_data Unused (NULL).
 * @return Always true (never short-circuits).
 */
bool log_before(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Logging after-hook: print `[ip] METHOD path -> status (µs)`.
 * @param ctx Request context (start time from attrs[0]).
 * @param res Response carrying the status code.
 * @param user_data Unused (NULL).
 */
void log_after(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Content-negotiation before-hook (/api/ routes only).
 *
 * Negotiates the Accept header into ctx->accept_media. Unsupported
 * types short-circuit with 406 (returns false); otherwise sets
 * `Vary: Accept` and continues.
 *
 * @param ctx Request context (path + Accept header).
 * @param[out] res Receives the 406 response when short-circuiting.
 * @param user_data Unused (NULL).
 * @return true to continue dispatch; false to send the 406.
 */
bool content_negotiation_before(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Content-negotiation after-hook: transcode JSON to plain text.
 *
 * When text/plain was negotiated for an /api/ request, rewrites the
 * JSON body (entities, lists, errors) as readable plain text.
 *
 * @param ctx Request context (accept_media from the before-hook).
 * @param res Response to transcode in place.
 * @param user_data Unused (NULL).
 */
void content_negotiation_after(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Common-headers before-hook: set `X-Framework`.
 * @param ctx Unused.
 * @param[out] res Receives the X-Framework header.
 * @param user_data Unused (NULL).
 * @return Always true.
 */
bool headers_before(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Cache before-hook: capture metadata + request CC + LRU.
 *
 * For GET/HEAD `/api/todos`, snapshots db_todo_max_timestamp() and
 * the route's stale-while-revalidate window (30s list / 15s single)
 * into per-request scratch (attrs[1]). Also parses the request
 * `Cache-Control` header (no-cache / no-store / max-age /
 * only-if-cached / max-stale) into the meta. Mutations on `/api/`
 * invalidate the `GET:/api/todos*` + `HEAD:/api/todos*` LRU prefixes
 * before dispatch. An `/api/` `only-if-cached` request first tries
 * the LRU (key = method:path:negotiated-media; HEAD resolves via
 * the GET entry): a hit short-circuits with the stored 200 +
 * `Age` + `X-Cache: HIT`; a miss short-circuits with 504 +
 * `no-store` + `X-Cache: MISS` (RFC 9111 §5.2.1.7). Dispatch still
 * runs executed after-hooks (cache_after preserves both outcomes).
 * Always allocates attrs[1] so cache_after can free unconditionally;
 * allocation failure leaves attrs[1] NULL (after-hook tolerates).
 *
 * @param ctx Request context (method + path + Accept).
 * @param[out] res Receives the HIT/MISS response when short-circuiting.
 * @param user_data Unused (NULL).
 * @return true to continue dispatch; false to send HIT/504.
 */
bool cache_before(rest_context_t *ctx, http_response_t *res, void *user_data);

/**
 * @brief Cache after-hook: Cache-Control, Last-Modified, ETag → 304.
 *
 * Route policy (after negotiation has transcoded the body):
 * - static (non-/api/) GET/HEAD 200: `public, max-age=3600`
 *   (200 only — static sends bypass res, so no ETag/Last-Modified;
 *   the header lands on the dispatcher's later 404 fallthrough).
 * - /api/ mutations + >=400 safe-read errors: `no-store`.
 * - GET/HEAD `/api/todos`: `public, max-age=0, must-revalidate,
 *   stale-while-revalidate=30` (RFC 5861; ETag/Last-Modified make
 *   revalidation cheap).
 * - GET/HEAD `/api/todos/:id`: `private, max-age=5, must-revalidate,
 *   stale-while-revalidate=15`.
 * - other /api/ GET/HEAD 200: `no-cache`.
 *
 * Last-Modified (IMF-fixdate): the collection max timestamp captured
 * by cache_before for the list; the body's last_modified_timestamp
 * field for a single todo (absent/unparseable → no header).
 *
 * ETag: seeded FNV-1a 64 over body → Content-Type → Vary →
 * Last-Modified, emitted weak (`W/"<16 hex>"`) on GET/HEAD 200s
 * only. Preconditions (RFC 9110 §13 + RFC 9111 §5.2): request
 * `Cache-Control: no-cache` / `no-store` / `max-age=0` suppress 304
 * entirely (full 200, validators still emitted; `max-age=N>0` does
 * not block; `only-if-cached` already short-circuited in
 * cache_before (this hook preserves HIT/MISS verbatim);
 * `max-stale` is tracked but inert at an origin). Otherwise a
 * present If-None-Match (weak comparison,
 * `*`, comma lists) alone decides — matching → 304, non-matching →
 * 200 even under a future If-Modified-Since. Absent If-None-Match,
 * a parseable IMS with `lm <= ims` → 304; malformed IMS is ignored.
 * 304s carry an empty body and preserve ETag, Last-Modified,
 * Cache-Control, and Vary. Cacheable todo 200s are stored in the
 * LRU (unless request `no-store` or served-from-LRU) and tagged
 * `X-Cache: MISS`; origin 200s on todo routes always carry X-Cache.
 *
 * @param ctx Request context (method, path, attrs[1] meta, conditionals).
 * @param[in,out] res Response to tag / convert to 304 in place.
 * @param user_data Unused (NULL).
 */
void cache_after(rest_context_t *ctx, http_response_t *res, void *user_data);

#endif /* INTERCEPTORS_H */
