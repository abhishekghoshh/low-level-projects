/*
 * skiplist.c — Redis-style zskiplist + zset dual index (see skiplist.h).
 *
 * Ordering: ascending (score, member) with member compared binary-safe
 * (sdscmp). Insert/delete walk the classic update[] array while
 * accumulating per-level ranks; span counters are maintained exactly
 * as in Redis' zskiplist (link span = number of level-0 steps it
 * skips), which makes zsl_get_by_rank O(log N) expected.
 *
 * Accounting: every node/header/list allocation goes through zmalloc,
 * so node memory (struct + level array) is inside mem_used(); member
 * sds payloads are owned by the companion dict and counted there.
 */
#include <stdlib.h>
#include <string.h>

#include "ds/skiplist.h"
#include "mem/mem.h"

/* Deterministic-enough PRNG for level generation (own state, no libc
 * global interference). Seeded from a fixed constant at first use;
 * level distribution quality only needs to be geometric-ish. */
static unsigned long long zsl_rng_state = 0;

static unsigned int zsl_rand32(void)
{
    unsigned long long x;
    if (zsl_rng_state == 0)
        zsl_rng_state = 0x9E3779B97F4A7C15ULL;
    x = zsl_rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    zsl_rng_state = x;
    return (unsigned int)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

/** @brief Random node level: geometric with p=ZSKIPLIST_P, capped. */
int zsl_random_level(void)
{
    int level = 1;
    while (level < ZSKIPLIST_MAX_LEVEL &&
           (zsl_rand32() % 10000u) < (unsigned int)(ZSKIPLIST_P * 10000.0))
        level++;
    return level;
}

/** @brief Allocate a node with the given level (member/score set by caller). */
static skiplist_node_t *zsl_new_node(int level, double score, sds member)
{
    skiplist_node_t *n = (skiplist_node_t *)zmalloc(
        sizeof(skiplist_node_t) + sizeof(skiplist_level_t) * (size_t)level);
    n->score = score;
    n->member = member;
    n->backward = NULL;
    return n;
}

/** @brief Create an empty skiplist with a header sentinel. */
skiplist_t *zsl_create(void)
{
    int j;
    skiplist_t *zsl = (skiplist_t *)zmalloc(sizeof(skiplist_t));
    zsl->header = zsl_new_node(ZSKIPLIST_MAX_LEVEL, 0, NULL);
    for (j = 0; j < ZSKIPLIST_MAX_LEVEL; j++) {
        zsl->header->level[j].forward = NULL;
        zsl->header->level[j].span = 0;
    }
    zsl->tail = NULL;
    zsl->length = 0;
    zsl->level = 1;
    return zsl;
}

/** @brief Free a skiplist and all its nodes (members are borrowed). */
void zsl_free(skiplist_t *zsl)
{
    skiplist_node_t *node, *next;
    if (!zsl)
        return;
    node = zsl->header->level[0].forward;
    while (node) {
        next = node->level[0].forward;
        zfree(node);
        node = next;
    }
    zfree(zsl->header);
    zfree(zsl);
}

/** @brief Member comparison used for the (score,member) total order. */
static int zsl_member_cmp(const sds a, const sds b)
{
    return sdscmp(a, b);
}

/** @brief Strict (score,member) less-than: is (s1,m1) < (s2,m2)? */
static int zsl_less(double s1, sds m1, double s2, sds m2)
{
    if (s1 != s2)
        return s1 < s2;
    return zsl_member_cmp(m1, m2) < 0;
}

/**
 * @brief Insert (score, member). Member is borrowed (ownership stays
 *        with the companion dict key).
 * @return The inserted node. Span bookkeeping follows Redis exactly:
 *         per-level rank[] accumulates the span of traversed links.
 */
skiplist_node_t *zsl_insert(skiplist_t *zsl, double score, sds member)
{
    skiplist_node_t *update[ZSKIPLIST_MAX_LEVEL];
    unsigned long rank[ZSKIPLIST_MAX_LEVEL];
    skiplist_node_t *x;
    int i, level;

    x = zsl->header;
    for (i = zsl->level - 1; i >= 0; i--) {
        rank[i] = (i == (zsl->level - 1)) ? 0 : rank[i + 1];
        while (x->level[i].forward &&
               zsl_less(x->level[i].forward->score,
                        x->level[i].forward->member, score, member)) {
            rank[i] += x->level[i].span;
            x = x->level[i].forward;
        }
        update[i] = x;
    }
    level = zsl_random_level();
    if (level > zsl->level) {
        for (i = zsl->level; i < level; i++) {
            rank[i] = 0;
            update[i] = zsl->header;
            zsl->header->level[i].span = zsl->length;
        }
        zsl->level = level;
    }
    x = zsl_new_node(level, score, member);
    for (i = 0; i < level; i++) {
        x->level[i].forward = update[i]->level[i].forward;
        update[i]->level[i].forward = x;
        /* span of new link = old span minus steps before the insertion
         * point at this level; predecessor link gets the remainder. */
        x->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
        update[i]->level[i].span = (rank[0] - rank[i]) + 1;
    }
    for (i = level; i < zsl->level; i++) {
        update[i]->level[i].span++;
    }
    x->backward = (update[0] == zsl->header) ? NULL : update[0];
    if (x->level[0].forward)
        x->level[0].forward->backward = x;
    else
        zsl->tail = x;
    zsl->length++;
    return x;
}

/**
 * @brief Delete (score, member) when present.
 * @return 1 when removed, 0 when absent.
 */
int zsl_delete(skiplist_t *zsl, double score, sds member)
{
    skiplist_node_t *update[ZSKIPLIST_MAX_LEVEL];
    skiplist_node_t *x;
    int i;

    x = zsl->header;
    for (i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward &&
               zsl_less(x->level[i].forward->score,
                        x->level[i].forward->member, score, member))
            x = x->level[i].forward;
        update[i] = x;
    }
    x = x->level[0].forward;
    if (x && x->score == score && zsl_member_cmp(x->member, member) == 0) {
        for (i = 0; i < zsl->level; i++) {
            if (update[i]->level[i].forward == x) {
                update[i]->level[i].span += x->level[i].span - 1;
                update[i]->level[i].forward = x->level[i].forward;
            } else {
                update[i]->level[i].span--;
            }
        }
        if (x->level[0].forward)
            x->level[0].forward->backward = x->backward;
        else
            zsl->tail = x->backward;
        while (zsl->level > 1 &&
               zsl->header->level[zsl->level - 1].forward == NULL)
            zsl->level--;
        zfree(x);
        zsl->length--;
        return 1;
    }
    return 0;
}

