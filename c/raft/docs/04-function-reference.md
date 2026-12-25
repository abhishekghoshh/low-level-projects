# Function Reference (every public & internal function)

[← Back to README](../README.md)

Signature + internal behavior for every function, grouped by file. Public API contracts are stated in `include/raft/raft.h` (Doxygen on every prototype); this document adds the internal mechanics and edge cases. Conventions: all fallible functions return `raft_status_t`; `[[nodiscard]]` marks must-check results; persistence hooks are invoked **before** any acknowledgement that depends on them (section 5.1).

## 1. include/raft/raft.h — public API (implemented in src/raft_core.c)

### Lifecycle & recovery

- **`raft_node_create(cfg, out_node)`** — Validates non-NULL cfg/out and non-zero `cfg->id`; copies env by value; applies defaults (150 ms election, 50 ms heartbeat, 64 entries/RPC) for zero fields; deep-copies `initial_config` via `raft_membership_set_config`; builds the peer table. On any failure the half-built node is destroyed and `*out_node` stays NULL.
- **`raft_node_destroy(node)`** — Ordered teardown: detach (follower, leader cleared) → `reset_snapshot_staging()` → free installed retention → peers/membership/log destructors → zero `env` last → free node. Safe after any failed RPC; NULL-tolerant no-op.
- **`raft_recover_state(node, term, has_vote, voted_for, snap_index, snap_term, snap_config, entries, entry_count)`** — Installs persisted hard state verbatim (no re-persist), sets the snapshot boundary (`base_index = snap_index+1`), restarts `commit_index`/`last_applied` at the boundary, swaps in `snap_config` when non-NULL/non-empty, appends the suffix entries (indices assigned by log position), rebuilds peers. Role forced to follower, timers zeroed. Call once, before ticking/RPCs.

### Time & client operations

- **`raft_tick(node, elapsed_ms)`** — The only clock. Leader: heartbeat accumulator → `broadcast_replication` on expiry. Follower/candidate: election accumulator → `start_election` on expiry.
- **`raft_propose(node, data, data_len, out_index)`** — Leader-only (`RAFT_ERR_NOT_LEADER` otherwise); `data_len>0` with `data==NULL` → `RAFT_ERR_INVALID_ARG`. Appends `{current_term, COMMAND, copy(data)}`, persists the stored entry (on `RAFT_ERR_IO` the just-appended entry is rolled back in memory), replicates immediately; single-voter configs commit+apply synchronously. `out_index` may be NULL.
- **`raft_change_membership(node, new_voters, new_voter_count)`** — Rejects NULL/empty lists, zero voter IDs and duplicates before any mutation; leader-only; `RAFT_ERR_CONFIG_IN_PROGRESS` while joint. Switches membership to C_old,new (+ peer rebuild), appends/persists CONFIG_JOINT (persist failure rolls back entry + membership + peers), records `pending_config_index`, broadcasts. Finalization happens in `advance_commit_index` (below).
- **`raft_compact_log(node, compact_through_index, snapshot_data, snapshot_len)`** — Rejects `snapshot_len>0` with NULL data, `> last_applied` (`RAFT_ERR_INVALID_ARG`) and already-discarded indices (`RAFT_ERR_LOG_COMPACTED`); empty snapshot (`len==0`, NULL data) is valid. Persists snapshot + current config first, retains a heap copy as the installed snapshot, then compacts the log prefix.

### RPC handlers (inbound)

