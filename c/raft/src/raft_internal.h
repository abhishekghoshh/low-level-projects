#ifndef RAFT_C23_INTERNAL_H
#define RAFT_C23_INTERNAL_H

/**
 * @file raft_internal.h
 * @brief Private state shared by raft_core.c, raft_log.c and raft_membership.c.
 *
 * This header is intentionally not installed: raft_node_t stays opaque to
 * callers (include/raft/raft.h) while the three implementation files share
 * one definition. The split mirrors the paper's own layering — durable log
 * (raft_log.c), quorum arithmetic (raft_membership.c), protocol state
 * machine (raft_core.c) — and each function here is documented at its
 * definition in the owning .c file.
 */

#include "raft/raft.h"

#include <stdbool.h>
#include <stddef.h>

/**
 * @brief In-memory replicated log with a compacted prefix.
 *
 * Indices are absolute Raft log indices, never array offsets: items[0]
 * lives at base_index (= snap_index + 1), and indices at or below
 * snap_index have been discarded into a snapshot whose last term is
 * snap_term. Payloads are owned (deep-copied on append, freed on
 * truncate/compact/destroy); durability is the caller's persist_* hooks,
 * invoked by raft_core.c around every mutation here.
 */
typedef struct {
    raft_entry_t *items;      /**< Owned entry copies for indices base_index..last. */
    size_t count;             /**< Number of entries currently held in `items`. */
    size_t capacity;          /**< Allocated slots in `items`. */
    raft_index_t base_index;  /**< Index of items[0]; always snap_index + 1. */
    raft_term_t snap_term;    /**< Term of the entry at snap_index (0 when snap_index is 0). */
    raft_index_t snap_index;  /**< Last index discarded into a snapshot. */
} raft_log_t;

/**
 * @brief Active membership: C_old plus, during joint consensus, C_new.
 *
 * voters/next_voters are owned copies. joint_active is true exactly when
 * next_voter_count > 0, i.e. between the CONFIG_JOINT entry taking effect
 * locally and the CONFIG_FINAL entry doing so. pending_config_index is the
 * leader-side index of the CONFIG_JOINT entry whose commit triggers
 * appending CONFIG_FINAL (0 when no transition is in flight on this node).
 */
typedef struct {
    raft_node_id_t *voters;          /**< Owned C_old voter ids. */
    size_t voter_count;              /**< Size of `voters`. */
    raft_node_id_t *next_voters;     /**< Owned C_new voter ids; NULL unless joint. */
    size_t next_voter_count;         /**< Size of `next_voters`; 0 unless joint. */
    bool joint_active;               /**< True while C_old,new governs quorums. */
    raft_index_t pending_config_index; /**< CONFIG_JOINT index awaiting commit (leader). */
} raft_membership_t;

/**
 * @brief Complete node state (paper Figure 2, grouped by lifetime).
 *
 * Persistent fields (current_term, has_vote, voted_for, log, membership
 * as-of-last-config-entry) are exactly what the caller must durably store
 * and hand back through raft_recover_state(); everything else is rebuilt
 * or re-learned. `leader_id` is 0 when no leader is currently known.
 * snap_buf/snap_buf_* serve two roles: the retained local snapshot sent to
 * lagging followers, and the reassembly buffer for inbound snapshot
 * chunks; raft_core.c resets them at each compaction/receipt boundary.
 */
struct raft_node {
    raft_node_id_t id;       /**< This node's identity. */
    raft_env_t env;          /**< Caller hooks, copied by value at creation. */
    raft_role_t role;        /**< Current Figure-2 role. */
    raft_node_id_t leader_id;/**< Known leader, or 0 when unknown. */

    /* Persistent state */

    raft_term_t current_term;   /**< Latest term seen; only ever increases. */
    bool has_vote;              /**< Whether voted_for is valid in current_term. */
    raft_node_id_t voted_for;   /**< Candidate voted for in current_term (0 = none). */
    raft_log_t log;             /**< Replicated log plus snapshot boundary. */
    raft_membership_t membership;/**< Membership per latest config entry in the log. */

    /* Volatile state (all servers) */

    raft_index_t commit_index;  /**< Highest index known committed. */
    raft_index_t last_applied;  /**< Highest index delivered to the state machine. */

    /* Leader volatile state */

    raft_peer_state_t *peers;   /**< Per-peer replication/election state (excludes self). */
    size_t peer_count;          /**< Number of tracked peers. */
    size_t peer_capacity;       /**< Allocated slots in `peers`. */

    /* Timing */

    uint64_t election_timeout_ms;  /**< Silence before campaigning (follower/candidate). */
    uint64_t heartbeat_interval_ms;/**< AppendEntries period while leader. */
    uint64_t election_elapsed_ms;  /**< Ms since last valid leader contact/vote grant. */
    uint64_t heartbeat_elapsed_ms; /**< Ms since last replication broadcast. */
    size_t max_entries_per_rpc;    /**< Flow-control cap on entries per AppendEntries. */

