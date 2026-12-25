#ifndef RAFT_C23_RAFT_H
#define RAFT_C23_RAFT_H

/**
 * @file raft.h
 * @brief Public contract of the raft C23 consensus engine.
 *
 * This header is the only interface between a caller (transport, storage,
 * state machine) and the Raft protocol core in src/raft_core.c,
 * src/raft_log.c and src/raft_membership.c. Everything the paper leaves
 * unspecified — wire serialization, network I/O, fsync scheduling — is
 * delegated to the caller-supplied raft_env_t callback table, so this
 * header deliberately contains no sockets, no file formats and no locking.
 * See docs/00-architecture.md for the component mapping against Ongaro &
 * Ousterhout, "In Search of an Understandable Consensus Algorithm".
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Identity of a cluster member. 0 is reserved for "none". */
typedef uint64_t raft_node_id_t;

/** @brief Monotonically increasing term number (paper Figure 2). */
typedef uint64_t raft_term_t;

/** @brief Monotonically increasing log index; 0 is the imaginary entry before the log. */
typedef uint64_t raft_index_t;

/**
 * @brief Server role (paper Figure 2).
 *
 * Exactly one role is active at a time; transitions happen only inside
 * raft_tick() and the RPC handlers in src/raft_core.c.
 */
typedef enum : uint8_t {
    RAFT_ROLE_FOLLOWER = 0, /**< Passive server; obeys the current leader. */
    RAFT_ROLE_CANDIDATE,    /**< Campaigning for election in currentTerm. */
    RAFT_ROLE_LEADER        /**< Handles all client requests; replicates the log. */
} raft_role_t;

/**
 * @brief Kind of a replicated log entry.
 *
 * COMMAND entries carry opaque state-machine payloads. CONFIG_JOINT is the
 * C_old,new entry of joint consensus (paper section 6) and CONFIG_FINAL is
 * the C_new entry appended once C_old,new is committed. How voter IDs are
 * encoded inside config entry payloads is the caller's codec choice (see
 * docs/09-known-issues.md); this engine tracks membership through explicit
 * raft_cluster_config_t snapshots instead of decoding entry bytes.
 */
typedef enum : uint8_t {
    RAFT_ENTRY_COMMAND = 0,       /**< Opaque client command for the state machine. */
    RAFT_ENTRY_CONFIG_JOINT,      /**< C_old,new: joint-consensus configuration entry. */
    RAFT_ENTRY_CONFIG_FINAL       /**< C_new: final configuration entry after joint commit. */
} raft_entry_type_t;

/**
 * @brief Status returned by every fallible engine entry point.
 *
 * Errors are values: handlers never abort on peer input, and a non-OK
 * status always means the operation did not complete (the caller may retry
 * or destroy and recover the node; see docs/09-known-issues.md for the
 * persist-failure caveat).
 */
typedef enum : int32_t {
    RAFT_OK = 0,                    /**< Success. */
    RAFT_ERR_INVALID_ARG,           /**< Null pointer, zero id, or empty voter set. */
    RAFT_ERR_NOT_LEADER,            /**< Operation requires RAFT_ROLE_LEADER. */
    RAFT_ERR_NO_MEMORY,             /**< Allocation failure; node state unchanged where possible. */
    RAFT_ERR_IO,                    /**< A caller persistence callback reported failure. */
    RAFT_ERR_STALE_TERM,            /**< Reserved for RPCs carrying an outdated term. */
    RAFT_ERR_CONFIG_IN_PROGRESS,    /**< Joint consensus is already active. */
    RAFT_ERR_LOG_COMPACTED,         /**< Index lies at or below the snapshot boundary. */
    RAFT_ERR_CAPACITY               /**< Caller-configured capacity exceeded. */
} raft_status_t;

/**
 * @brief One replicated log entry.
 *
 * `data` is borrowed on input and deep-copied by the log (src/raft_log.c),
 * so callers may reuse their buffer immediately after a successful call.
 * On the leader-to-follower path, entries in an AppendEntries request point
 * into the leader's log and are only valid for the duration of the
 * send_append_entries callback — copy them synchronously (docs/09).
 */