/**
 * @brief First node with score >= min (and score <= max when max >= min).
 * @return Node pointer or NULL when the range is empty ahead.
 */
skiplist_node_t *zsl_first_in_range(skiplist_t *zsl, double min, double max)
{
    skiplist_node_t *x = zsl->header;
    int i;
    (void)max;
    for (i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward && x->level[i].forward->score < min)
            x = x->level[i].forward;
    }
    x = x->level[0].forward;
    if (x && x->score > max)
        return NULL;
    return x;
}

/**
 * @brief Node at 1-based rank (1 = first), O(log N) expected via spans.
 * @return Node or NULL when rank is out of range.
 */
skiplist_node_t *zsl_get_by_rank(skiplist_t *zsl, unsigned long rank)
{
    skiplist_node_t *x = zsl->header;
    unsigned long traversed = 0;
    int i;
    if (rank == 0 || rank > zsl->length)
        return NULL;
    for (i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward &&
               (traversed + x->level[i].span) <= rank) {
            traversed += x->level[i].span;
            x = x->level[i].forward;
        }
        if (traversed == rank)
            return x;
    }
    return NULL;
}

/**
 * @brief Collect nodes for 0-based inclusive [start, stop] (already
 *        normalised by the caller) using one rank seek + level-0 walk.
 * @return Number of nodes written (at most max_out).
 */
