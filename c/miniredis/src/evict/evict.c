/*
 * evict.c — approximate eviction engine (see evict.h).
 *
 * Sampling note (documented simplification, Redis-style): each round
 * draws up to `sample_size` (default 5) random live keys via the store
 * adapter, picks the best victim per policy, deletes it, and repeats
 * until mem_used() + needed_bytes <= mem_max(). No full scans.
 *
 * Policies:
 *   LRU            max idle seconds (24-bit clock delta, wrap-safe)
 *   LFU            min logarithmic counter (hotter = harder to evict
 *                  past, per evict_lfu_touch's Morris increment)
 *   FIFO           min insertion sequence (oldest resident first)
 *   RANDOM         uniform pick from the sample
 *   volatile-ttl   min remaining TTL among TTL keys (extension)
 * Volatile variants only ever sample keys carrying a TTL; when none
 * exist the engine reports EVICT_OOM (Redis semantics).
 */
#include <stdlib.h>
#include <string.h>

#include "evict/evict.h"
#include "stats/stats.h"

/** @brief xorshift64* PRNG (own state; never libc rand()). */
static uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state ? *state : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545f4914f6cdd1dULL;
}

/** @brief Whether a policy only considers keys with a TTL. */
int evict_is_volatile_policy(int policy)
{
    switch (policy) {
    case EVICT_VOLATILE_LRU:
    case EVICT_VOLATILE_LFU:
    case EVICT_VOLATILE_RANDOM:
    case EVICT_VOLATILE_TTL:
    case EVICT_VOLATILE_FIFO:
        return 1;
    default:
        return 0;
    }
}

/** @brief Refresh cached keyspace sizes for INFO (cheap counter copy). */
void evict_stats_refresh(dict_t *db, expire_table_t *exp)
{
    stats_set_keyspace(dict_size(db), exp ? expire_count(exp) : 0);
}

/** @brief Initialize an engine (sample_size 0 -> default 5, capped). */
void evict_init(evict_engine_t *eng, evict_policy_t policy,
                int volatile_only, size_t sample_size)
{
    if (!eng)
        return;
    memset(eng, 0, sizeof(*eng));
    eng->policy = policy;
    eng->volatile_only = volatile_only ? 1 : 0;
    eng->sample_size = (sample_size == 0) ? EVICT_SAMPLE_SIZE
                     : (sample_size > EVICT_MAX_SAMPLES
                            ? EVICT_MAX_SAMPLES
                            : sample_size);
    eng->max_rounds = 100000;
}

/** @brief Retarget an engine's policy (e.g. after CONFIG SET). */
void evict_set_policy(evict_engine_t *eng, evict_policy_t policy,
                      int volatile_only)
{
    if (!eng)
        return;
    eng->policy = policy;
    eng->volatile_only = volatile_only ? 1 : 0;
}

/** @brief Wrap-safe 24-bit LRU idle delta in seconds. */
static uint32_t lru_idle_delta(uint32_t now_clk, uint32_t key_clk)
{
    const uint32_t mask = 0x00FFFFFFU;
    now_clk &= mask;
    key_clk &= mask;
    return (now_clk >= key_clk) ? (now_clk - key_clk)
                                 : ((mask - key_clk) + now_clk + 1U);
}

/** @brief Index of the best victim in pool[0..n), or -1 when none. */
static int pick_victim_index(const evict_engine_t *eng,
                             const evict_candidate_t *pool, size_t n,
                             uint32_t now_clk, uint64_t *rng)
{
    size_t best_idx = 0;
    size_t i;
    int have_best = 0;
    if (n == 0)
        return -1;
    if (eng->policy == EVICT_ALLKEYS_RANDOM ||
        eng->policy == EVICT_VOLATILE_RANDOM)
        return (int)(xorshift64(rng) % n);
    if (eng->policy == EVICT_NOEVICTION)
        return -1;
    for (i = 0; i < n; i++) {
        int better;
        if (!pool[i].key)
            continue;
        /* volatile-ttl never considers keys without a TTL, even if a
         * store's sampler returned them (defense in depth: the store
         * should already filter via volatile_only). */
        if (eng->policy == EVICT_VOLATILE_TTL && pool[i].ttl_ms < 0)
            continue;
        if (!have_best) {
            best_idx = i;
            have_best = 1;
            continue;
        }
        switch (eng->policy) {
        case EVICT_ALLKEYS_LRU:
        case EVICT_VOLATILE_LRU:
            better = lru_idle_delta(now_clk, pool[i].lru_clock) >
                     lru_idle_delta(now_clk, pool[best_idx].lru_clock);
            break;
        case EVICT_ALLKEYS_LFU:
        case EVICT_VOLATILE_LFU:
            better = pool[i].lfu_counter < pool[best_idx].lfu_counter;
            break;
        case EVICT_ALLKEYS_FIFO:
        case EVICT_VOLATILE_FIFO:
            better = pool[i].insert_seq < pool[best_idx].insert_seq;
            break;
        case EVICT_VOLATILE_TTL:
            if (pool[i].ttl_ms < 0)
                better = 0;
            else if (pool[best_idx].ttl_ms < 0)
                better = 1;
            else
                better = pool[i].ttl_ms < pool[best_idx].ttl_ms;
            break;
        default:
            return -1;
        }
        if (better)
            best_idx = i;
    }
    return have_best ? (int)best_idx : -1;
}

/**
 * @brief Ensure mem_used() + needed_bytes <= mem_max() by eviction.
 * @return EVICT_OK when the caller may proceed, EVICT_OOM otherwise.
 */
