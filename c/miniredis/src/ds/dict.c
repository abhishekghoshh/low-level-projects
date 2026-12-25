/*
 * dict.c — chained hash table with incremental rehashing (see dict.h).
 *
 * Two tables (ht[0], ht[1]); while rehashing, ht[1] grows/shrinks target
 * and entries migrate in bounded steps (100 buckets per step from the
 * pointer, or while the chain is empty past it). Lookup checks both
 * tables. Resize triggers: used/size > 1 grows; used/size < 0.1 shrinks
 * (minimum size 4). Sizes are powers of two.
 */
#include <stdlib.h>
#include <string.h>

#include "ds/dict.h"
#include "ds/sds.h"
#include "mem/mem.h"

#define DICT_INITIAL_SIZE 4
#define REHASH_STEPS 100

/* Forward declarations: the public dict_rehash()/dict_is_rehashing()
 * wrappers live above their static helpers. */
static int dict_rehash_step(dict_t *d, int n);
static void dict_rehash_if_needed(dict_t *d);

/** @brief Next power-of-two size >= n (minimum DICT_INITIAL_SIZE). */
static unsigned long dict_next_power(unsigned long size)
{
    unsigned long i = DICT_INITIAL_SIZE;
    if (size >= (1UL << 31))
        return size;
    while (i < size)
        i <<= 1;
    return i;
}

/** @brief Whether a rehash from ht[0] to ht[1] is in progress. */
int dict_is_rehashing(dict_t *d)
{
    return d->rehashidx != -1;
}

/**
 * @brief Drive incremental rehashing by up to `steps` buckets on demand.
 *
 * Normal operations already step internally (1 bucket per find, up to
 * REHASH_STEPS per add/delete); this public form lets callers/cron drain
 * a rehash explicitly — e.g. a periodic serverCron tick — so a large
 * resize finishes promptly without any single command paying for it.
 * Starts a grow/shrink if the current load factor demands one first.
 * @return 1 while still rehashing, 0 when finished/idle.
 */
int dict_rehash(dict_t *d, int steps)
{
    if (steps <= 0)
        steps = 1;
    if (!dict_is_rehashing(d)) {
        dict_rehash_if_needed(d);
        if (!dict_is_rehashing(d))
            return 0;
    }
    return dict_rehash_step(d, steps);
}

