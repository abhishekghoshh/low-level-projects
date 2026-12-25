# 3. Commands & Data Structures

[← Back to README](../README.md)

Source: `src/cmd/commands.{h,c}` (dispatcher + handlers), `src/ds/{sds,dict,skiplist}.{h,c}`, `src/mem/mem.{h,c}` (value object).

## 3.1 The value object

Every key maps to a `robj_t` (mem.h) — the single metadata layout all modules share:

```c
typedef struct robj {
    uint8_t  type;        /* VAL_STRING/LIST/SET/HASH/ZSET */
    void    *ptr;         /* sds | list_obj_t* | dict_t* | zset_obj_t* */
    uint32_t lru_clock;   /* 24-bit seconds counter (LRU idle time) */
    uint32_t lfu_counter; /* LFU access counter (low 16 bits used) */
    uint64_t fifo_seq;    /* monotonic insertion sequence (FIFO) */
    int      refcount;
} robj_t;
```

Created via `create_string/list/set/hash/zset_object()`, freed by `robj_free` (refcount-aware; freed through the dict value destructor). `robj_touch()` refreshes the LRU clock and bumps the LFU counter with Redis' logarithmic-probability rule (saturates at 255).

## 3.2 Data structures

**sds** — header `{len, alloc, flags}` with 4 widths (u8/u16/u32/u64); flags byte is the last header byte. All field access goes through `memcpy` helpers (headers can be misaligned for wide types — direct struct access is UB under UBSan; see doc 09). Growth doubles below 1 MiB, +512 KiB steps above; widening uses `memmove` (destination is only `(new_hdr − old_hdr)` bytes past the source in the same block). API: `sdsnewlen/sdsdup/sdscatlen/sdscatprintf/sdscatfmt/sdsrange/ sds_drop_head/sdscmp` + allocations accounted via `zmalloc`.

**dict** — chained hash table, 2-table **incremental rehashing**: sizes are powers of two (min 4); expand when load factor > 1 (`used/size > 1`), shrink below 0.1; each operation migrates ≤100 buckets (plus 1 in `dict_find`). Lookup checks ht[1] first while rehashing. Hashing is **FNV-1a 64-bit** with an avalanche finalizer (fast, documented — not SipHash; see architecture §7). The keyspace dict uses sds keys with binary-safe compare; expiry keys share the same sds objects (key destructor NULL there).

**skiplist** — classic Redis zskiplist for sorted sets, ordered by `(score, member)`: geometric levels `p=0.25` (max 32), header sentinel, **backward links** and **span counters** on every level link (Redis-exact insert/delete bookkeeping), giving O(log N) expected rank access (`zsl_get_by_rank`, `zsl_range_by_rank`) and O(1) tail/predecessor steps. The `zset_*` layer (`zset_create/free/ add/add_sds/remove/remove_sds/score/score_sds/card/range`) pairs it with a `dict` member→score in `zset_obj_t` (sds members, borrowed by the skiplist nodes) and backs ZADD/ZSCORE/ZREM/ZCARD/ZRANGE; ZADD additionally estimates each new member's cost (boxed score + dict entry + skiplist node) via `mem_would_exceed` before committing, on top of the global eviction gate. Covered by `tests/test_ds.c` (`make test-unit`): rehash completion, 10k-insert span/rank stress, binary-safe keys, accounting round-trip.

**list** — singly linked list (head/tail pointers); LPUSH/LPOP O(1), RPOP walks to the predecessor.

**set/hash** — `dict_t` directly (set values are heap `long long` sentinels; hash values are `sds`).

## 3.3 The `db` layer & dispatch

`g_db = { dict, expires }`. Every read goes through `db_get(key, touch)` which performs the **passive expiry check** (doc 04) and optionally touches LRU/LFU + hit/miss counters. `db_add` copies the key; `db_set_key` replaces in place keeping the original key sds (so the shared expiry-table key stays valid). Empty collections delete their key (`maybe_delete_empty`, Redis semantics).

`execute_command(out, argc, argv, resp3, from_aof)`:

1. `stats_on_command()`; find the table entry (case-insensitive).
2. Fixed-arity check → `-ERR wrong number of arguments for '<cmd>' command`.
3. Run the handler (appends exactly one reply).
4. If the entry is mutating **and** the reply is not an error: `config_dirty_add(1)` + AOF append (unless replaying). EXPIRE/ PEXPIRE are rewritten to absolute `PEXPIREAT` in the AOF.

The command table (`command_table[]`) carries name/arity/mutating/handler; `COMMAND`, `CONFIG`, `SAVE`/`BGSAVE`/`LASTSAVE` dispatch specially (they need table/config/persist access).

## 3.4 Command reference (all real, Redis-worded errors)

| Group | Commands |
|---|---|
| Connection | `PING [msg]`, `ECHO msg`, `HELLO [2\|3]` |
| Strings | `SET` (EX/PX/EXAT/PXAT/NX/XX/KEEPTTL/GET), `GET`, `APPEND`, `STRLEN`, `INCR/INCRBY/DECR/DECRBY` (int64 overflow-checked) |
| Keys | `DEL`, `EXISTS` (duplicates counted), `TYPE`, `KEYS` (glob `* ? []`, sorted), `RENAME` (TTL preserved), `DBSIZE`, `FLUSHALL/FLUSHDB` |
| Expiry | `EXPIRE/PEXPIRE/EXPIREAT/PEXPIREAT` (NX/XX/GT/LT), `TTL/PTTL`, `PERSIST` |
| Lists | `LPUSH/RPUSH`, `LPOP/RPOP [count]`, `LLEN`, `LRANGE`, `LINDEX` |
| Sets | `SADD`, `SREM`, `SISMEMBER`, `SMEMBERS`, `SCARD` |
| Hashes | `HSET`, `HGET`, `HDEL`, `HEXISTS`, `HGETALL`, `HLEN` |
| Sorted sets | `ZADD` (NX/XX/GT/LT/CH/INCR), `ZSCORE`, `ZREM`, `ZCARD`, `ZRANGE [WITHSCORES]` |
| Server | `INFO [section]`, `MEMORY STATS/USAGE/HELP`, `COMMAND [COUNT/DOCS/INFO]`, `CONFIG GET/SET (maxmemory, maxmemory-policy, maxmemory-samples)`, `SAVE`, `BGSAVE`, `LASTSAVE`, `BGREWRITEAOF` |

Notes: `ZRANGE` is index-based only (no `BYSCORE/BYLEX/REV` — documented). `KEYS` is sorted for determinism (Redis is unordered; documented deviation). `SET ... GET` on a non-string old value → `WRONGTYPE` with no write (Redis semantics). Negative `LPOP` counts and non-integer arguments → `-ERR value is not an integer or out of range`.

```mermaid
flowchart LR
    A["execute_command"] --> B{"known?"}
    B -->|no| C["-ERR unknown command"]
    B -->|yes| D{"arity?"}
    D -->|fixed mismatch| E["-ERR wrong number…"]
    D -->|ok| F["handler"]
    F --> G{"reply starts '-'?"}
    G -->|error| H["no AOF, no dirty++"]
    G -->|ok + mutating| I["dirty++ + AOF append"]
```
