# 4. Memory, Eviction & Expiry

[← Back to README](../README.md)

Sources: `src/mem/mem.{h,c}`, `src/evict/evict.{h,c}`, `src/expire/expire.{h,c}`.

## 4.1 `zmalloc` accounting

Every allocation carries a `size_t` header (requested bytes); `used_memory` = Σ(`size + 8`) over live blocks, adjusted on `zrealloc`/`zfree`. This includes `sds` payloads, dict buckets, `robj_t`s, skiplist nodes, the AOF/RDB write buffers, **and client input/output buffers** (both are `sds`). `zcalloc` memsets after counting. `maxmemory == 0` means unlimited (the check short-circuits). `mem_parse_limit` accepts plain bytes and `KB/MB/GB`/`K/M/G`/`B` suffixes (1024-based); `CONFIG SET maxmemory` revalidates strictly.

## 4.2 Eviction (`evict_ensure_space` engine)

Called on the loop thread **before** SET / collection-growth commits via `gate_oom(needed_bytes)` in commands.c. The engine (`src/evict/evict.{h,c}`) is storage-agnostic: it works through an `evict_store_ops_t` adapter (`key_count` / `sample_keys` / `delete_key` / `lru_clock`) supplied by the keyspace, draws a bounded sample of `evict_candidate_t`s (key, `lru_clock`, `lfu_counter`, `insert_seq`, TTL) per round — default 5, capped at 64 — picks the best victim per policy, deletes it, and repeats until `mem_used() + needed_bytes <= mem_max()` or nothing is evictable (`EVICT_OOM`). `mem_max()` is the process-wide limit set at startup from `config.maxmemory` (`mem_set_max`); `mem_used()` aliases `zmalloc_used()`; `mem_would_exceed(needed)` is the 1-arg form. Every growth command passes a real byte estimate (SET: value + robj/entry overhead; APPEND: delta; LPUSH/SADD/HSET: per-element sums; ZADD: per-member dict+node estimate) so eviction runs *before* allocations commit — a rejected write never needs rollback. Sampling attempts are bounded (×20 guard) so a mostly-ineligible volatile pool terminates. `evict_lfu_touch()` implements the logarithmic LFU increment with per-minute decay (cap 255), mirroring `robj_touch`. The legacy `evict_perform()` remains as a thin shim over the engine for compatibility.

| Policy | Victim | Pool |
|---|---|---|
| `noeviction` | — (reject) | — |
| `allkeys-lru` / `volatile-lru` | max idle seconds (24-bit clock) | all / TTL keys |
| `allkeys-lfu` / `volatile-lfu` | min LFU counter | all / TTL keys |
| `allkeys-random` / `volatile-random` | first sampled | all / TTL keys |
| `allkeys-fifo` (+`volatile-fifo`) | min insertion seq | all / TTL keys |
| `volatile-ttl` | shortest remaining TTL | TTL keys |

Canonical names both ways (`evict_policy_name`/`evict_policy_parse`); Redis `-approx` aliases parse to the same enum values. **Default is `volatile-lru`** (upstream Redis defaults to `noeviction`; deviation documented — with no TTL keys, `volatile-*` evicts nothing and writes are `-OOM`-rejected, matching Redis).

Metadata maintenance lives on `robj_t` (mem.h): `lru_clock` (seconds since first init, wraps at 2^24 ≈ 194 days — idle computation handles the wrap), `lfu_counter` (log-probabilistic increment in `robj_touch`), `fifo_seq` (monotonic). Each eviction bumps `evicted_keys`; the keyspace-size cache for INFO is refreshed on every mutation (`evict_stats_refresh`).

## 4.3 Expiry (dual)

The expiry table maps the **shared key sds** → heap `int64_t` deadline (unix-ms); the expiry dict's key destructor is NULL (main dict owns the sds).

- **Passive**: `db_get` checks `expire_is_expired()` on every access; an overdue key is deleted on the spot, counted (`expired_keys`), and reported as a miss.
- **Active**: the 100 ms `server_cron` calls `expire_cycle()`: sample ≤20 random TTL keys per round, delete the overdue ones via the `db_delete_for_expire` callback, repeat while >25% of a round expired, bounded to 10 rounds (≤200 samples/cycle) so the loop is never starved.
- `EXPIRE` with a past deadline deletes immediately (returns 1); `TTL` rounds `(remain_ms + 500) / 1000` (Redis rounding); `PTTL` is exact. `NX/XX/GT/LT` options follow Redis semantics.
- The clock is `unix_ms()` (`CLOCK_REALTIME`) with a test override hook (`expire_set_now_override`).

```mermaid
flowchart TD
    subgraph WRITE["write path"]
        A["SET / grow handler"] --> B["gate_oom → evict_ensure_space"]
        B --> C{"still over?"}
        C -->|yes| D["-OOM, nothing written"]
        C -->|no| E["commit + AOF + dirty++"]
    end
    subgraph READ["read path"]
        F["db_get"] --> G{"deadline passed?"}
        G -->|yes| H["delete now, count expired"]
        G -->|no| I["touch LRU/LFU, count hit"]
    end
    subgraph CRON["100ms cron"]
        J["expire_cycle: ≤20 sampled/round<br/>repeat while >25% expired (≤10 rounds)"]
    end
```
