/*
 * config.c — config file + CLI parsing (see config.h).
 *
 * File format: one directive per line (`key value...`), `#` comments,
 * blank lines ignored. Size values accept plain bytes and KB/MB/GB
 * (1024-based) plus K/M/G suffixes; "0" means unlimited for maxmemory.
 * CLI flags mirror the file keys with `--key value` spelling; unknown
 * flags are a hard error.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"

server_config_t server_config;

static long long dirty_counter = 0;
static time_t last_snapshot_time = 0;

/** @brief Reset the global config to documented defaults. */
void config_defaults(void)
{
    memset(&server_config, 0, sizeof(server_config));
    server_config.port = 6379;
    server_config.maxclients = 4096;
    strncpy(server_config.bind, "127.0.0.1", sizeof(server_config.bind) - 1);
    server_config.maxmemory = 0;
    server_config.maxmemory_policy = EVICT_VOLATILE_LRU;
    server_config.maxmemory_samples = 5;
    server_config.rdb_enabled = 1;
    server_config.rdb_fail_on_error = 0; /* corrupt snapshot: warn, replay AOF */
    strncpy(server_config.dir, ".", sizeof(server_config.dir) - 1);
    strncpy(server_config.dbfilename, "dump.rdb",
            sizeof(server_config.dbfilename) - 1);
    strncpy(server_config.appendfilename, "appendonly.aof",
            sizeof(server_config.appendfilename) - 1);
    server_config.appendonly = 0;
    server_config.appendfsync = 1; /* everysec */
    server_config.aof_rewrite_min_bytes = 64ULL * 1024ULL * 1024ULL;
    server_config.bio_threads = 1;
    server_config.daemonize = 0;
    /* Redis-like default save points (used for shutdown-save decision) */
    server_config.save_seconds[0] = 900;
    server_config.save_changes[0] = 1;
    server_config.save_seconds[1] = 300;
    server_config.save_changes[1] = 10;
    server_config.save_seconds[2] = 60;
    server_config.save_changes[2] = 10000;
    server_config.save_count = 3;
    dirty_counter = 0;
    last_snapshot_time = time(NULL);
}

/** @brief Current dirty-command counter (drives save-point decisions). */
long long config_dirty(void)
{
    return dirty_counter;
}

/** @brief Add n to the dirty counter (called by mutating commands). */
void config_dirty_add(long long n)
{
    dirty_counter += n;
}

/** @brief Subtract a fork-time dirty snapshot (clamped at zero). */
void config_dirty_subtract(long long n)
{
    if (n <= 0)
        return;
    dirty_counter -= n;
    if (dirty_counter < 0)
        dirty_counter = 0;
}

/** @brief Reset dirty counter + timestamp after a successful snapshot. */
void config_snapshot_done(void)
{
    dirty_counter = 0;
    last_snapshot_time = time(NULL);
}

/** @brief Whether any configured save point is satisfied right now. */
int config_should_snapshot(void)
{
    int i;
    time_t now = time(NULL);
    for (i = 0; i < server_config.save_count; i++) {
        if (server_config.save_seconds[i] > 0 &&
            (now - last_snapshot_time) >= server_config.save_seconds[i] &&
            dirty_counter >= server_config.save_changes[i])
            return 1;
    }
    return 0;
}

/**
 * @brief Parse a memory limit: plain bytes, or KB/MB/GB/K/M/G (1024-based).
 * @return Byte count, or 0 for "0"/invalid (invalid sets *out via caller check:
 *         this function returns 0 both for "0" and garbage; callers that care
 *         re-validate with a strtoull endptr check — see parse helpers).
 */
uint64_t mem_parse_limit(const char *s)
{
    char *end = NULL;
    unsigned long long v;
    double mult = 1.0;
    if (!s || !*s)
        return 0;
    v = strtoull(s, &end, 10);
    if (end == s)
        return 0;
    if (*end) {
        char c0 = (char)toupper((unsigned char)end[0]);
        char c1 = (end[1]) ? (char)toupper((unsigned char)end[1]) : '\0';
        if (c0 == 'K' && (c1 == 'B' || c1 == '\0'))
            mult = 1024.0;
        else if (c0 == 'M' && (c1 == 'B' || c1 == '\0'))
            mult = 1024.0 * 1024.0;
        else if (c0 == 'G' && (c1 == 'B' || c1 == '\0'))
            mult = 1024.0 * 1024.0 * 1024.0;
        else if (c0 == 'B' && c1 == '\0')
            mult = 1.0;
        else
            return 0;
    }
    return (uint64_t)((double)v * mult);
}

