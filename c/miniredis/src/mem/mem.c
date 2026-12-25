/*
 * mem.c — zmalloc accounting, value-object lifecycle, policy naming,
 * and the shared 24-bit LRU clock (see mem.h).
 *
 * Accounting invariant: used_memory == sum over live zmalloc blocks of
 * (requested size + sizeof(size_t) header). zrealloc adjusts by the
 * delta; zfree subtracts. Doubles as the maxmemory enforcement input:
 * mem.h's helpers never block — eviction is attempted by callers via
 * evict_perform_eviction() before commit, and rejected with -OOM when
 * memory is still over the limit afterwards.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mem/mem.h"
#include "ds/dict.h"
#include "ds/skiplist.h"
#include "stats/stats.h"

#define PREFIX_SIZE (sizeof(size_t))

static size_t used_memory_counter = 0;
static size_t maxmemory_limit = 0; /* 0 = unlimited (set from config at startup) */
static uint64_t fifo_seq_counter = 0;
static uint32_t server_lru_clock = 0;

/** @brief Initialize memory accounting (must be called once at startup). */
void mem_init(void)
{
    used_memory_counter = 0;
    fifo_seq_counter = 0;
    (void)lru_clock();
}

/** @brief Total accounted bytes (headers included). */
size_t zmalloc_used(void)
{
    return used_memory_counter;
}

/** @brief Record the configured hard limit (0 = unlimited). */
void mem_set_max(size_t maxmemory)
{
    maxmemory_limit = maxmemory;
}

/** @brief Configured hard limit in bytes (0 = unlimited). */
size_t mem_max(void)
{
    return maxmemory_limit;
}

/** @brief Eviction-facing alias of zmalloc_used(). */
size_t mem_used(void)
{
    return used_memory_counter;
}

/** @brief Would `add_bytes` more exceed `maxmemory`? (0 = unlimited.) */
int mem_would_exceed2(size_t add_bytes, size_t maxmemory)
{
    if (maxmemory == 0)
        return 0;
    return used_memory_counter + add_bytes > maxmemory;
}

/** @brief Would `add_bytes` more exceed the configured mem_max()? */
int mem_would_exceed(size_t add_bytes)
{
    return mem_would_exceed2(add_bytes, maxmemory_limit);
}

/** @brief Allocate `size` bytes with a size_t accounting header. */
void *zmalloc(size_t size)
{
    void *ptr = malloc(size + PREFIX_SIZE);
    size_t *hdr;
    if (!ptr)
        return NULL;
    hdr = (size_t *)ptr;
    *hdr = size;
    used_memory_counter += size + PREFIX_SIZE;
    return (char *)ptr + PREFIX_SIZE;
}

/** @brief Allocate zeroed `size` bytes (accounted like zmalloc). */
void *zcalloc(size_t size)
{
    void *ptr = zmalloc(size);
    if (ptr)
        memset(ptr, 0, size);
    return ptr;
}

/** @brief Resize an accounted block (NULL behaves like zmalloc). */
void *zrealloc(void *ptr, size_t size)
{
    size_t *hdr, old_size;
    void *newptr;
    if (!ptr)
        return zmalloc(size);
    hdr = (size_t *)((char *)ptr - PREFIX_SIZE);
    old_size = *hdr;
    newptr = realloc(hdr, size + PREFIX_SIZE);
    if (!newptr)
        return NULL;
    ((size_t *)newptr)[0] = size;
    used_memory_counter = used_memory_counter - (old_size + PREFIX_SIZE) +
                          (size + PREFIX_SIZE);
    return (char *)newptr + PREFIX_SIZE;
}

/** @brief Free an accounted block (NULL-safe). */
void zfree(void *ptr)
{
    size_t *hdr;
    if (!ptr)
        return;
    hdr = (size_t *)((char *)ptr - PREFIX_SIZE);
    used_memory_counter -= *hdr + PREFIX_SIZE;
    free(hdr);
}

/** @brief Milliseconds since the Unix epoch (CLOCK_REALTIME). */
uint64_t unix_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000LL);
}

/** @brief Current 24-bit LRU clock: seconds since process start/boot. */
uint32_t lru_clock(void)
{
    static int base_set = 0;
    static time_t base_time = 0;
    time_t now = time(NULL);
    if (!base_set) {
        base_time = now;
        base_set = 1;
        server_lru_clock = 0;
        return 0;
    }
    server_lru_clock = (uint32_t)(now - base_time) & 0x00FFFFFFu;
    return server_lru_clock;
}