    /* Snapshot staging (inbound reassembly) vs installed retention.
     *
     * snap_buf* is the *staging* buffer for an in-flight InstallSnapshot
     * transfer: valid only while snap_buf_active is true, and only for
     * the (leader_id, leader_term, last_included_index/term) epoch that
     * started it at offset 0. installed_snap* is the completed snapshot
     * retained for onward serving to lagging followers (sent by
     * send_peer_replication). Keeping them separate is what makes a
     * mid-chunk leader change safe: the staging epoch dies with the old
     * term, never splices with the new leader's tail, and never clobbers
     * the installed snapshot until a transfer completes. */

    uint8_t *snap_buf;              /**< Staging bytes being reassembled (owned). */
    size_t snap_buf_len;            /**< Bytes staged so far (contiguous from 0). */
    raft_index_t snap_buf_index;    /**< last_included_index of the staging epoch. */
    raft_term_t snap_buf_term;      /**< last_included_term of the staging epoch. */
    raft_node_id_t snap_buf_leader_id; /**< Leader that opened the staging epoch (offset 0). */
    raft_term_t snap_buf_leader_term;  /**< Leader term that opened the staging epoch. */
    bool snap_buf_active;           /**< True while an epoch is being staged. */

    uint8_t *installed_snap;        /**< Completed snapshot retained for onward sends (owned). */
    size_t installed_snap_len;      /**< Length of `installed_snap`. */
    raft_index_t installed_snap_index; /**< Boundary `installed_snap` belongs to. */
    raft_term_t installed_snap_term;   /**< Term at installed_snap_index. */
};

/* Log helpers (src/raft_log.c) — see definitions for the contracts. */

/** @brief Initialise an empty log whose first index will be 1. */
void raft_log_init(raft_log_t *log);
/** @brief Free all owned payloads and storage, then re-initialise. NULL-tolerant. */
void raft_log_destroy(raft_log_t *log);
/**
 * @brief Append a deep copy of `entry`, assigning the next index.
 * @return RAFT_OK, or RAFT_ERR_NO_MEMORY with the log unchanged.
 */
[[nodiscard]] raft_status_t raft_log_append(raft_log_t *log, const raft_entry_t *entry);
/**
 * @brief Discard every entry from `index` onward (conflict overwrite).
 * @return RAFT_OK, RAFT_ERR_LOG_COMPACTED when `index` is at/below the snapshot.
 */
[[nodiscard]] raft_status_t raft_log_truncate_from(raft_log_t *log, raft_index_t index);
/**
 * @brief Discard the prefix through `new_snap_index`, moving the boundary.
 *
 * Idempotent when the boundary does not advance. When the whole log is
 * covered, the array empties and base_index jumps past the snapshot.
 */
[[nodiscard]] raft_status_t raft_log_compact(
    raft_log_t *log, raft_index_t new_snap_index, raft_term_t new_snap_term);
/**
 * @brief Look up the term at an absolute index (snapshot boundary included).
 * @return false when the index is compacted away, beyond the tail, or out_term is NULL.
 */
[[nodiscard]] bool raft_log_term_at(
    const raft_log_t *log, raft_index_t index, raft_term_t *out_term);
/** @brief @return Index of the last entry, or snap_index for an empty log. */
raft_index_t raft_log_last_index(const raft_log_t *log);
/** @brief @return Term of the last entry, or snap_term for an empty log. */
raft_term_t raft_log_last_term(const raft_log_t *log);
/**
 * @brief Borrowed pointer to the entry at `index`, or NULL when absent.
 * Valid until the next log mutation.
 */
const raft_entry_t *raft_log_get(const raft_log_t *log, raft_index_t index);

/* Membership helpers (src/raft_membership.c) — see definitions for the contracts. */

/** @brief Initialise an empty (voter-less) membership; call set_config next. */
void raft_membership_init(raft_membership_t *m);
/** @brief Free owned voter arrays and re-initialise. NULL-tolerant. */
void raft_membership_destroy(raft_membership_t *m);
/**
 * @brief Replace the membership with a deep copy of `cfg`.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG (NULL/empty), or RAFT_ERR_NO_MEMORY.
 */
[[nodiscard]] raft_status_t raft_membership_set_config(
    raft_membership_t *m, const raft_cluster_config_t *cfg);
/** @brief @return true when `id` votes in C_old, or in C_new during joint consensus. */
bool raft_membership_is_voter(const raft_membership_t *m, raft_node_id_t id);
/**
 * @brief Joint-aware quorum test (majority of C_old and of C_new when joint).
 *
 * `pred` qualifies peer records (e.g. vote_granted); self counts when it is
 * a voter of the group being tested — the caller asserts its own vote/match
 * implicitly by including self_id.
 */
bool raft_membership_has_quorum(
    const raft_membership_t *m, const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, bool (*pred)(const raft_peer_state_t *p, void *ctx), void *ctx);
/**
 * @brief Highest index a quorum (per group) is known to hold.
 *
 * Considers the leader's own match_index as one vote, unlike has_quorum's
 * predicate model; under joint consensus the result is the minimum of the
 * per-group indices, because both majorities must hold the entry.
 */
raft_index_t raft_membership_commit_index(
    const raft_membership_t *m, const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, raft_index_t self_match_index);

#endif /* RAFT_C23_INTERNAL_H */