typedef struct {
    raft_term_t term;        /**< Term that created this entry. */
    raft_index_t index;      /**< 1-based position; assigned by the log on append. */
    raft_entry_type_t type;  /**< COMMAND, CONFIG_JOINT or CONFIG_FINAL. */
    const uint8_t *data;     /**< Opaque payload (borrowed in, owned copy in the log). */
    size_t data_len;         /**< Payload length in bytes; 0 means no payload. */
} raft_entry_t;

/**
 * @brief A membership snapshot: the set of voting servers.
 *
 * During joint consensus `next_voters` holds C_new while `voters` still
 * holds C_old, and quorums must be majorities of both sets (paper section
 * 6). Outside joint consensus `next_voters` is NULL and `next_voter_count`
 * is 0.
 */
typedef struct {
    raft_node_id_t *voters;        /**< C_old (or the sole config when not joint). */
    size_t voter_count;            /**< Number of entries in `voters`. */
    raft_node_id_t *next_voters;   /**< C_new; non-null only during joint consensus. */
    size_t next_voter_count;       /**< Number of entries in `next_voter_count`. */
} raft_cluster_config_t;

/**
 * @brief RequestVote RPC arguments (paper Figure 2).
 *
 * The up-to-date restriction (section 5.4.1) compares (last_log_term,
 * last_log_index) lexicographically against the receiver's own log tail.
 */
typedef struct {
    raft_term_t term;              /**< Candidate's currentTerm. */
    raft_node_id_t candidate_id;   /**< Candidate requesting the vote. */
    raft_index_t last_log_index;   /**< Index of candidate's last log entry. */
    raft_term_t last_log_term;     /**< Term of candidate's last log entry. */
} raft_request_vote_req_t;

/** @brief RequestVote RPC results (paper Figure 2). */
typedef struct {
    raft_term_t term;              /**< Receiver's currentTerm. */
    bool vote_granted;             /**< True iff the vote was given and persisted. */
} raft_request_vote_resp_t;

/**
 * @brief AppendEntries RPC arguments (paper Figure 2).
 *
 * `prev_log_index`/`prev_log_term` implement the log matching property
 * (section 5.3): the follower only accepts entries when its log matches the
 * leader's at prev_log_index. `entries` is a borrowed slice of the leader's
 * log, capped by the leader's max_entries_per_rpc flow-control setting.
 */
typedef struct {
    raft_term_t term;                  /**< Leader's currentTerm. */
    raft_node_id_t leader_id;          /**< So follower can redirect clients. */
    raft_index_t prev_log_index;       /**< Index preceding `entries`. */
    raft_term_t prev_log_term;         /**< Term of entry at prev_log_index. */
    const raft_entry_t *entries;       /**< Borrowed replication slice; valid during the callback. */
    size_t entry_count;                /**< Number of entries in the slice. */
    raft_index_t leader_commit;        /**< Leader's commitIndex. */
} raft_append_entries_req_t;

/**
 * @brief AppendEntries RPC results (paper Figure 2).
 *
 * On failure, `conflict_index`/`conflict_term` carry the follower's
 * backtracking hint (first index of the conflicting term) so the leader can
 * converge nextIndex in a few round trips instead of one entry at a time
 * (design decision documented in docs/00-architecture.md).
 */
typedef struct {
    raft_term_t term;              /**< Receiver's currentTerm. */
    bool success;                  /**< True iff prev_log matched and entries were stored durably. */
    raft_index_t conflict_index;   /**< First index to retry from; 0 when unused. */
    raft_term_t conflict_term;     /**< Conflicting term at prev_log_index; 0 when unused. */
} raft_append_entries_resp_t;

/**
 * @brief InstallSnapshot RPC arguments (paper Figure 2, section 7).
 *
 * Snapshot bytes travel in (offset, data) chunks; the final chunk sets
 * `done`. This engine's leader sends a single whole-buffer chunk, but the
 * receiver reassembles arbitrary chunkings, and that generality is tested.
 * The request carries no membership payload: snapshot configuration is
 * restored through recovery (raft_recover_state), not the wire (docs/09).
 */