- **`raft_handle_request_vote(node, req, resp)`** — Higher term → demote+pPersist. Reject when stale term, non-voter self, already voted for another candidate, or candidate log not up-to-date (section 5.4.1 lexicographic `(term, index)`). On grant: record vote, reset election timer, persist **before** setting `resp->vote_granted`.
- **`raft_handle_request_vote_response(node, from, resp)`** — Higher term → demote. Candidate-only otherwise. Records granted votes on the peer record; joint-aware quorum (`vote_pred`) promotes to leader, resets all peers (`nextIndex = last+1`, `matchIndex = 0`, in-flight/snapshot flags cleared) and broadcasts a heartbeat.
- **`raft_handle_append_entries(node, req, resp)`** — Sequence: term gate (stale rejected; candidate steps down on valid leader; election timer reset) → prev-log match (short log → `conflict_index = last+1`; term mismatch → `conflict_term` + first-index-of-term hint; `prev < snap_index` → accept-with-commit-propagation, see docs/03) → merge (skip identical entries; truncate at first term conflict + `persist_truncate_from`; append remainder + `persist_append_entries`) → `commitIndex = min(leader_commit, lastIndex)` + apply (+ CONFIG_FINAL membership switch when the applied entry is final). `resp` always populated on `RAFT_OK`.
- **`raft_handle_append_entries_response(node, from, resp)`** — Leader-only; higher term demotes. Success: `matchIndex = max(matchIndex, inflight_prev + inflight_count)` clamped to tail, `nextIndex = matchIndex+1`, re-evaluate commit, pipeline next batch if still behind. Failure: `nextIndex = conflict_index` (or decrement), clear in-flight, retry immediately via `send_peer_replication` (which routes to InstallSnapshot when at/below the boundary).
- **`raft_handle_install_snapshot(node, req, resp)`** — Term gate + leader sighting. Offset-0 chunks at/below the installed boundary ack/ignore; continuations are validated **before** that ack (active epoch, leader/term/boundary match, contiguity `offset ≤ snap_buf_len`, overflow-checked end) or rejected with `RAFT_ERR_INVALID_ARG`. `offset==0` opens a fresh staging epoch; on `done`: `persist_snapshot` (config NULL — docs/10) → log compact (matching suffix retained) → boundary raises → move staged bytes to installed retention → `restore_snapshot` → clear staging.
- **`raft_handle_install_snapshot_response(node, from, resp)`** — Leader-only; higher term demotes. Peer `matchIndex` rises to `snap_index` (never regresses), `nextIndex` resumes after it, snapshot flag clears, commit re-evaluates, remaining suffix replicates.

### Observability

- **`raft_get_role(node)`** — Current role; NULL reads as `RAFT_ROLE_FOLLOWER`.
- **`raft_get_current_term(node)`** — Current term; NULL reads as 0.
- **`raft_get_commit_index(node)`** — Commit index; NULL reads as 0.
- **`raft_get_leader_id(node)`** — Known leader id (0 when unknown); NULL reads as 0.

All four are NULL-tolerant by design so status/logging paths never need a guard (scenario 37).

### Internal helpers in raft_core.c (static)

- **`rebuild_peers(node)`** — Peer table = union(C_old, C_new) − self, deduped; survivors keep next/match/vote/snapshot/in-flight records; newcomers start `next = last+1, match = 0`. Called on create/recover/membership change/finalization.
- **`find_peer(node, id)`** — Linear scan (peer tables are cluster-sized).
- **`reset_snapshot_staging(node)`** — Frees the staging buffer and zeroes every `snap_buf_*` epoch field; installed retention is untouched. Called on term increase, at offset 0, on completion, and from `raft_node_destroy`.
- **`install_snapshot_bytes(node, index, term, data, len)`** — Replaces the retained installed snapshot with a deep copy (old retention freed only after the copy succeeds).
- **`become_follower(node, new_term, leader_id)`** — Sets role/leader, resets election timer; on term increase discards staging, persists `{new_term, false, 0}` **before** committing volatile term/vote (a persist failure leaves the old epoch intact — scenario 41), then clears the vote.
- **`send_peer_replication(node, peer)`** — Snapshot branch when `next_index ≤ snap_index` (sets `sent_snapshot`); else records in-flight `(prev, count)` **before** the send hook and emits a capped AppendEntries slice with the leader's commit.
- **`broadcast_replication(node)`** — Sends to all peers (first error returned, all attempted), resets heartbeat accumulator.
- **`apply_committed(node)`** — Drains `last_applied+1 .. commit_index` through `apply_entry`, advancing `lastApplied` only after success; stops (returns error) on hook failure.
- **`advance_commit_index(node)`** — Leader-only. Candidate = `raft_membership_commit_index(...)`; moves commit only when the candidate's term is the current term (section 5.4.2), applies, and — when the pending CONFIG_JOINT has committed — appends+persists CONFIG_FINAL, switches membership to C_new, rebuilds peers, broadcasts.
- **`apply_config_final_if_present(node, entry)`** — Follower-side switch: on applying a CONFIG_FINAL entry while joint, promotes `next_voters` to the sole config and rebuilds peers.
- **`start_election(node)`** — Persists `{term+1, self-vote}` first, then commits candidacy to volatile state (persist failure leaves the old epoch intact); peer votes cleared, single-voter shortcut, else RequestVote fan-out with the log tail.

