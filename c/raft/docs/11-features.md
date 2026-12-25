# Features

[← Back to README](../README.md)

This page inventories only what exists in `c/raft` today — the Raft protocol engine in `src/` behind the contract in `include/raft/raft.h`, and the verification harness in `tests/test_raft.c` plus `tools/raft_inspector.html` that exercises it — counted below as 24 features (12 protocol-engine, 11 test-harness, and 1 build/delivery entry), with rationale in [Architecture](00-architecture.md), flow detail in the [Protocol Walkthrough](03-protocol-walkthrough.md), and known limits deferred to [Known Issues & Limitations](10-known-issues.md).

| Feature | What it does | Where (module/entry point) |
|---|---|---|
| Leader elections & terms | Follower/candidate/leader roles with monotonic terms, self-vote persisted before solicitation, joint-aware majority promotion, instant step-down on higher terms | `src/raft_core.c` — `start_election()`, `become_follower()`, `raft_handle_request_vote_response()` |
| Virtual-time ticking & heartbeats | The engine's only clock is explicit elapsed time: followers campaign on election silence, leaders broadcast heartbeats on interval, with engine defaults when timeouts/batch sizes are zero | `src/raft_core.c` — `raft_tick()`; defaults in `raft_config_t` (`include/raft/raft.h`) |
| Persist-before-ack voting | RequestVote grants require the section 5.4.1 up-to-date log test, voter status, and one vote per term, and the vote is durable before a true reply leaves | `src/raft_core.c` — `raft_handle_request_vote()` |
| AppendEntries replication | Log-matching merge with conflict-hint backtracking, an in-flight record that translates bare success replies into exact `matchIndex`, immediate broadcast on propose, pipelining to lagging peers, and a per-RPC entry cap | `src/raft_core.c` — `raft_propose()`, `send_peer_replication()`, `raft_handle_append_entries()`, `raft_handle_append_entries_response()`; `src/raft_log.c` |
| Quorum commit & ordered apply | `commitIndex` advances only to a quorum-held current-term index (prior terms commit indirectly beneath it), then entries apply in order exactly once | `src/raft_core.c` — `advance_commit_index()`, `apply_committed()`; `src/raft_membership.c` — `raft_membership_commit_index()` |
| Joint-consensus membership | `C_old,new` governs with dual majorities from the moment the joint entry is appended, then finalizes to `C_new` alone once the joint entry commits; overlapping changes are rejected | `src/raft_core.c` — `raft_change_membership()`; `src/raft_membership.c` — `raft_membership_has_quorum()` |
| Local log compaction | Caller-built snapshot through an applied index is persisted (with current membership) and retained for lagging followers before the log prefix is discarded | `src/raft_core.c` — `raft_compact_log()`; `src/raft_log.c` — `raft_log_compact()` |
| InstallSnapshot catch-up | A peer stranded at or below the leader's compaction boundary receives the retained snapshot, reassembles arbitrary chunkings, compacts keeping any term-matching suffix, restores the state machine, and resumes from boundary+1 | `src/raft_core.c` — `raft_handle_install_snapshot()`, `raft_handle_install_snapshot_response()`, `send_peer_replication()` |
| Snapshot staging epochs | Inbound reassembly is bound to one `(leader_id, leader_term, last_included_index/term)` epoch opened at offset 0 and kept separate from the installed snapshot, so mid-chunk leader changes, retries, and gaps cannot splice or clobber state | `src/raft_core.c` — `reset_snapshot_staging()`, `raft_handle_install_snapshot()`; fields in `src/raft_internal.h` |
| Persist-failure rollback | A failing `persist_*` hook aborts the step with `RAFT_ERR_IO` and undoes the volatile mutation — hard state, proposed entry, AppendEntries merge tail (via a deep-copied undo snapshot), and joint config — instead of leaking it | `src/raft_core.c` — `raft_handle_append_entries()`, `raft_propose()`, `raft_change_membership()`, vote paths |
| Crash-recovery hydration | A fresh node replays durable term/vote, snapshot boundary and config, and the log suffix without re-persisting, restarting `commitIndex`/`lastApplied` conservatively at the snapshot boundary | `src/raft_core.c` — `raft_recover_state()` |
| `raft_env_t` caller boundary | All side effects (persist, apply/restore, send hooks) leave through one callback table with an opaque `ctx`; any hook may be NULL for a pure in-memory state machine, and observability getters tolerate a NULL node | `include/raft/raft.h` — `raft_env_t`, `raft_get_role()`/`raft_get_current_term()`/`raft_get_commit_index()`/`raft_get_leader_id()` |
| Deterministic simulation clusters | Whole multi-node clusters run over a FIFO batch transport with deep-copied RPC payloads and a virtual clock, so partitions, snapshots, membership changes, and crashes reproduce byte-for-byte, with the safety oracle checked after every step | `tests/test_raft.c` — `sim_cluster_t`, `sim_advance()`, `sim_deliver_all()` |
| Partition, loss & crash switches | A symmetric `blocked[a][b]` partition matrix, per-node alive flags, drop-all-appends/drop-all-votes switches, and WAL/snapshot mirrors that let scenarios crash a node and recover it from durable state alone | `tests/test_raft.c` — `set_partition()`, `sim_crash_node()`, `sim_recover_node()` |
| Per-step safety oracle | Election Safety, State Machine Safety/Log Matching against a pinned committed-entry table, Leader Completeness (including snapshot boundaries), and applied-payload agreement are asserted continuously, not just at scenario end | `tests/test_raft.c` — `assert_raft_safety_invariants()`, `sim_assert_safety_invariants()` |
| SplitMix64 PRNG fault loop | Three seeded 300-step runs on five nodes shuffle batches with Fisher-Yates, drop messages, propose on the leader, and crash/recover leaders while asserting every fault counter actually fired | `tests/test_raft.c` — `test_sim_prng_fault_injection()`, `sim_deliver_faulty()` |
| Seeded jittered fault sweep | A bounded (4096-entry) jittered queue injects drops, reorder delay, duplication, leader crashes with timed recovery, and minority partitions, checking safety per step and convergence only after a fault-free drain | `tests/test_raft.c` — `sim_fault_step()`, `sim_fault_run_single_seed()`, `test_fault_injection_seed_sweep()` |
| Environment-tunable sweep budgets | Start seed, seed count, steps, overflow-drop/warning budgets, strictness, suite name, and summary path are all env-overridable, with overflow warnings emitted up to a cap and then suppressed-but-counted | `tests/test_raft.c` — `sim_env_u64()`/`sim_env_bool()`, `RAFT_FUZZ_*` variables in `test_fault_injection_seed_sweep()` |
| Wire codecs (test harness) | Encode/decode/clone pairs for all six RPC types (RequestVote, AppendEntries, InstallSnapshot, each request and response), proving payloads survive independently of the source holder | `tests/test_raft.c` — `sim_msg_encode_*()`/`sim_msg_decode_*()`, `test_wire_codecs_round_trip()` |
| Cloning & exact framing | Every queued message is deep-copied on encode/clone so delayed, reordered, or duplicated copies never alias live engine buffers, and trailing-garbage blobs are rejected without leaking the partial decode | `tests/test_raft.c` — `sim_msg_clone()`, `sim_decoded_append_free()`/`sim_decoded_snapshot_free()` |
| JSON fuzz summaries | Each sweep prints a human `[raft-fuzz]` line and a structured `[raft-fuzz-json]` object to stdout and, when configured, writes the same object to a summary file for tooling | `tests/test_raft.c` — `sim_write_fuzz_json_object()`, `RAFT_FUZZ_SUMMARY_JSON` |
| One-command replay | A sweep failure prints the failing seed/step/sequence/phase and assertion location, plus a ready-to-paste single-seed rerun; CMake exposes the same replay as a named CTest entry | `tests/test_raft.c` — `[raft-fuzz-fail]`/`[raft-fuzz-replay]` output; `CMakeLists.txt` — `raft_replay_seed` |
| Fuzz inspector UI | A standalone page loads summary JSON/JSONL files (or a built-in sample abort run), shows KPI cards and fault-ratio bars, tabulates runs, filters traces, scrubs JSONL events, and builds/copies the replay command for a chosen test binary | `tools/raft_inspector.html` |
| Build & diagnostic variants | Makefile (primary) and CMake (secondary) build the same static library and test binary, with per-variant sanitizer/Valgrind/perf objects and CTest smoke, nightly-fuzz, and replay suites feeding the inspector JSON | `Makefile` — `san`/`vg`/`perf-bin`/`stress-san`; `CMakeLists.txt` — `raft_smoke`/`raft_nightly_fuzz`/`raft_replay_seed` |

