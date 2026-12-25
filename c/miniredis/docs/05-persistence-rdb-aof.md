# 5. Persistence: RDB & AOF

[← Back to README](../README.md)

Sources: `src/persist/rdb.{h,c}`, `src/persist/aof.{h,c}`, `src/bio/bio.{h,c}`. Both formats are miniredis-owned (below), real, and round-tripping. Startup order: RDB load first (if the file exists), then AOF replay on top (for `appendonly yes`).

## 5.1 RDB — `MRDB` v1 snapshot

All integers little-endian (explicit shift/mask, never struct aliasing); doubles via IEEE-754 bit copy to u64 then LE.

```text
offset  size  field
0       4     magic "MRDB"
4       4     format version u32 = 1
8       4     entry count u32
12      …     entries (below)
end-8   8     FNV-1a checksum u64 over all preceding bytes

per entry:
  type     u8   0 string | 1 list | 2 set | 3 hash | 4 zset
  expire   i64  absolute unix-ms deadline, -1 = none
  key      u32 len + bytes
  payload  string: u32 len + bytes
           list:   u32 count, then elements (u32 len + bytes)
           set:    u32 count, then members
           hash:   u32 count, then (field, value) pairs
           zset:   u32 count, then (member, f64 score) pairs
```

- **SAVE** writes synchronously in-process (buffered `sds`, one `fwrite`, `fflush`+`fsync`, then atomic `rename` from `<dir>/<dbfilename>.tmp.<pid>`). Already-expired keys are skipped.
- **BGSAVE** `fork()`s: the child `_exit`s after writing the COW point-in-time image; the parent keeps serving (invariant 1 — the child never mutates parent state). A `waitpid(WNOHANG)` poll in `rdb_poll_child()` reaps and stamps `last_save_time`; concurrent BGSAVE is rejected (`ERR Background save already in progress`).
- **Load** verifies magic/version/checksum and exact-EOF; any corruption aborts startup with a clean error (missing file = empty start, the normal first boot). Load reconstructs all five types, restoring deadlines.
- `LASTSAVE` returns the last successful snapshot's unix time.
- **Scheduler** (`rdb_scheduler.{h,c}`): a 1000 ms ae timer evaluates the `save <seconds> <changes>` rules against `config_dirty()` and the last-save timestamp, then forks via `rdb_save_background` (single overlap guard owned by `rdb.c`, shared with manual `BGSAVE`). On reap it subtracts only the fork-time dirty count (`config_dirty_subtract`), so mutations landing during the snapshot stay dirty for the next cycle. `rdb-enabled no` (or `save ""`) disables scheduling and the shutdown save.

## 5.2 AOF — raw RESP arrays

The dispatcher appends the exact RESP encoding of every successful mutating command (one `write()` per command). `EXPIRE`/`PEXPIRE` are rewritten to absolute `PEXPIREAT` so replay is exact regardless of restart timing. `FLUSHALL` is logged like any mutation.

fsync policies (`appendfsync`):

| Policy | Behavior |
|---|---|
| `always` | BIO fsync job per command (fd `dup()`ed on the loop thread; worker fsyncs + closes) |
| `everysec` | `aof_maybe_fsync()` from the 100 ms cron, at most once/sec via BIO |
| `no` | never (OS page cache only) |

Queue-full (`BIO_ERR_FULL`) falls back to an inline `fsync` on the caller's own dup'ed fd — never a silent drop (the AOF fd is independent once dup'ed, so inline fsync from the loop thread is safe, just slower).

**Replay** streams the file in 64 KiB chunks through `resp_parse` with a carry-over tail buffer, executing with `from_aof=1` (no re-append, still counts commands). A truncated/corrupt tail (crash mid-write) stops replay cleanly, keeping the parsed prefix.

## 5.2a Background AOF rewrite (`aof_rewrite.{h,c}`)

Compaction without blocking the loop: `BGREWRITEAOF` (or the 64 MiB appended-bytes threshold in the 100 ms cron) forks a child that serializes the live keyspace as canonical RESP arrays (`SET`/`RPUSH`/ `SADD`/`HSET`/`ZADD` + absolute `PEXPIREAT`) into `<aof>.rewrite.<pid>`, fsyncs (BIO job + direct fsync), and exits. While it runs, the dispatcher buffers every successful mutation into a delta buffer (`aof_rewrite_hook_append`, called alongside each AOF append); on reap (`aof_rewrite_poll` from cron) the parent appends the delta, fsyncs, atomically renames over the live AOF, and reopens (`aof_reopen`) so appends land on the new inode. Failures drop the temp file and leave the live AOF untouched.

## 5.3 BIO queue

One worker thread, bounded FIFO (`BIO_QUEUE_MAX` 256), mutex + condition variables. Job types: `BIO_FSYNC` (worker-owned dup'ed fd) and `BIO_LAZY_FREE` (detached non-zmalloc block). Workers never touch keyspace/accounting state. `bio_shutdown()` drains then joins; enqueue returns `BIO_ERR_FULL`/`BIO_ERR_NOTINIT` explicitly.

```mermaid
flowchart LR
    subgraph LOOP["loop thread"]
        D["dispatcher"] -->|mutating + ok| A["aof_append_command"]
        A -->|"always"| F{"queue full?"}
        F -->|no| J[("BIO queue")]
        F -->|yes| K["inline fsync(dup fd)"]
        A -->|"everysec"| T["100ms cron → bio_submit_fsync"]
    end
    J --> W["BIO worker: fsync + close"]
    T --> J
    subgraph SNAP["snapshots"]
        S["SAVE"] --> SY["sync write + rename"]
        B["BGSAVE"] -->|"fork"| C["child writes COW image"]
        C --> RN["rename into place"]
    end
```
