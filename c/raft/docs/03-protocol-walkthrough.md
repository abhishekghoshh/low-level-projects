# Protocol Walkthrough: Election, Replication, Snapshots, Membership

[← Back to README](../README.md)

The four protocol flows as implemented, in execution order. Theory lives in docs/01; signatures in docs/04. Paper section references are to Ongaro & Ousterhout.

## 1. Leader election (section 5.2, section 5.4.1)

```mermaid
sequenceDiagram
    participant N as Node (follower/candidate)
    participant E as raft_env_t hooks
    participant P as Peers
    Note over N: raft_tick — silence ≥ election_timeout_ms
    N->>N: start_election: term++, role=Candidate, self-vote
    N->>E: persist_hard_state(term, true, self) — before any RPC
    alt single-voter config
        N->>N: quorum(self) → Leader + immediate heartbeat broadcast
    else
        N->>P: send_request_vote × peers
        P-->>N: raft_handle_request_vote_response(granted)
        Note over N: joint-aware majority? has_quorum(vote_pred)
        N->>N: role=Leader; nextIndex=last+1, matchIndex=0 ∀ peers
        N->>P: heartbeat broadcast (assert leadership now)
    end
```

Details that matter:

- **Vote persistence precedes solicitation** (section 5.1): the self-vote is durable before the first RequestVote leaves, so a crash-restart in the same term cannot double-vote.
- **Granting side** (`raft_handle_request_vote`): a higher candidate term demotes first; then the vote requires (i) this node hasn't voted this term (or already voted for this candidate), (ii) the section 5.4.1 up-to-date test — candidate `(last_log_term, last_log_index)` lexicographically ≥ ours — and (iii) this node is itself a voter. The grant is persisted before `vote_granted` is set in the reply, and granting resets the election timer.
- **Split votes** are the expected failure mode: simultaneous candidacies split the vote, nobody reaches a majority, timers expire again — with distinct per-node timeouts the retry is staggered and resolves. Identical timeouts ticked synchronously can livelock; randomization is the caller's duty (docs/10), and the sim suite demonstrates both the split and the resolution.
- **Higher terms demote instantly**, everywhere: any RPC or reply carrying `term > currentTerm` triggers `become_follower()` (vote cleared + persisted).

## 2. Log replication (section 5.3, section 5.4.2)

```mermaid
flowchart TD
    A["raft_propose (leader)<br/>append + persist_append_entries"] --> B["broadcast_replication<br/>per-peer AppendEntries slice<br/>(≤ max_entries_per_rpc)"]
    B --> C["follower: term gate +<br/>prev_log matching (section 5.3)"]
    C -->|mismatch| D["reply success=false<br/>+ conflict hint"]
    D --> E["leader: nextIndex = conflict_index<br/>retry immediately"]
    E --> B
    C -->|match| F["merge: keep matching prefix,<br/>truncate conflict suffix,<br/>append + persist"]
    F --> G["reply success=true"]
    G --> H["leader: matchIndex = inflight_prev + inflight_count<br/>nextIndex = matchIndex+1"]
    H --> I{"quorum holds candidate<br/>AND candidate term == currentTerm?"}
    I -->|yes| J["commitIndex = candidate<br/>apply in order (exactly once)"]
    I -->|no| K["wait for more acks / heartbeat"]
    J --> L["heartbeat carries new leader_commit<br/>followers advance + apply"]
```

Key mechanics:

- **Immediate broadcast on propose**, not heartbeat-paced: client latency doesn't wait for the next heartbeat tick. (Heartbeat-paced retries still occur via `raft_tick`.)
- **In-flight record**: before invoking `send_append_entries`, the leader stores `(prev_log_index, entry_count)` on the peer. The success reply translates to `matchIndex = prev + count` — exact, non-regressing, clamped to the log tail. Without this, a success arriving after further appends would undershoot and commit would stall (the classic naive-implementation bug; see docs/10).
- **Pipelining**: when a success leaves the follower still behind (`nextIndex ≤ last`), the leader sends the next batch immediately instead of waiting for the heartbeat.
- **Conflict hints**: a mismatch reply carries `conflict_term` (the term at the follower's `prev_log_index`) and `conflict_index` (the first index of that term locally, or `lastIndex+1` when the follower's log is simply short). The leader jumps `nextIndex` straight to the hint — converging in O(terms) round trips rather than O(entries).
- **Commit rule (section 5.4.2)**: `advance_commit_index()` recomputes the quorum-held candidate (joint-aware minimum under joint consensus) and moves `commitIndex` only if that index's term equals the leader's current term. Prior-term entries commit indirectly underneath. Single-voter leaders commit synchronously inside `raft_propose`.
- **Follower commit**: `commitIndex = min(leader_commit, lastIndex)`, then `apply_committed()` drains in order; `lastApplied` advances only after `apply_entry` succeeds.