typedef struct {
    raft_term_t term;                  /**< Leader's currentTerm. */
    raft_node_id_t leader_id;          /**< Leader sending the snapshot. */
    raft_index_t last_included_index;  /**< Last index covered by the snapshot. */
    raft_term_t last_included_term;    /**< Term of last_included_index. */
    uint64_t offset;                   /**< Byte offset of `data` within the snapshot. */
    const uint8_t *data;               /**< Snapshot chunk bytes (borrowed during the callback). */
    size_t data_len;                   /**< Chunk length in bytes. */
    bool done;                         /**< True on the final chunk. */
} raft_install_snapshot_req_t;

/** @brief InstallSnapshot RPC results (paper Figure 2). */
typedef struct {
    raft_term_t term; /**< Receiver's currentTerm. */
} raft_install_snapshot_resp_t;

/**
 * @brief Caller-supplied environment: persistence, application, transport.
 *
 * The engine is a pure protocol state machine; every side effect goes
 * through this table. Contract, in order of importance:
 *
 * 1. Persistence hooks (persist_*) must make their records durable — or at
 *    least stable for the caller's recovery path — before returning
 *    RAFT_OK, because the engine acknowledges RPCs only after every
 *    persist_* call for that RPC has succeeded (paper section 5.1:
 *    currentTerm, votedFor and the log update on stable storage before
 *    responding).
 * 2. Callbacks run synchronously on the caller's thread and must copy any
 *    borrowed buffers before returning. They must not call back into the
 *    same raft_node_t synchronously; queue inbound RPCs/timers instead.
 * 3. Any hook may be NULL, in which case that step is skipped. The engine
 *    is then a pure in-memory state machine, which is how the unit tests
 *    drive it — at the cost of crash durability, which the caller accepted
 *    by leaving the hook NULL.
 * 4. One raft_node_t is single-threaded: serialize all engine calls per
 *    node (actor loop or per-node mutex). Different nodes may run on
 *    different threads freely.
 */
typedef struct raft_env {
    void *ctx; /**< Opaque caller context passed as first argument to every hook. */

    /* Persistence hooks (must be durable before returning RAFT_OK) */

    /** @brief Persist currentTerm/votedFor. `has_vote` false means voted_for is ignored (0). */
    [[nodiscard]] raft_status_t (*persist_hard_state)(
        void *ctx, raft_term_t term, bool has_vote, raft_node_id_t voted_for);
    /** @brief Persist a contiguous run of newly appended log entries, in index order. */
    [[nodiscard]] raft_status_t (*persist_append_entries)(
        void *ctx, const raft_entry_t *entries, size_t count);
    /** @brief Discard persisted entries from `first_discarded_index` onward. */
    [[nodiscard]] raft_status_t (*persist_truncate_from)(
        void *ctx, raft_index_t first_discarded_index);
    /**
     * @brief Persist a completed snapshot replacing the log prefix.
     *
     * `config` carries the membership as of the snapshot when the caller
     * compacts locally (raft_compact_log); it is NULL on the inbound
     * InstallSnapshot path because the RPC has no config payload (docs/09).
     */
    [[nodiscard]] raft_status_t (*persist_snapshot)(
        void *ctx, raft_index_t last_included_index, raft_term_t last_included_term,
        const uint8_t *data, size_t data_len, const raft_cluster_config_t *config);

    /* State machine application */

    /** @brief Apply one committed entry. Called in index order, each index exactly once. */
    [[nodiscard]] raft_status_t (*apply_entry)(
        void *ctx, const raft_entry_t *entry);
    /** @brief Replace state-machine state with a received snapshot. */
    [[nodiscard]] raft_status_t (*restore_snapshot)(
        void *ctx, raft_index_t last_included_index, raft_term_t last_included_term,
        const uint8_t *data, size_t data_len);

    /* Outbound RPC hooks */

    /** @brief Queue/send a RequestVote to `peer`. May be NULL when running single-node. */
    [[nodiscard]] raft_status_t (*send_request_vote)(
        void *ctx, raft_node_id_t peer, const raft_request_vote_req_t *req);
    /** @brief Queue/send AppendEntries to `peer`; request buffers are borrowed for the call only. */
    [[nodiscard]] raft_status_t (*send_append_entries)(
        void *ctx, raft_node_id_t peer, const raft_append_entries_req_t *req);
    /** @brief Queue/send InstallSnapshot to `peer`; request buffers are borrowed for the call only. */
    [[nodiscard]] raft_status_t (*send_install_snapshot)(
        void *ctx, raft_node_id_t peer, const raft_install_snapshot_req_t *req);
} raft_env_t;