## 2. src/raft_log.c — replicated log (internal; see raft_internal.h)

- **`raft_log_init(log)`** — Empty log, `base_index = 1`, boundary (0,0).
- **`raft_log_destroy(log)`** — Frees payloads + array, re-initialises. NULL-tolerant.
- **`raft_log_append(log, entry)`** — Doubling growth (64 → ×2, overflow-checked); deep-copies payload (`clone_entry_data`); assigns `index = last+1` regardless of the input field. Allocation failure leaves the log unchanged.
- **`raft_log_truncate_from(log, index)`** — `RAFT_ERR_LOG_COMPACTED` at/below the boundary; no-op past the tail; frees the suffix otherwise. Used only for proven-conflicting (hence uncommitted) suffixes.
- **`raft_log_compact(log, new_snap_index, new_snap_term)`** — No-op when the boundary doesn't advance. Whole-log case empties the array; partial case frees + memmoves the covered prefix. Suffix entries after the boundary are retained verbatim.
- **`raft_log_term_at(log, index, out_term)`** — Boundary-aware lookup (0→0, snap→snap_term, in-range→entry term); false compacted-away/past-tail/NULL-out.
- **`raft_log_last_index / raft_log_last_term`** — Tail or snapshot boundary when empty.
- **`raft_log_get(log, index)`** — Borrowed entry pointer or NULL; valid until next mutation.
- Statics: **`clone_entry_data`** (header copy + payload clone; NULL data with len>0 defensively zeroed), **`free_entries_range`** (frees payloads, NULLs pointers).

## 3. src/raft_membership.c — membership & quorums (internal)

- **`raft_membership_init/destroy(m)`** — Zero / free-and-rezero. NULL-tolerant destroy.
- **`raft_membership_set_config(m, cfg)`** — Validates non-empty voters plus zero/duplicate IDs in either set; deep-copies both sets (old arrays freed only after both copies succeed — failure leaves prior membership intact); sets `joint_active = next_voter_count > 0`.
- **`raft_membership_is_voter(m, id)`** — Union test: C_old, or (when joint) C_new. Used to gate vote granting.
- **`raft_membership_has_quorum(m, peers, n, self_id, pred, ctx)`** — `group_has_quorum` per governing group (self counts when in-group; empty group vacuously true); joint requires **both** groups. Used for elections (`vote_pred`).
- **`raft_membership_commit_index(m, peers, n, self_id, self_match)`** — `group_agreed_index` per group: tries every peer `matchIndex` **and the leader's own `self_match`** as candidates, takes the highest a strict majority holds; joint result is the per-group minimum. The self-candidate pass is what makes single-voter commit possible.
- Statics: **`id_in_list`**, **`dup_ids`**, **`group_has_quorum`**, **`peer_matches`**, **`group_agreed_index`**, plus the `match_ctx_t` predicate context.

## 4. Conventions

- Every public function is Doxygen-documented in both `raft.h` (contract) and its `.c` file (why + edge cases). Internal helpers carry `@brief/@param/@return` at their definitions in `src/raft_internal.h` / file-locally.
- Caller buffers (payloads, voter arrays, config snapshots) are borrowed during calls and deep-copied where retained; RPC entry slices handed to `send_*` hooks borrow leader-log memory — copy synchronously (docs/00 section 5).
- No function aborts on peer input; malformed/NULL arguments return `RAFT_ERR_INVALID_ARG`.
