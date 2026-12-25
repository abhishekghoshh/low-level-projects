# Architecture (comprehensive)

[← Back to README](../README.md)

This document is the contributor's map of `c/raft`: what the engine is, how each Raft mechanism from Ongaro & Ousterhout's *In Search of an Understandable Consensus Algorithm* lands in a C23 module, what the paper deliberately leaves unspecified (and therefore belongs to the caller), and the contracts you must not break. Read this first; the numbered deep dives fill in theory, data structures, the protocol walkthrough, and the function reference.

---

## 1. What this project is — and is not

`c/raft` is a **protocol engine library**, not a server. It implements the Raft consensus state machine (paper Figure 2) as pure C23: time enters through `raft_tick()`, RPCs enter through `raft_handle_*()` entry points, and every side effect — durable storage, state-machine application, outbound RPCs — leaves through the caller-supplied `raft_env_t` callback table in `include/raft/raft.h`. There are no sockets, no file formats, no threads and no clocks inside the engine, which is exactly the boundary the paper draws: Raft specifies *rules for state transitions in response to RPCs and timeouts*; transport and storage are engineering choices around it.

That boundary is what makes the project testable to the standard the workspace demands: the deterministic simulation suite in `tests/test_raft.c` runs whole clusters (elections under partitions, conflict backtracking, snapshot catch-up, joint-consensus membership changes) over an in-memory FIFO transport with a virtual clock, so every failure is byte-for-byte reproducible.

What it deliberately is not: a networked cluster (wire serialization and retries are caller concerns — see section 7), a storage engine (fsync scheduling and WAL layout are caller concerns), or a client API (no read-index/lease reads, no linearizable read path — see docs/10).

## 2. Protocol inventory & component mapping

Per Ongaro & Ousterhout, the core mechanisms map to isolated modules:

| Raft mechanism | Protocol requirement | Implementation module |
|---|---|---|
| Server roles & terms | Monotonically increasing `currentTerm`, `votedFor`, Follower / Candidate / Leader states, term-bump demotion | `include/raft/raft.h`, `src/raft_core.c` |
| Leader election | Randomized election timeouts, RequestVote RPC, up-to-date log restriction (section 5.4.1), majority quorums | `src/raft_core.c`, `src/raft_membership.c` |
| Log replication | AppendEntries RPC, log matching property (section 5.3), conflict backtracking, `commitIndex` advancement | `src/raft_core.c`, `src/raft_log.c` |
| Safety & state machine | Election restriction, leader completeness (section 5.4), monotonic `lastApplied` application | `src/raft_core.c` |
| Log compaction | InstallSnapshot RPC, snapshot index/term boundaries, discarding prefix entries (section 7) | `src/raft_core.c`, `src/raft_log.c` |
| Cluster membership | Joint consensus (C_old,new) configuration entries, dual-quorum evaluation, single-server catch-up (section 6) | `src/raft_membership.c`, `src/raft_core.c` |
| Persistence & I/O | Durable `currentTerm`, `votedFor`, log and snapshot metadata **before** replying to RPCs | Caller-supplied `raft_env_t` callbacks |

Supporting modules and their ownership:

| Module | Owns | Key entry points |
|---|---|---|
| Contract | `include/raft/raft.h` | `raft_node_t`, `raft_env_t`, RPC structs, `raft_status_t`, every public prototype |
| Core state machine | `src/raft_core.c` | `raft_node_create/destroy`, `raft_tick`, `raft_propose`, `raft_change_membership`, `raft_compact_log`, `raft_recover_state`, all `raft_handle_*` RPC handlers, observability getters |
| Replicated log | `src/raft_log.c` (internal) | `raft_log_append/truncate_from/compact`, `raft_log_term_at/get/last_index/last_term` |
| Membership/quorums | `src/raft_membership.c` (internal) | `raft_membership_set_config/is_voter/has_quorum/commit_index` |
| Private state | `src/raft_internal.h` | `struct raft_node`, `raft_log_t`, `raft_membership_t` definitions shared by the three `.c` files (not installed) |

```mermaid
flowchart TB
    subgraph CALLER["Caller (transport + storage + app)"]
        T["sockets / queues<br/>delivers RPCs, drives raft_tick"]
        S["durable storage<br/>WAL · snapshot files"]
        A["state machine<br/>apply_entry / restore_snapshot"]
    end
    subgraph ENG["raft engine (this project)"]
        CORE["src/raft_core.c<br/>roles · elections · replication · snapshots"]
        LOG["src/raft_log.c<br/>absolute-index log + compaction"]
        MEM["src/raft_membership.c<br/>C_old / C_new quorums"]
        CORE --> LOG
        CORE --> MEM
    end
    T -->|"raft_handle_* · raft_tick"| CORE
    CORE -->|"send_* hooks"| T
    CORE -->|"persist_* hooks"| S
    CORE -->|"apply / restore"| A
```

