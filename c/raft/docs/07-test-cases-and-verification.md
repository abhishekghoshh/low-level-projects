# Test Cases & Verification Script

[← Back to README](../README.md)

How to run each level, what it covers, and how to read failures. One binary (`tests/test_raft.c`) carries both layers — unit checks driven through recording no-op hooks, then whole-cluster deterministic simulations over a synchronous-batch in-memory transport with a partition matrix, alive flags and a virtual clock. Determinism is total: virtual time advances only via `raft_tick()`, delivery is FIFO batches, so any failure reproduces byte-for-byte.

## 1. Running

```sh
make clean && make        # zero warnings (hard gate)
make test-unit            # unit checks + sims (one suite, one binary)
make test                 # quick/full run — same binary
make test-full            # integration target — same binary (sims ARE the integration)
make stress-san           # ASan/UBSan harness (docs/08)
```

CMake equivalent: `cmake -B build-cmake && cmake --build build-cmake && ctest --test-dir build-cmake --output-on-failure`.

The suite prints one `ok:` line per scenario and ends with `All Raft unit + deterministic multi-node simulation and PRNG fault tests passed.` Any failed `assert()` aborts with file/line and a non-zero exit — there is no soft-fail path.

## 2. Unit layer (single node, recording callbacks)

| Test | Pins down |
|---|---|
| `test_election_and_replication` | Timeout → candidacy (2 RequestVotes for a 3-voter config) → majority vote → leader + heartbeat broadcast → propose → peer ack → `commitIndex` advances, entry applies exactly once |
| `test_vote_restriction` | section 5.4.1: candidate with a lagging last-entry term gets no vote even in the current term |
| `test_single_node_commit_and_guards` | Single-voter self-election + synchronous commit/apply; `raft_propose` before leadership → `RAFT_ERR_NOT_LEADER`; compaction past `lastApplied` → `RAFT_ERR_INVALID_ARG`; NULL-tolerant getters/destroy |

## 3. Simulation layer (multi-node, deterministic)

Harness (`sim_cluster_t` in `tests/test_raft.c`): nodes with full `raft_env_t` (WAL mirror, apply log, snapshot store), FIFO batch delivery with deep-copied RPC payloads, symmetric `blocked[a][b]` partition matrix, per-node `alive` flags, `drop_all_appends`/`drop_all_votes` loss switches, and `sim_advance()` virtual-time stepping. `sim_advance()` also runs the safety oracle (`assert_raft_safety_invariants`) after every step: **Election Safety** (at most one leader per term), **State Machine Safety** (every node's WAL at or below its `commitIndex` must agree — term and payload — with the first committed observation pinned in the oracle's `committed_log` table), and **Leader Completeness** (section 5.4: the first time a slot is observed leading a term, its log — or snapshot, below its compaction boundary — must contain every entry pinned in `committed_log[1..highest_committed_index]`; tracked via per-node `last_leader_term` and the `leader_has_entry_at` helper).

