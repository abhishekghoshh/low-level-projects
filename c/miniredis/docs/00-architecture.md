# Architecture — a contributor's handbook

[← Back to README](../README.md)

This document explains **what Redis is, why it is built the way it is, what this codebase implements, and where the simplifications are** — then walks the actual flows (startup, a command, a write under memory pressure, persistence) and finishes with the practical parts: ownership rules you must not break, how to debug, and how to add a feature. If you read one file before touching code, read this one; then follow the numbered deep dives it links to.

---

## 1. What is Redis, and why does it exist?

Think of Redis as a **fast, networked, persistent data-structure server**. Instead of a database you query with SQL, you talk to it over TCP with a tiny text/bulk protocol (RESP) and commands like `SET`, `LPUSH`, `ZADD`. Everything lives in RAM, so reads/writes are sub-millisecond; structures (lists, sets, hashes, sorted sets) are first-class server-side types, not something you simulate with string keys on the client.

Why build such a thing — i.e., why not just use a disk database?

- **Latency.** RAM access is ~1000× faster than disk seeks. Session stores, caches, leaderboards, rate limiters, queues and pub/sub buffers are latency-sensitive and fit in memory easily.
- **Atomicity without locks.** If one thread executes one command at a time, every command is atomic by construction: no interleaving, no race conditions between clients. `INCR`, `LPUSH`, `ZADD`+`ZRANGE` never tear.
- **Simple protocol.** RESP is line/bulk framed and trivially pipelined: a client can send 10,000 commands before reading replies and the server processes them in order. Parsing is incremental — partial frames just wait for more bytes.
- **Durability on demand.** Pure caches lose everything on restart. Redis offers two complementary mechanisms (below) so you choose your own durability/speed trade-off.
- **Memory as a managed resource.** Caches grow until RAM runs out. Redis makes `maxmemory` explicit and evicts (LRU/LFU/etc.) *before* committing a write, or rejects with `-OOM` under `noeviction`.

The five ideas everything else hangs off:

1. **Single-threaded event loop.** One thread reads sockets, executes commands, and (in Redis) also writes replies. Blocking work (fsync, big snapshots) is pushed to helper threads or forked children so the loop never stalls. No locks on the keyspace — one owner.
2. **RESP.** Arrays of bulk strings in, typed replies out (simple string, error, integer, bulk, array; maps in RESP3). Binary-safe because every string is length-prefixed.
3. **TTL expiry, two ways.** *Passive*: check the deadline when the key is touched. *Active*: a periodic sampler deletes expired keys nobody touches (otherwise memory leaks forever). Redis does both — and so do we.
4. **Persistence: RDB + AOF.** - *RDB snapshots*: compact binary dump of the whole keyspace. `BGSAVE` forks; the child writes a point-in-time image (COW) while the parent serves. Fast restart, compact file, but you can lose everything since the last snapshot. - *AOF (append-only file)*: log every mutating command as it executes. Restart = replay the log. Durable (fsync policy is your choice: `always`/`everysec`/`no`), but the log grows forever — hence *rewrites*: fork a child that writes a minimal equivalent command stream (one `SET` per key, absolute `PEXPIREAT` for TTLs), rename it over the log, splice in whatever arrived meanwhile.
5. **Approximate eviction.** Exact LRU over millions of keys is too expensive per write. Redis samples N random keys and evicts the worst of those. Good enough, bounded cost, no global ordering bookkeeping.

### What miniredis implements — and what it deliberately simplifies

| Area | Real Redis | miniredis |
|---|---|---|
| Event loop | ae/epoll (+ threads for I/O in 6/7) | Same shape: `ae` + epoll/kqueue, loop-owned keyspace |
| BIO | fsync/lazy-free threads | Same idea, `bio-threads` (default 1) |
| Types | string/list/set/hash/zset (+ streams, bitmaps, geos…) | The five core types, hand-rolled DS |
| Commands | ~400 | 60 core commands (see [features](10-features.md)) |
| RESP | RESP2 + RESP3 | RESP2 + RESP3 maps (`HELLO 3`) |
| Expiry | passive + active sampling | Same dual model (100 ms cron) |
| Eviction | sampled, 10 policies | Same 10 policies, sampled pre-commit gate |
| RDB | own binary format, fork BGSAVE | Own format `MRDB` v1, fork/COW, atomic rename |
| AOF | RESP log + fork rewrite + delta | Same model, incl. delta splice |
| Hashing | SipHash (flood-resistant) | FNV-1a (**not** flood-resistant — documented) |
| Replication/cluster/modules/pubsub | Yes | **No** — out of scope |
| HTTP API/UI | (separate modules) | Built in, multiplexed on the data port |

