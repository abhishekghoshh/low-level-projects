#ifndef MINIRedis_RDB_H
#define MINIRedis_RDB_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "ds/dict.h"
#include "ds/sds.h"
#include "expire/expire.h"

/*
 * rdb — miniredis snapshot format (own format; see docs/05).
 *
 * File layout (all integers little-endian, explicit shift/mask):
 *   magic "MRDB" (4)
 *   version u32 = 1
 *   entry_count u32
 *   per entry:
 *     type u8 (0 string,1 list,2 set,3 hash,4 zset)
 *     expire_ms i64 (-1 = none; absolute unix-ms)
 *     key: len u32 + bytes
 *     payload per type:
 *       string: len u32 + bytes
 *       list:   count u32, then per elem len u32 + bytes
 *       set:    count u32, then per member len u32 + bytes
 *       hash:   count u32, then per pair flen u32+bytes, vlen u32+bytes
 *       zset:   count u32, then per pair member len+bytes, score f64 LE bits
 *   checksum u64: FNV-1a over all preceding bytes (verified on load)
 *
 * Writes: SAVE writes synchronously in-process; BGSAVE fork()s — the
 * child writes the point-in-time image (COW) while the parent keeps
 * serving (invariant 1: the child never touches the parent's state).
 * The final file is installed via rename() only on full success.
 */
int rdb_save_sync(const char *dir, const char *dbfilename, dict_t *db,
                  expire_table_t *expires);
int rdb_save_background(const char *dir, const char *dbfilename, dict_t *db,
                        expire_table_t *expires);
int rdb_load(const char *dir, const char *dbfilename, dict_t *db,
             expire_table_t *expires);
time_t rdb_last_save_time(void);
int rdb_save_in_progress(void);
/* Reap a finished BGSAVE child without blocking (call from cron).
 * Returns 1 when a child was reaped (status in *exit_status when
 * non-NULL), 0 while still running / never started, -1 on error. */
int rdb_poll_child2(int *exit_status);

#endif /* MINIRedis_RDB_H */
