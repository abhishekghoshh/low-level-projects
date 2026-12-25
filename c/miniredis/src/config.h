#ifndef MINIRedis_CONFIG_H
#define MINIRedis_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "mem/mem.h"

/*
 * config — miniredis.conf + CLI parsing (main.c is wiring only).
 *
 * Precedence: defaults < config file < CLI overrides. Unknown config
 * directives and unknown CLI flags are hard errors (loud failure beats
 * silent misconfiguration). `save` points are stored as
 * "seconds changes" pairs; when at least one is configured, shutdown
 * performs a save (documented simplification of Redis' save-on-shutdown
 * when dirty).
 */
typedef struct server_config {
    int port;                 /* default 6379 */
    int maxclients;           /* accept cap (default 4096) */
    char bind[64];            /* default "127.0.0.1" */
    uint64_t maxmemory;       /* bytes; 0 = unlimited */
    int maxmemory_policy;     /* evict_policy_t */
    int maxmemory_samples;    /* eviction sample size (default 5, cap 64) */
    int rdb_enabled;          /* save rules + shutdown save gate */
    int rdb_fail_on_error;    /* 1 = abort startup on a corrupt RDB;
                               * 0 = warn and continue (AOF replay) */
    char dir[512];            /* working dir for rdb/aof (default ".") */
    char dbfilename[256];     /* RDB basename inside dir (default "dump.rdb") */
    char appendfilename[256]; /* AOF basename inside dir (default "appendonly.aof") */
    int appendonly;           /* 0/1 */
    int appendfsync;          /* 0=no, 1=everysec, 2=always */
    uint64_t aof_rewrite_min_bytes; /* auto-rewrite threshold (default 64MiB) */
    int bio_threads;          /* BIO worker threads (default 1, cap 8) */
    int daemonize;            /* 0/1 (simple fork; see main.c) */
    /* save points: up to 8 (seconds, changes) pairs; 0 = none set */
    long save_seconds[8];
    long save_changes[8];
    int save_count;
} server_config_t;

extern server_config_t server_config;

void config_defaults(void);
int config_load_file(const char *path);
int config_parse_cli(int argc, char **argv);
uint64_t mem_parse_limit(const char *s);
long long config_dirty(void);
void config_dirty_add(long long n);
/* Subtract a fork-time dirty snapshot after a successful background
 * save, preserving mutations that landed during the snapshot. */
void config_dirty_subtract(long long n);
int config_should_snapshot(void);
void config_snapshot_done(void);

#endif /* MINIRedis_CONFIG_H */
