# Internal Data Structures & Invariants

[← Back to README](../README.md)

Every struct in `raft_internal.h` and `raft.h`, field by field, plus the invariants the code maintains. If a change seems to violate an invariant below, the change is wrong — fix the change, not the invariant.

## 1. raft_log_t — absolute-indexed log with compacted prefix

```c
typedef struct {
    raft_entry_t *items;      /* owned copies for base_index..last */
    size_t count, capacity;
    raft_index_t base_index;  /* index of items[0]; always snap_index + 1 */
    raft_index_t snap_index;  /* last index discarded into a snapshot */
    raft_term_t  snap_term;   /* term of snap_index */
} raft_log_t;
```

Indices are **absolute Raft indices, never array offsets** — the single most important structural decision in the log. `items[0]` lives at `base_index`, so compaction is a boundary move (`snap_index`/`snap_term`/`base_index` advance, covered prefix freed and memmoved out), and term lookups resolve uniformly: index 0 → term 0, `snap_index` → `snap_term`, anything in `[base_index, last]` → `items[idx - base_index]`, anything else → not found. An empty log's tail is the snapshot itself (`last_index == snap_index`, `last_term == snap_term`), which is why a fully compacted node still campaigns and votes correctly.

Invariants:

- `base_index == snap_index + 1` at all times.
- Payloads are owned deep copies; truncation/compaction/destroy free them and NULL the pointers (never leave a dangling `data`).
- `raft_log_append` ignores the caller's index field and assigns `last + 1` — the log position is the authority, so a stale peer hint can never corrupt ordering.

## 2. raft_membership_t — C_old, C_new, transition state

```c
typedef struct {
    raft_node_id_t *voters;  size_t voter_count;       /* C_old (owned) */
    raft_node_id_t *next_voters; size_t next_voter_count; /* C_new when joint (owned) */
    bool joint_active;                /* == (next_voter_count > 0) */
    raft_index_t pending_config_index;/* leader: CONFIG_JOINT index awaiting commit */
} raft_membership_t;
```

`joint_active` is derived, never independently set: it is true exactly while C_old,new governs quorums. Arrays are deep-copied on every `raft_membership_set_config()` and the old arrays are freed only after both new copies succeed, so a failed config swap leaves the previous membership fully intact. `pending_config_index` is leader-side bookkeeping (which node is *driving* the transition); followers just hold the joint config until they apply CONFIG_FINAL.

## 3. raft_peer_state_t — leader/candidate view of one peer

```c
typedef struct {
    raft_node_id_t id;
    raft_index_t next_index;   /* next index to send this peer */
    raft_index_t match_index;  /* highest index known replicated here */
    bool vote_granted;         /* vote received this candidacy */
    bool sent_snapshot;        /* InstallSnapshot outstanding */
    bool inflight_valid;       /* AppendEntries outstanding */
    raft_index_t inflight_prev_index;
    size_t inflight_count;
} raft_peer_state_t;
```

The `inflight_*` triple deserves emphasis because it repairs a real gap in the paper's reply shape: AppendEntries results carry only `{term, success}` — no match index. When a success arrives, the leader must know *which* prev+entries the follower accepted; guessing from `next_index` (as naive implementations do) undershoots when several batches are in flight or appends happened after the send, and the entry then never counts toward commit. Recording `(prev_log_index, entry_count)` at send time and setting `match_index = prev + count` (clamped to the log tail, never regressing) makes the translation exact. New peers start at `next_index = lastLogIndex + 1, match_index = 0` per Figure 2 and backtrack or snapshot-catch-up from there; surviving peers keep their records across membership rebuilds (`rebuild_peers`).

## 4. raft_node_t — Figure 2, grouped by lifetime

| Group | Fields | Survives crash? |
|---|---|---|
| Persistent | `current_term`, `has_vote`, `voted_for`, `log`, `membership` | Yes — caller stores via `persist_*`, restores via `raft_recover_state()` |
| Volatile (all) | `commit_index`, `last_applied` | No — `last_applied` restarts at the snapshot boundary on recovery |
| Leader volatile | `peers[]` | No — rebuilt from membership; re-learned by replication |
| Timing | `election_timeout_ms`, `heartbeat_interval_ms`, accumulators, `max_entries_per_rpc` | No — configuration + counters |
| Snapshot staging | `snap_buf`, `snap_buf_len`, `snap_buf_index/term`, `snap_buf_leader_id/leader_term`, `snap_buf_active` | No — an in-flight transfer epoch; discarded on term change |
| Installed snapshot | `installed_snap`, `installed_snap_len/index/term` | No (rebuilt from durable snapshot on recovery) |

