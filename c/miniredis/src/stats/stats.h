#ifndef MINIRedis_STATS_H
#define MINIRedis_STATS_H

#include <stdint.h>
#include <time.h>

/*
 * stats — process counters + INFO/MEMORY STATS rendering.
 *
 * All counters below are touched ONLY on the event-loop thread (plus
 * startup-time resets), so no atomics or locks. INFO rendering (used by
 * the INFO command and /api/stats) lives here so both surfaces share
 * one source of truth.
 */
typedef struct server_stats {
    uint64_t total_commands_processed;
    uint64_t total_connections;
    uint64_t expired_keys;
    uint64_t evicted_keys;
    uint64_t keyspace_hits;
    uint64_t keyspace_misses;
    uint64_t rejected_connections;
    uint64_t rdb_saves;
    uint64_t aof_rewrites_completed;
    uint64_t aof_current_size;
    uint64_t rdb_last_error;
    time_t uptime_start;
} server_stats_t;

extern server_stats_t g_stats;

void stats_init(void);
void stats_on_command(void);
void stats_on_connect(void);
void stats_on_expire(void);
void stats_on_evict(void);
void stats_on_hit(void);
void stats_on_miss(void);

/* Forward decl: the keyspace lives in commands.h but stats needs only
 * counts; main.c passes them in at render time via these setters. */
void stats_set_keyspace(unsigned long keys, unsigned long expires_keys);
void stats_set_persistence(uint64_t rdb_saves_completed,
                           uint64_t aof_rewrites_completed,
                           uint64_t aof_current_size);
unsigned long stats_keyspace_keys(void);
unsigned long stats_keyspace_expires(void);

/* Append a bulk-string of INFO sections to buf (sds). */
struct sds_buf;
void stats_build_info(char *buf, size_t cap);
void stats_build_memory_stats(char *buf, size_t cap);

#endif /* MINIRedis_STATS_H */
