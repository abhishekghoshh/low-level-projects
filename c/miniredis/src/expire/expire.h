#ifndef MINIRedis_EXPIRE_H
#define MINIRedis_EXPIRE_H

#include <stdint.h>

#include "ds/dict.h"
#include "ds/sds.h"

/*
 * expire — TTL table (key -> int64 expiry unix-ms) + dual expiration.
 *
 * Entry shape: the expiry dict maps the SAME sds key object used by the
 * main dict (shared pointer) to a heap int64_t deadline. Sharing the
 * key pointer means dict_get_expire() lookups use the caller's key.
 *
 *   - Passive: db_get() consults expire_is_expired() on every access;
 *     expired keys are deleted on the spot (and counted).
 *   - Active:  expire_cycle() runs on a 100 ms ae timer; it samples up
 *     to 20 keys per round (like Redis) and repeats while more than
 *     25% of a round expired, bounded by total work per cycle.
 *
 * "Now" comes from unix_ms() (mem.h) unless overridden for tests via
 * expire_set_now_override().
 */
typedef struct expire_table {
    dict_t *d; /* key sds (shared) -> heap int64_t deadline ms */
} expire_table_t;

expire_table_t *expire_create(void);
void expire_free(expire_table_t *t);

/* Set/clear deadlines (key pointer must be the dict key sds; storing
 * shares that same pointer — the expiry dict's key destructor is NULL
 * because the main dict owns the sds). */
void expire_set(expire_table_t *t, sds key, int64_t deadline_ms);
void expire_remove(expire_table_t *t, const sds key);
int64_t expire_get(expire_table_t *t, const sds key); /* -1 when absent */
int expire_is_expired(expire_table_t *t, const sds key);
unsigned long expire_count(expire_table_t *t);

/* Test clock override (0 = use real time). */
void expire_set_now_override(uint64_t ms);

/* Active cycle: returns number of keys expired this cycle. */
int expire_cycle(expire_table_t *t, dict_t *db, void (*del_fn)(void *, const sds));

#endif /* MINIRedis_EXPIRE_H */