## Protocol engine features

The engine is a pure C23 protocol state machine: no sockets, no file formats, no threads, and no internal clock — time enters through `raft_tick()`, RPCs through `raft_handle_*()` entry points, and every side effect leaves through the caller-supplied `raft_env_t` table, as laid out in [Architecture](00-architecture.md) section 1 and section 5.

Elections follow paper section 5.2 and section 5.4.1: silence reaching `election_timeout_ms` triggers `start_election()`, which bumps the term, persists a self-vote before any RPC leaves, and either promotes a single-voter candidate immediately or solicits RequestVotes; a joint-aware majority (both `C_old` and `C_new` while joint) promotes the candidate, resets every peer to `nextIndex = lastLogIndex + 1` / `matchIndex = 0`, and broadcasts an immediate heartbeat, while any higher term seen anywhere demotes the node instantly via `become_follower()`.

Replication centers on log matching (section 5.3): `raft_propose()` appends and persists on the leader, then broadcasts immediately rather than heartbeat-paced, in slices capped by `max_entries_per_rpc` (64 by default when zero), and followers verify `prev_log_index`/`prev_log_term`, truncate any conflicting suffix, persist, and only then reply success — the section 5.1 persist-before-ack rule applied uniformly, including to vote grants.

Two leader-side mechanisms keep that pipeline exact and fast: each peer carries an in-flight record of the last sent `(prev_log_index, entry_count)` so a bare success reply converts to `matchIndex = prev + count` without guessing (pipelining the next batch immediately if the follower is still behind), and mismatch replies carry conflict hints — the conflicting term and its first local index — so `nextIndex` jumps straight to the retry point instead of backing down one entry per round trip.