The point of the project is learning the *mechanism* — event loop, incremental parsing, dict/skiplist internals, fork-based persistence, eviction sampling — not API completeness. Where we deviate, the code says so in a comment and doc 09 lists it.

---

## 2. System map

One process, **two kinds of concurrency**, neither of which touches the keyspace from outside the loop thread:

- **main loop thread** — accepts, reads, parses, executes, replies, expires, evicts. Owns: keyspace dict, expire table, `used_memory`, client buffers, stats counters.
- **BIO worker(s)** — detached jobs only: `dup()`ed fd → `fsync()`, orphaned allocation → `free()`. Never reads server state.
- **Forked children** — BGSAVE snapshot writer, AOF rewrite writer. COW snapshot at fork instant; parent keeps serving; child never writes back into parent memory.

```mermaid
flowchart TB
    subgraph PROC["miniredis-server process"]
        direction TB
        LOOP["ae loop thread<br/>accept · read RESP/HTTP · execute<br/>cron 100ms: expiry, fsync tick,<br/>rewrite poll, child reap"]
        BIO["BIO worker thread(s)<br/>fsync · lazy-free"]
        RDBKID["BGSAVE child<br/>COW snapshot writer"]
        RWKID["Rewrite child<br/>minimal AOF image writer"]
    end
    CLI["RESP clients"] -->|":6379"| LOOP
    WEB["browser / curl"] -->|"same port"| LOOP
    LOOP -->|"BIO_FSYNC (dup'ed fd)"| BIO
    LOOP -->|"fork + COW"| RDBKID
    LOOP -->|"fork + COW"| RWKID
    LOOP <--> KS[("keyspace<br/>dict + expires + stats")]
    LOOP --> AOF[("appendonly.aof<br/>RESP frames")]
    RDBKID --> RDB[("dump.rdb<br/>MRDB v1")]
    RWKID --> TMP[("appendonly.aof.rewrite.&lt;pid&gt;<br/>→ rename over AOF")]
    BIO --> AOF
```

Module map (one concern per file; `main.c` is wiring only):

| File | Owns | Start here |
|---|---|---|
| `src/main.c` | signals, init order, listener, sniff, client I/O, cron | `main`, `client_read_handler`, `server_cron` |
| `src/config.{h,c}` | defaults < file < CLI (one parser), save points, dirty counter | `config_apply`, `config_parse_cli` |
| `src/net/ae.h`, `ae_epoll.c`, `ae_kqueue.c` | event loop + timers, two backends one API | `ae_poll`, `ae_process_timers` |
| `src/resp/resp.{h,c}` | incremental RESP parser + serializers (`resp_*`) | `resp_parse`, `resp_parse_array` |
| `src/cmd/commands.{h,c}` | keyspace `db_*`, command table, dispatcher + handlers, compat engine | `execute_command`, `cmd_execute`, `gate_oom` |
| `src/ds/sds.{h,c}` | binary-safe length-prefixed strings | `sdsnewlen`, `sds_case_equal` |
| `src/ds/dict.{h,c}` | chained hash table, 2-table incremental rehash | `dict_add`, `dict_find`, `dict_random_entry` |
| `src/ds/skiplist.{h,c}` | zskiplist + `zset_*` layer (spans, backward links) | `zset_add`, `zset_range` |
| `src/mem/mem.{h,c}` | `zmalloc` accounting, `robj_t`, LRU clock, policy parse/name | `zmalloc`, `mem_would_exceed` |
| `src/evict/evict.{h,c}` | sampled eviction over a store-ops adapter | `evict_ensure_space` |
| `src/expire/expire.{h,c}` | TTL table, passive checks, active cycle | `expire_cycle`, `expire_is_expired` |
| `src/bio/bio.{h,c}` | bounded FIFO job queue + worker | `bio_submit_fsync`, `bio_shutdown` |
| `src/persist/rdb.{h,c}` | `MRDB` v1 snapshot; `SAVE`/`BGSAVE`(fork)/load | `rdb_save_background`, `rdb_load` |
| `src/persist/aof.{h,c}` | RESP log append + streaming replay | `aof_append_command`, `aof_load` |
| `src/persist/aof_rewrite.{h,c}` | fork rewrite, delta buffer, finalize+rename | `aof_rewrite_poll` |
| `src/persist/rdb_scheduler.{h,c}` | periodic `save <sec> <changes>` evaluation | `rdb_scheduler_attach` |
| `src/stats/stats.{h,c}` | counters, `INFO`/`MEMORY STATS` rendering | `stats_build_info` |
| `src/web/http_api.{h,c}`, `ui_assets.h` | HTTP/1.1 router + REST + embedded SPA | `http_handle_request`, `http_request_complete` |

