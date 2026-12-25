# Known Issues & Limitations

[← Back to README](../README.md)

Documented stances and sharp edges. Items marked *(inherited design)* come from the protocol-engine scope decisions in docs/00 section 7; items marked *(deviation)* differ from a naive reading of the paper and say why. Nothing here is a silent bug — if you find one, it belongs on this list until fixed.

## 1. Caller-owned concerns (by design)

- **Election timeout randomization is the caller's job** *(deviation)*. The paper (section 5.2) prescribes randomized 150–300 ms timeouts, re-randomized per election. This engine applies `election_timeout_ms` verbatim and owns no RNG/clock, so identical timeouts on nodes ticked synchronously can livelock in split votes (the sim suite demonstrates the split and its resolution under staggered timeouts). Production callers must supply distinct, jittered timeouts. Fix direction: a caller-side jitter helper (docs/09 good first tasks), never internal randomness — determinism is a feature here.
- **No wire format, transport, retries or storage backend** *(inherited design)*. Serialization, framing, connection management, fsync scheduling and WAL/snapshot file layout all live behind `raft_env_t`. If your deployment needs a reference transport, it belongs in a caller/example program, not the library.
- **Membership is tracked via config snapshots, not entry decoding** *(inherited design, with a consequence)*. `RAFT_ENTRY_CONFIG_JOINT`/`CONFIG_FINAL` entries carry no voter payload in this engine; membership moves through `raft_cluster_config_t` at create/recover/compact/finalize. Consequence: the InstallSnapshot RPC carries no membership (paper Figure 2 agrees — the snapshot *contents* are the caller's state machine encoding), so a follower restored from a snapshot whose config changed while it was partitioned keeps its pre-partition config until recovery supplies `snap_config` or a later config entry arrives. Local compaction does persist the current membership with the snapshot (`persist_snapshot` config argument), so the recovery path is fully supported — the caller must use it.
- **Persist failures roll back in-memory state** *(hardened)*. If a `persist_*` hook returns an error mid-operation, the engine undoes the volatile mutation it just made: hard state (term/vote) commits only after a successful persist, `raft_propose` drops the just-appended entry, the AppendEntries merge restores the pre-merge tail from a deep-copied undo snapshot, and joint-membership entry+config roll back together. The one case rollback cannot fully cover is a persist that fails *after* partially writing (truncate persisted but append failed): memory returns to the pre-merge tail while storage holds the truncation — still safe, because the leader re-replicates and the follower re-truncates/re-appends on retry; a hard crash in that window recovers from storage via `raft_recover_state()` as before. Hooks should still be effectively infallible (retry internally) wherever possible.
- **Empty snapshot payloads must clear stored length** *(caller duty)*. A standalone empty InstallSnapshot (`data_len==0`, `done=true`) persists/restores with length 0. Callers whose `persist_snapshot` hook only writes when `data_len>0` must still clear any previously stored snapshot length, or a stale non-empty snapshot survives an empty install (pinned by scenario 18).
- **No linearizable reads** *(inherited design)*. No read-index, lease reads, or leader-read fast path. Clients read from the state machine they own; followers must not serve reads as if committed. `raft_get_leader_id()` supports redirect-based clients.
- **Single-threaded per node** *(inherited design)*. Serialize calls per `raft_node_t` (actor loop or mutex). Concurrent calls on one node are UB by contract; different nodes may run in parallel freely.
- **Leader sends snapshots as one whole-buffer chunk** *(inherited design)*. Chunked sending is a flow-control concern the caller could add behind `send_install_snapshot`; the receiver already reassembles arbitrary chunkings, and `max_entries_per_rpc` bounds AppendEntries batches only.

## 2. Engine behaviors worth knowing (correct, but surprising)

- **AppendEntries probing before the snapshot boundary is accepted.** A follower whose `prev_log_index < snap_index` replies success (with commit propagation) instead of a conflict hint; the leader's snapshot-response path then resumes it at boundary+1. This avoids a permanent wedge when a follower compacted past the leader's probe point — it is a deliberate deviation from the plain Figure-3 reading, chosen because rejection would livelock `nextIndex` below the boundary.
- **A stale leader mid-partition keeps its role** until it hears a higher term (standard Raft): its proposals append locally and simply never commit. This is safety-correct; callers needing fast step-down must layer failure detection over `raft_tick` heartbeats.
- **`commitIndex` on recovery restarts at the snapshot boundary** even if durable state "knows" more was committed pre-crash. Volatile state is volatile (section 5.1): re-commit happens under the next leader, and section 5.4.2 protects correctness throughout.

## 3. Testing limitations

- **The sim transport is batch-synchronous**, not a network: no reordering within a batch beyond FIFO, no partial delivery mid-batch, no real clocks. It proves protocol convergence under partitions/loss switches, not behavior under adversarial timing.
- **Divergent-log states are forged via `raft_recover_state()`** because the public API intentionally has no log-mutation hook (see `tests/test_raft.c` header). A future fuzz/corruption harness (workspace section 9.4 stress tier) would extend `stress_san.sh` rather than the public API.
- **`make test`, `test-unit` and `test-full` run the same binary**: the suite is one program by design (unit checks + sims), so the three targets are aliases documenting intent rather than separate binaries.

## 4. Platform notes

- **LeakSanitizer is Linux-only.** On macOS, `make stress-san` runs ASan/UBSan with leak detection off; audit leaks via `leaks --atExit -- build/test_raft_vg` (docs/08).
- **C23 is required** (`-std=c23`): `nullptr`, `[[nodiscard]]` on function pointers, fixed-underlying-type enums. Older toolchains will (correctly) refuse to build — use a current gcc/clang.
- **Windows**: build via MSYS2-MinGW64 (Makefile) or CMake with a C23-capable compiler; the library is static, so no DLL export concerns.