/** @brief FNV-1a 64-bit hash over a raw byte range (avalanche-finalized). */
uint64_t dict_hash_fnv1a_raw(const char *key, size_t len)
{
    const unsigned char *p = (const unsigned char *)key;
    uint64_t h = 1469598103934665603ULL; /* offset basis */
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL; /* FNV prime */
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

/** @brief Total entries across both tables. */
unsigned long dict_size(const dict_t *d)
{
    return d->ht[0].used + d->ht[1].used;
}

/** @brief Create an empty dict with the given callbacks (may be NULL dtors). */
dict_t *dict_create(dict_hash_fn hash_fn, dict_compare_fn compare_fn,
                    dict_dtor_fn key_dtor, dict_dtor_fn val_dtor)
{
    dict_t *d = (dict_t *)zmalloc(sizeof(dict_t));
    d->hash_fn = hash_fn;
    d->compare_fn = compare_fn;
    d->key_dtor = key_dtor;
    d->val_dtor = val_dtor;
    d->ht[0].table = NULL;
    d->ht[0].size = 0;
    d->ht[0].sizemask = 0;
    d->ht[0].used = 0;
    d->ht[1] = d->ht[0];
    d->rehashidx = -1;
    d->iter_count = 0;
    return d;
}

/** @brief Free a dict, its entries, keys and values (via destructors). */
void dict_free(dict_t *d)
{
    int t;
    if (!d)
        return;
    for (t = 0; t < 2; t++) {
        unsigned long i;
        for (i = 0; i < d->ht[t].size; i++) {
            dict_entry_t *e = d->ht[t].table ? d->ht[t].table[i] : NULL;
            while (e) {
                dict_entry_t *next = e->next;
                if (d->key_dtor)
                    d->key_dtor(e->key);
                if (d->val_dtor)
                    d->val_dtor(e->value);
                zfree(e);
                e = next;
            }
        }
        zfree(d->ht[t].table);
    }
    zfree(d);
}

/** @brief Allocate a fresh bucket array of the given size. */
static dict_entry_t **dict_alloc_table(unsigned long size)
{
    dict_entry_t **tab = (dict_entry_t **)zmalloc(sizeof(dict_entry_t *) * size);
    memset(tab, 0, sizeof(dict_entry_t *) * size);
    return tab;
}

/**
 * @brief Begin rehashing into a new ht[1] of `size` buckets.
 * @return DICT_OK, or DICT_ERR if already rehashing.
 */
int dict_resize(dict_t *d, unsigned long size)
{
    unsigned long realsize;
    if (dict_is_rehashing(d) || size < DICT_INITIAL_SIZE)
        return DICT_ERR;
    realsize = dict_next_power(size);
    if (d->ht[0].size && realsize == d->ht[0].size)
        realsize *= 2;
    d->ht[1].table = dict_alloc_table(realsize);
    d->ht[1].size = realsize;
    d->ht[1].sizemask = realsize - 1;
    d->ht[1].used = 0;
    d->rehashidx = 0;
    return DICT_OK;
}

/** @brief Finish rehashing: ht[1] becomes ht[0], drop the old table. */
static void dict_rehash_complete(dict_t *d)
{
    zfree(d->ht[0].table);
    d->ht[0] = d->ht[1];
    d->ht[1].table = NULL;
    d->ht[1].size = 0;
    d->ht[1].sizemask = 0;
    d->ht[1].used = 0;
    d->rehashidx = -1;
}

/**
 * @brief Migrate up to `n` non-empty buckets from ht[0] to ht[1].
 * @return 1 if rehashing continues, 0 if finished or not rehashing.
 */
static int dict_rehash_step(dict_t *d, int n)
{
    dict_ht_t *src, *dst;
    if (!dict_is_rehashing(d))
        return 0;
    src = &d->ht[0];
    dst = &d->ht[1];
    while (n-- > 0 && src->used > 0) {
        dict_entry_t *e;
        if (d->rehashidx < 0 || (unsigned long)d->rehashidx >= src->size) {
            /* safety: should not happen while used > 0 */
            break;
        }
        e = src->table[d->rehashidx];
        while (e) {
            dict_entry_t *next = e->next;
            uint64_t h = d->hash_fn(e->key);
            unsigned long idx = (unsigned long)(h & dst->sizemask);
            e->next = dst->table[idx];
            dst->table[idx] = e;
            src->used--;
            dst->used++;
            e = next;
        }
        src->table[d->rehashidx] = NULL;
        d->rehashidx++;
    }
    if (src->used == 0) {
        dict_rehash_complete(d);
        return 0;
    }
    return 1;
}

/**
 * @brief Incremental housekeeping run before most dict operations:
 *        migrate a step if rehashing, else start grow/shrink if needed.
 */
static void dict_rehash_if_needed(dict_t *d)
{
    unsigned long used;
    if (dict_is_rehashing(d)) {
        (void)dict_rehash_step(d, REHASH_STEPS);
        return;
    }
    used = dict_size(d);
    if (d->ht[0].size == 0) {
        if (used > 0)
            (void)dict_resize(d, DICT_INITIAL_SIZE);
        return;
    }
    if (used > d->ht[0].size) { /* load factor > 1 */
        (void)dict_resize(d, used * 2);
    } else if (d->ht[0].size > DICT_INITIAL_SIZE &&
               used * 10 < d->ht[0].size) { /* used/size < 0.1 */
        unsigned long newsize = used * 2;
        if (newsize < DICT_INITIAL_SIZE)
            newsize = DICT_INITIAL_SIZE;
        (void)dict_resize(d, dict_next_power(newsize));
    }
}

/**
 * @brief Allocate (but do not link) an entry for key/val.
 *        Takes ownership of both pointers.
 */
static dict_entry_t *dict_new_entry(void *key, void *val)
{
    dict_entry_t *e = (dict_entry_t *)zmalloc(sizeof(dict_entry_t));
    e->key = key;
    e->value = val;
    e->next = NULL;
    return e;
}

/** @brief Find the entry for key, checking ht[1] first while rehashing. */
dict_entry_t *dict_find(dict_t *d, const void *key)
{
    uint64_t h;
    unsigned long idx;
    dict_entry_t *e;
    if (d->ht[0].size == 0 && d->ht[1].size == 0)
        return NULL;
    if (dict_is_rehashing(d))
        (void)dict_rehash_step(d, 1);
    h = d->hash_fn(key);
    if (dict_is_rehashing(d) && d->ht[1].table) {
        idx = (unsigned long)(h & d->ht[1].sizemask);
        e = d->ht[1].table[idx];
        while (e) {
            if (d->compare_fn(e->key, key) == 0)
                return e;
            e = e->next;
        }
    }
    if (d->ht[0].size) {
        idx = (unsigned long)(h & d->ht[0].sizemask);
        e = d->ht[0].table[idx];
        while (e) {
            if (d->compare_fn(e->key, key) == 0)
                return e;
            e = e->next;
        }
    }
    return NULL;
}

/**
 * @brief Insert key/val. Takes ownership on success only.
 * @return DICT_OK on insert, DICT_ERR if the key already exists (caller
 *         keeps ownership of key and val in that case).
 */
int dict_add(dict_t *d, void *key, void *val)
{
    dict_entry_t *e;
    uint64_t h;
    unsigned long idx;
    int table;
    if (d->ht[0].size == 0 && d->ht[1].size == 0) {
        /* First insert: allocate ht[0] directly (no rehash dance). */
        d->ht[0].table = dict_alloc_table(DICT_INITIAL_SIZE);
        d->ht[0].size = DICT_INITIAL_SIZE;
        d->ht[0].sizemask = DICT_INITIAL_SIZE - 1;
        d->ht[0].used = 0;
    } else {
        dict_rehash_if_needed(d);
    }
    e = dict_find(d, key);
    if (e)
        return DICT_ERR;
    h = d->hash_fn(key);
    table = dict_is_rehashing(d) ? 1 : 0;
    idx = (unsigned long)(h & d->ht[table].sizemask);
    e = dict_new_entry(key, val);
    e->next = d->ht[table].table[idx];
    d->ht[table].table[idx] = e;
    d->ht[table].used++;
    return DICT_OK;
}

/**
 * @brief Insert or replace key/val (owns new key/val on success; on
 *        replace, the OLD key is freed with the key destructor and the
 *        old value with the value destructor, and the new ones take over).
 */
int dict_replace(dict_t *d, void *key, void *val)
{
    dict_entry_t *e = dict_find(d, key);
    if (!e) {
        if (dict_add(d, key, val) == DICT_OK)
            return 1;
        return 0;
    }
    if (d->key_dtor)
        d->key_dtor(e->key);
    if (d->val_dtor)
        d->val_dtor(e->value);
    e->key = key;
    e->value = val;
    return 0;
}

/** @brief Unlink and free the entry for key (frees key+value). */
int dict_delete(dict_t *d, const void *key)
{
    dict_entry_t *he, **prevref;
    uint64_t h;
    int table;
    if (dict_is_rehashing(d))
        (void)dict_rehash_step(d, REHASH_STEPS);
    h = d->hash_fn(key);
    for (table = dict_is_rehashing(d) ? 1 : 0; ; table--) {
        unsigned long idx;
        if (d->ht[table].size == 0) {
            if (table == 0)
                break;
            continue;
        }
        idx = (unsigned long)(h & d->ht[table].sizemask);
        he = d->ht[table].table[idx];
        prevref = &d->ht[table].table[idx];
        while (he) {
            if (d->compare_fn(he->key, key) == 0) {
                *prevref = he->next;
                d->ht[table].used--;
                if (d->key_dtor)
                    d->key_dtor(he->key);
                if (d->val_dtor)
                    d->val_dtor(he->value);
                zfree(he);
                return DICT_OK;
            }
            prevref = &he->next;
            he = he->next;
        }
        if (table == 0)
            break;
    }
    return DICT_ERR;
}

/** @brief Delete only if the stored value pointer matches `val`. */
int dict_delete_entry(dict_t *d, const void *key, void *val)
{
    dict_entry_t *e = dict_find(d, key);
    if (!e || e->value != val)
        return DICT_ERR;
    return dict_delete(d, key);
}

/**
 * @brief Internal xorshift64* PRNG for random sampling (eviction).
 *
 * Deliberately NOT rand()/srand(): keeping our own state avoids global
 * libc interference, and sampling quality only needs to be uniform-ish.
 * Initialized lazily from a fixed seed mixed with the dict address —
 * good enough for keyspace sampling; not a security primitive.
 */
static unsigned long long dict_rng_state = 0;

static unsigned long dict_rand(void)
{
    unsigned long long x;
    if (dict_rng_state == 0)
        dict_rng_state = 0x2545F4914F6CDD1DULL ^ (unsigned long long)(uintptr_t)&dict_rng_state;
    x = dict_rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    dict_rng_state = x;
    return (unsigned long)(x * 0x2545F4914F6CDD1DULL);
}

/** @brief A uniformly random entry, or NULL when empty. */
dict_entry_t *dict_random_entry(dict_t *d)
{
    unsigned long tries = 0;
    unsigned long total = dict_size(d);
    if (total == 0)
        return NULL;
    /* Rejection-sample an arbitrary bucket; bounded so a pathological
     * empty-bucket layout still terminates. */
    while (tries < total * 10UL + 100UL) {
        unsigned long idx;
        dict_entry_t *e;
        int table = 0;
        tries++;
        if (dict_is_rehashing(d) && (dict_rand() & 1UL))
            table = 1;
        if (d->ht[table].size == 0)
            table = 1 - table;
        if (d->ht[table].size == 0)
            return NULL;
        idx = dict_rand() % d->ht[table].size;
        e = d->ht[table].table[idx];
        if (e) {
            unsigned long skip = dict_rand() % total;
            while (e && skip) {
                e = e->next;
                skip--;
            }
            if (e)
                return e;
        }
    }
    return NULL;
}

/** @brief Get a safe iterator over all entries (delete-safe via next). */
dict_iterator_t *dict_get_iterator(dict_t *d)
{
    dict_iterator_t *iter = (dict_iterator_t *)zmalloc(sizeof(dict_iterator_t));
    iter->d = d;
    iter->table = 0;
    iter->index = -1;
    iter->entry = NULL;
    iter->next_entry = NULL;
    d->iter_count++;
    return iter;
}

/** @brief Next entry from the iterator, or NULL when exhausted. */
dict_entry_t *dict_next(dict_iterator_t *iter)
{
    while (1) {
        if (iter->entry) {
            dict_entry_t *e = iter->entry;
            iter->entry = e->next;
            return e;
        }
        iter->index++;
        if (iter->index >= 0 &&
            (unsigned long)iter->index < iter->d->ht[iter->table].size) {
            iter->entry = iter->d->ht[iter->table].table[iter->index];
            continue;
        }
        iter->index = -1;
        iter->table++;
        if (iter->table > 1)
            return NULL;
    }
}

/** @brief Release an iterator obtained from dict_get_iterator(). */
void dict_release_iterator(dict_iterator_t *iter)
{
    if (!iter)
        return;
    if (iter->d)
        iter->d->iter_count--;
    zfree(iter);
}

/** @brief FNV-1a 64-bit hash over raw bytes (see dict.h caveat). */
uint64_t dict_sds_hash(const void *key)
{
    return dict_hash_fnv1a_raw((const char *)key, sdslen((const sds)key));
}

/** @brief sds equality: length + memcmp (binary-safe). */
int dict_sds_compare(const void *key1, const void *key2)
{
    return sdscmp((const sds)key1, (const sds)key2);
}

/** @brief Key destructor for sds keys. */
void dict_sds_dtor(void *ptr)
{
    sdsfree((sds)ptr);
}

/** @brief Value destructor for heap int64_t values. */
void dict_int64_dtor(void *ptr)
{
    zfree(ptr);
}

/** @brief Value destructor for heap double values. */
void dict_double_dtor(void *ptr)
{
    zfree(ptr);
}