/** @brief Force LRU clock initialization (call once at startup). */
void lru_clock_init(void)
{
    (void)lru_clock();
}

/** @brief Seconds since `o` was last touched (wraps at 2^24 seconds). */
uint32_t lru_idle_seconds(robj_t *o)
{
    uint32_t now = lru_clock();
    uint32_t last = o->lru_clock & 0x00FFFFFFu;
    if (now >= last)
        return now - last;
    return now + (0x01000000u - last);
}

/**
 * @brief Mark a value as accessed: refresh LRU clock and bump the LFU
 *        counter with logarithmic probability (Redis LFU strategy:
 *        p = 1/(counter - LFU_INIT_VAL + 1), capping at 255).
 */
void robj_touch(robj_t *o)
{
    o->lru_clock = lru_clock();
    /* LFU logarithmic increment (deterministic-ish: use a cheap hash
     * of the counter+clock so behavior is stable without rand()). */
    {
        uint32_t cnt = o->lfu_counter & 0xFFFFu;
        uint32_t base = cnt > 10 ? cnt - 10 : 0;
        /* counter saturates at 255 (8 bits in the low half) */
        uint32_t r = (o->lru_clock ^ (cnt * 2654435761u)) & 0xFFu;
        if (cnt < 255 && r < (255u / (base + 1u)))
            o->lfu_counter = cnt + 1;
    }
}

/** @brief Allocate a robj_t skeleton with fresh metadata. */
static robj_t *robj_new(int type, void *ptr)
{
    robj_t *o = (robj_t *)zmalloc(sizeof(robj_t));
    o->type = (uint8_t)type;
    o->ptr = ptr;
    o->lru_clock = lru_clock();
    o->lfu_counter = 5; /* LFU_INIT_VAL */
    o->fifo_seq = ++fifo_seq_counter;
    o->refcount = 1;
    return o;
}

/** @brief Create a string value from raw bytes (copied into an sds). */
robj_t *create_string_object(const char *ptr, size_t len)
{
    return robj_new(VAL_STRING, sdsnewlen(ptr, len));
}

/** @brief Create an empty list value. */
robj_t *create_list_object(void)
{
    list_obj_t *l = (list_obj_t *)zmalloc(sizeof(list_obj_t));
    l->head = NULL;
    l->tail = NULL;
    l->len = 0;
    return robj_new(VAL_LIST, l);
}

/** @brief Create an empty set value (values are heap longlong sentinels). */
robj_t *create_set_object(void)
{
    dict_t *d = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                            dict_int64_dtor);
    return robj_new(VAL_SET, d);
}

/** @brief Create an empty hash value (field sds -> value sds). */
robj_t *create_hash_object(void)
{
    dict_t *d = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                            dict_sds_dtor);
    return robj_new(VAL_HASH, d);
}

/** @brief Create an empty sorted-set value (dict + skiplist halves). */
robj_t *create_zset_object(void)
{
    zset_obj_t *z = (zset_obj_t *)zmalloc(sizeof(zset_obj_t));
    robj_t *o;
    z->dict = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                          dict_double_dtor);
    z->zsl = zsl_create();
    o = robj_new(VAL_ZSET, z);
    return o;
}

/** @brief Increment a value's refcount (defensive; server is single-threaded). */
void incr_ref_count(robj_t *o)
{
    if (o)
        o->refcount++;
}

/** @brief Decrement a value's refcount. */
void decr_ref_count(robj_t *o)
{
    if (o)
        o->refcount--;
}

/** @brief Deep-free a typed payload pointer (does not free the robj). */
static void robj_free_payload(robj_t *o)
{
    switch (o->type) {
    case VAL_STRING:
        sdsfree((sds)o->ptr);
        break;
    case VAL_LIST: {
        list_obj_t *l = (list_obj_t *)o->ptr;
        list_node_t *n = l->head;
        while (n) {
            list_node_t *next = n->next;
            sdsfree(n->elem);
            zfree(n);
            n = next;
        }
        zfree(l);
        break;
    }
    case VAL_SET:
    case VAL_HASH:
        dict_free((dict_t *)o->ptr);
        break;
    case VAL_ZSET: {
        zset_obj_t *z = (zset_obj_t *)o->ptr;
        if (z->dict)
            dict_free((dict_t *)z->dict);
        if (z->zsl)
            zsl_free((skiplist_t *)z->zsl);
        zfree(z);
        break;
    }
    default:
        break;
    }
}

