/*
 * expire.c — TTL dict + passive/active expiration (see expire.h).
 *
 * The expiry dict shares the main dict's key sds objects; its key
 * destructor is therefore NULL (ownership stays with the main dict).
 * Deadlines are heap int64_t unix-milliseconds.
 */
#include <stdlib.h>
#include <string.h>

#include "expire/expire.h"
#include "mem/mem.h"
#include "stats/stats.h"

static uint64_t now_override_ms = 0;

/** @brief Current time for expiry checks (override wins; used by tests). */
static uint64_t expire_now(void)
{
    if (now_override_ms)
        return now_override_ms;
    return unix_ms();
}

/** @brief Test hook: pin "now" (0 restores wall clock). */
void expire_set_now_override(uint64_t ms)
{
    now_override_ms = ms;
}

/** @brief Create the expiry table (key dtors NULL: shared key ownership). */
expire_table_t *expire_create(void)
{
    expire_table_t *t = (expire_table_t *)zmalloc(sizeof(expire_table_t));
    t->d = dict_create(dict_sds_hash, dict_sds_compare, NULL, dict_int64_dtor);
    return t;
}

/** @brief Free the expiry table (deadlines only; keys stay with main dict). */
void expire_free(expire_table_t *t)
{
    if (!t)
        return;
    dict_free(t->d);
    zfree(t);
}

/** @brief Set/replace the deadline for a key sds that already exists. */
void expire_set(expire_table_t *t, sds key, int64_t deadline_ms)
{
    int64_t *v = (int64_t *)zmalloc(sizeof(int64_t));
    *v = deadline_ms;
    if (dict_add(t->d, (void *)key, v) == DICT_OK)
        return;
    /* existed: replace value (keep the shared key pointer) */
    {
        dict_entry_t *e = dict_find(t->d, key);
        if (e) {
            zfree(e->value);
            e->value = v;
        } else {
            zfree(v);
        }
    }
}

/** @brief Remove a key's deadline (no-op when absent). */
void expire_remove(expire_table_t *t, const sds key)
{
    (void)dict_delete(t->d, key);
}

/** @brief Deadline for key, or -1 when it has none. */
int64_t expire_get(expire_table_t *t, const sds key)
{
    dict_entry_t *e = dict_find(t->d, key);
    if (!e)
        return -1;
    return *(int64_t *)e->value;
}

/** @brief Number of keys carrying a TTL. */
unsigned long expire_count(expire_table_t *t)
{
    return dict_size(t->d);
}

/** @brief Whether key's deadline has passed (absent deadline = not expired). */
int expire_is_expired(expire_table_t *t, const sds key)
{
    int64_t dl = expire_get(t, key);
    if (dl < 0)
        return 0;
    return (uint64_t)dl <= expire_now();
}

/**
 * @brief Active expiration cycle (Redis-like sampling).
 *
 * Each round samples up to 20 random TTL keys; expired ones are deleted
 * via del_fn (which frees the main-dict entry and the expiry entry).
 * While >25% of a round expired, repeat (bounded to 10 rounds / 200
 * samples per cycle so the loop thread is never starved).
 *
 * @param del_fn Callback (db dict, key) deleting a key from the keyspace.
 * @return Keys expired this cycle.
 */
int expire_cycle(expire_table_t *t, dict_t *db,
                 void (*del_fn)(void *, const sds))
{
    int total_expired = 0;
    int round;
    (void)db;
    if (dict_size(t->d) == 0)
        return 0;
    for (round = 0; round < 10; round++) {
        int sampled = 0;
        int expired_this_round = 0;
        int i;
        for (i = 0; i < 20; i++) {
            dict_entry_t *e = dict_random_entry(t->d);
            sds key;
            if (!e)
                break;
            key = (sds)e->key;
            sampled++;
            if (expire_is_expired(t, key)) {
                del_fn(NULL, key);
                stats_on_expire();
                expired_this_round++;
                total_expired++;
            }
        }
        if (sampled == 0)
            break;
        if (expired_this_round * 4 <= sampled) /* <=25% expired: stop */
            break;
        if (dict_size(t->d) == 0)
            break;
    }
    return total_expired;
}