## 3. Log compaction & InstallSnapshot (section 7)

```mermaid
sequenceDiagram
    participant App as Caller
    participant L as Leader
    participant F as Lagging follower
    App->>L: raft_compact_log(through=lastApplied)
    L->>App: persist_snapshot(boundary, term, bytes, config) — durable first
    L->>L: retain snap_buf copy; raft_log_compact() drops prefix
    Note over L: nextIndex(peer) ≤ snap_index on next replication
    L->>F: InstallSnapshot(lastIncludedIndex/Term, offset=0, done)
    F->>F: reassemble chunks → persist_snapshot → compact log (keep matching suffix)
    F->>F: commitIndex/lastApplied := boundary; restore_snapshot()
    F-->>L: term reply
    L->>L: matchIndex=boundary, nextIndex=boundary+1, re-eval commit
    L->>F: AppendEntries for remaining suffix
```

Local compaction (`raft_compact_log`) refuses indices past `lastApplied` (unapplied entries have no snapshot representation yet) and indices already discarded (`RAFT_ERR_LOG_COMPACTED`). It persists first, retains the bytes for onward serving, then drops the prefix — in that order, so a crash between steps replays from durable state.

Inbound snapshots reassemble by `(offset, data_len)`; `offset == 0` resets the buffer. On the `done` chunk: persist → compact (a suffix whose term still matches the boundary survives, per section 7) → raise `commitIndex`/`lastApplied` → `restore_snapshot`. Snapshots at or below the current boundary are stale: acknowledged, ignored. The leader sends one whole-buffer chunk; receivers handle arbitrary chunkings (the unit suite feeds multi-chunk streams).

One deliberate overlap tolerance: AppendEntries probing *before* the follower's snapshot boundary (`prev_log_index < snap_index`) is accepted with commit propagation instead of a conflict loop — the entries overlap state already in the snapshot, and rejecting would wedge `nextIndex` below the boundary forever. The leader-side snapshot response handler treats the peer as caught up to the boundary and resumes from there.

## 4. Joint consensus membership change (section 6)

```mermaid
sequenceDiagram
    participant L as Leader
    participant M as Membership (leader)
    participant F as Followers
    L->>L: raft_change_membership(new_voters)
    L->>M: switch to C_old,new immediately (dual quorums now govern)
    L->>L: append + persist CONFIG_JOINT entry; pending_config_index := idx
    L->>F: replicate C_old,new
    Note over L,F: commit requires majority of C_old AND of C_new
    L->>L: advance_commit_index sees CONFIG_JOINT committed
    L->>L: append + persist CONFIG_FINAL; switch membership to C_new alone
    L->>F: replicate C_new
    Note over F: followers switch when CONFIG_FINAL commits/applies locally
```

- The leader uses the newest config in its log immediately (section 6 rule): joint takes effect locally at append time, before commit — which is safe because dual majorities are strictly conservative.
- A second change while joint returns `RAFT_ERR_CONFIG_IN_PROGRESS`.
- New voters participate via normal catch-up: a fresh node's `nextIndex` backtracks (or snapshot-installs) until it holds the joint entry; only then can it contribute to the C_new majority — the paper's reason single-server changes are the safe growth pattern (section 6).
- Followers adopt C_old,new when they receive the CONFIG_JOINT entry (membership is tracked via config snapshots, not entry-byte decoding — docs/10) and C_new when CONFIG_FINAL applies.
- Elections under joint consensus also need dual majorities (`raft_membership_has_quorum` with `vote_pred`), so a transition in flight cannot strand the cluster in either config.

## 5. Recovery flow

`raft_recover_state()` hydrates persistent state without re-persisting: term/vote, snapshot boundary + snapshot config (if given), and the log suffix entries in order. `commitIndex`/`lastApplied` restart at the snapshot boundary — correct because everything ≤ boundary is inside the snapshot, and everything above must re-earn commit under the next leader (section 5.4.2 protects this). The node comes up a follower with a zeroed election timer; call it exactly once after `raft_node_create()`, before any tick or RPC.
