# Example Commands & Integration Guide

[← Back to README](../README.md)

Commands for building/testing (full instructions in docs/05), the local fuzz-inspector UI, then a complete caller-side integration sketch: env hooks, transport wiring, and the membership-change sequence. The authoritative, runnable version of this wiring is the simulator in `tests/test_raft.c` — this doc explains *why* it is shaped that way.

## 1. Commands

```sh
make                 # build library + test binary
make test            # full suite (unit checks + 4 deterministic sims)
make test-unit       # same suite via the unit target
make test-full       # same suite via the integration target
make stress-san      # ASan/UBSan run of the sim suite
ctest --test-dir build-cmake --output-on-failure   # CMake path
```

Expected output ends with `All Raft unit + deterministic multi-node simulation and PRNG fault tests passed.` — one `ok:` line per scenario precedes it (unit checks, deterministic sims, handler-level snapshot cases, and the seeded fault sweep; this suite lives in the single `tests/test_raft.c` binary).

## 1b. Loading the fuzz inspector UI on localhost

`tools/raft_inspector.html` is a standalone, zero-backend page (Materialize CSS/JS from CDN) for inspecting fuzz runs: drop a `RAFT_FUZZ_SUMMARY_JSON` file (or paste `[raft-fuzz-json]` log lines) and it shows KPIs (seeds, drops, overflow drops, crashes/partitions), the pass/abort gate with failing seed/step/seq and `failure_file:failure_line — failure_expr`, fault-ratio bars, and a copyable one-seed replay command. Serving it over `http://127.0.0.1` (rather than opening the file directly) keeps browser fetch/module rules and the clipboard API behaving normally.

From the repository root (the page lives at `c/raft/tools/raft_inspector.html`, so serve from the repo root and use the full path below — or run the same commands from `c/raft/` and drop the `c/raft/` prefix):

```bash
# Python 3 (from the repository root)
python3 -m http.server 8080 --bind 127.0.0.1
# then open http://127.0.0.1:8080/c/raft/tools/raft_inspector.html
```

```bash
# Node.js alternative, same repo-root directory:
npx --yes http-server . -p 8080 -a 127.0.0.1
# then open http://127.0.0.1:8080/c/raft/tools/raft_inspector.html
```

Drop or select summary files from your CMake artifact dir (e.g. `build-cmake/raft_fuzz_artifacts/raft_smoke.json`, `raft_nightly_fuzz.json`, `raft_replay_seed.json` — the exact paths CTest writes are listed in docs/07) or paste `[raft-fuzz-json] …` lines from a test log; use **Load Sample Abort Run** to see the layout with no files yet. Notes: binding to `127.0.0.1` keeps artifacts off your LAN; `navigator.clipboard.writeText` works on `http://localhost` / `http://127.0.0.1` (if blocked, copy directly from the replay box); stop the server with Ctrl+C. The page needs internet once for the Materialize CDN assets — vendor the two CDN files locally for air-gapped use. Per-step RPC/state trace scrubbing additionally needs `[raft-fuzz-trace]` NDJSON lines from the harness (`RAFT_FUZZ_TRACE=1`); the summary JSON alone carries aggregates + abort metadata only.

## 2. Creating a node (the only entry points a caller needs)

```c
raft_node_id_t voters[] = {1, 2, 3};
raft_config_t cfg = {
    .id = 1,                                            /* this node */
    .initial_config = { .voters = voters, .voter_count = 3 },
    .election_timeout_ms = 150 + DISTINCT_PER_NODE_RANDOM,  /* see docs/10 */
    .heartbeat_interval_ms = 50,
    .max_entries_per_rpc = 64,
    .env = my_env,   /* raft_env_t copied by value; ctx is yours */
};
raft_node_t *node = NULL;
raft_status_t st = raft_node_create(&cfg, &node);
/* after a restart, before any tick/RPC: */
st = raft_recover_state(node, term, has_vote, voted_for,
                        snap_index, snap_term, &snap_config,
                        suffix_entries, suffix_count);
```

