#ifndef MINIRedis_AOF_H
#define MINIRedis_AOF_H

#include "ds/sds.h"

/*
 * aof — append-only file: raw RESP arrays, one per mutating command.
 *
 * The dispatcher appends the exact original argv encoding (with
 * EXPIRE/PEXPIRE rewritten to absolute PEXPIREAT so replay is exact).
 * appendfsync: always  -> BIO fsync job per command (loop thread never
 *                         blocks inline except queue-full fallback);
 *              everysec-> fsync at most once per second (ae timer in
 *                         main.c calls aof_maybe_fsync());
 *              no      -> never fsync (OS page cache only).
 * Startup: aof_load() replays the file through the normal dispatcher
 * with from_aof=1 (no re-append), stopping at the first protocol error
 * (truncated tail from a crash is tolerated: keep what parsed).
 */
int aof_open(const char *dir, const char *appendfilename, int appendonly,
             int appendfsync);
void aof_close(void);
int aof_append_command(int argc, sds *argv);
int aof_maybe_fsync(void);
/* Periodic sync tick (call from a 1s ae timer): under everysec it
 * fsyncs via BIO at most once per second; under always it is a no-op
 * (each append already submitted a BIO fsync); under no, no-op. */
int aof_sync_tick(void);
/* Live append fd (or -1) and total bytes appended since open —
 * used by the background rewrite poll to reopen after rename and by
 * main.c's size threshold trigger. */
int aof_fd_value(void);
uint64_t aof_bytes_written(void);
/* Reopen the AOF by path after an atomic rewrite rename replaced it
 * (closes the stale-inode fd, opens the new file for append, resets
 * the byte counter). Returns 1 on success, 0 on failure. */
int aof_reopen(void);
int aof_load(void (*exec_fn)(sds *out, int argc, sds *argv, int resp3,
                             int from_aof));

#endif /* MINIRedis_AOF_H */