Snapshot state is split in two, deliberately. `snap_buf*` is the *staging* buffer for one in-flight InstallSnapshot transfer: it is valid only while `snap_buf_active` is true, and only for the `(leader_id, leader_term, last_included_index/term)` epoch that opened it at offset 0 (continuation chunks must match that epoch and be contiguous, or they are rejected with `RAFT_ERR_INVALID_ARG`). A term increase discards the epoch via `reset_snapshot_staging()` in `become_follower()`, so a new leader can never splice its tail onto the previous leader's partial bytes. `installed_snap*` is the *completed* snapshot retained for onward serving to lagging followers: `raft_compact_log()` populates it after persisting, a completed inbound transfer moves its staged bytes there, and `send_peer_replication()` sends from it — which is what lets a leader serve intervals it no longer holds as log entries. The two never alias: staging is cleared on completion and on term change; installed retention survives both until replaced by a newer completed snapshot.

## 5. raft_env_t — the persistence/application/transport seam

| Hook group | Hooks | Contract highlights |
|---|---|---|
| Persistence | `persist_hard_state`, `persist_append_entries`, `persist_truncate_from`, `persist_snapshot` | Must be durable before `RAFT_OK`; engine acks/commits/applies only after success |
| Application | `apply_entry`, `restore_snapshot` | In-order, exactly-once delivery; errors stop the drain without advancing `lastApplied` |
| Transport | `send_request_vote`, `send_append_entries`, `send_install_snapshot` | synchronous copy-or-queue; buffers borrowed for the call only; no re-entrant engine calls |

Any hook may be NULL (in-memory mode). `persist_snapshot` receives `config == NULL` on the inbound InstallSnapshot path because the RPC carries no membership payload (docs/10) — the *local* compaction path passes the current membership.

## 6. raft_cluster_config_t — membership snapshot type

The wire-free membership type used at creation, recovery, compaction and joint transitions: `{voters, voter_count, next_voters, next_voter_count}`. Non-joint configs leave `next_voters` NULL/0. `raft_membership_set_config()` rejects NULL/empty voter sets with `RAFT_ERR_INVALID_ARG`.

## 7. Invariants checklist (enforced in code, cited in review)

1. `current_term` never decreases; every increase clears the vote and persists before replying.
2. Election restriction (section 5.4.1): a vote is granted only if the candidate's `(last_log_term, last_log_index)` is lexicographically ≥ the voter's.
3. Commit (section 5.4.2): leader `commitIndex` moves only to indices that are (a) quorum-held (joint-aware when joint) and (b) in the leader's current term.
4. Follower `commitIndex` = `min(leader_commit, lastIndex)`; `lastApplied` monotone, entries applied in index order, each exactly once.
5. Log matching (section 5.3): entries are accepted only when `prev_log` matches locally; conflicting suffixes truncate, never merge.
6. Snapshot boundary: `commitIndex`/`lastApplied` ≥ `snap_index` after install; stale snapshots (≤ boundary) are acked and ignored; compaction never passes `lastApplied`.
7. Joint consensus: while joint, every quorum/commit decision requires a majority of C_old **and** C_new; second changes are rejected with `RAFT_ERR_CONFIG_IN_PROGRESS`.
8. Persistence-before-ack: no success reply, commit advance, or application happens before the corresponding `persist_*` hook returned `RAFT_OK`; hard state (`currentTerm`/`votedFor`) is committed to volatile fields only after its persist succeeds, and log mutations roll back on `RAFT_ERR_IO` (see docs/04).
9. Snapshot staging epochs: inbound chunks are valid only for the `(leader_id, leader_term, last_included_index/term)` epoch opened at offset 0, must be contiguous (`offset ≤ snap_buf_len`), and are discarded on any term increase; the installed snapshot (`installed_snap*`) is separate completed state used for onward serving.

```mermaid
flowchart LR
    A["offset 0 chunk<br/>open staging epoch"] --> B["continuation chunks<br/>epoch + contiguity checked"]
    B -->|"done"| C["persist → compact log →<br/>restore → install retention"]
    B -->|"term bump / mismatch"| D["reject RAFT_ERR_INVALID_ARG<br/>staging discarded"]
    C --> E["installed_snap* served<br/>to lagging followers"]
```
