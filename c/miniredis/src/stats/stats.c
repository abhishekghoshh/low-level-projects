/*
 * stats.c — counters and INFO / MEMORY STATS rendering (see stats.h).
 * Keyspace counts are cached by main.c/commands.c via stats_set_keyspace
 * whenever the dict size changes (keeps stats.c free of keyspace deps).
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "stats/stats.h"
#include "config.h"
#include "mem/mem.h"

server_stats_t g_stats;

static unsigned long cached_keys = 0;
static unsigned long cached_expires = 0;

/** @brief Reset all counters (called once at startup). */
void stats_init(void)
{
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.uptime_start = time(NULL);
    cached_keys = 0;
    cached_expires = 0;
}

/** @brief Count one executed command (incremented by the dispatcher). */
void stats_on_command(void)
{
    g_stats.total_commands_processed++;
}

/** @brief Count one accepted client connection. */
void stats_on_connect(void)
{
    g_stats.total_connections++;
}

/** @brief Count one expired key (passive or active). */
void stats_on_expire(void)
{
    g_stats.expired_keys++;
}

/** @brief Count one evicted key (memory-policy eviction). */
void stats_on_evict(void)
{
    g_stats.evicted_keys++;
}

/** @brief Count a keyspace hit (GET-like access found the key). */
void stats_on_hit(void)
{
    g_stats.keyspace_hits++;
}

/** @brief Count a keyspace miss (GET-like access missed / expired). */
void stats_on_miss(void)
{
    g_stats.keyspace_misses++;
}

/** @brief Cache current keyspace sizes for INFO rendering. */
void stats_set_keyspace(unsigned long keys, unsigned long expires_keys)
{
    cached_keys = keys;
    cached_expires = expires_keys;
}

/** @brief Cache persistence counters for INFO / /api/stats rendering. */
void stats_set_persistence(uint64_t rdb_saves_completed,
                           uint64_t aof_rewrites_completed,
                           uint64_t aof_current_size)
{
    g_stats.rdb_saves = rdb_saves_completed;
    g_stats.aof_rewrites_completed = aof_rewrites_completed;
    g_stats.aof_current_size = aof_current_size;
}

/** @brief Last cached key count. */
unsigned long stats_keyspace_keys(void)
{
    return cached_keys;
}

/** @brief Last cached key-with-TTL count. */
unsigned long stats_keyspace_expires(void)
{
    return cached_expires;
}

/** @brief OS name for INFO (compile-time, no macro-in-arguments). */
static const char *stats_os_name(void)
{
#if defined(__linux__)
    return "Linux";
#elif defined(__APPLE__)
    return "Darwin";
#else
    return "unknown";
#endif
}

/**
 * @brief Render RESP INFO text (CRLF sections) into buf.
 *
 * `miniredis_version` is the version surface (some clients probe
 * redis_version; we deliberately brand ours). Uptime in seconds.
 */
void stats_build_info(char *buf, size_t cap)
{
    long uptime = (long)(time(NULL) - g_stats.uptime_start);
    if (uptime < 0)
        uptime = 0;
    snprintf(buf, cap,
             "# Server\r\n"
             "miniredis_version:1.0.0\r\n"
             "miniredis_mode:standalone\r\n"
             "os:%s\r\n"
             "arch_bits:64\r\n"
             "uptime_in_seconds:%ld\r\n"
             "# Clients\r\n"
             "connected_clients:1\r\n"
             "# Memory\r\n"
             "used_memory:%zu\r\n"
             "used_memory_human:%zuB\r\n"
             "maxmemory:%llu\r\n"
             "maxmemory_human:%lluB\r\n"
             "maxmemory_policy:%s\r\n"
             "# Stats\r\n"
             "total_commands_processed:%llu\r\n"
             "total_connections_received:%llu\r\n"
             "expired_keys:%llu\r\n"
             "evicted_keys:%llu\r\n"
             "keyspace_hits:%llu\r\n"
             "keyspace_misses:%llu\r\n"
             "# Persistence\r\n"
             "rdb_saves:%llu\r\n"
             "rdb_saves_completed:%llu\r\n"
             "aof_rewrites_completed:%llu\r\n"
             "aof_current_size:%llu\r\n"
             "rdb_last_error:%llu\r\n"
             "# Keyspace\r\n"
             "db0:keys=%lu,expires=%lu,avg_ttl=0\r\n",
             stats_os_name(),
             uptime,
             zmalloc_used(),
             zmalloc_used(),
             (unsigned long long)server_config.maxmemory,
             (unsigned long long)server_config.maxmemory,
             evict_policy_name(server_config.maxmemory_policy),
             (unsigned long long)g_stats.total_commands_processed,
             (unsigned long long)g_stats.total_connections,
             (unsigned long long)g_stats.expired_keys,
             (unsigned long long)g_stats.evicted_keys,
             (unsigned long long)g_stats.keyspace_hits,
             (unsigned long long)g_stats.keyspace_misses,
             (unsigned long long)g_stats.rdb_saves,
             (unsigned long long)g_stats.rdb_saves,
             (unsigned long long)g_stats.aof_rewrites_completed,
             (unsigned long long)g_stats.aof_current_size,
             (unsigned long long)g_stats.rdb_last_error,
             cached_keys, cached_expires);
}

/**
 * @brief Render MEMORY STATS array content as flat text lines
 *        (MEMORY STATS command wraps these as a RESP map in commands.c).
 *
 * Lines are "key value" pairs; the command layer turns them into a map.
 */
void stats_build_memory_stats(char *buf, size_t cap)
{
    snprintf(buf, cap,
             "peak.allocated %zu\n"
             "allocated %zu\n"
             "maxmemory %llu\n"
             "maxmemory-policy %s\n"
             "keys %lu\n"
             "expires %lu\n",
             zmalloc_used(), zmalloc_used(),
             (unsigned long long)server_config.maxmemory,
             evict_policy_name(server_config.maxmemory_policy),
             cached_keys, cached_expires);
}