evict_status_t evict_ensure_space(evict_engine_t *eng,
                                  const evict_store_ops_t *ops,
                                  size_t needed_bytes)
{
    size_t max_mem;
    size_t rounds = 0;
    static uint64_t rng_state = 0x517cc1b727220a95ULL;
    evict_candidate_t pool[EVICT_MAX_SAMPLES];

    if (!eng || !ops || !ops->delete_key || !ops->sample_keys)
        return EVICT_OOM;
    max_mem = mem_max();
    if (max_mem == 0 || !mem_would_exceed(needed_bytes))
        return EVICT_OK;
    if (eng->policy == EVICT_NOEVICTION)
        return EVICT_OOM;
    if (needed_bytes > max_mem)
        return EVICT_OOM;

    while (mem_would_exceed(needed_bytes) && rounds < eng->max_rounds) {
        size_t sampled;
        uint32_t now_clk;
        int victim;
        rounds++;
        eng->evicted_rounds++;
        if (ops->key_count && ops->key_count(ops->ctx) == 0)
            return EVICT_OOM;
        sampled = ops->sample_keys(ops->ctx, pool, eng->sample_size,
                                   eng->volatile_only, &rng_state);
        if (sampled == 0)
            return EVICT_OOM;
        now_clk = ops->lru_clock ? ops->lru_clock(ops->ctx) : 0;
        victim = pick_victim_index(eng, pool, sampled, now_clk, &rng_state);
        if (victim < 0 || !pool[victim].key)
            return EVICT_OOM;
        if (!ops->delete_key(ops->ctx, pool[victim].key))
            return EVICT_OOM;
        eng->evicted_total++;
        stats_on_evict();
    }
    return mem_would_exceed(needed_bytes) ? EVICT_OOM : EVICT_OK;
}

/**
 * @brief Logarithmic LFU increment with decay (see robj_touch parity:
 *        p = 1/(base+1) where base = counter-5 clamped at 0, cap 255).
 */
uint8_t evict_lfu_touch(uint8_t counter, uint8_t age_minutes,
                        uint64_t *rng_state)
{
    double p, r;
    if (age_minutes > 0)
        counter = (counter > age_minutes) ? (uint8_t)(counter - age_minutes) : 0;
    if (counter == 255)
        return 255;
    p = 1.0 / ((counter >= 5 ? (double)(counter - 5) : 0.0) + 1.0);
    r = (double)(xorshift64(rng_state) & 0xFFFFFFFFULL) / 4294967296.0;
    if (r < p)
        counter++;
    return counter;
}

/* ------------------------------------------------------------------ */
/* Legacy shim: evict_perform() over a temporary store adapter.       */
/* ------------------------------------------------------------------ */

typedef struct {
    dict_t *db;
    expire_table_t *exp;
    evict_delete_fn del_fn;
} evict_shim_ctx_t;

static size_t shim_key_count(void *ctx)
{
    return dict_size(((evict_shim_ctx_t *)ctx)->db);
}

static size_t shim_sample(void *vctx, evict_candidate_t *out, size_t count,
                          int volatile_only, uint64_t *rng_state)
{
    evict_shim_ctx_t *ctx = (evict_shim_ctx_t *)vctx;
    size_t got = 0, guard = 0;
    (void)rng_state;
    while (got < count && guard < count * 20) {
        dict_entry_t *e = dict_random_entry(ctx->db);
        robj_t *o;
        int64_t ttl;
        guard++;
        if (!e)
            break;
        ttl = expire_get(ctx->exp, (sds)e->key);
        if (volatile_only && ttl < 0)
            continue;
        o = (robj_t *)e->value;
        out[got].key = (const char *)e->key;
        out[got].lru_clock = o->lru_clock & 0x00FFFFFFu;
        out[got].lfu_counter = o->lfu_counter & 0xFFFFu;
        out[got].insert_seq = o->fifo_seq;
        out[got].ttl_ms = ttl;
        out[got].has_ttl = (ttl >= 0) ? 1 : 0;
        got++;
    }
    return got;
}

static int shim_delete(void *vctx, const char *key)
{
    evict_shim_ctx_t *ctx = (evict_shim_ctx_t *)vctx;
    /* The legacy deleter takes an sds; our sampled keys already are
     * sds payloads (borrowed from dict entries), so pass through. */
    ctx->del_fn(ctx->db, ctx->exp, (sds)key);
    return 1;
}

static uint32_t shim_clock(void *vctx)
{
    (void)vctx;
    return lru_clock();
}

/**
 * @brief Legacy entry point: evict until at/under maxmemory.
 * @return 1 when under the limit (or unlimited), else 0.
 */
int evict_perform(dict_t *db, expire_table_t *exp, int policy,
                  uint64_t maxmemory, evict_delete_fn del_fn)
{
    evict_engine_t eng;
    evict_store_ops_t ops;
    evict_shim_ctx_t ctx;
    size_t saved_max;
    evict_status_t st;
    if (maxmemory == 0)
        return 1;
    ctx.db = db;
    ctx.exp = exp;
    ctx.del_fn = del_fn;
    ops.ctx = &ctx;
    ops.key_count = shim_key_count;
    ops.sample_keys = shim_sample;
    ops.delete_key = shim_delete;
    ops.lru_clock = shim_clock;
    evict_init(&eng, (evict_policy_t)policy,
               evict_is_volatile_policy(policy), EVICT_SAMPLE_SIZE);
    /* The shim's maxmemory parameter wins for this call (the engine
     * reads mem_max()); restore afterwards for nested safety. */
    saved_max = mem_max();
    mem_set_max((size_t)maxmemory);
    st = evict_ensure_space(&eng, &ops, 0);
    mem_set_max(saved_max);
    return st == EVICT_OK ? 1 : 0;
}
