#ifndef MINIRedis_MEM_H
#define MINIRedis_MEM_H

#include <stddef.h>
#include <stdint.h>

#include "ds/sds.h"

/*
 * mem — zmalloc accounting + the keyspace value object.
 *
 * Every allocation in miniredis goes through zmalloc/zrealloc/zfree.
 * Each block carries a size_t header storing the requested size; the
 * global used_memory counter includes the header bytes (and, for
 * values created by create_* helpers, the size of the string payload
 * itself, which is itself a zmalloc block). The server never frees
 * with plain free() except in one-time process-exit teardown where
 * accounting no longer matters.
 *
 * Value object (robj_t): the heart of the keyspace. Every key maps to
 * one robj_t holding the type tag, payload pointer, LRU/LFU clock,
 * access counter bits (LFU), FIFO insertion sequence, and refcount.
 * All keyspace mutation happens on the event-loop thread; BIO workers
 * only ever receive detached allocations (see bio/) — no locking.
 */

/* Eviction policies. Names are defined by config parsing both ways:
 *   noeviction, allkeys-lru, volatile-lru, allkeys-lfu, volatile-lfu,
 *   allkeys-random, volatile-random, allkeys-fifo, volatile-ttl.
 * The *_APPROX names used by Redis ("volatile-lru-approx" etc.) are
 * accepted as aliases. This enum is the canonical set; volatile-*
 * variants share the samplers of their allkeys counterparts but only
 * consider keys that carry a TTL. */
typedef enum {
    EVICT_NOEVICTION = 0,
    EVICT_ALLKEYS_LRU,
    EVICT_VOLATILE_LRU,
    EVICT_ALLKEYS_LFU,
    EVICT_VOLATILE_LFU,
    EVICT_ALLKEYS_RANDOM,
    EVICT_VOLATILE_RANDOM,
    EVICT_ALLKEYS_FIFO,
    EVICT_VOLATILE_TTL,
    EVICT_VOLATILE_FIFO /* extension: FIFO over volatile keys */
} evict_policy_t;

/* Value types (TYPE command answers). */
typedef enum {
    VAL_STRING = 0,
    VAL_LIST,
    VAL_SET,
    VAL_HASH,
    VAL_ZSET
} value_type_t;

/* Value payloads (allocated lazily per type; see commands.c). */
typedef struct list_node {
    sds elem;
    struct list_node *next;
} list_node_t;
typedef struct list_obj {
    list_node_t *head;
    list_node_t *tail;
    size_t len;
} list_obj_t;

typedef struct skiplist skiplist_t;
typedef struct zset_obj {
    void *dict;       /* member sds -> score (heap double*) */
    skiplist_t *zsl;  /* (score, member) ordered index */
} zset_obj_t;

typedef struct robj {
    uint8_t type;          /* value_type_t */
    void *ptr;             /* sds | list_obj_t* | dict_t*(set/hash) | zset_obj_t* */
    uint32_t lru_clock;    /* 24-bit seconds counter (LRU idle time) */
    uint32_t lfu_counter;  /* LFU access counter, low 16 bits used */
    uint64_t fifo_seq;     /* monotonic insertion sequence (FIFO) */
    int refcount;
} robj_t;

/* Allocation API (accounted). */
void *zmalloc(size_t size);
void *zcalloc(size_t size);
void *zrealloc(void *ptr, size_t size);
void zfree(void *ptr);
size_t zmalloc_used(void);
void mem_init(void);

/* Configured hard memory limit in bytes (0 = unlimited). Set once at
 * startup from config.maxmemory via mem_set_max(); read by the eviction
 * engine (mem_max) the same way Redis' allocator knows the limit. */
void mem_set_max(size_t maxmemory);
size_t mem_max(void);
/* mem_used() is the eviction-facing alias of zmalloc_used(). */
size_t mem_used(void);

/* Would allocating `add_bytes` more push used_memory over the limit?
 * (maxmemory==0 means unlimited.) Used by growth commands (ZADD above
 * all) to estimate the cost of a new member/entry BEFORE committing
 * allocations, so the -OOM/eviction decision never depends on
 * partial-insert rollback. The single-argument form compares against
 * the configured mem_max(). */
int mem_would_exceed2(size_t add_bytes, size_t maxmemory);
int mem_would_exceed(size_t add_bytes);

/* Value object API. */
robj_t *create_string_object(const char *ptr, size_t len);
robj_t *create_list_object(void);
robj_t *create_set_object(void);
robj_t *create_hash_object(void);
robj_t *create_zset_object(void);
void incr_ref_count(robj_t *o);
void decr_ref_count(robj_t *o);
size_t robj_memory_usage(robj_t *o);
void robj_free(robj_t *o);

/* Eviction policy naming (canonical names; see enum comment). */
const char *evict_policy_name(int policy);
int evict_policy_parse(const char *name);

/* Unix-time helpers shared by expiry/eviction. */
uint64_t unix_ms(void);
uint32_t lru_clock(void);
void lru_clock_init(void);
uint32_t lru_idle_seconds(robj_t *o);
void robj_touch(robj_t *o);

#endif /* MINIRedis_MEM_H */