Defaults: zero timeouts/batch sizes select 150 ms / 50 ms / 64 (docs/05). Distinct election timeouts per node are a liveness requirement, not a nicety (docs/01 section 3).

## 3. The env hooks, wired for production-ish use

The simulator's hooks are the template; a real caller maps them to storage/transport:

| Hook | Simulator does | Production mapping |
|---|---|---|
| `persist_hard_state` | Records term/vote in a struct | fsync a tiny hard-state record *before* returning |
| `persist_append_entries` | Appends rows to a WAL mirror | Append+fsync WAL records (batching allowed *inside* the hook) |
| `persist_truncate_from` | Drops WAL rows ≥ index | WAL truncation marker/record |
| `persist_snapshot` | Stores bytes + boundary, prunes WAL | Write temp file + fsync + atomic rename + dir fsync |
| `apply_entry` | Records payloads in order | Apply to the real state machine (idempotent delivery guaranteed by engine) |
| `restore_snapshot` | Counts a restore | Replace state-machine state wholesale from bytes |
| `send_*` | Deep-copies into a FIFO queue | Serialize to your wire format and enqueue for socket delivery |

Two rules drive the shapes above (full contracts in docs/00 section 5): persist hooks must complete durability before returning `RAFT_OK`, and send hooks must *copy* borrowed RPC buffers synchronously — queue by value, never by reference.

## 4. Driving the engine

```c
/* event loop, per node (serialize all calls for a given node): */
raft_tick(node, elapsed_ms_since_last_tick);          /* timers/elections/heartbeats */
/* on socket readability: decode one RPC, then dispatch exactly one of: */
raft_handle_request_vote(node, &req, &resp);
raft_handle_request_vote_response(node, from, &resp);
raft_handle_append_entries(node, &req, &resp);
raft_handle_append_entries_response(node, from, &resp);
raft_handle_install_snapshot(node, &req, &resp);
raft_handle_install_snapshot_response(node, from, &resp);
/* encode resp and send it back to `from` */
```

Never call engine functions for a node from inside its own env hooks — deliver via queue (docs/00 section 5, rule 3). Read `raft_get_leader_id()` for client redirects; `raft_get_role()`/`raft_get_commit_index()` for status.

## 5. Client proposals & membership changes

```c
raft_index_t idx;
st = raft_propose(leader, cmd, len, &idx);          /* RAFT_ERR_NOT_LEADER if not leader */
st = raft_change_membership(leader, new_voters, n); /* joint consensus; one at a time */
/* the application decides when a snapshot is ready, then: */
st = raft_compact_log(node, last_applied_index, snapshot_bytes, snapshot_len);
```

`raft_change_membership` only *starts* the transition; finalization (CONFIG_FINAL) happens automatically when C_old,new commits (docs/03 section 4). Grow membership one server at a time so the newcomer can catch up before it must contribute to the C_new majority (paper section 6).

## 6. Worked scenario map (what the sim suite demonstrates)

| Scenario | Demonstrates |
|---|---|
| `test_sim_split_votes_convergence` | 2/2 partition of a 4-node cluster: term-1 split vote, no leader; heal → single leader in a higher term (docs/03 section 1) |
| `test_sim_log_conflict_backtracking` | Divergent uncommitted suffix forged via `raft_recover_state`; conflict hints walk `nextIndex` back and overwrite it (docs/03 section 2) |
| `test_sim_install_snapshot` | Leader compacts prefix; lagging follower can only be served by InstallSnapshot, then resumes via AppendEntries (docs/03 section 3) |
| `test_sim_joint_consensus_membership` | {1,2,3} → {1,2,3,4}: C_old,new commits under dual majorities, C_new finalizes, node 4 joins voting and applies post-change commands (docs/03 section 4) |