## 3. System map: where state lives

A `raft_node_t` is paper Figure 2 made concrete, grouped by lifetime (full field-by-field treatment in docs/02):

- **Persistent** (must survive crashes; hydrated via `raft_recover_state()`): `current_term`, `has_vote`/`voted_for`, the log (including its snapshot boundary), and the membership as of the latest configuration entry.
- **Volatile, all servers**: `commit_index`, `last_applied` — rebuilt from the leader/commit propagation after restart; `last_applied` conservatively restarts at the snapshot boundary.
- **Leader volatile**: the per-peer table (`next_index`, `match_index`, outstanding in-flight record, vote/snapshot flags), rebuilt from membership whenever it changes.
- **Timing**: election/heartbeat accumulators fed exclusively by `raft_tick(elapsed_ms)` — the engine owns no clock, which is what makes the simulation deterministic.

## 4. Control flow in one page

- **Election**: election silence reaches the timeout → `start_election()` bumps the term, persists a self-vote, and solicits RequestVotes. Granters apply the section 5.4.1 up-to-date restriction and persist before replying true. A joint-aware majority (both C_old and C_new when joint) promotes the candidate, resets every peer's `nextIndex = lastLogIndex + 1` / `matchIndex = 0`, and broadcasts an immediate heartbeat.
- **Replication**: the leader appends and persists, then broadcasts AppendEntries slices capped at `max_entries_per_rpc`. Followers verify `prev_log_index/prev_log_term` (log matching, section 5.3), merge (truncate conflicting suffix, append the rest), persist, then advance `commitIndex = min(leader_commit, lastIndex)` and apply in order. Replies drive `matchIndex`/`nextIndex`; failures carry a conflict hint (first index of the conflicting term) so backtracking converges in a few round trips, and lagging peers pipeline without waiting for the heartbeat.
- **Commit (section 5.4.2)**: the leader moves `commitIndex` only to an index a quorum holds **and** whose entry belongs to the leader's current term; older entries commit indirectly beneath it. Single-voter clusters commit immediately (self is the quorum).
- **Snapshots (section 7)**: a peer whose `nextIndex` fell at/below the leader's compaction boundary receives the retained snapshot via InstallSnapshot. The receiver reassembles chunks, persists, compacts (keeping a term-matching suffix), raises `commitIndex`/`lastApplied` to the boundary, and restores the state machine; the leader then resumes AppendEntries from boundary+1.
- **Membership (section 6)**: `raft_change_membership()` switches the leader to C_old,new immediately, appends/persists C_old,new, and replicates. When that entry commits, the leader appends C_new and switches to it alone; followers switch when C_new commits/applies on their side. Every quorum decision in between requires majorities of **both** sets.

## 5. The raft_env_t contract (the caller-facing boundary)

`raft_env_t` (in `include/raft/raft.h`) is the engine's only I/O surface. Four rules govern it; violating any one breaks safety or liveness:

1. **Persist before acknowledging.** `persist_hard_state`, `persist_append_entries`, `persist_truncate_from` and `persist_snapshot` must make their records durable — or at least stable for the caller's recovery path — before returning `RAFT_OK`. The engine replies success to RPCs, advances `commitIndex`, and applies entries only after every persist hook for that step succeeded (paper section 5.1). A hook that returns an error aborts the enclosing operation with that status; the node's in-memory state may then be ahead of storage, so the documented recovery is destroy + `raft_recover_state()` from storage (see docs/10).
2. **Copy borrowed buffers synchronously.** RPC payloads handed to `send_append_entries`/`send_install_snapshot` point into the leader's log/snapshot buffer and are valid only for the duration of the callback. Queue them by copying, never by reference (the sim harness deep-copies at enqueue for exactly this reason).
3. **Never re-enter the same node synchronously.** Callbacks run on the caller's thread; calling back into the same `raft_node_t` from inside a hook corrupts the operation in progress. Deliver inbound RPCs and ticks from a queue/event loop instead.
4. **NULL hooks mean in-memory only.** Any hook may be NULL (step skipped), turning the engine into a pure state machine — the unit tests rely on this. The cost is crash durability, accepted explicitly by whoever leaves the hook NULL.

`ctx` is an opaque pointer passed as the first argument to every hook, so one env implementation serves every node in a process.

## 6. Threading & shutdown model

**One `raft_node_t` is single-threaded by design.** Serialize all engine calls per node — an actor/event loop per node or a per-node mutex held across each public call. Different nodes may run concurrently on different threads; they share nothing (each node owns its log, membership copies and peer table). There is no internal locking, no background thread and therefore no shutdown handshake: destroying a node is just `raft_node_destroy()` once the caller has stopped delivering messages/ticks to it.

Why no internal concurrency: Raft's safety argument is about *sequential* state transitions per server. Locking inside the engine would only re-implement the caller's event loop, worse. The caller-facing consequence is documented in docs/10 (wire up delivery serialization in the transport layer).