/**
 * @brief Leader/candidate view of one peer (paper Figure 2 leader state).
 *
 * `match_index` is the highest index known replicated on the peer;
 * `next_index` is the next index the leader will send it. The inflight_*
 * triple records the last AppendEntries actually sent to this peer so a
 * bare success response (which carries no explicit match index) can be
 * translated into match_index = inflight_prev_index + inflight_count
 * without guessing. `sent_snapshot` suppresses duplicate snapshot sends
 * until the follower acknowledges.
 */
typedef struct {
    raft_node_id_t id;               /**< Peer identity. */
    raft_index_t next_index;         /**< Next index to send this peer. */
    raft_index_t match_index;        /**< Highest index known replicated on this peer. */
    bool vote_granted;               /**< Vote received in the current candidacy. */
    bool sent_snapshot;              /**< An InstallSnapshot is outstanding. */
    bool inflight_valid;             /**< An AppendEntries is outstanding. */
    raft_index_t inflight_prev_index;/**< prev_log_index of the outstanding AppendEntries. */
    size_t inflight_count;           /**< Entry count of the outstanding AppendEntries. */
} raft_peer_state_t;

/** @brief Opaque node handle; the definition lives in src/raft_internal.h. */
typedef struct raft_node raft_node_t;

/**
 * @brief Creation parameters for raft_node_create().
 *
 * Zero timeouts/batch sizes select engine defaults (150 ms election
 * timeout, 50 ms heartbeat, 64 entries per RPC). Give each node a distinct
 * election_timeout_ms: this engine applies the configured timeout as-is
 * and leaves per-restart randomization to the caller (see the deviation
 * note in docs/09-known-issues.md), so identical timeouts on synchronously
 * ticked nodes can livelock in split votes.
 */
typedef struct {
    raft_node_id_t id;                       /**< This node's identity; must be non-zero and a voter. */
    raft_env_t env;                          /**< Persistence/application/transport hooks (copied by value). */
    raft_cluster_config_t initial_config;    /**< Bootstrap membership; voter arrays are deep-copied. */
    uint64_t election_timeout_ms;            /**< Follower silence before campaigning; 0 selects the default. */
    uint64_t heartbeat_interval_ms;          /**< Leader AppendEntries period; 0 selects the default. */
    size_t max_entries_per_rpc;              /**< Flow-control batch cap per AppendEntries; 0 selects the default. */
} raft_config_t;

/**
 * @brief Create a follower node from `cfg`.
 *
 * @param cfg Creation parameters; `cfg->id` must be non-zero and
 *            `cfg->initial_config` must name at least one voter.
 * @param out_node Receives the new node on RAFT_OK; owned by the caller and
 *                 released with raft_node_destroy().
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or RAFT_ERR_NO_MEMORY.
 */
[[nodiscard]] raft_status_t raft_node_create(const raft_config_t *cfg, raft_node_t **out_node);

/**
 * @brief Destroy a node, freeing its log, membership and peer state.
 *
 * @param node Node from raft_node_create(), or NULL (no-op).
 */
void raft_node_destroy(raft_node_t *node);

/**
 * @brief Hydrate a freshly created node from durable state after restart.
 *
 * Installs the persisted hard state, snapshot boundary and log suffix
 * without re-persisting anything: recovery replays what storage already
 * holds. commitIndex/lastApplied restart at the snapshot boundary, which
 * is safe because applied entries are covered by the snapshot. Call once,
 * before any raft_tick() or RPC handling.
 *
 * @param node Node to hydrate.
 * @param term Persisted currentTerm.
 * @param has_vote Whether a durable vote exists in `term`.
 * @param voted_for The voted-for candidate when `has_vote` is true.
 * @param snap_index Last log index covered by the persisted snapshot.
 * @param snap_term Term of snap_index.
 * @param snap_config Membership stored with the snapshot, or NULL to keep
 *                    the creation-time initial_config.
 * @param entries Persisted log suffix after the snapshot (may be NULL when 0).
 * @param entry_count Number of entries in `entries`.
 * @return RAFT_OK or an allocation/config error from the log/membership layer.
 */