/** @brief Strict validation wrapper: 1 when `s` parses as a limit. */
static int limit_is_valid(const char *s)
{
    char *end = NULL;
    if (!s || !*s)
        return 0;
    (void)strtoull(s, &end, 10);
    if (end == s)
        return 0;
    if (*end == '\0')
        return 1;
    if (end[1] == '\0' &&
        (toupper((unsigned char)end[0]) == 'K' ||
         toupper((unsigned char)end[0]) == 'M' ||
         toupper((unsigned char)end[0]) == 'G' ||
         toupper((unsigned char)end[0]) == 'B'))
        return 1;
    if (end[2] == '\0' && toupper((unsigned char)end[1]) == 'B' &&
        (toupper((unsigned char)end[0]) == 'K' ||
         toupper((unsigned char)end[0]) == 'M' ||
         toupper((unsigned char)end[0]) == 'G'))
        return 1;
    return 0;
}

/** @brief Parse a yes/no boolean (also true/false/1/0/on/off). */
static int parse_config_bool(const char *s, int *out)
{
    if (strcmp(s, "yes") == 0 || strcmp(s, "true") == 0 ||
        strcmp(s, "1") == 0 || strcmp(s, "on") == 0) {
        *out = 1;
        return 1;
    }
    if (strcmp(s, "no") == 0 || strcmp(s, "false") == 0 ||
        strcmp(s, "0") == 0 || strcmp(s, "off") == 0) {
        *out = 0;
        return 1;
    }
    return 0;
}

/**
 * @brief Split a configured file path into canonical dir + basename fields.
 *
 * Absolute paths set dir to the parent and basename to the final component.
 * A bare filename keeps the current dir. Relative paths with directories
 * are resolved relative to the current configured dir only when the
 * existing dir is ".", matching the persistence layer's dir/filename model.
 */
static int config_apply_path(char *dir, size_t dir_cap, char *base,
                             size_t base_cap, const char *path)
{
    const char *slash;
    size_t dir_len, base_len;
    if (!path || !*path || strlen(path) >= dir_cap + base_cap)
        return 0;
    slash = strrchr(path, '/');
    if (!slash) {
        strncpy(base, path, base_cap - 1);
        base[base_cap - 1] = '\0';
        return 1;
    }
    if (slash == path) {
        strncpy(dir, "/", dir_cap - 1);
    } else {
        dir_len = (size_t)(slash - path);
        if (dir_len >= dir_cap)
            return 0;
        memcpy(dir, path, dir_len);
        dir[dir_len] = '\0';
    }
    dir[dir_cap - 1] = '\0';
    base_len = strlen(slash + 1);
    if (base_len == 0 || base_len >= base_cap)
        return 0;
    memcpy(base, slash + 1, base_len + 1);
    return 1;
}