Commit follows section 5.4.2 in `advance_commit_index()`: the leader moves `commitIndex` only to a quorum-held index whose entry belongs to its own current term (older entries commit indirectly underneath, and a single-voter leader commits synchronously inside `raft_propose()`), after which `apply_committed()` delivers entries to `apply_entry` in index order, each exactly once, with `lastApplied` advancing only on success — while followers advance to `min(leader_commit, lastIndex)` and apply the same way.

Membership changes implement joint consensus (section 6) in `raft_change_membership()`: the leader switches to `C_old,new` locally at append time (dual majorities are strictly conservative, so this is safe before commit), replicates the `CONFIG_JOINT` entry until a majority of both sets holds it, then appends `CONFIG_FINAL` and switches to `C_new` alone, with followers adopting each config as the corresponding entry arrives/commits and any overlapping change rejected as `RAFT_ERR_CONFIG_IN_PROGRESS`.

Compaction and catch-up implement section 7 on both sides: `raft_compact_log()` refuses indices past `lastApplied` or already discarded, persists the caller's snapshot bytes with the current membership first, retains a copy for onward serving, and only then drops the prefix via `raft_log_compact()` over absolute indices (`base_index = snap_index + 1`); a lagging peer whose `nextIndex` has fallen to the boundary instead receives that retained snapshot through InstallSnapshot.