[[nodiscard]] raft_status_t raft_recover_state(
    raft_node_t *node, raft_term_t term, bool has_vote, raft_node_id_t voted_for,
    raft_index_t snap_index, raft_term_t snap_term, const raft_cluster_config_t *snap_config,
    const raft_entry_t *entries, size_t entry_count);

/**
 * @brief Advance timers by `elapsed_ms` (the engine's only clock).
 *
 * Followers/candidates campaign when election silence reaches
 * election_timeout_ms; leaders broadcast heartbeats when the heartbeat
 * interval elapses. Passing time explicitly keeps the engine
 * deterministic and unit-testable — the caller owns the real clock and
 * should call this from its event loop.
 *
 * @param node Node to tick.
 * @param elapsed_ms Milliseconds since the previous tick.
 * @return RAFT_OK or the first callback error encountered while campaigning/replicating.
 */
[[nodiscard]] raft_status_t raft_tick(raft_node_t *node, uint64_t elapsed_ms);

/**
 * @brief Append a client command and replicate it (leader only).
 *
 * The entry is persisted (persist_append_entries) before replication
 * starts, and replication is broadcast immediately rather than waiting for
 * the next heartbeat. In a single-voter cluster the entry commits and
 * applies synchronously inside this call.
 *
 * @param node Leader node.
 * @param data Command payload, borrowed; deep-copied into the log.
 * @param data_len Payload length; may be 0 with data == NULL.
 * @param out_index Optional receiver for the assigned log index.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG, RAFT_ERR_NOT_LEADER, RAFT_ERR_NO_MEMORY or a persist error.
 */
[[nodiscard]] raft_status_t raft_propose(
    raft_node_t *node, const uint8_t *data, size_t data_len, raft_index_t *out_index);

/**
 * @brief Start joint consensus toward `new_voters` (leader only, paper section 6).
 *
 * Switches the local membership to C_old,new immediately (leaders use the
 * latest config in their log), appends and persists a CONFIG_JOINT entry,
 * and replicates it. Once that entry commits, the leader appends a
 * CONFIG_FINAL entry and switches to C_new alone; see
 * docs/02-protocol-and-rpc.md for the full sequence. The new set must
 * already be able to catch up (single-server changes are the catch-up-safe
 * way to grow); see the paper's section 6 discussion.
 *
 * @param node Leader node.
 * @param new_voters Desired final voter set, borrowed during the call.
 * @param new_voter_count Size of `new_voters`; must be non-zero.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG, RAFT_ERR_NOT_LEADER,
 *         RAFT_ERR_CONFIG_IN_PROGRESS or a persist/allocation error.
 */
[[nodiscard]] raft_status_t raft_change_membership(
    raft_node_t *node, const raft_node_id_t *new_voters, size_t new_voter_count);

/**
 * @brief Compact the local log through an applied index (paper section 7).
 *
 * Persists the caller-built snapshot (with the current membership) first,
 * retains a copy for lagging followers, and only then discards the covered
 * prefix. `compact_through_index` must be at or below lastApplied: entries
 * are applied exactly once, so compacting past application would lose
 * state-machine effects that no snapshot here can reproduce.
 *
 * @param node Node to compact (any role; typically called by the application).
 * @param compact_through_index Highest index the snapshot covers.
 * @param snapshot_data Caller-built snapshot bytes, borrowed during the call.
 * @param snapshot_len Snapshot length; the retained copy is heap-cloned.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG, RAFT_ERR_LOG_COMPACTED or a persist/allocation error.
 */
[[nodiscard]] raft_status_t raft_compact_log(
    raft_node_t *node, raft_index_t compact_through_index,
    const uint8_t *snapshot_data, size_t snapshot_len);

/**
 * @brief Handle an inbound RequestVote RPC.
 *
 * Applies the section 5.4.1 up-to-date restriction before granting, and
 * persists the granted vote before replying true (section 5.1). A higher
 * candidate term demotes this node to follower first.
 *
 * @param node Receiving node.
 * @param req RPC arguments.
 * @param resp Receives the reply; always populated on RAFT_OK.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or a persist error.
 */
[[nodiscard]] raft_status_t raft_handle_request_vote(
    raft_node_t *node, const raft_request_vote_req_t *req, raft_request_vote_resp_t *resp);