/** @brief Apply one `key rest` directive pair; 0 on unknown/invalid. */
static int config_apply(const char *key, const char *rest)
{
    if (strcmp(key, "port") == 0) {
        long p = strtol(rest, NULL, 10);
        if (p <= 0 || p > 65535)
            return 0;
        server_config.port = (int)p;
        return 1;
    }
    if (strcmp(key, "maxclients") == 0) {
        long n = strtol(rest, NULL, 10);
        if (n <= 0 || n > 1000000)
            return 0;
        server_config.maxclients = (int)n;
        return 1;
    }
    if (strcmp(key, "bind") == 0) {
        strncpy(server_config.bind, rest, sizeof(server_config.bind) - 1);
        server_config.bind[sizeof(server_config.bind) - 1] = '\0';
        return 1;
    }
    if (strcmp(key, "maxmemory") == 0) {
        if (!limit_is_valid(rest))
            return 0;
        server_config.maxmemory = mem_parse_limit(rest);
        return 1;
    }
    if (strcmp(key, "maxmemory-policy") == 0 || strcmp(key, "policy") == 0) {
        /* --policy accepts the compact names (lru/lfu/fifo/random/
         * noeviction -> allkeys-* variants) plus every canonical
         * maxmemory-policy name. */
        int pol;
        if (strcmp(rest, "lru") == 0 || strcmp(rest, "LRU") == 0)
            pol = EVICT_ALLKEYS_LRU;
        else if (strcmp(rest, "lfu") == 0 || strcmp(rest, "LFU") == 0)
            pol = EVICT_ALLKEYS_LFU;
        else if (strcmp(rest, "fifo") == 0 || strcmp(rest, "FIFO") == 0)
            pol = EVICT_ALLKEYS_FIFO;
        else if (strcmp(rest, "random") == 0 || strcmp(rest, "RANDOM") == 0)
            pol = EVICT_ALLKEYS_RANDOM;
        else
            pol = evict_policy_parse(rest);
        if (pol < 0)
            return 0;
        server_config.maxmemory_policy = pol;
        return 1;
    }
    if (strcmp(key, "maxmemory-samples") == 0 ||
        strcmp(key, "samples") == 0) {
        long n = strtol(rest, NULL, 10);
        if (n <= 0)
            return 0;
        if (n > 64)
            n = 64;
        server_config.maxmemory_samples = (int)n;
        return 1;
    }
    if (strcmp(key, "dir") == 0) {
        strncpy(server_config.dir, rest, sizeof(server_config.dir) - 1);
        server_config.dir[sizeof(server_config.dir) - 1] = '\0';
        return 1;
    }
    if (strcmp(key, "rdb-enabled") == 0) {
        return parse_config_bool(rest, &server_config.rdb_enabled);
    }
    if (strcmp(key, "rdb-fail-on-error") == 0) {
        return parse_config_bool(rest, &server_config.rdb_fail_on_error);
    }
    if (strcmp(key, "rdb-path") == 0) {
        return config_apply_path(server_config.dir,
                                 sizeof(server_config.dir),
                                 server_config.dbfilename,
                                 sizeof(server_config.dbfilename), rest);
    }
    if (strcmp(key, "dbfilename") == 0) {
        strncpy(server_config.dbfilename, rest,
                sizeof(server_config.dbfilename) - 1);
        server_config.dbfilename[sizeof(server_config.dbfilename) - 1] = '\0';
        return 1;
    }
    if (strcmp(key, "aof-path") == 0) {
        return config_apply_path(server_config.dir,
                                 sizeof(server_config.dir),
                                 server_config.appendfilename,
                                 sizeof(server_config.appendfilename), rest);
    }
    if (strcmp(key, "appendfilename") == 0) {
        strncpy(server_config.appendfilename, rest,
                sizeof(server_config.appendfilename) - 1);
        server_config.appendfilename[sizeof(server_config.appendfilename) - 1] =
            '\0';
        return 1;
    }
    if (strcmp(key, "appendonly") == 0) {
        if (strcmp(rest, "yes") == 0) {
            server_config.appendonly = 1;
            return 1;
        }
        if (strcmp(rest, "no") == 0) {
            server_config.appendonly = 0;
            return 1;
        }
        return 0;
    }
    if (strcmp(key, "appendfsync") == 0 || strcmp(key, "aof-sync") == 0) {
        if (strcmp(rest, "no") == 0) {
            server_config.appendfsync = 0;
            return 1;
        }
        if (strcmp(rest, "everysec") == 0) {
            server_config.appendfsync = 1;
            return 1;
        }
        if (strcmp(rest, "always") == 0) {
            server_config.appendfsync = 2;
            return 1;
        }
        return 0;
    }
    if (strcmp(key, "aof-rewrite-min-bytes") == 0) {
        if (!limit_is_valid(rest))
            return 0;
        server_config.aof_rewrite_min_bytes = mem_parse_limit(rest);
        return 1;
    }
    if (strcmp(key, "bio-threads") == 0) {
        long n = strtol(rest, NULL, 10);
        if (n <= 0)
            return 0;
        if (n > 8)
            n = 8;
        server_config.bio_threads = (int)n;
        return 1;
    }
    if (strcmp(key, "daemonize") == 0) {
        if (strcmp(rest, "yes") == 0) {
            server_config.daemonize = 1;
            return 1;
        }
        if (strcmp(rest, "no") == 0) {
            server_config.daemonize = 0;
            return 1;
        }
        return 0;
    }
    if (strcmp(key, "save") == 0) {
        /* "save <seconds> <changes>" appends; "save \"\"" clears. */
        char a[64], b[64];
        int n = sscanf(rest, "%63s %63s", a, b);
        if (n == 1 && strcmp(a, "\"\"") == 0) {
            server_config.save_count = 0;
            return 1;
        }
        if (n != 2)
            return 0;
        if (server_config.save_count >= 8)
            return 0;
        server_config.save_seconds[server_config.save_count] = atol(a);
        server_config.save_changes[server_config.save_count] = atol(b);
        server_config.save_count++;
        return 1;
    }
    return 0;
}