Deep dives: [01 Lifecycle](./01-server-lifecycle-and-event-loop.md) · [02 RESP](./02-resp-protocol.md) · [03 Commands/DS](./03-commands-and-data-structures.md) · [04 Memory/Expiry](./04-memory-eviction-and-expiry.md) · [05 Persistence](./05-persistence-rdb-aof.md) · [06 HTTP/UI](./06-http-api-and-web-ui.md) · [07 Build/Config](./07-build-configuration-and-execution.md) · [08 Testing](./08-testing.md) · [09 Known issues](./09-known-issues.md) · [Features inventory](10-features.md)

---

## 3. The flows (what actually happens)

### 3.1 Startup

```mermaid
flowchart TD
    A["main(): signals=SIG_IGN SIGPIPE"] --> B["config_parse_cli<br/>defaults < --config file < CLI flags"]
    B --> C["mem_init · mem_set_max<br/>lru clock · stats_init · db_init"]
    C --> D["bind engines<br/>cmd_engine_init + http_api_bind<br/>evict_init from config policy"]
    D --> E{"rdb_load?<br/>missing file = empty start"}
    E -->|"corrupt + rdb-fail-on-error yes"| X["log 'rdb_load failed …'<br/>exit 1"]
    E -->|"corrupt, default"| W["warn, continue"]
    E -->|"ok / missing"| F["aof_open (create if needed)"]
    W --> F
    F --> G["aof_load replay ON TOP of RDB<br/>appendonly only; tail-tolerant"]
    G --> H["bio_init · ae_create · listener<br/>bind port, register accept handler"]
    H --> I["timers: 100ms server_cron<br/>+ 1s rdb scheduler · signals"]
    I --> J["ae_poll loop"]
```

Key point: **AOF replays after RDB, onto the same keyspace** — which is why newer AOF writes always win over a stale snapshot (smoke phase 3c proves it). A missing `dump.rdb` is a normal first boot, never an error, in both policy modes.

### 3.2 One RESP command, end to end

```mermaid
flowchart TD
    S["bytes arrive → append to client inbuf (sds)"] --> P["resp_parse_array:<br/>complete frame? no → wait for more<br/>(pipelining = loop over frames)"]
    P -->|yes| G{"gate_oom(needed)?<br/>evict-ensure-space pre-commit"}
    G -->|"no (still over budget)"| OOM["-OOM …"] --> R
    G -->|yes| D["execute_command dispatch<br/>handler: arity/type checks → db_get (passive expiry)"]
    D --> M["mutating? → aof_append_command<br/>+ aof_rewrite_hook_append (delta, if rewriting)<br/>EXPIRE logged as absolute PEXPIREAT"]
    M --> R["reply appended to outbuf<br/>WRITE event armed until drained"]
    R --> S
```

Two paths converge here and both must stay consistent: RESP2 goes `cmd_execute` (compat engine: counters + budget pre-gate, then forwards to `execute_command`); RESP3 connections and HTTP adapters call `execute_command` directly. AOF append + stats counting live in the shared core so neither path can drift (double-counting was a real bug class here — see §5).

### 3.3 A write under memory pressure