Staging epochs harden the receiving side beyond the plain paper flow: inbound chunks accumulate in a staging buffer (`snap_buf*`) that is valid only while a transfer is active and only for the `(leader_id, leader_term, last_included_index/term)` epoch opened at offset 0, so continuations must match that epoch exactly and be contiguous (`offset == staged length` appends, a gap or a foreign leader's mid-chunk tail is rejected, a retry at offset 0 resets cleanly, and a continuation after `done` finds no active epoch), while the completed installed snapshot (`installed_snap*`) is replaced only when a transfer completes and survives any discarded staging.

Rollback closes the failure path the tests inject directly: because persist hooks must be durable before `RAFT_OK`, a mid-operation `RAFT_ERR_IO` undoes the volatile mutation just made — hard state commits only after a successful persist so no term/vote leaks, `raft_propose` drops its just-appended entry, the AppendEntries merge restores its pre-merge tail from a deep-copied undo snapshot, and a joint-membership change rolls entry and config back together — with scenarios 39–42 in `tests/test_raft.c` pinning each of these paths, and the one uncoverable window (a persist that half-writes) documented in [Known Issues & Limitations](10-known-issues.md).

Recovery is the mirror image: `raft_recover_state()` hydrates a freshly created follower from durable term/vote, snapshot boundary and snapshot config, and the persisted log suffix without re-persisting anything, restarting `commitIndex`/`lastApplied` at the snapshot boundary so everything above must re-earn commit under the next leader, and it must be called exactly once before any tick or RPC.

```mermaid
flowchart TD
    TICK["raft_tick<br/>virtual time only"] --> CORE["src/raft_core.c<br/>roles · elections · replication · snapshots"]
    RPC["raft_handle_* RPCs"] --> CORE
    CORE --> LOG["src/raft_log.c<br/>absolute-index log + compaction<br/>raft_log_append / truncate_from / compact"]
    CORE --> MEM["src/raft_membership.c<br/>C_old / C_new dual quorums<br/>has_quorum / commit_index"]
    CORE -->|"persist_* durable first"| ENV["raft_env_t caller hooks<br/>storage · state machine · transport"]
    CORE -->|"send_* (borrowed buffers)"| TRANS["caller-queued RPCs"]
    SIM["tests/test_raft.c<br/>sim_cluster_t + seeded sweep"] --> CORE
    SIM -->|"further reading"| DOCS["docs/03-protocol-walkthrough.md"]
```

## Test harness features

The harness is one binary (`tests/test_raft.c`, run identically by `make test`, `make test-unit`, `make test-full`, and the CMake `raft_protocol_tests` entry) whose scenarios are the feature proof: `main()` runs single-node unit checks first, then deterministic multi-node simulations — split-vote convergence, conflict backtracking, InstallSnapshot catch-up, joint-consensus membership, committed-entries-survive-leader-crashes, partitioned-leader exclusion, recovered-stale-WAL overwrite (by AppendEntries and by snapshot), and the snapshot staging-epoch companions — and finally the wire-codec round-trips and the seeded fault sweep, ending with `All Raft unit + deterministic multi-node simulation and PRNG fault tests passed.` on success, as catalogued in [Test Cases & Verification](07-test-cases-and-verification.md).

Determinism is structural rather than aspirational: `sim_cluster_t` delivers deep-copied RPCs in FIFO batches under a virtual clock advanced only by `raft_tick()` inside `sim_advance()`, partitions are a symmetric `blocked[a][b]` matrix (`set_partition()`), message-loss switches (`drop_all_appends`, `drop_all_votes`) and per-node alive flags model isolation and crashes, and WAL/snapshot mirrors per node let `sim_crash_node()`/`sim_recover_node()` destroy and rebuild a node from durable state alone — with the batch drain guard-capped at 4096 rounds so a livelock fails instead of hanging.

The safety oracle runs after every simulation step (`assert_raft_safety_invariants()` inside `sim_advance()`, extended by `sim_assert_safety_invariants()` for the fault paths): Election Safety (at most one leader per term), State Machine Safety and Log Matching (every node's WAL at or below its `commitIndex` agrees in term and payload with the first committed observation pinned in the oracle's `committed_log` table), Leader Completeness (section 5.4 — a new leader's log, or its snapshot below the compaction boundary, must contain every previously committed entry), and applied-payload prefix agreement across nodes.

Fault injection exists at two generations: the scenario-level loop `test_sim_prng_fault_injection()` drives three SplitMix64 seeds × 300 steps on five nodes with Fisher-Yates-shuffled batches at 15% loss (`sim_deliver_faulty()`), leader proposals every 5th step, leader crashes every 37 steps that never break the 3-node majority, and coin-flip WAL recovery, asserting every fault counter be non-zero so silent loss of injection fails loudly; the seeded sweep `test_fault_injection_seed_sweep()` generalizes this through `sim_fault_step()` — one SplitMix64 stream drives 12% drops, up to 75 ms reorder jitter, 4% duplication, leader crashes (1.5% per tick, at most one concurrent, 150 ms restart delay), and symmetric minority partitions (2.5% per step) over a bounded 4096-capped jittered queue whose overflows are counted — checking safety per step (config entries excluded, since membership travels outside entry payloads) and requiring convergence only after heal-and-drain via `sim_assert_post_drain_convergence()`.

The sweep is environment-tuned, not recompiled: `RAFT_FUZZ_START` (default 1000), `RAFT_FUZZ_SEEDS` (16), `RAFT_FUZZ_STEPS` (200), `RAFT_FUZZ_MAX_OVERFLOW_DROPS` (256) and `RAFT_FUZZ_MAX_OVERFLOW_WARNINGS` (8), `RAFT_FUZZ_STRICT_OVERFLOW` (true), `RAFT_FUZZ_SUITE`, and `RAFT_FUZZ_SUMMARY_JSON` are read through `sim_env_u64()`/`sim_env_bool()`, and CMake presets the same variables for its `raft_smoke` (start 1000, 16 seeds × 200 steps, strict), `raft_nightly_fuzz` (start 10000, 1024 seeds × 400 steps, advisory, 1800 s timeout), and `raft_replay_seed` (single seed from `RAFT_REPLAY_SEED`/`RAFT_REPLAY_STEPS`) CTest entries, with sanitizer options scoped to the test target only.

Wire codecs belong to the harness, not the engine (the engine has no wire format — see [Architecture](00-architecture.md) section 7): `sim_msg_encode_*()`/`sim_msg_decode_*()` pairs serialize all six RPC structs into deep-copied blobs so delayed, reordered, or duplicated deliveries never alias the leader's borrowed buffers, `test_wire_codecs_round_trip()` proves each survives encode→clone→clear-source→decode byte-exactly (including AppendEntries conflict hints and entry payloads), and a trailing-garbage blob is rejected on exact framing with the partial decode freed rather than leaked — so the fault paths exercise the same handlers over real bytes as the FIFO path.

JSON summaries close the loop to tooling: `sim_write_fuzz_json_object()` always prints the human `[raft-fuzz]` line and the structured `[raft-fuzz-json]` object (suite, status, failing seed/step/sequence/phase and assertion file/line/expression on failure, start seed, seeds × steps, strict-overflow budgets, warning counts, and totals for drops, overflow drops, reordered, crashes, and partitions) and also writes that object to `RAFT_FUZZ_SUMMARY_JSON` when set — by default under `build-cmake/raft_fuzz_artifacts/` for the CMake suites — while any failure additionally prints `[raft-fuzz-fail]` diagnostics and a `[raft-fuzz-replay] RAFT_FUZZ_START=<seed> RAFT_FUZZ_SEEDS=1 <test_binary>` line, reproduced here in the form the inspector generates:

```sh
RAFT_FUZZ_START=1007 RAFT_FUZZ_SEEDS=1 RAFT_FUZZ_STEPS=200 ./build/test_raft
```

The inspector at `tools/raft_inspector.html` is a standalone Materialize page (CDN stylesheet/script, so serve it locally over `127.0.0.1` as its own panel shows) that accepts summary `.json` files and `[raft-fuzz-json]`/JSONL trace files by drag-and-drop or picker, parses a single summary object or line-prefixed records into runs and traces (including bare `RAFT_FUZZ_START=` replay lines), and renders KPI cards (seeds, drops, overflow drops, crashes/partitions), fault-ratio bars, a failure banner with seed/step/phase/assertion location, a filterable runs table, and a trace scrubber slider — with a binary-path field driving the generated replay command, a copy-to-clipboard button, and a built-in sample abort run so the page is demoable without a prior sweep.

```sh
python3 -m http.server 8080 --bind 127.0.0.1
# open http://127.0.0.1:8080/c/raft/tools/raft_inspector.html
```

```mermaid
flowchart LR
    SEED["RAFT_FUZZ_START seed<br/>one SplitMix64 stream"] --> STEP["sim_fault_step<br/>tick · deliver due · crash leader?<br/>partition? · queue (cap 4096)"]
    STEP --> ORACLE{"sim_assert_safety_invariants<br/>election · log matching<br/>leader completeness"}
    ORACLE -->|"pass"| NEXT["next step / next seed"]
    ORACLE -->|"fail"| FAIL["[raft-fuzz-fail]<br/>seed · step · seq · expr · file:line"]
    FAIL --> REPLAY["[raft-fuzz-replay]<br/>RAFT_FUZZ_START=seed RAFT_FUZZ_SEEDS=1"]
    NEXT --> SUM["[raft-fuzz] + [raft-fuzz-json]<br/>stdout summary"]
    SUM --> FILE["RAFT_FUZZ_SUMMARY_JSON<br/>build-cmake/raft_fuzz_artifacts/*.json"]
    FILE --> INSPECT["raft_inspector.html<br/>KPIs · ratios · runs · replay cmd"]
    SUM --> INSPECT
```

## Build & delivery variants

Both drivers build the identical three engine sources and the identical test binary with the strict C23 warning set — the `Makefile` as primary (`build/libraft.a` plus `build/test_raft`, with `test`/`test-unit`/`test-full` as aliases for the one suite binary) and `CMakeLists.txt` as secondary (CTest `raft_protocol_tests` for the plain suite, `raft_smoke`/`raft_nightly_fuzz`/`raft_replay_seed` for the env-preset sweeps above) — and the Makefile additionally builds never-mixed diagnostic variants (`make san` ASan/UBSan, `make vg` for Valgrind/`leaks`, `make perf-bin` for perf) under per-variant object dirs and runs `make stress-san` over the sim suite, per [Test Cases & Verification](07-test-cases-and-verification.md) section 1 and docs/08.

## Limits

The limits of every feature above — caller-owned election-timeout randomization and the split-vote livelock it prevents, the absent wire format/transport/storage backend, membership tracked via config snapshots rather than entry payloads (and the InstallSnapshot gap that creates), no linearizable reads, single-threaded-per-node use, whole-buffer snapshot sending, the persist-rollback caveat, and the harness's own batch-synchronous transport — are catalogued with rationale and fix directions in [Known Issues & Limitations](10-known-issues.md), which is authoritative where this inventory and that page disagree.