/**
 * @brief Load a config file (missing file is an error: caller decides).
 * @return 1 on success, 0 with an Error line on stderr otherwise.
 */
int config_load_file(const char *path)
{
    FILE *fp = fopen(path, "r");
    char line[1024];
    if (!fp) {
        fprintf(stderr, "Error: cannot open config file '%s'\n", path);
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        char key[128];
        char *rest;
        while (*p && isspace((unsigned char)*p))
            p++;
        if (*p == '\0' || *p == '#')
            continue;
        if (sscanf(p, "%127s", key) != 1)
            continue;
        rest = p + strlen(key);
        while (*rest && isspace((unsigned char)*rest))
            rest++;
        /* trim trailing whitespace/newline of rest */
        {
            size_t L = strlen(rest);
            while (L > 0 && isspace((unsigned char)rest[L - 1]))
                rest[--L] = '\0';
        }
        if (!config_apply(key, rest)) {
            fprintf(stderr, "Error: bad config directive '%s' in '%s'\n",
                    key, path);
            fclose(fp);
            return 0;
        }
    }
    fclose(fp);
    return 1;
}

/**
 * @brief Parse CLI overrides: --port N, --maxmemory V, --maxmemory-policy P,
 *        --dir D, --dbfilename F, --appendonly yes|no, --daemonize yes|no,
 *        --config FILE (loaded when seen, so later flags override it).
 * @return 1 on success, 0 (with Error line) on unknown/malformed args.
 */
int config_parse_cli(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        char keybuf[128];
        char valbuf[512];
        const char *val = NULL;
        size_t klen;
        if (strncmp(arg, "--", 2) != 0) {
            fprintf(stderr, "Error: unknown argument '%s'\n", arg);
            return 0;
        }
        arg += 2;
        /* split on '=' or take next argv */
        {
            const char *eq = strchr(arg, '=');
            if (eq) {
                klen = (size_t)(eq - arg);
                if (klen >= sizeof(keybuf))
                    klen = sizeof(keybuf) - 1;
                memcpy(keybuf, arg, klen);
                keybuf[klen] = '\0';
                val = eq + 1;
            } else {
                klen = strlen(arg);
                if (klen >= sizeof(keybuf))
                    klen = sizeof(keybuf) - 1;
                memcpy(keybuf, arg, klen);
                keybuf[klen] = '\0';
                if (i + 1 >= argc) {
                    /* flag without value: only valid for --help-style; error */
                    fprintf(stderr, "Error: missing value for '--%s'\n",
                            keybuf);
                    return 0;
                }
                val = argv[++i];
            }
        }
        if (strcmp(keybuf, "config") == 0) {
            if (!config_load_file(val))
                return 0;
            continue;
        }
        strncpy(valbuf, val, sizeof(valbuf) - 1);
        valbuf[sizeof(valbuf) - 1] = '\0';
        if (!config_apply(keybuf, valbuf)) {
            fprintf(stderr, "Error: unknown or invalid CLI option '--%s %s'\n",
                    keybuf, valbuf);
            return 0;
        }
    }
    return 1;
}
