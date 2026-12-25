#ifndef MINIRedis_SKIPLIST_H
#define MINIRedis_SKIPLIST_H

#include <stddef.h>
#include <stdint.h>

#include "ds/dict.h"
#include "ds/sds.h"

/*
 * skiplist — Redis-style zskiplist for sorted sets.
 *
 * Ordered by (score, member) with double scores and sds members.
 * Classic probabilistic skip list: random levels (geometric, p=0.25,
 * max 32), a header sentinel, BACKWARD links, and SPAN counters on
 * every level link (number of nodes skipped over). Spans give
 * O(log N) rank access (zsl_get_by_rank) and rank-range scans
 * (zsl_range_by_rank) instead of O(N) level-0 walks; backward links
 * give O(1) predecessor steps and maintain the tail pointer in O(1).
 *
 * The zset_t layer below pairs this ordered index with a companion
 * dict (member -> boxed double* score): O(1) average score lookup,
 * O(log N) rank/range operations — exactly the dual-index design of
 * the Redis zset. Members are sds (binary-safe); the skiplist stores
 * BORROWED member pointers owned by the dict keys (create_zset_object
 * in mem.c keeps the same invariants; zset_* below is the convenience
 * API used by commands.c).
 */
#define ZSKIPLIST_MAX_LEVEL 32
#define ZSKIPLIST_P 0.25

typedef struct skiplist_level {
    struct skiplist_node *forward;
    unsigned long span; /* nodes skipped over by this link */
} skiplist_level_t;

struct skiplist_node {
    sds member;                 /* borrowed (owned by companion dict) */
    double score;
    struct skiplist_node *backward;
    skiplist_level_t level[];
};
typedef struct skiplist_node skiplist_node_t;

typedef struct skiplist {
    struct skiplist_node *header;
    struct skiplist_node *tail;
    unsigned long length;
    int level;
} skiplist_t;

/* --- raw ordered index (member borrowed) --- */
skiplist_t *zsl_create(void);
void zsl_free(skiplist_t *zsl);
struct skiplist_node *zsl_insert(skiplist_t *zsl, double score, sds member);
int zsl_delete(skiplist_t *zsl, double score, sds member);
struct skiplist_node *zsl_first_in_range(skiplist_t *zsl, double min, double max);
struct skiplist_node *zsl_get_by_rank(skiplist_t *zsl, unsigned long rank); /* 1-based */
size_t zsl_range_by_rank(skiplist_t *zsl, long start, long stop,
                         skiplist_node_t **out_nodes, size_t max_out);
int zsl_random_level(void);

/* --- zset: dual-index sorted set (dict member->score + skiplist) --- */
typedef struct zset {
    dict_t *dict;      /* member sds -> boxed double* (owned by dict) */
    skiplist_t *zsl;   /* (score, member) ordered index, borrowed members */
} zset_t;

zset_t *zset_create(void);
void zset_free(zset_t *zs);
/* Add or update (C-string member). Returns 1 inserted-new, 0 updated, -1 OOM. */
int zset_add(zset_t *zs, double score, const char *member);
/* Add or update (sds member, binary-safe; used by commands.c argv path).
 * Returns 1 inserted-new, 0 updated, -1 on allocation failure. */
int zset_add_sds(zset_t *zs, double score, sds member);
/* Remove by member. Returns 1 removed, 0 absent. */
int zset_remove(zset_t *zs, const char *member);
int zset_remove_sds(zset_t *zs, sds member);
/* Score lookup. Returns 1 found (score in *out), 0 absent. */
int zset_score(zset_t *zs, const char *member, double *out_score);
int zset_score_sds(zset_t *zs, sds member, double *out_score);
size_t zset_card(const zset_t *zs);
/* 0-based inclusive [start, stop] with negative-index normalisation.
 * Writes borrowed member pointers into out_members (if non-NULL) and/or
 * scores into out_scores (if non-NULL); at most max_out each.
 * Returns number of entries written. */
size_t zset_range(const zset_t *zs, long start, long stop,
                  const char **out_members, double *out_scores, size_t max_out);

#endif /* MINIRedis_SKIPLIST_H */