```mermaid
flowchart TD
    W["write command arrives"] --> E["evict_ensure_space(needed):<br/>used + needed ≤ maxmemory?"]
    E -->|yes| OK["proceed"]
    E -->|no| N{"policy == noeviction?"}
    N -->|yes| REJ["-OOM, nothing evicted, nothing written"]
    N -->|no| L["loop ≤ max_rounds:<br/>sample N keys → pick worst<br/>(LRU/LFU/FIFO/random/TTL) → delete"]
    L -->|"fits now"| OK
    L -->|"no eligible keys / rounds exhausted"| REJ2["-OOM<br/>(some keys may already be evicted)"]
```

Sampling is approximate by design; `used_memory` also counts retained dict capacity and AOF buffers, so the *live keyspace* (DBSIZE) is the precise thing the budget bounds — the smoke suite asserts exactly that.

### 3.4 Persistence lifecycle

```mermaid
flowchart LR
    subgraph RDB["RDB"]
        R1["save 1 1 rule met<br/>or SAVE/BGSAVE"] --> R2["fork: child writes<br/>MRDB image to temp"]
        R2 --> R3["exit 0 → parent renames<br/>over dump.rdb"]
        R3 --> R4["rdb_saves_completed++<br/>dirty -= fork-time snapshot"]
    end
    subgraph AOF["AOF"]
        A1["each mutation:<br/>RESP frame → AOF fd"] --> A2{"rewrite active?"}
        A2 -->|yes| A3["also append to<br/>in-memory delta buffer"]
        A2 -->|"size ≥ threshold<br/>or BGREWRITEAOF"| A4["fork: child writes minimal<br/>image (PEXPIREAT, no expired keys)"]
        A4 --> A5["parent polls in cron:<br/>append delta → fsync → rename<br/>→ aof_reopen()"]
        A5 --> A6["aof_rewrites_completed++<br/>aof_current_size = stat size"]
    end
```

### 3.5 HTTP request on the data port

```mermaid
flowchart TD
    C["new connection: sniff first bytes<br/>'*' → RESP · verb+space → HTTP"] --> H{"http_request_complete?<br/>headers done + body ≥ Content-Length"}
    H -->|no| WAIT["keep buffering (next read event)<br/>4 MiB runaway cap"]
    H -->|yes| ROUTE["http_handle_request route:<br/>GET / · /api/stats · /api/keys<br/>POST /api/keys · DELETE /api/keys/&lt;name&gt;"]
    ROUTE --> ADP["default adapter over g_db:<br/>budget gate → DEL-then-write<br/>expire_apply(canonical key)"]
    ADP --> RESP["one JSON response, Connection: close"]
```

The completeness gate matters: Python's `http.client` sends headers and body in separate segments; dispatching on the first chunk used to return spurious `400`s.

### 3.6 Shutdown

SIGINT/SIGTERM only set a `volatile sig_atomic_t` flag (second signal → `_exit(1)`; `SIGPIPE` ignored). The loop exits at the next poll; if `rdb-enabled` and a save point is satisfied and the dirty counter is non-zero, a final snapshot is taken; then listener close, BIO drain, AOF close, event-loop delete.

---

## 4. Ownership rules (the part that bites)

These invariants are load-bearing. Every one of them has caused a real bug in this codebase; the comments at each site say why.

