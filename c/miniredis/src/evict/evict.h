#ifndef MINIRedis_EVICT_H
#define MINIRedis_EVICT_H

#include <stddef.h>
#include <stdint.h>

#include "ds/dict.h"
#include "ds/sds.h"
#include "expire/expire.h"
#include "mem/mem.h"

/*
 * evict — approximate maxmemory enforcement engine (see evict.c).
 *
 * The engine is policy-agnostic storage access via evict_store_ops_t:
 * it draws a bounded random sample (default 5, Redis' maxmemory-samples
 * analogue) of candidate keys, picks the best victim per policy
 * (LRU: max idle seconds; LFU: min counter; FIFO: min insert_seq;
 * RANDOM: uniform pick; volatile-ttl: min remaining TTL), deletes it
 * on the main command thread, and repeats until
 * mem_used() + needed_bytes <= mem_max() or nothing is evictable.
 * It evicts BEFORE the caller commits growth allocations, so a
 * rejected write never needs rollback.
 *
 * Policy mapping onto evict_policy_t (mem.h): EVICT_ALLKEYS_* are the
 * allkeys-* policies, EVICT_VOLATILE_* the volatile-* ones;
 * EVICT_VOLATILE_TTL is kept as a first-class policy (shortest TTL
 * first) and EVICT_VOLATILE_FIFO is our FIFO-over-volatile extension.
 * Short aliases EVICT_LRU/LFU/FIFO/RANDOM below map to the allkeys
 * variants for callers that think in the compact enum.
 *
 * evict_perform() is retained as a compatibility shim (now a thin
 * wrapper over evict_ensure_space with needed_bytes == 0 semantics
 * expressed as "evict until at/under the limit"); new code should
 * use the engine directly via evict_ensure_space().
 */

#define EVICT_LRU EVICT_ALLKEYS_LRU
#define EVICT_LFU EVICT_ALLKEYS_LFU
#define EVICT_FIFO EVICT_ALLKEYS_FIFO
#define EVICT_RANDOM EVICT_ALLKEYS_RANDOM

typedef enum {
    EVICT_OK = 0,
    EVICT_OOM = -1
} evict_status_t;

/** @brief One sampled key's eviction metadata (populated by sample_keys). */
typedef struct {
    const char *key;        /* borrowed key bytes (owned by the dict) */
    uint32_t lru_clock;     /* 24-bit monotonic second clock at last access */
    uint32_t lfu_counter;   /* logarithmic frequency counter (low 16 bits) */
    uint64_t insert_seq;    /* monotonic insertion sequence (FIFO) */
    int64_t ttl_ms;         /* remaining TTL in ms, -1 when none (volatile-ttl) */
    int has_ttl;            /* non-zero iff the key carries an expiration */
} evict_candidate_t;

/** @brief Keyspace adapter supplied by the main database engine. */
typedef struct {
    void *ctx;
    size_t (*key_count)(void *ctx);
    /* Fill up to `count` random live candidates, honouring volatile_only;
     * return the number populated. `rng_state` is the engine's xorshift
     * state (thread-local use only — keep it on the stack/struct). */
    size_t (*sample_keys)(void *ctx, evict_candidate_t *out, size_t count,
                          int volatile_only, uint64_t *rng_state);
    /* Delete a key atomically on the main thread (updates mem_used). */
    int (*delete_key)(void *ctx, const char *key);
    /* Current 24-bit LRU clock in seconds. */
    uint32_t (*lru_clock)(void *ctx);
} evict_store_ops_t;

typedef struct {
    evict_policy_t policy;
    int volatile_only;       /* 1 for volatile-* policies, 0 for allkeys-* */
    size_t sample_size;      /* default 5, capped at EVICT_MAX_SAMPLES */
    size_t max_rounds;       /* safety cap on eviction iterations */
    uint64_t evicted_total;  /* cumulative evicted key counter */
    uint64_t evicted_rounds; /* cumulative eviction passes */
} evict_engine_t;

#define EVICT_MAX_SAMPLES 64
#define EVICT_SAMPLE_SIZE 5

void evict_init(evict_engine_t *eng, evict_policy_t policy,
                int volatile_only, size_t sample_size);
void evict_set_policy(evict_engine_t *eng, evict_policy_t policy,
                      int volatile_only);

/* Ensure mem_used() + needed_bytes <= mem_max() by evicting sampled
 * keys on the calling (main) thread. Returns EVICT_OK when the write
 * may proceed, EVICT_OOM when the policy is noeviction, nothing is
 * evictable, or the budget cannot be met even after evicting. */
evict_status_t evict_ensure_space(evict_engine_t *eng,
                                  const evict_store_ops_t *ops,
                                  size_t needed_bytes);

/* Logarithmic LFU increment with per-`age_minutes` decay by one step
 * (mirrors robj_touch()'s counter logic: p = 1/(base+1), cap 255, so
 * hotter keys get harder to increment). */
uint8_t evict_lfu_touch(uint8_t counter, uint8_t age_minutes,
                        uint64_t *rng_state);

/* --- legacy shim + helpers (see evict.c) --- */
typedef void (*evict_delete_fn)(dict_t *db, expire_table_t *exp,
                                const sds key);
int evict_perform(dict_t *db, expire_table_t *exp, int policy,
                  uint64_t maxmemory, evict_delete_fn del_fn);
int evict_is_volatile_policy(int policy);
void evict_stats_refresh(dict_t *db, expire_table_t *exp);

#endif /* MINIRedis_EVICT_H */