## 7. What the paper leaves unspecified — caller decisions

The Raft paper specifies safety invariants and RPC semantics but leaves several engineering choices open. This engine takes the following positions (also catalogued in docs/10-known-issues.md):

- **Wire format & transport framing** (protobuf/CBOR/raw structs, retries, network I/O) are outside Raft; modeled here as abstract `send_*` callbacks plus caller-routed `raft_handle_*` calls.
- **Storage durability backend** (fsync scheduling, write-ahead log layout, atomic snapshot replacement) is delegated to the `persist_*` callbacks.
- **Configuration entry payload encoding**: how node IDs are serialized inside `RAFT_ENTRY_CONFIG_JOINT` / `RAFT_ENTRY_CONFIG_FINAL` is left to the caller's codec; this engine tracks membership through explicit `raft_cluster_config_t` snapshots passed through the env/recovery interface instead of decoding entry bytes (the known limitation this creates is in docs/10).
- **Batch limits** (max entries per AppendEntries, snapshot chunk size) are caller-configured (`max_entries_per_rpc`), not protocol constants. The leader sends one whole-buffer snapshot chunk; the receiver reassembles arbitrary chunkings.
- **Election timeout randomization** is the caller's job: the engine applies the configured timeout as-is (`raft_config_t.election_timeout_ms`, distinct per node recommended). Identical timeouts on synchronously-ticked nodes can livelock in split votes (paper section 5.2 recommends randomized 150–300 ms timeouts per election).
- **Read-index / lease reads** are omitted: baseline Raft has no linearizable read path, and this engine adds none.

## 8. Error taxonomy

Every fallible entry point returns `raft_status_t` (errors are values; the engine never aborts on peer input):

| Status | Meaning | Typical cause |
|---|---|---|
| `RAFT_OK` | Success | — |
| `RAFT_ERR_INVALID_ARG` | Bad arguments | NULL node/request/response, zero node id, empty voter set, compaction past `lastApplied` |
| `RAFT_ERR_NOT_LEADER` | Needs leadership | `raft_propose` / `raft_change_membership` on a follower |
| `RAFT_ERR_NO_MEMORY` | Allocation failure | Log growth, peer-table rebuild, snapshot reassembly |
| `RAFT_ERR_IO` | A `persist_*` hook failed | Storage error surfaced through the env table |
| `RAFT_ERR_STALE_TERM` | Reserved | Future use by transport-facing helpers |
| `RAFT_ERR_CONFIG_IN_PROGRESS` | Joint consensus active | Second `raft_change_membership` before finalization |
| `RAFT_ERR_LOG_COMPACTED` | Index unavailable | Query/truncate at or below the snapshot boundary; compacting an already-discarded index |
| `RAFT_ERR_CAPACITY` | Configured bound hit | Reserved for caller buffer limits |

Observability getters (`raft_get_role/term/commit_index/leader_id`) are NULL-tolerant and return the zero state for a NULL node, so logging/status paths never need a guard.

## 9. Key design decisions (and where to read more)

- **Explicit virtual time** (`raft_tick`) instead of an internal clock — determinism for tests, freedom for callers. Deep dive: docs/03.
- **In-flight replication record per peer** — AppendEntries replies carry no match index (paper Figure 2), so the leader records the last sent (prev,count) to translate a bare success into `matchIndex` exactly. Deep dive: docs/02, docs/03.
- **Conflict hints** (`conflict_index`/`conflict_term`) extend the paper's reply with the standard backtracking optimization, halving convergence round trips vs decrement-by-one in the common cases. Deep dive: docs/03.
- **Snapshot prefix retention**: followers receiving InstallSnapshot keeps a term-matching suffix (paper section 7 explicitly permits this), and AppendEntries overlapping a compacted prefix is accepted rather than rejected. Deep dive: docs/03.
- **Membership via config snapshots, not entry decoding** — simplest correct stance for a library with no wire format; the trade-off (snapshot-carried membership on the InstallSnapshot path) is documented in docs/10.
- **Persist-before-ack everywhere**, including vote grants and truncation: the section 5.1 durability rule is applied uniformly, even where a caller might consider a step volatile. Deep dive: docs/02.

## 10. Build & test at a glance

The Makefile is the primary build (`make`, `make test`, `make test-unit`, `make test-full`, plus `san`/`vg`/`perf-bin`/`stress-san` diagnostics in per-variant object dirs); `CMakeLists.txt` is a secondary path (`cmake -B build-cmake && cmake --build build-cmake && ctest --test-dir build-cmake`). Both build the same three sources and the same test binary with the strict warning set. Full instructions: docs/05-compilation-and-execution.md. Test ladder (unit checks + deterministic multi-node simulations + seeded fault sweep): docs/07-test-cases-and-verification.md. Diagnostics discipline (never Valgrind/perf the sanitizer binary): docs/08-memory-and-performance-diagnostics.md.