/**
 * @brief Handle a RequestVote reply to this node's candidacy.
 *
 * A higher reply term demotes the node to follower. Enough granted votes
 * (joint-aware quorum) promote it to leader, reset every peer's
 * nextIndex/matchIndex (paper Figure 2), and broadcast an initial
 * heartbeat so followers learn the new leader immediately.
 *
 * @param node Candidate node.
 * @param from Voter that sent the reply.
 * @param resp RPC results.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or a send/persist error from the promotion broadcast.
 */
[[nodiscard]] raft_status_t raft_handle_request_vote_response(
    raft_node_t *node, raft_node_id_t from, const raft_request_vote_resp_t *resp);

/**
 * @brief Handle an inbound AppendEntries RPC.
 *
 * Verifies prev_log_index/prev_log_term (log matching, section 5.3),
 * appends/truncates to match the leader, persists before replying success,
 * then advances commitIndex to min(leader_commit, last log index) and
 * applies newly committed entries in order.
 *
 * @param node Receiving node.
 * @param req RPC arguments.
 * @param resp Receives the reply; always populated on RAFT_OK.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or a persist/apply error.
 */
[[nodiscard]] raft_status_t raft_handle_append_entries(
    raft_node_t *node, const raft_append_entries_req_t *req, raft_append_entries_resp_t *resp);

/**
 * @brief Handle an AppendEntries reply as leader.
 *
 * Success converts the in-flight record into matchIndex/nextIndex, advances
 * commitIndex if a quorum now covers a current-term entry (section 5.4.2),
 * and pipelines the next batch when the follower is still behind. Failure
 * applies the conflict hint to nextIndex and retries immediately.
 *
 * @param node Leader node.
 * @param from Follower that sent the reply.
 * @param resp RPC results.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or a downstream callback error.
 */
[[nodiscard]] raft_status_t raft_handle_append_entries_response(
    raft_node_t *node, raft_node_id_t from, const raft_append_entries_resp_t *resp);

/**
 * @brief Handle an inbound InstallSnapshot RPC.
 *
 * Reassembles chunks into the snapshot buffer, and on the final chunk
 * persists the snapshot, compacts the log (retaining suffix entries whose
 * term still matches, section 7), restores the state machine, and raises
 * commitIndex/lastApplied to the snapshot boundary. Stale snapshots at or
 * below the current boundary are acknowledged and ignored.
 *
 * @param node Receiving node.
 * @param req RPC arguments.
 * @param resp Receives the reply term; always populated on RAFT_OK.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG, RAFT_ERR_NO_MEMORY or a persist/restore error.
 */
[[nodiscard]] raft_status_t raft_handle_install_snapshot(
    raft_node_t *node, const raft_install_snapshot_req_t *req, raft_install_snapshot_resp_t *resp);

/**
 * @brief Handle an InstallSnapshot reply as leader.
 *
 * Marks the peer caught up to the snapshot boundary
 * (matchIndex = snap_index, nextIndex = snap_index + 1), clears the
 * outstanding-snapshot flag, and re-evaluates commit advancement: a peer
 * that was blocking a quorum may now unblock it.
 *
 * @param node Leader node.
 * @param from Follower that sent the reply.
 * @param resp RPC results.
 * @return RAFT_OK or RAFT_ERR_INVALID_ARG.
 */
[[nodiscard]] raft_status_t raft_handle_install_snapshot_response(
    raft_node_t *node, raft_node_id_t from, const raft_install_snapshot_resp_t *resp);

/* Observability (NULL-tolerant: a NULL node reads as the zero state). */

/** @brief @return The node's current role, or RAFT_ROLE_FOLLOWER for NULL. */
raft_role_t raft_get_role(const raft_node_t *node);
/** @brief @return The node's currentTerm, or 0 for NULL. */
raft_term_t raft_get_current_term(const raft_node_t *node);
/** @brief @return The node's commitIndex, or 0 for NULL. */
raft_index_t raft_get_commit_index(const raft_node_t *node);
/** @brief @return The known leader id (0 when unknown), or 0 for NULL. */
raft_node_id_t raft_get_leader_id(const raft_node_t *node);

#endif /* RAFT_C23_RAFT_H */