size_t zsl_range_by_rank(skiplist_t *zsl, long start, long stop,
                         skiplist_node_t **out_nodes, size_t max_out)
{
    skiplist_node_t *x;
    size_t count = 0;
    long i;
    if (start < 0 || stop < start || max_out == 0)
        return 0;
    x = zsl_get_by_rank(zsl, (unsigned long)start + 1UL);
    for (i = start; x && i <= stop && count < max_out; i++) {
        out_nodes[count++] = x;
        x = x->level[0].forward;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* zset — dual-index sorted set (dict member->score + skiplist)        */
/* ------------------------------------------------------------------ */

/** @brief Create an empty zset (dict + skiplist halves). */
zset_t *zset_create(void)
{
    zset_t *zs = (zset_t *)zmalloc(sizeof(zset_t));
    if (!zs)
        return NULL;
    zs->dict = dict_create(dict_sds_hash, dict_sds_compare, dict_sds_dtor,
                           dict_double_dtor);
    zs->zsl = zsl_create();
    if (!zs->dict || !zs->zsl) {
        zset_free(zs);
        return NULL;
    }
    return zs;
}

/** @brief Free a zset (dict owns members/scores; skiplist nodes freed). */
void zset_free(zset_t *zs)
{
    if (!zs)
        return;
    if (zs->dict)
        dict_free(zs->dict);
    if (zs->zsl)
        zsl_free(zs->zsl);
    zfree(zs);
}

/**
 * @brief Add or update (score, member).
 *
 * Callers must apply the OOM gate (evict + mem_would_exceed) BEFORE
 * calling for the new-member case — this function allocates the boxed
 * score, the dict entry, and the skiplist node.
 *
 * Dict keys are sds (length-prefixed, binary-safe), so the probe goes
 * through a temporary sds copy of the C string; the member bytes
 * stored in the dict (and borrowed by the skiplist node) are an owned
 * sds duplicate. Members with embedded NULs must use the sds-native
 * entry point (commands.c passes resp argv sds directly via the
 * internal helper below).
 * @return 1 inserted-new, 0 updated-existing, -1 on allocation failure.
 */
int zset_add_sds(zset_t *zs, double score, sds member)
{
    dict_entry_t *e = dict_find(zs->dict, member);
    if (e) {
        double old = *(double *)e->value;
        if (old != score) {
            zsl_delete(zs->zsl, old, (sds)e->key);
            *(double *)e->value = score;
            if (!zsl_insert(zs->zsl, score, (sds)e->key))
                return -1;
        }
        return 0;
    }
    {
        double *boxed = (double *)zmalloc(sizeof(double));
        sds keycopy;
        dict_entry_t *ne;
        if (!boxed)
            return -1;
        *boxed = score;
        keycopy = sdsdup(member);
        if (dict_add(zs->dict, keycopy, boxed) != DICT_OK) {
            sdsfree(keycopy);
            zfree(boxed);
            return -1;
        }
        ne = dict_find(zs->dict, keycopy);
        if (!zsl_insert(zs->zsl, score, (sds)ne->key)) {
            dict_delete(zs->dict, keycopy);
            return -1;
        }
        return 1;
    }
}

int zset_add(zset_t *zs, double score, const char *member)
{
    sds probe = sdsnew(member);
    int rc = zset_add_sds(zs, score, probe);
    sdsfree(probe);
    return rc;
}

/** @brief Remove member (sds, binary-safe). Returns 1 removed, 0 absent. */
int zset_remove_sds(zset_t *zs, sds member)
{
    dict_entry_t *e = dict_find(zs->dict, member);
    if (!e)
        return 0;
    zsl_delete(zs->zsl, *(double *)e->value, (sds)e->key);
    return (dict_delete(zs->dict, member) == DICT_OK) ? 1 : 0;
}

/** @brief Remove member (C string). Returns 1 removed, 0 absent. */
int zset_remove(zset_t *zs, const char *member)
{
    sds probe = sdsnew(member);
    int rc = zset_remove_sds(zs, probe);
    sdsfree(probe);
    return rc;
}

/** @brief Score lookup (sds, binary-safe). Returns 1 found, 0 absent. */
int zset_score_sds(zset_t *zs, sds member, double *out_score)
{
    dict_entry_t *e = dict_find(zs->dict, member);
    if (!e)
        return 0;
    if (out_score)
        *out_score = *(double *)e->value;
    return 1;
}

/** @brief Score lookup by C-string member. Returns 1 found, 0 absent. */
int zset_score(zset_t *zs, const char *member, double *out_score)
{
    sds probe = sdsnew(member);
    int found = zset_score_sds(zs, probe, out_score);
    sdsfree(probe);
    return found;
}

/** @brief Cardinality (skiplist length; equals dict size by invariant). */
size_t zset_card(const zset_t *zs)
{
    return zs ? zs->zsl->length : 0;
}

/**
 * @brief Rank range with Redis-style negative-index normalisation.
 * @return Entries written (bounded by max_out and the range size).
 */
size_t zset_range(const zset_t *zs, long start, long stop,
                  const char **out_members, double *out_scores, size_t max_out)
{
    long len = (long)zset_card(zs);
    skiplist_node_t *x;
    size_t count = 0;
    long i;
    if (len == 0 || max_out == 0)
        return 0;
    if (start < 0)
        start = len + start;
    if (stop < 0)
        stop = len + stop;
    if (start < 0)
        start = 0;
    if (start > stop || start >= len)
        return 0;
    if (stop >= len)
        stop = len - 1;
    x = zsl_get_by_rank(zs->zsl, (unsigned long)start + 1UL);
    for (i = start; x && i <= stop && count < max_out; i++) {
        if (out_members)
            out_members[count] = x->member;
        if (out_scores)
            out_scores[count] = x->score;
        count++;
        x = x->level[0].forward;
    }
    return count;
}
