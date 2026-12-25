# Theory: What Raft Is, Why It's Needed, Log Matching & Leader Completeness

[← Back to README](../README.md)

This document explains what Raft is, why the problem it solves is hard, why strong consistency is worth its cost, and the three ideas everything else hangs off — strong leader, log matching, and election restriction — before the implementation walkthrough (docs/03) shows where each one lives in code. It follows Ongaro & Ousterhout, *In Search of an Understandable Consensus Algorithm* (USENIX ATC '14); section numbers below cite the paper.

## Why was Raft needed? (the simple version)

Imagine a service that must never forget anything and never disagree with itself, even when computers crash. One computer is not enough: if it dies, everything is lost. So we keep copies of the same information on several computers. The catch is keeping those copies in sync. If two computers accept different updates at the same time, nobody knows which copy is true anymore. And if the computer in charge crashes halfway through copying an update, the survivors cannot tell whether that update was safely saved everywhere or only in one place.

Before Raft, the standard answer to this problem was an algorithm called Paxos. Paxos works, but it has a serious bottleneck: almost nobody can really understand it. Its reasoning is tangled, different people implement it in different ways, and many implementations turn out to be subtly wrong. A wrong consensus implementation is dangerous because failure is silent — the system keeps running while quietly losing or scrambling data. Raft was created to remove that bottleneck: same guarantees, but explained as separate, simple rules that an ordinary engineer can follow, implement, and check. The next section defines Raft in technical terms; everything after that explains why each rule exists.

## 1. What Raft is

Raft is a **replicated log consensus algorithm**: a protocol by which a cluster of machines agrees on a single, ordered sequence of commands and applies that sequence to identical state machines, so the cluster behaves like one reliable machine. It was designed (Diego Ongaro's Stanford PhD work, with John Ousterhout) explicitly to be *understandable* — the paper's title is the point. Paxos had been the consensus algorithm of record for two decades, but its proofs are famously opaque and its implementations diverge; Raft's claim is that the same guarantees can be decomposed into mechanisms a competent engineer can reason about, implement, and — critically — get right (the paper reports user-study evidence: Raft outperformed Paxos on understandability measures, and every Raft user-study implementation was correct where most Paxos ones were not).

Three vocabulary points worth fixing before anything else, because the rest of this document (and the code) uses them loosely otherwise:

- **Consensus** in the distributed-systems sense means agreement on a *single value* despite failures. Raft applies it to a *stream* of values: the cluster repeatedly consents to "the next command is X", building the replicated log one slot at a time. Log replication *is* repeated consensus — the log is the sequence of settled values.
- **Replicated state machine (RSM)** is the abstraction Raft implements: deterministic servers, identical inputs, identical outputs. Determinism is load-bearing — if a state machine flips a coin, two replicas fed the same log diverge, and no consensus protocol can save you. (Wall-clock time, randomness and local I/O must be kept outside the state machine or made part of the replicated input.)
- **Leader-based** describes Raft's shape: at any moment one server is designated leader (per term) and funnels all writes through itself. This is the single biggest understandability win over Paxos (section 7 below) and the source of both its strengths and its limits (section 8; real deployments in section 11).

In production, Raft is the coordination core inside systems like etcd (Kubernetes' control plane), Consul, CockroachDB's replication layer, TiKV, and HashiCorp's Vault — durable configuration stores, metadata services, and strongly-consistent databases. This project (`c/raft`) implements the core protocol as a library; the transport and storage around it are the caller's (docs/00 section 7).

## 2. Why consensus is needed at all: the replicated service problem

Why replicate? Because a single server is a single point of failure, and modern services must survive machine crashes, network partitions and rolling restarts while continuing to answer correctly. Copying data to N servers naively does not work, for three distinct reasons that consensus exists to solve:

1. **Agreement.** All replicas must end up with the *same* data. If two servers accept different writes to the same key, the service has silently forked — reads now depend on which replica answers, and the corruption is usually discovered only after damage is done.
2. **Order.** Even with identical writes, applying them in different orders breaks invariants (transfer $A \rightarrow B$ then $B \rightarrow C$ is not the same program as the reverse). Agreement must include sequencing, not just content.
3. **Survival.** When the server holding the latest accepted write crashes, the survivors must still know about it. Any write acknowledged to a client but held by only one machine is a write waiting to be lost — so acknowledgement must wait until a *majority* holds the write. That majority rule is quorum intersection doing duty as a durability guarantee (section 3).

The failure that makes this genuinely hard is not crashes alone; it is crashes *mid-agreement*. A leader can accept a command, replicate it to exactly one follower, reply success, and die — all before the third server hears of it. The survivors now face a question with no locally-checkable answer: was that command committed (acknowledged) or not? Committing it risks applying a command the client was told failed; discarding it risks losing one the client was told succeeded. Every consensus protocol is, at its core, a disciplined way to answer that question identically on every survivor. Raft's answer — committed entries can never be lost because election restriction guarantees they are present on any future leader (section 5) — is simple to state and, unusually for consensus, simple to verify in code.

A replicated service is a set of servers each running the same deterministic state machine, fed the same sequence of commands. If every server applies the same commands in the same order, their states stay identical — that is **state machine replication**. The hard part is agreement: when leaders crash mid-stream, the survivors must (a) never lose a committed command, (b) never apply two different commands at the same index, and (c) eventually make progress once a majority of servers are reachable. Paxos solves this but is famously hard to understand and implement correctly; Raft's contribution is decomposing the same guarantees into separately-motivated mechanisms, each of which maps to a module here.

The five ideas everything in this codebase hangs off:

1. **Strong leader.** At any moment most servers believe there is one leader; all log entries flow from it. Safety (never losing committed entries) then reduces to *election restriction*: only servers whose logs are sufficiently up-to-date may win, so a new leader always holds every committed entry (section 5.4).
2. **Terms as logical clocks.** `currentTerm` increases monotonically; higher terms demote lower-term leaders instantly. Term comparison replaces most split-brain reasoning with a single integer (section 5.1).
3. **Log matching.** Two logs with an entry at the same index and term are identical up to that index, and that entry's prefix is identical too. This one invariant (section 5.3) makes replication a prefix-extension problem: find the common prefix, overwrite the rest.
4. **Commit by quorum + current term.** An entry is committed when a majority stores it — but only entries from the leader's own term count directly; earlier entries commit indirectly beneath them (section 5.4.2). This closes the Figure-8 hole where counting replicas of an old entry can lose it.
5. **Durability before acknowledgement.** `currentTerm`, `votedFor` and the log hit stable storage before any RPC reply that depends on them (section 5.1). Without this, a crash-and-restart server can double-vote or forget accepted entries, and every guarantee above evaporates.

## 3. The failure model Raft assumes

Every guarantee below is scoped by explicit assumptions; knowing them is knowing what Raft does *not* promise:

| Assumption | Meaning |
|---|---|
| Crash-stop failures | Servers crash and may restart with durable state intact; they do not lie, corrupt messages, or act maliciously (Byzantine behavior is out of scope — that is PBFT-family territory) |
| Durable storage survives | What `persist_*` hooks acknowledged is still there after restart; without this, double-voting (paper section 5.1 durability rule) breaks everything |
| Asynchronous network | Messages may be delayed, reordered, duplicated or dropped; no timing bounds are assumed for *safety* (liveness needs eventual delivery — section 6) |
| Deterministic state machines | Identical command sequences produce identical states on every server |
| Majority connectivity for progress | At least ⌊N/2⌋+1 servers are alive and mutually reachable; a minority partition cannot elect a leader and must stop acknowledging writes |

The majority rule deserves emphasis because it is the source of both Raft's fault tolerance and its best-known limitation: a 5-node cluster tolerates 2 crashes, a 3-node cluster tolerates 1, and a 2-node cluster tolerates **0** (losing either node loses the majority, so the survivor must refuse writes). Odd cluster sizes are therefore almost universal in practice.

## 4. Why strong consistency — and what it costs

Raft provides **linearizability** (the paper's "safety" plus sequential consistency of the replicated log): every acknowledged write is visible to every later read, whichever server answers, and writes take effect in a single global order. That is the strongest useful consistency model short of strict serializability, and it is what coordination data demands (leader leases, configuration, shard maps, locks — anything where "slightly stale" means "two primaries").

The costs are real and should be stated plainly:

- **Write latency** is bounded below by a round trip to a majority plus durable fsyncs; a write acknowledged on one machine is a write that can still be lost, so acknowledgement waits for replication.
- **Availability under partition** drops: the minority side must refuse writes rather than diverge (CAP-theorem territory — Raft chooses consistency over availability on the minority side, which is the correct trade for coordination data and the wrong one for, say, a shopping cart).
- **Reads are not free either**: baseline Raft has no safe follower reads (section 8), so read-heavy workloads either funnel reads to the leader, add a read-index/lease protocol, or replicate state outward after commit and accept staleness there.

For the class of systems Raft targets — small, precious, must-never-diverge state — that trade is overwhelmingly favorable: correctness bugs in coordination data (double-booked shards, split leadership, lost configuration) are catastrophic and nearly impossible to debug after the fact, whereas latency and minority unavailability are operational costs you can engineer around.

## 5. Safety properties Raft maintains

```mermaid
flowchart LR
    E["Election restriction<br/>section 5.4.1 — only up-to-date<br/>candidates can win"] --> LC["Leader Completeness<br/>section 5.4 — leaders hold every<br/>committed entry"]
    LM["Log Matching<br/>section 5.3 — same index+term<br/>⇒ same prefix"] --> LC
    LC --> LS["Log Safety<br/>no committed entry<br/>ever overwritten"]
    LS --> SMR["State Machine Safety<br/>same commands, same order<br/>⇒ same state everywhere"]
```

Why Raft is understandable where Paxos is not: each property is enforced by a *local rule a reviewer can check*, not by a global invariant over interleavings. Election restriction is a lexicographic comparison at vote time. Log matching is an equality check on (index, term) at AppendEntries time. Leader Completeness is then a theorem, not a mechanism — it *follows* from the two rules. This codebase mirrors that structure: two small predicates (`up_to_date` in `raft_handle_request_vote`, the prev-log check in `raft_handle_append_entries`) carry almost all of the safety weight.

## 6. Liveness assumptions

Raft guarantees safety unconditionally (even under arbitrary partitions); progress needs eventual synchrony: a majority reachable, messages eventually delivered, and election timeouts that don't collide forever. The paper's prescription (section 5.2) is randomized election timeouts (150–300 ms recommended) re-randomized per election, so split votes resolve probabilistically. This engine leaves randomization to the caller (section 5.4.1 applies the configured timeout verbatim; see docs/10) — a deliberate testability trade: deterministic timeouts make the simulation suite reproducible, at the cost of the caller owning the jitter.

```mermaid
sequenceDiagram
    participant F as Follower (silence ≥ timeout)
    participant C as Candidate (term+1, self-vote persisted)
    participant P as Peers
    F->>C: start_election()
    C->>P: RequestVote(lastLogIndex, lastLogTerm)
    P-->>C: voteGranted (only if candidate log ≥ voter's, section 5.4.1)
    Note over C: majority of C_old (and C_new if joint)
    C->>P: AppendEntries heartbeat (assert leadership)
```

## 7. Benefits and advantages: why Raft won adoption

Raft's advantages are best stated against the alternatives it displaced or complements:

- **Understandability as a correctness feature.** The paper's user study is the empirical core of the Raft pitch: participants with distributed-systems experience implemented Raft correctly at much higher rates than Paxos, and rated Raft easier to understand. This is not aesthetics — consensus bugs are catastrophic and silent (a violated safety property corrupts data without crashing anything), so an algorithm more engineers can implement *and review* directly reduces production risk. Every mechanism here (section 5's two local predicates) can be audited by reading one handler.
- **Strong leader simplifies everything downstream.** Because one leader orders all writes, there are no competing proposers, no duelling ballots, and no "which value won?" archaeology. Followers are simple: accept the leader's log or reject with a hint. Membership changes (section 6 joint consensus), log compaction (section 7 snapshots) and linearizable client semantics all build on that single ordering authority instead of re-deriving agreement per operation.
- **Modular decomposition.** Election, replication, safety and membership are separable concerns with separable proofs (section 5's diagram). A bug or an optimization touches one mechanism, not the whole protocol — contrast Paxos variants where a change to the acceptor logic reverberates through the safety argument. This codebase mirrors the decomposition literally: one module per concern (docs/00).
- **Operational maturity.** Raft's smaller design space produced a convergent implementation culture: the paper's Figure 2 is treated as a reference implementation, so etcd/Consul/CockroachDB-class systems share battle-tested idioms (pre-vote extensions, learner/observing nodes, snapshot catch-up) that transfer between deployments. Deterministic simulation testing — the style of `tests/test_raft.c` here — is itself a Raft-era practice: because timeouts and delivery are the only nondeterminism, seeded fault loops can replay failures exactly.
- **Predictable performance envelope.** One write path (leader → majority) means throughput and latency are easy to reason about and capacity-plan: batching appends and pipelining followers move the needle, and the bottleneck is understood (leader NIC/fsync), not emergent from proposer contention.

Versus the main alternatives: **Paxos** matches Raft's guarantees with a leaderless acceptor core — more flexible for geo-replication and multi-leader topologies, at the cost of the understandability that made Raft widespread. **Primary-backup replication** (one primary, async secondaries) is simpler still but loses acknowledged writes on failover — precisely the section 2 mid-agreement crash Raft exists to prevent. **CRDTs / eventual consistency** sidestep ordering entirely for commutative data, at the cost of invariants Raft gives for free (unique leader election, monotonic configuration). **Byzantine protocols (PBFT family)** tolerate lying nodes at 3f+1 replicas and much higher complexity — unnecessary when the failure model is crash-stop (section 3).

## 8. Trade-offs and limits (stated plainly)

- **Leader bottleneck and single write path.** All writes funnel through one node; a hot leader or a slow follower (head-of-line `nextIndex` backtracking) caps cluster throughput. Mitigations are operational (batching, pipelining — both in this engine) rather than structural.
- **Minority unavailability.** Below a majority, the cluster must refuse writes (section 4). Deployments that cannot tolerate that (multi-region active-active writes) need a different model, not a Raft tuning knob.
- **No built-in linearizable reads.** Serving reads from followers requires an added protocol (read-index heartbeats or leases, paper section 8); naive follower reads are unsafe. This engine's getters are observability only (docs/10).
- **Log growth without compaction.** Unbounded logs grow memory/disk and slow elections (term/index bookkeeping is O(1), but catch-up is not); section 7 snapshots are mandatory operational hygiene, not an optimization.
- **Configuration is the subtle part.** Joint consensus removes the single-server membership-change hazards, but membership bugs are still the most common Raft footgun in production (adding servers that cannot catch up, shrinking below quorum). The paper's single-server-change discipline (section 6) is the safe default — encoded here as the joint mechanism in `src/raft_membership.c`.

## 9. Pseudocode anchors for this implementation

The paper's Figures 2–3 are the literal specification of `src/raft_core.c`:

| Paper artifact | Code location |
|---|---|
| Figure 2, persistent state | `current_term`, `has_vote`/`voted_for`, `log` in `raft_node_t` |
| Figure 2, volatile state | `commit_index`, `last_applied` |
| Figure 2, leader state | per-peer `next_index`/`match_index` in `raft_peer_state_t` |
| Figure 2, RequestVote/AppendEntries/InstallSnapshot rules | the three `raft_handle_*` inbound handlers |
| Figure 3, RPC receiver rules | term checks + prev-log matching in `raft_handle_append_entries` |
| section 5.4.2 commit rule (current-term only) | `advance_commit_index()` term gate |
| section 6 joint consensus | `raft_change_membership()` + dual-quorum membership helpers + CONFIG_FINAL finalization |
| section 7 InstallSnapshot receiver rules | `raft_handle_install_snapshot()` (suffix retention included) |

## 10. What Raft does not provide

Baseline Raft (and this engine) has no linearizable reads: a follower cannot answer reads safely without a read-index/lease protocol (section 8 of the paper sketches one), and a leader must not serve reads until it has committed an entry in its term. Client interaction (redirects via `leader_id`, exactly-once client semantics) is likewise the caller's layer. These omissions are scope decisions, recorded in docs/10-known-issues.md rather than papered over.

## 11. Real-world deployments

Raft won adoption precisely where the state being replicated is small, precious, and must never diverge — cluster metadata and coordination data, not bulk user payloads. The pattern repeats across systems: embed a Raft quorum, replicate an ordered log of *decisions*, apply them to a deterministic state machine.

| System | Raft component | What the log decides | Why Raft fits |
|---|---|---|---|
| etcd (Kubernetes control plane) | 3/5-node etcd cluster | Keys/values: pod specs, deployments, leader leases, configuration | One strongly-consistent store every control-plane component trusts; linearizable reads/writes are a hard requirement |
| HashiCorp Consul | Raft-backed Raft store (gossip service discovery on top) | Service registrations, health checks, ACL tokens, prepared queries | Single source of truth for membership; elections and lease timing need total order |
| CockroachDB | Per-range Raft groups (Multi-Raft) | Key-range writes with per-range leaders | Strong consistency per range without a central coordinator; ranges scale independently |
| TiKV / FoundationDB-class stores | Raft per region/group | Region leadership, KV mutations, split/merge decisions | Raft is the replication substrate; having one for metadata and one for data proved simpler than two systems |
| Apache Kafka (KRaft) | Controller quorum (KIP-500, see below) | Topics, partitions, ISRs, broker registration, ACLs/config changes | See the dedicated analysis under this table |
| HashiCorp Vault / Nomad, RethinkDB, Panzura-class file systems | Embedded Raft quorums | Seal/unseal state, job placements, file metadata | Small clusters that need durable leader election + consistent config with no external coordinator |

Two recurring lessons from these deployments map directly onto this codebase's design choices. First, *membership is the hard part in production*: etcd/Consul/Kafka all needed learner/non-voting states and joint-consensus-style config changes before growth was safe, which is why section 6 joint consensus is a first-class module here rather than an afterthought. Second, *snapshots are operational necessities, not optimizations*: every long-lived Raft store compacts and ships InstallSnapshot-style catch-up (docs/03 section 3), because a fresh or long-partitioned replica whose needed entries were compacted away can only rejoin via a snapshot.

### 11.1 Why Kafka replaced ZooKeeper with KRaft (its own Raft quorum)

From Kafka 3.3 (early access) and production-ready in 3.5, Apache Kafka 4.0 (2025) *removed* ZooKeeper entirely: cluster metadata is now managed by controller nodes running a Raft-based **metadata quorum** (KRaft, from KIP-500). The paper this project implements is cited by name in KIP-500's own references.

**How it worked before.** Kafka stored topics, partitions, ISR (in-sync replica) sets and broker registrations as znodes in an external ZooKeeper ensemble, and elected one broker as controller via a ZooKeeper ephemeral node. The controller pushed state changes to brokers (e.g. `LeaderAndIsrRequest`), and brokers learned of changes through one-shot ZooKeeper watches.

**Why that broke down — the KIP-500 motivation, in three parts:**

1. **Divergent, stale metadata.** Metadata changes were treated as isolated writes, not an ordered stream. The controller pushed notifications and gave up after retries; brokers could miss changes and diverge silently. Worse, ZooKeeper (the store of record) and the controller's in-memory state routinely disagreed for seconds because watches are one-shot and notification-only — by the time the controller re-read a znode and re-armed a watch, the value could have changed again, and in the worst cases only a controller restart reconciled it.
2. **Scalability ceilings.** One-shot-watch fan-out and full-state reloads on controller failover do not scale to hundreds of thousands or millions of partitions: a new controller had to reload all of ZooKeeper, and every broker had to re-read full metadata instead of incremental deltas. ZooKeeper's own limits (watch counts, znode sizes, notification storms) became Kafka's limits.
3. **Two systems to run.** ZooKeeper is a separate Java service with its own config syntax, tuning and security model (e.g. SASL had to be configured in both systems or the "external" one stayed unauthenticated). Day-one deployment meant learning and operating two distributed systems, and a single-node/dev mode was impossible.

**How KRaft works.** Three (or five) controller nodes — brokers or dedicated processes, often colocated — form a Raft quorum managing a metadata log: every topic creation, partition-leader change, ISR update, broker registration and ACL/config change is a log entry. One controller is the Raft leader (the active controller); the others are hot standbys that already hold committed state, so failover needs no reload. Brokers don't get pushed notifications: each broker pulls deltas via `MetadataFetch` requests carrying its last-seen offset (exactly Raft's follower catch-up pattern), persists them locally, and heartbeats through the same RPC. A broker too far behind — or with no cached metadata — receives a full metadata *snapshot* image instead of the delta tail, the same InstallSnapshot story as docs/03 section 3. Brokers that cannot reach the active controller are fenced/removed from cluster metadata, closing the old hole where a broker partitioned from the controller (but not from ZooKeeper) kept serving stale leadership.

| Dimension | ZooKeeper era | KRaft (embedded Raft quorum) |
|---|---|---|
| Metadata representation | Znodes mutated in place; watches signal "changed", not the new state | Append-only metadata log: every change is an ordered, replayable entry; brokers consume deltas by offset |
| Controller failover | New controller reloads full ZooKeeper state (seconds–minutes at large scale) | Standby controllers already replicated committed entries; failover is just a Raft election |
| Consistency of broker views | Push notifications could be missed/retried-then-dropped; controller vs. ZooKeeper divergence | Pull-based: every broker applies the same committed prefix in the same order (log matching, section 5 above) |
| Scalability | Watch fan-out, znode and reload costs cap partition counts | Incremental fetch + snapshots scale to millions of partitions; startup reads only the delta since its persisted offset |
| Operations | Two systems: separate config, tuning, security, upgrades | One system: unified config/security model, single-node mode possible, no external ensemble to monitor |
| Membership safety | Brokers could serve traffic while partitioned from the controller | Membership is in the metadata log itself; unfetchable brokers are fenced out automatically |

**Trade-offs Kafka accepted.** The metadata quorum is another quorum to size correctly (3 controllers tolerate 1 failure, 5 tolerate 2 — section 3's majority rule, unchanged), metadata writes now pay Raft replication latency (irrelevant at metadata rates, unlike data-plane traffic), and migration required a bridge release plus rolling-upgrade dance because every broker, tool and client that touched ZooKeeper had to move to controller APIs. KIP-500 explicitly rejected the alternative of making the metadata layer pluggable (etcd/Consul/etc.): it would not have delivered log-structured metadata, would have forced least-common-denominator APIs, and multiplied the test matrix. Embedding Raft — the algorithm whose pitch is "understandable enough that the Kafka team could own it" — was the deliberate choice.