| Scenario | Setup → assertion |
|---|---|
| `test_sim_split_votes_convergence` | 4 nodes, identical 100 ms timeouts, 2/2 partition → both halves campaign in term 1, **no leader** (majority of 4 is 3). Heal → re-campaigns resolve: exactly one leader, all terms ≤ leader's term |
| `test_sim_log_conflict_backtracking` | Majority commits op1/op2; node 3 is recreated via `raft_recover_state()` with a forged divergent suffix (bad2/bad3, term 2); majority commits op3; heal → conflict hints + truncation overwrite the suffix; node 3 applies op1/op2/op3 in order, never the bad payloads |
| `test_sim_install_snapshot` | Node 3 partitioned while cmd-1..4 commit; leader compacts 1..3 into `snap@3`; heal → leader must InstallSnapshot (entries gone locally) → node 3 `restored_snapshots == 1`, boundary 3, then applies exactly `cmd-4` via AppendEntries and reaches `commitIndex == 4` |
| `test_sim_joint_consensus_membership` | Bootstrap {1,2,3} with a fourth observing node; `raft_change_membership → {1,2,3,4}`; C_old,new commits under dual majorities, C_new finalizes; post-change command applies on node 4; a follow-up shrink change is accepted again after finalization |
| `test_sim_committed_survives_leader_crashes` | 5 nodes commit batch1-1..3, then two consecutive leaders crash (3-node majority always alive); survivors re-elect and commit post-crash commands each round (round 1 recreates survivors with staggered timeouts to break the synchronous split-vote lockstep). Every oracle slot is then checked explicitly on every surviving node via `leader_has_entry_at`, crashed nodes recover from WAL, and the cluster drains to full agreement |
| `test_sim_partitioned_leader_uncommitted_excluded` | Leader 1 isolated from {2,3,4,5} appends orphan-3/orphan-4 (indexes 3–4) that can never quorum, then crashes; majority re-elects and commits maj-3 at index 3. Asserts `committed_log[3]` is maj-3 (never orphan-3) and slot 4 stays unseen — before and after healing + recovery overwrites the ex-leader's divergent suffix |
| `test_sim_crashed_leader_recovery_overwrites_wal` | Isolated leader 1 appends stale-3/stale-4 (never quorum), crashes with them in its WAL; majority commits canon-3/canon-4 at the same indexes. Node 1 recovers via `sim_recover_node` — WAL still holds the stale rows immediately after restart (checked via `wal_find_index`) — then heartbeat conflict backtracking truncates and overwrites indexes 3–4 with the canonical entries; ex-leader ends at `commitIndex` 4 with no stale payload anywhere |
| `test_sim_recovered_stale_wal_compacted_by_snapshot` | Scenario 8's snapshot-path twin: isolated leader 1 crashes with stale-3/stale-4 durable; majority commits maj-3..maj-6 and compacts through index 5, so the needed entries no longer exist as log entries. Node 1 recovers with stale WAL intact (checked via `wal_find_index`), then `nextIndex` backtracks to the snapshot boundary and the leader sends InstallSnapshot: node 1 persists `snap@5`, compacts (stale rows 3–5 gone from the WAL, `restored_snapshots == 1`, `snap_index == 5`), then receives maj-6 by AppendEntries and commits through 6 |
| `test_install_snapshot_multi_chunk_reassembly` | Handler-level (no transport): drives `raft_handle_install_snapshot` directly with three chunks — offset 0 `done=false`, offset=len0 `done=false`, final slice `done=true`. Asserts the staged half does not persist/restore or move `snap_index`/`commitIndex`, then final reassembly matches the concatenated payload (`snap_data`/`snap_len`, `snap_index` 10, `snap_term` 3, `commitIndex` 10, exactly one restore). Pins the receiver's chunked contract even though the leader sends whole-buffer snapshots (docs/10) |
| `test_sim_prng_fault_injection` | 3 SplitMix64 seeds × 300 steps on 5 nodes: each step ticks live nodes, delivers one Fisher-Yates-shuffled batch at 15% loss (`sim_deliver_faulty`), proposes on the leader every 5th step, crashes the leader every 37 steps (never below a 3-node majority; `sim_crash_node`), and coin-flip recovers dead nodes from their WAL mirrors (`sim_recover_node` → `raft_recover_state`). Oracle checked after every step. Heal (revive all + fault-free drain) must converge to a leader, and every fault counter (drops, reorders, crashes, proposals) must be non-zero so silent loss of injection fails loudly |
| `test_wire_codecs_round_trip` (61) | All six RPCs encode→clone→clear-source→decode byte-exactly (vote req/resp, AppendEntries req incl. conflict hints, InstallSnapshot req/resp); trailing-garbage blobs reject exact framing without leaking the partial decode |
| `test_fault_injection_seed_sweep` (62) | Seeded harness (`sim_fault_step`): bounded jittered queue (4096 cap, `queue_overflow_drops` counted), 12% drops / 75 ms reorder jitter / 4% duplication / leader crashes with WAL recovery / symmetric minority partitions (2.5%/step, 120–360 ms), safety oracle + post-drain convergence asserted per step. Env-tunable (`RAFT_FUZZ_START/SEEDS/STEPS/MAX_OVERFLOW_*`); prints `[raft-fuzz]` + `[raft-fuzz-json]` summaries (also to `RAFT_FUZZ_SUMMARY_JSON` when set); failures print `[raft-fuzz-replay]` for one-command replay |

Harness caveats inherited from the design (documented in the test file): divergent state is forged through `raft_recover_state()` because the public API exposes no log-mutation hook; the conflict scenario needs extra virtual time for the forged term-2 node to re-campaign into a term ≥ 2 leadership before its suffix can be overwritten. The fault loop's oracle skips config entries (membership travels outside entry payloads — docs/10) and checks safety only, never progress: a run may legitimately fail to commit under sustained loss, and only the post-heal assertions require convergence.

## 4. Negative paths covered

Stale-term RPCs rejected without state damage; vote restriction (lagging term, shorter log, single-vote-per-term, idempotent re-vote); `RAFT_ERR_NOT_LEADER` on propose/membership from followers; `RAFT_ERR_CONFIG_IN_PROGRESS` on overlapping membership changes; duplicate/zero voter-ID and NULL-buffer guards; compaction guards (past `lastApplied`, already-compacted, NULL data with nonzero length); NULL argument rejection across all six handlers and the core API; stale snapshots acked-and-ignored; split votes producing *no* leader rather than two; `RAFT_ERR_IO` rollback paths (persist fault injection for append/truncate/snapshot/hard-state, no term/vote/log leaks); malformed AppendEntries (`entries==NULL` with count>0) rejected before dereference.

## 5. Reading failures

- **Assertion in a unit test** — protocol regression in `raft_core.c`; the `ok:` lines printed so far localize which scenario broke.
- **Assertion in a sim scenario** — convergence broke; reproduce deterministically (same binary, same inputs), then instrument `sim_deliver_all` batching (guard-capped at 4096 rounds — a livelock exhausts the guard instead of hanging).
- **Sanitizer exit 42/43 under `make stress-san`** — memory/UB failure, not a protocol assertion; see docs/08 for the exit-code map. Fix the memory bug; never suppress.