1. **Loop thread owns the keyspace.** BIO/fork children get detached copies (dup'ed fds, COW snapshots, splice buffers). Never pass live keyspace pointers off-thread.
2. **The keyspace dict owns its key `sds`.** `db_add` dups the key; `db_set_key` keeps the *original* key sds on replace. The expire table **shares that same pointer** (`expire_set` stores it directly). Therefore expire calls from adapters must resolve the canonical keyspace key — see `expire_apply()` in `src/web/http_api.c`. Passing a temp `sds` you then free leaves a dangling expire-dict key and crashes `expire_cycle` (this was a real SIGBUS).
3. **`zmalloc` ownership is exact.** Every allocation carries a size header; `used_memory` is the sum. Free with `zfree`/`sdsfree` *only* what you allocated; on every error path (`goto cleanup` style), release partial work and `remove()` partial files. A leak here skews eviction decisions, not just memory.
4. **Config is the policy source of truth; engines are caches.** `evict_ensure_space` gates re-sync policy from `server_config` on every call (`gate_oom`, `engine_ensure_budget`, `http_ensure_budget`). An engine bound once at startup that nobody re-syncs will happily evict after the operator switched to `noeviction` — also a real bug, caught by the watcher test.
5. **One append site for AOF.** Mutations log in `execute_command` (plus the rewrite delta hook beside it). New mutation paths must go through the dispatcher, not ad-hoc dict writes, or they will silently miss durability. `EXPIRE` logs as absolute `PEXPIREAT`.
6. **Budget before commit.** Estimate growth, gate, *then* mutate. `needed_bytes > maxmemory` is OOM even before sampling. Under `noeviction` the gate must evict nothing.
7. **Errors are one line + clean state.** `Error: …` to stderr (startup) or a RESP `-ERR …` (runtime); return `false`/`EXIT_FAILURE`; never `abort()` on input. Protocol errors close just that connection.
8. **Partial files never install.** RDB and rewrite write temp files and `rename()` only on full success. A crash mid-save leaves the previous good artifact intact.

---

## 5. Error taxonomy

| Class | Wire form | Where |
|---|---|---|
| Wrong arity | `-ERR wrong number of arguments for '<cmd>' command` | dispatcher table (fixed arity) + handlers |
| Wrong type | `-WRONGTYPE Operation against a key holding the wrong kind of value` | type-checked handlers |
| Not an integer | `-ERR value is not an integer or out of range` | `get_int64` failures |
| OOM | `-OOM command not allowed when the memory is used up.` | pre-commit gate |
| Syntax | `-ERR syntax error` | option parsing (SET flags, CONFIG values) |
| Overflow | `-ERR increment or decrement would overflow` | INCR family |
| Protocol | `-ERR Protocol error` (then close that client) | RESP parser |
| Unknown cmd | `-ERR unknown command '<name>', with args beginning with:` | dispatcher |
| No such key | `-ERR no such key` | RENAME/RENAMENX source |
| HTTP 400 | `{"error":"invalid_payload"}` | strict JSON/ttl/score validation |
| HTTP 404 | `{"error":"not_found"}` | missing/expired key, unknown route |
| HTTP 405 | `Method Not Allowed` | known route, wrong verb |
| HTTP 507 | `{"error":"oom"}` | over budget under `noeviction` |

---

## 6. Debugging playbook

**First questions, in order:**

1. **Is it alive and answering?** `PING`, then `INFO`. A dead listener with a live process usually means startup aborted (check stderr / `server*.log` — configuration errors and the `rdb-fail-on-error` guard both exit before bind).
2. **What do the counters say?** `INFO` (or `GET /api/stats`): `used_memory` vs `maxmemory`, `evicted_keys`/`expired_keys` movement, `rdb_saves_completed`/`aof_rewrites_completed`/ `aof_current_size`. Most "mystery" behaviors (keys vanishing, sizes at 0) are visible here before you read any code.
3. **Which path served it?** RESP2 (`cmd_execute` → forward), RESP3 (`execute_command` direct), or HTTP (adapter → dispatcher)? Bugs that only reproduce on one path usually live in its pre-gate or adapter (see `expire_apply`, `del_key_first`).
4. **Reproduce small, then fuzz the neighborhood.** The smoke suites are the fastest repro harness: `tests/smoke_test.py` against a scratch server, and `tests/smoke_test.sh` phases for persistence (restart, truncation, corruption, precedence). Exit codes: `1` = clean rejection (expected), signal/ASan = bug.

**Tools:**

| Symptom | Tool |
|---|---|
| Crash / UAF / double-free | `make san` build (ASan+UBSan, `-fno-sanitize-recover=all`), run the repro; ASan prints the exact free/use pair |
| Leak on shutdown | `make vg` + `leaks`/Valgrind on the *non-sanitizer* binary (never mix; see doc 08) |
| Slow path / hot loop | `make perf-bin` + `sample`/`perf`; escalate only with data |
| Wrong wire bytes | `nc`/python socket raw send; the parser is incremental, split frames at every offset |
| Persistence weirdness | stop server, inspect `appendonly.aof` (it's just RESP — `strings` works), `dump.rdb` magic/checksum errors print to stderr at load |
| "Key vanished" | check `evicted_keys` delta + `maxmemory`/policy (`CONFIG GET`), then expiry (`TTL` on a twin key) |

**Historical traps worth recognizing** (all fixed, all still easy to reintroduce): expire table keyed by a freed temp `sds`; startup-bound eviction engine ignoring runtime `CONFIG SET`; HTTP dispatched before the full `Content-Length` arrived; AOF delta missed by a mutation path that bypasses the dispatcher; type-overwrite via `HSET` on a string key; RENAME during dict rehash missing entries (walkers must cover both tables — `http_api.c` set/hash detail collection does).

---

## 7. How to extend (recipes)

### Add a RESP command

1. Write `cmd_<name>(sds *out, int argc, sds *argv)` in `src/cmd/commands.c` — Doxygen `@brief/@param/@return` explaining *why*, arity + type checks first, `gate_oom(estimate)` before any mutation, `db_get(..., touch)` for passive expiry, `WRONGTYPE` via the shared helpers. Return replies with `resp_simple/resp_integer/ resp_bulk_sds/resp_error`.
2. Register `{"<name>", arity, is_write, cmd_<name>}` in `command_table` (negative arity = variadic minimum).
3. Mutating? It is now AOF-logged automatically via the dispatcher — do **not** add a second append. Read-only? `is_write = 0`.
4. If it's a compat-engine command, add its counter/pre-gate branch in `cmd_execute` (mirror an existing one) — and keep counting in exactly one place.
5. Test: add a check to the python suite in `tests/smoke_test.sh` phase 1 and/or `tests/smoke_test.py`; run `make test-unit && make test`. `COMMAND COUNT` grows — suites assert `>=`, not `==`.

### Add a config directive

File and CLI share `config_apply()` in `src/config.c` — one branch teaches both. Add the field to `server_config_t` (`config.h`), the default in `config_defaults`, validation in the branch (hard-fail on garbage; unknown keys already error). If it's runtime-tunable, wire `CONFIG GET/SET` in `ops_config_set`/the GET list **and** make sure every consumer re-reads config per call (the eviction-gate lesson). Document it in doc 07 and `10-features.md`.

### Add / change an HTTP endpoint

Routes live in `http_handle_request` (`src/web/http_api.c`); storage goes through `http_db_ops_t` callbacks (default adapter installed by `http_ensure_default_ops`). Rules of the house: budget-gate before writer adapters, `expire_apply(key, ttl)` for TTLs (never raw `expire_set` with a temp), `del_key_first` for overwrites, strict payload validation → `400`, missing → `404`, over-budget → `507`. SPA changes go in `ui_assets.h` — remember the 4095-byte literal limit: split into `UI_HTML`/`UI_HTML_JS*` parts and concat in the serve site, and avoid `??'` sequences (C trigraphs). Test with `http_json` cases in `smoke_test.py`.

### Change persistence formats

Any byte-changing edit to `MRDB` or AOF emission **bumps the version constant loudly** and gets a regression test: write with the old server, read with the new one (and vice versa where feasible). The smoke restart phases are the template.

---

## 8. Reading order for newcomers

1. This file (the map) → 2. [features.md](10-features.md) (the surface) →
3. [01 Lifecycle](./01-server-lifecycle-and-event-loop.md) (loop, sniff, cron) → 4. [02 RESP](./02-resp-protocol.md) →
5. [03 Commands/DS](./03-commands-and-data-structures.md) →
6. [04 Memory/Expiry](./04-memory-eviction-and-expiry.md) →
7. [05 Persistence](./05-persistence-rdb-aof.md) →
8. [06 HTTP/UI](./06-http-api-and-web-ui.md) → code-along with `src/main.c` open. Build/flags in doc 07, tests in doc 08, honest limitations in doc 09.

**Standing rules** (workspace `AGENTS.md` §7/§9, abbreviated): split by responsibility, docs + tests are part of done, warning-free `make && make test-unit && make test` before declaring done, errors clean up on every path, determinism where bytes must match. When in doubt, mirror the shape of the code you're standing next to.