/** @brief Free a value object and its payload (when refcount reaches 0). */
void robj_free(robj_t *o)
{
    if (!o)
        return;
    o->refcount--;
    if (o->refcount > 0)
        return;
    robj_free_payload(o);
    zfree(o);
}

/** @brief Approximate accounted bytes of a value (payload + robj). */
size_t robj_memory_usage(robj_t *o)
{
    size_t n = sizeof(robj_t) + PREFIX_SIZE;
    switch (o->type) {
    case VAL_STRING:
        n += sdsalloc((sds)o->ptr) + 16;
        break;
    case VAL_LIST: {
        list_obj_t *l = (list_obj_t *)o->ptr;
        list_node_t *node = l->head;
        n += sizeof(list_obj_t);
        while (node) {
            n += sizeof(list_node_t) + sdsalloc(node->elem) + 16;
            node = node->next;
        }
        break;
    }
    case VAL_SET:
    case VAL_HASH: {
        dict_t *d = (dict_t *)o->ptr;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *e;
        while ((e = dict_next(it)) != NULL) {
            n += sizeof(dict_entry_t) + sdsalloc((sds)e->key) + 16;
            if (o->type == VAL_HASH)
                n += sdsalloc((sds)e->value) + 16;
            else if (o->type == VAL_ZSET)
                n += sizeof(double) + PREFIX_SIZE;
        }
        dict_release_iterator(it);
        break;
    }
    case VAL_ZSET: {
        zset_obj_t *z = (zset_obj_t *)o->ptr;
        dict_t *d = (dict_t *)z->dict;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *e;
        n += sizeof(zset_obj_t) + sizeof(skiplist_t);
        while ((e = dict_next(it)) != NULL) {
            n += sizeof(dict_entry_t) + sizeof(double) + PREFIX_SIZE +
                 sdsalloc((sds)e->key) + 16;
        }
        dict_release_iterator(it);
        break;
    }
    default:
        break;
    }
    return n;
}

/** @brief Canonical policy name for CONFIG GET / INFO (see mem.h enum). */
const char *evict_policy_name(int policy)
{
    switch (policy) {
    case EVICT_ALLKEYS_LRU: return "allkeys-lru";
    case EVICT_VOLATILE_LRU: return "volatile-lru";
    case EVICT_ALLKEYS_LFU: return "allkeys-lfu";
    case EVICT_VOLATILE_LFU: return "volatile-lfu";
    case EVICT_ALLKEYS_RANDOM: return "allkeys-random";
    case EVICT_VOLATILE_RANDOM: return "volatile-random";
    case EVICT_ALLKEYS_FIFO: return "allkeys-fifo";
    case EVICT_VOLATILE_FIFO: return "volatile-fifo";
    case EVICT_VOLATILE_TTL: return "volatile-ttl";
    case EVICT_NOEVICTION:
    default: return "noeviction";
    }
}

/**
 * @brief Parse a policy name (both canonical and Redis -approx aliases).
 * @return Policy enum value, or -1 when unknown.
 */
int evict_policy_parse(const char *name)
{
    if (!name)
        return -1;
    if (strcmp(name, "noeviction") == 0)
        return EVICT_NOEVICTION;
    if (strcmp(name, "allkeys-lru") == 0 ||
        strcmp(name, "allkeys-lru-approx") == 0)
        return EVICT_ALLKEYS_LRU;
    if (strcmp(name, "volatile-lru") == 0 ||
        strcmp(name, "volatile-lru-approx") == 0)
        return EVICT_VOLATILE_LRU;
    if (strcmp(name, "allkeys-lfu") == 0 ||
        strcmp(name, "allkeys-lfu-approx") == 0)
        return EVICT_ALLKEYS_LFU;
    if (strcmp(name, "volatile-lfu") == 0 ||
        strcmp(name, "volatile-lfu-approx") == 0)
        return EVICT_VOLATILE_LFU;
    if (strcmp(name, "allkeys-random") == 0)
        return EVICT_ALLKEYS_RANDOM;
    if (strcmp(name, "volatile-random") == 0)
        return EVICT_VOLATILE_RANDOM;
    if (strcmp(name, "allkeys-fifo") == 0)
        return EVICT_ALLKEYS_FIFO;
    if (strcmp(name, "volatile-fifo") == 0)
        return EVICT_VOLATILE_FIFO;
    if (strcmp(name, "volatile-ttl") == 0)
        return EVICT_VOLATILE_TTL;
    return -1;
}
