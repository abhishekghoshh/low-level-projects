#include "raft_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/**
 * @file raft_core.c
 * @brief Raft protocol state machine: elections, replication, snapshots (paper Figures 2-3).
 *
 * One raft_node_t is a pure state machine: time enters only through
 * raft_tick(), messages only through the raft_handle_* entry points, and
 * every side effect (persistence, state-machine application, outbound
 * RPCs) leaves through the raft_env_t table. Safety follows the paper:
 * persistent state is written before any acknowledgement (section 5.1),
 * elections obey the up-to-date restriction (5.4.1), only current-term
 * entries commit by counting replicas (5.4.2), and log matching plus the
 * Leader Completeness property (5.3/5.4) fall out of those rules.
 */

#define RAFT_DEFAULT_ELECTION_TIMEOUT_MS 150U
#define RAFT_DEFAULT_HEARTBEAT_INTERVAL_MS 50U
#define RAFT_DEFAULT_MAX_ENTRIES_PER_RPC 64U

/**
 * @brief Election predicate: the peer granted us its vote this candidacy.
 */
static bool vote_pred(const raft_peer_state_t *p, void *ctx) {
    (void)ctx;
    return p->vote_granted;
}

/**
 * @brief Rebuild the leader peer table from the active membership.
 *
 * Peers are the union of C_old and C_new minus self, deduplicated. Records
 * for surviving peers keep their nextIndex/matchIndex so a configuration
 * change never loses replication progress; newcomers start at
 * nextIndex = lastLogIndex + 1 (paper Figure 2 leader initialization) and
 * backtrack from there, or receive a snapshot once nextIndex falls at or
 * below the compaction boundary.
 */
static raft_status_t rebuild_peers(raft_node_t *node) {
    size_t max_ids = node->membership.voter_count + node->membership.next_voter_count;
    raft_node_id_t *ids = max_ids > 0 ? calloc(max_ids, sizeof(raft_node_id_t)) : nullptr;
    if (max_ids > 0 && ids == nullptr) {
        return RAFT_ERR_NO_MEMORY;
    }
    size_t id_count = 0;

    for (size_t i = 0; i < node->membership.voter_count; ++i) {
        raft_node_id_t id = node->membership.voters[i];
        if (id == node->id) {
            continue;
        }
        bool seen = false;
        for (size_t j = 0; j < id_count; ++j) {
            if (ids[j] == id) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            ids[id_count++] = id;
        }
    }
    for (size_t i = 0; i < node->membership.next_voter_count; ++i) {
        raft_node_id_t id = node->membership.next_voters[i];
        if (id == node->id) {
            continue;
        }
        bool seen = false;
        for (size_t j = 0; j < id_count; ++j) {
            if (ids[j] == id) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            ids[id_count++] = id;
        }
    }

    raft_peer_state_t *next_peers =
        id_count > 0 ? calloc(id_count, sizeof(raft_peer_state_t)) : nullptr;
    if (id_count > 0 && next_peers == nullptr) {
        free(ids);
        return RAFT_ERR_NO_MEMORY;
    }

    raft_index_t next_idx = raft_log_last_index(&node->log) + 1;
    for (size_t i = 0; i < id_count; ++i) {
        next_peers[i] = (raft_peer_state_t){
            .id = ids[i],
            .next_index = next_idx,
            .match_index = 0,
            .vote_granted = false,
            .sent_snapshot = false,
            .inflight_valid = false,
            .inflight_prev_index = 0,
            .inflight_count = 0
        };
        for (size_t j = 0; j < node->peer_count; ++j) {
            if (node->peers[j].id == ids[i]) {
                next_peers[i].next_index = node->peers[j].next_index;
                next_peers[i].match_index = node->peers[j].match_index;
                next_peers[i].sent_snapshot = node->peers[j].sent_snapshot;
                next_peers[i].inflight_valid = node->peers[j].inflight_valid;
                next_peers[i].inflight_prev_index = node->peers[j].inflight_prev_index;
                next_peers[i].inflight_count = node->peers[j].inflight_count;
                break;
            }
        }
    }

    free(ids);
    free(node->peers);
    node->peers = next_peers;
    node->peer_count = id_count;
    node->peer_capacity = id_count;
    return RAFT_OK;
}

/**
 * @brief Find the peer record for `id`, or NULL when not tracked.
 */
static raft_peer_state_t *find_peer(raft_node_t *node, raft_node_id_t id) {
    for (size_t i = 0; i < node->peer_count; ++i) {
        if (node->peers[i].id == id) {
            return &node->peers[i];
        }
    }
    return nullptr;
}

/**
 * @brief Discard any in-flight snapshot staging epoch.
 *
 * Frees the staging buffer and zeroes its epoch metadata. The installed
 * snapshot (installed_snap*) is deliberately untouched: it is completed
 * state, not transfer scratch. Called on every term increase (a new
 * leader's transfer must never splice onto the old leader's partial
 * bytes), at offset 0 of a fresh transfer, and after a transfer completes.
 */
static void reset_snapshot_staging(raft_node_t *node) {
    free(node->snap_buf);
    node->snap_buf = nullptr;
    node->snap_buf_len = 0;
    node->snap_buf_index = 0;
    node->snap_buf_term = 0;
    node->snap_buf_leader_id = 0;
    node->snap_buf_leader_term = 0;
    node->snap_buf_active = false;
}

/**
 * @brief Replace the retained installed snapshot with a copy of `data`.
 *
 * Used both by local compaction (raft_compact_log) and by a completed
 * inbound InstallSnapshot, so onward serving always sends the newest
 * completed snapshot bytes. Frees the previous retention only after the
 * new copy succeeds; on RAFT_ERR_NO_MEMORY the old snapshot is kept.
 */
static raft_status_t install_snapshot_bytes(
    raft_node_t *node, raft_index_t index, raft_term_t term,
    const uint8_t *data, size_t data_len) {
    uint8_t *copy = nullptr;
    if (data_len > 0) {
        copy = malloc(data_len);
        if (copy == nullptr) {
            return RAFT_ERR_NO_MEMORY;
        }
        memcpy(copy, data, data_len);
    }
    free(node->installed_snap);
    node->installed_snap = copy;
    node->installed_snap_len = data_len;
    node->installed_snap_index = index;
    node->installed_snap_term = term;
    return RAFT_OK;
}

/**
 * @brief Demote to follower at `new_term`, optionally recording a leader.
 *
 * On a term increase the vote is cleared and persisted before any reply
 * that depends on it (paper section 5.1 / Figure 2 rules for all servers).
 * The election timer resets so a fresh leader is not immediately
 * challenged. Any in-flight snapshot staging epoch is discarded: it
 * belongs to the old leader/term and must never splice with the next
 * leader's chunks.
 */
static raft_status_t become_follower(
    raft_node_t *node, raft_term_t new_term, raft_node_id_t leader_id) {
    bool term_changed = new_term > node->current_term;
    node->role = RAFT_ROLE_FOLLOWER;
    node->leader_id = leader_id;
    node->election_elapsed_ms = 0;
    if (term_changed) {
        /* Persist BEFORE committing volatile fields: on RAFT_ERR_IO the
         * node must remain observably at the old term/vote — committing
         * first would leak a term bump the caller never made durable
         * (scenario 41). Staging reset is in-memory only, safe either way. */
        reset_snapshot_staging(node);
        if (node->env.persist_hard_state != nullptr) {
            raft_status_t st = node->env.persist_hard_state(
                node->env.ctx, new_term, false, 0);
            if (st != RAFT_OK) {
                return st;
            }
        }
        node->current_term = new_term;
        node->has_vote = false;
        node->voted_for = 0;
    }
    return RAFT_OK;
}

/**
 * @brief Send one peer its due replication RPC (or a snapshot when behind).
 *
 * When the peer's nextIndex has fallen at or below the compaction
 * boundary the needed entries no longer exist locally, so the engine
 * sends the retained snapshot instead (paper section 7) and marks it
 * outstanding. Otherwise it records the in-flight prev/count before
 * invoking the send hook, because the eventual success reply carries no
 * explicit match index and this record is how it is recovered.
 */
static raft_status_t send_peer_replication(raft_node_t *node, raft_peer_state_t *peer) {
    if (peer->next_index <= node->log.snap_index) {
        if (node->env.send_install_snapshot == nullptr) {
            return RAFT_OK;
        }
        raft_install_snapshot_req_t req = {
            .term = node->current_term,
            .leader_id = node->id,
            .last_included_index = node->log.snap_index,
            .last_included_term = node->log.snap_term,
            .offset = 0,
            .data = node->installed_snap,
            .data_len = node->installed_snap_len,
            .done = true
        };
        peer->sent_snapshot = true;
        return node->env.send_install_snapshot(node->env.ctx, peer->id, &req);
    }

    if (node->env.send_append_entries == nullptr) {
        return RAFT_OK;
    }

    raft_index_t prev_idx = peer->next_index - 1;
    raft_term_t prev_term = 0;
    if (!raft_log_term_at(&node->log, prev_idx, &prev_term)) {
        prev_idx = node->log.snap_index;
        prev_term = node->log.snap_term;
    }

    raft_index_t last_idx = raft_log_last_index(&node->log);
    size_t count = 0;
    const raft_entry_t *entries = nullptr;
    if (peer->next_index <= last_idx) {
        entries = raft_log_get(&node->log, peer->next_index);
        count = (size_t)(last_idx - peer->next_index + 1);
        if (node->max_entries_per_rpc > 0 && count > node->max_entries_per_rpc) {
            count = node->max_entries_per_rpc;
        }
    }

    peer->inflight_valid = true;
    peer->inflight_prev_index = prev_idx;
    peer->inflight_count = count;

    raft_append_entries_req_t req = {
        .term = node->current_term,
        .leader_id = node->id,
        .prev_log_index = prev_idx,
        .prev_log_term = prev_term,
        .entries = entries,
        .entry_count = count,
        .leader_commit = node->commit_index
    };
    return node->env.send_append_entries(node->env.ctx, peer->id, &req);
}

/**
 * @brief Broadcast replication to every peer; first error wins, all are sent.
 *
 * Resets the heartbeat clock only when the broadcast actually went out
 * (at least the attempt was made for every peer).
 */
static raft_status_t broadcast_replication(raft_node_t *node) {
    raft_status_t first_err = RAFT_OK;
    for (size_t i = 0; i < node->peer_count; ++i) {
        raft_status_t st = send_peer_replication(node, &node->peers[i]);
        if (st != RAFT_OK && first_err == RAFT_OK) {
            first_err = st;
        }
    }
    node->heartbeat_elapsed_ms = 0;
    return first_err;
}

/**
 * @brief Deliver every newly committed entry to the state machine, in order.
 *
 * lastApplied advances only after apply_entry succeeds, so a failing
 * application hook stops the drain and the entry is retried on the next
 * commit advancement rather than silently skipped. Each index is applied
 * exactly once from this node's point of view.
 */
static raft_status_t apply_committed(raft_node_t *node) {
    while (node->last_applied < node->commit_index) {
        raft_index_t next_apply = node->last_applied + 1;
        const raft_entry_t *entry = raft_log_get(&node->log, next_apply);
        if (entry == nullptr) {
            /* Entry was compacted into a snapshot whose install already
             * raised last_applied; nothing remains to deliver here. */
            break;
        }
        if (node->env.apply_entry != nullptr) {
            raft_status_t st = node->env.apply_entry(node->env.ctx, entry);
            if (st != RAFT_OK) {
                return st;
            }
        }
        node->last_applied = next_apply;
    }
    return RAFT_OK;
}

/**
 * @brief Commit the highest quorum-held current-term entry, then apply.
 *
 * Implements section 5.4.2: an entry from a previous term is never
 * committed by counting replicas alone — it becomes committed indirectly
 * once a current-term entry above it commits, which this loop achieves by
 * only ever moving commitIndex to an index whose own term is current.
 * Single-voter configs commit immediately (self is the quorum).
 */
static raft_status_t advance_commit_index(raft_node_t *node) {
    if (node->role != RAFT_ROLE_LEADER) {
        return RAFT_OK;
    }
    raft_index_t self_match = raft_log_last_index(&node->log);
    raft_index_t candidate = raft_membership_commit_index(
        &node->membership, node->peers, node->peer_count, node->id, self_match);

    if (candidate <= node->commit_index) {
        return RAFT_OK;
    }
    raft_term_t term = 0;
    if (!raft_log_term_at(&node->log, candidate, &term) || term != node->current_term) {
        return RAFT_OK;
    }
    node->commit_index = candidate;
    raft_status_t st = apply_committed(node);
    if (st != RAFT_OK) {
        return st;
    }

    /* Joint consensus finalization (section 6): once C_old,new commits,
     * append C_new and switch locally. Followers switch when they apply
     * the CONFIG_FINAL entry; see apply_config_final_if_present. */
    if (node->membership.joint_active &&
        node->membership.pending_config_index > 0 &&
        node->membership.pending_config_index <= node->commit_index) {
        raft_cluster_config_t final_cfg = {
            .voters = node->membership.next_voters,
            .voter_count = node->membership.next_voter_count,
            .next_voters = nullptr,
            .next_voter_count = 0
        };
        raft_entry_t entry = {
            .term = node->current_term,
            .index = raft_log_last_index(&node->log) + 1,
            .type = RAFT_ENTRY_CONFIG_FINAL,
            .data = nullptr,
            .data_len = 0
        };
        st = raft_log_append(&node->log, &entry);
        if (st != RAFT_OK) {
            return st;
        }
        if (node->env.persist_append_entries != nullptr) {
            st = node->env.persist_append_entries(
                node->env.ctx, raft_log_get(&node->log, entry.index), 1);
            if (st != RAFT_OK) {
                return st;
            }
        }
        st = raft_membership_set_config(&node->membership, &final_cfg);
        if (st != RAFT_OK) {
            return st;
        }
        node->membership.pending_config_index = 0;
        st = rebuild_peers(node);
        if (st != RAFT_OK) {
            return st;
        }
        return broadcast_replication(node);
    }
    return RAFT_OK;
}

/**
 * @brief Apply a committed CONFIG_FINAL entry's membership switch (follower path).
 *
 * The leader switched locally when it appended the entry; followers switch
 * when the entry commits/applies on their side. The new voter set is copied
 * from the node's current next_voters, which every node that applied
 * C_old,new already holds — config entry payloads are never decoded by
 * this engine (see docs/09-known-issues.md).
 */
static void apply_config_final_if_present(raft_node_t *node, const raft_entry_t *entry) {
    if (entry->type != RAFT_ENTRY_CONFIG_FINAL || !node->membership.joint_active) {
        return;
    }
    raft_cluster_config_t final_cfg = {
        .voters = node->membership.next_voters,
        .voter_count = node->membership.next_voter_count,
        .next_voters = nullptr,
        .next_voter_count = 0
    };
    if (raft_membership_set_config(&node->membership, &final_cfg) == RAFT_OK) {
        node->membership.pending_config_index = 0;
        (void)rebuild_peers(node);
    }
}

/**
 * @brief Start an election: bump term, vote for self, solicit peers.
 *
 * The vote is persisted before any RequestVote leaves (section 5.1: a
 * server may vote only once per term, even across crashes). A single-voter
 * configuration wins immediately and asserts leadership with a broadcast.
 * Vote tallies from any previous candidacy are cleared first.
 */
static raft_status_t start_election(raft_node_t *node) {
    /* Durable first (same no-leak rule as become_follower): only commit
     * the candidacy to volatile state after the self-vote persists. */
    raft_term_t new_term = node->current_term + 1;
    raft_status_t st = RAFT_OK;
    if (node->env.persist_hard_state != nullptr) {
        st = node->env.persist_hard_state(node->env.ctx, new_term, true, node->id);
        if (st != RAFT_OK) {
            return st;
        }
    }
    node->role = RAFT_ROLE_CANDIDATE;
    node->current_term = new_term;
    node->has_vote = true;
    node->voted_for = node->id;
    node->leader_id = 0;
    node->election_elapsed_ms = 0;

    for (size_t i = 0; i < node->peer_count; ++i) {
        node->peers[i].vote_granted = false;
    }

    if (raft_membership_has_quorum(
            &node->membership, node->peers, node->peer_count, node->id, vote_pred, nullptr)) {
        node->role = RAFT_ROLE_LEADER;
        node->leader_id = node->id;
        return broadcast_replication(node);
    }

    raft_request_vote_req_t req = {
        .term = node->current_term,
        .candidate_id = node->id,
        .last_log_index = raft_log_last_index(&node->log),
        .last_log_term = raft_log_last_term(&node->log)
    };

    raft_status_t first_err = RAFT_OK;
    for (size_t i = 0; i < node->peer_count; ++i) {
        if (node->env.send_request_vote != nullptr) {
            st = node->env.send_request_vote(node->env.ctx, node->peers[i].id, &req);
            if (st != RAFT_OK && first_err == RAFT_OK) {
                first_err = st;
            }
        }
    }
    return first_err;
}

/**
 * @brief Create a follower node from `cfg`.
 *
 * @param cfg Creation parameters; `cfg->id` must be non-zero and
 *            `cfg->initial_config` must name at least one voter.
 * @param out_node Receives the new node on RAFT_OK.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG or RAFT_ERR_NO_MEMORY (no node leaked).
 */
raft_status_t raft_node_create(const raft_config_t *cfg, raft_node_t **out_node) {
    if (cfg == nullptr || out_node == nullptr || cfg->id == 0) {
        return RAFT_ERR_INVALID_ARG;
    }
    *out_node = nullptr;
    raft_node_t *node = calloc(1, sizeof(raft_node_t));
    if (node == nullptr) {
        return RAFT_ERR_NO_MEMORY;
    }

    node->id = cfg->id;
    node->env = cfg->env;
    node->role = RAFT_ROLE_FOLLOWER;
    node->leader_id = 0;
    node->election_timeout_ms =
        cfg->election_timeout_ms ? cfg->election_timeout_ms : RAFT_DEFAULT_ELECTION_TIMEOUT_MS;
    node->heartbeat_interval_ms =
        cfg->heartbeat_interval_ms ? cfg->heartbeat_interval_ms : RAFT_DEFAULT_HEARTBEAT_INTERVAL_MS;
    node->max_entries_per_rpc =
        cfg->max_entries_per_rpc ? cfg->max_entries_per_rpc : RAFT_DEFAULT_MAX_ENTRIES_PER_RPC;
    raft_log_init(&node->log);
    raft_membership_init(&node->membership);

    raft_status_t st = raft_membership_set_config(&node->membership, &cfg->initial_config);
    if (st != RAFT_OK) {
        raft_node_destroy(node);
        return st;
    }
    st = rebuild_peers(node);
    if (st != RAFT_OK) {
        raft_node_destroy(node);
        return st;
    }

    *out_node = node;
    return RAFT_OK;
}

/**
 * @brief Destroy a node, freeing its log, membership, peers and snapshot buffers.
 *
 * Teardown order is deliberate and unconditional, so it is safe after
 * any failed RPC (invalid-arg rejections, RAFT_ERR_IO persist failures,
 * partial snapshot staging): (1) detach — NULL-guard, drop to follower
 * so no further tick/RPC mutates state; (2) release staged snapshot
 * transfer via reset_snapshot_staging() (frees snap_buf and zeroes every
 * snap_buf_* epoch field, so nothing staged leaks); (3) free the
 * installed snapshot retention; (4) tear down peers, membership and log
 * while env is still fully valid (no destructor helper reads env, but
 * subsystem teardown must never observe a half-zeroed callback table);
 * (5) zero env last — after this the node cannot call back into caller
 * memory; (6) free the node itself.
 *
 * @param node Node from raft_node_create(), or NULL (no-op).
 */
void raft_node_destroy(raft_node_t *node) {
    if (node == nullptr) {
        return;
    }
    node->role = RAFT_ROLE_FOLLOWER;
    node->leader_id = 0;
    reset_snapshot_staging(node);
    free(node->installed_snap);
    node->installed_snap = nullptr;
    node->installed_snap_len = 0;
    free(node->peers);
    node->peers = nullptr;
    node->peer_count = 0;
    node->peer_capacity = 0;
    raft_membership_destroy(&node->membership);
    raft_log_destroy(&node->log);
    node->env = (raft_env_t){0};
    free(node);
}

/**
 * @brief Hydrate a freshly created node from durable state after restart.
 *
 * Installs persisted hard state, snapshot boundary/config and the log
 * suffix without re-persisting. commitIndex/lastApplied restart at the
 * snapshot boundary — correct because the snapshot covers everything at
 * or below it, and anything above must re-commit under a (possibly new)
 * leader before it applies.
 */
raft_status_t raft_recover_state(
    raft_node_t *node, raft_term_t term, bool has_vote, raft_node_id_t voted_for,
    raft_index_t snap_index, raft_term_t snap_term, const raft_cluster_config_t *snap_config,
    const raft_entry_t *entries, size_t entry_count) {
    if (node == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (entry_count > 0 && entries == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    node->current_term = term;
    node->has_vote = has_vote;
    node->voted_for = voted_for;
    node->log.snap_index = snap_index;
    node->log.snap_term = snap_term;
    node->log.base_index = snap_index + 1;
    node->commit_index = snap_index;
    node->last_applied = snap_index;
    node->role = RAFT_ROLE_FOLLOWER;
    node->leader_id = 0;
    node->election_elapsed_ms = 0;
    node->heartbeat_elapsed_ms = 0;

    if (snap_config != nullptr && snap_config->voter_count > 0) {
        raft_status_t st = raft_membership_set_config(&node->membership, snap_config);
        if (st != RAFT_OK) {
            return st;
        }
    }
    for (size_t i = 0; i < entry_count; ++i) {
        raft_status_t st = raft_log_append(&node->log, &entries[i]);
        if (st != RAFT_OK) {
            return st;
        }
    }
    return rebuild_peers(node);
}

/**
 * @brief Advance timers by `elapsed_ms`.
 *
 * Leaders ignore the election clock and broadcast on the heartbeat clock;
 * followers/candidates count election silence and campaign on expiry.
 * Split votes resolve when the timeouts differ (see docs/09 on the
 * caller's randomization duty).
 */
raft_status_t raft_tick(raft_node_t *node, uint64_t elapsed_ms) {
    if (node == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }

    if (node->role == RAFT_ROLE_LEADER) {
        node->heartbeat_elapsed_ms += elapsed_ms;
        if (node->heartbeat_elapsed_ms >= node->heartbeat_interval_ms) {
            return broadcast_replication(node);
        }
        return RAFT_OK;
    }

    node->election_elapsed_ms += elapsed_ms;
    if (node->election_elapsed_ms >= node->election_timeout_ms) {
        return start_election(node);
    }
    return RAFT_OK;
}

/**
 * @brief Append a client command and replicate it (leader only).
 *
 * Order matters for durability: log append, then persist, then replicate.
 * A single-voter cluster commits and applies inside this call.
 */
raft_status_t raft_propose(
    raft_node_t *node, const uint8_t *data, size_t data_len, raft_index_t *out_index) {
    if (node == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (data_len > 0 && data == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (node->role != RAFT_ROLE_LEADER) {
        return RAFT_ERR_NOT_LEADER;
    }

    raft_entry_t entry = {
        .term = node->current_term,
        .index = raft_log_last_index(&node->log) + 1,
        .type = RAFT_ENTRY_COMMAND,
        .data = data,
        .data_len = data_len
    };
    raft_status_t st = raft_log_append(&node->log, &entry);
    if (st != RAFT_OK) {
        return st;
    }

    const raft_entry_t *stored = raft_log_get(&node->log, entry.index);
    if (node->env.persist_append_entries != nullptr && stored != nullptr) {
        st = node->env.persist_append_entries(node->env.ctx, stored, 1);
        if (st != RAFT_OK) {
            /* Roll back the just-appended entry: memory must not run
             * ahead of durable storage (destroy+recover would otherwise
             * need hypothetical callbacks; see docs/10). The truncate is
             * in-memory only — storage never saw the entry. */
            (void)raft_log_truncate_from(&node->log, entry.index);
            return st;
        }
    }

    if (out_index != nullptr) {
        *out_index = entry.index;
    }
    if (node->peer_count == 0) {
        return advance_commit_index(node);
    }
    return broadcast_replication(node);
}

/**
 * @brief Start joint consensus toward `new_voters` (leader only, paper section 6).
 *
 * The local membership switches to C_old,new at once (the leader uses the
 * latest config in its log), the CONFIG_JOINT entry is appended/persisted,
 * and replication broadcasts immediately. advance_commit_index() appends
 * CONFIG_FINAL once the joint entry commits. New voters with empty logs
 * are caught up through normal backtracking/snapshot replication.
 */
raft_status_t raft_change_membership(
    raft_node_t *node, const raft_node_id_t *new_voters, size_t new_voter_count) {
    if (node == nullptr || new_voters == nullptr || new_voter_count == 0) {
        return RAFT_ERR_INVALID_ARG;
    }
    /* Voter IDs must be usable identities: 0 is reserved for "none" and
     * duplicates would inflate the C_new quorum denominator (and corrupt
     * peer-table dedup). Rejected before any membership/log mutation. */
    for (size_t i = 0; i < new_voter_count; ++i) {
        if (new_voters[i] == 0) {
            return RAFT_ERR_INVALID_ARG;
        }
        for (size_t j = i + 1; j < new_voter_count; ++j) {
            if (new_voters[i] == new_voters[j]) {
                return RAFT_ERR_INVALID_ARG;
            }
        }
    }
    if (node->role != RAFT_ROLE_LEADER) {
        return RAFT_ERR_NOT_LEADER;
    }
    if (node->membership.joint_active) {
        return RAFT_ERR_CONFIG_IN_PROGRESS;
    }

    /* Pre-joint snapshot for rollback: set_config deep-copies, so
     * `before` may borrow the current arrays until the switch. */
    raft_cluster_config_t before = {
        .voters = node->membership.voters,
        .voter_count = node->membership.voter_count,
        .next_voters = nullptr,
        .next_voter_count = 0
    };
    raft_cluster_config_t joint = {
        .voters = before.voters,
        .voter_count = before.voter_count,
        .next_voters = (raft_node_id_t *)new_voters,
        .next_voter_count = new_voter_count
    };
    raft_status_t st = raft_membership_set_config(&node->membership, &joint);
    if (st != RAFT_OK) {
        return st;
    }
    st = rebuild_peers(node);
    if (st != RAFT_OK) {
        (void)raft_membership_set_config(&node->membership, &before);
        return st;
    }

    raft_entry_t entry = {
        .term = node->current_term,
        .index = raft_log_last_index(&node->log) + 1,
        .type = RAFT_ENTRY_CONFIG_JOINT,
        .data = nullptr,
        .data_len = 0
    };
    st = raft_log_append(&node->log, &entry);
    if (st != RAFT_OK) {
        (void)raft_membership_set_config(&node->membership, &before);
        (void)rebuild_peers(node);
        return st;
    }
    if (node->env.persist_append_entries != nullptr) {
        st = node->env.persist_append_entries(
            node->env.ctx, raft_log_get(&node->log, entry.index), 1);
        if (st != RAFT_OK) {
            /* Roll back both halves: drop the unpersisted CONFIG_JOINT
             * entry and restore C_old (peers rebuilt to match). */
            (void)raft_log_truncate_from(&node->log, entry.index);
            (void)raft_membership_set_config(&node->membership, &before);
            (void)rebuild_peers(node);
            return st;
        }
    }
    node->membership.pending_config_index = entry.index;
    return broadcast_replication(node);
}

/**
 * @brief Compact the local log through an applied index (paper section 7).
 *
 * The snapshot is persisted (with the current membership) before the
 * in-memory prefix is dropped, and a copy is retained for lagging
 * followers. Compaction past lastApplied is rejected: unapplied entries
 * have no snapshot representation yet.
 */
raft_status_t raft_compact_log(
    raft_node_t *node, raft_index_t compact_through_index,
    const uint8_t *snapshot_data, size_t snapshot_len) {
    if (node == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (snapshot_len > 0 && snapshot_data == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (compact_through_index > node->last_applied) {
        return RAFT_ERR_INVALID_ARG;
    }
    raft_term_t term = 0;
    if (!raft_log_term_at(&node->log, compact_through_index, &term)) {
        return RAFT_ERR_LOG_COMPACTED;
    }

    raft_cluster_config_t cfg = {
        .voters = node->membership.voters,
        .voter_count = node->membership.voter_count,
        .next_voters = node->membership.joint_active ? node->membership.next_voters : nullptr,
        .next_voter_count = node->membership.joint_active ? node->membership.next_voter_count : 0
    };

    if (node->env.persist_snapshot != nullptr) {
        raft_status_t st = node->env.persist_snapshot(
            node->env.ctx, compact_through_index, term, snapshot_data, snapshot_len, &cfg);
        if (st != RAFT_OK) {
            return st;
        }
    }

    /* Retain the completed snapshot for onward serving; staging state is
     * a separate inbound-transfer concern and is left untouched here. */
    raft_status_t st = install_snapshot_bytes(
        node, compact_through_index, term, snapshot_data, snapshot_len);
    if (st != RAFT_OK) {
        return st;
    }

    return raft_log_compact(&node->log, compact_through_index, term);
}

/**
 * @brief Handle an inbound RequestVote RPC.
 *
 * Higher candidate term demotes first. A vote is granted only when this
 * node has not voted in the term (or already voted for this candidate)
 * AND the candidate's log is at least as up-to-date (section 5.4.1); the
 * grant is persisted before the reply is marked granted. Granting resets
 * the election timer so the candidate is not immediately challenged.
 * Non-voters never grant votes.
 */
raft_status_t raft_handle_request_vote(
    raft_node_t *node, const raft_request_vote_req_t *req, raft_request_vote_resp_t *resp) {
    if (node == nullptr || req == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }

    if (req->term > node->current_term) {
        raft_status_t st = become_follower(node, req->term, 0);
        if (st != RAFT_OK) {
            return st;
        }
    }

    *resp = (raft_request_vote_resp_t){ .term = node->current_term, .vote_granted = false };
    if (req->term < node->current_term) {
        return RAFT_OK;
    }
    if (!raft_membership_is_voter(&node->membership, node->id)) {
        return RAFT_OK;
    }

    bool vote_available = !node->has_vote || node->voted_for == req->candidate_id;
    raft_index_t my_last_idx = raft_log_last_index(&node->log);
    raft_term_t my_last_term = raft_log_last_term(&node->log);
    bool up_to_date = (req->last_log_term > my_last_term) ||
                      (req->last_log_term == my_last_term && req->last_log_index >= my_last_idx);

    if (vote_available && up_to_date) {
        /* Durable first, volatile second (same rule as become_follower
         * and start_election): a failed persist must leave the previous
         * vote state intact, never a granted-but-undurable vote. */
        if (node->env.persist_hard_state != nullptr) {
            raft_status_t st = node->env.persist_hard_state(
                node->env.ctx, node->current_term, true, req->candidate_id);
            if (st != RAFT_OK) {
                return st;
            }
        }
        node->has_vote = true;
        node->voted_for = req->candidate_id;
        node->election_elapsed_ms = 0;
        resp->vote_granted = true;
    }
    return RAFT_OK;
}

/**
 * @brief Handle a RequestVote reply to this node's candidacy.
 *
 * A higher reply term demotes to follower. A granted vote is recorded on
 * the peer; a joint-aware quorum promotes this node to leader, resets
 * nextIndex/matchIndex per Figure 2, and broadcasts an immediate
 * heartbeat so followers stop timing out.
 */
raft_status_t raft_handle_request_vote_response(
    raft_node_t *node, raft_node_id_t from, const raft_request_vote_resp_t *resp) {
    if (node == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (resp->term > node->current_term) {
        return become_follower(node, resp->term, 0);
    }
    if (node->role != RAFT_ROLE_CANDIDATE || resp->term < node->current_term) {
        return RAFT_OK;
    }

    raft_peer_state_t *peer = find_peer(node, from);
    if (peer != nullptr && resp->vote_granted) {
        peer->vote_granted = true;
    }

    if (raft_membership_has_quorum(
            &node->membership, node->peers, node->peer_count, node->id, vote_pred, nullptr)) {
        node->role = RAFT_ROLE_LEADER;
        node->leader_id = node->id;
        raft_index_t next_idx = raft_log_last_index(&node->log) + 1;
        for (size_t i = 0; i < node->peer_count; ++i) {
            node->peers[i].next_index = next_idx;
            node->peers[i].match_index = 0;
            node->peers[i].sent_snapshot = false;
            node->peers[i].inflight_valid = false;
        }
        return broadcast_replication(node);
    }
    return RAFT_OK;
}

/**
 * @brief Handle an inbound AppendEntries RPC.
 *
 * The heart of replication (paper Figure 3, section 5.3):
 * 1. Term gate — stale leaders are rejected; a valid leader (same term)
 *    forces candidates to step down and resets the election timer.
 * 2. Log matching — prev_log_index/prev_log_term must match locally;
 *    failures return a conflict hint (first index of the conflicting
 *    term, or lastIndex+1 when the log is simply short).
 * 3. Merge — entries already present with the same term are kept;
 *    conflicting suffixes are truncated; the remainder is appended.
 * 4. Durability — truncation and appends persist before success replies.
 * 5. Commit — commitIndex advances to min(leader_commit, lastIndex) and
 *    newly committed entries apply in order.
 * Entries overlapping locally-held state past a compaction point are
 * tolerated: the prefix is already in the snapshot and never re-applied.
 */
raft_status_t raft_handle_append_entries(
    raft_node_t *node, const raft_append_entries_req_t *req, raft_append_entries_resp_t *resp) {
    if (node == nullptr || req == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (req->entry_count > 0 && req->entries == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }

    if (req->term > node->current_term) {
        raft_status_t st = become_follower(node, req->term, req->leader_id);
        if (st != RAFT_OK) {
            return st;
        }
    }

    *resp = (raft_append_entries_resp_t){
        .term = node->current_term,
        .success = false,
        .conflict_index = 0,
        .conflict_term = 0
    };

    if (req->term < node->current_term) {
        return RAFT_OK;
    }

    if (node->role == RAFT_ROLE_CANDIDATE) {
        node->role = RAFT_ROLE_FOLLOWER;
    }
    node->leader_id = req->leader_id;
    node->election_elapsed_ms = 0;

    raft_term_t local_prev_term = 0;
    if (req->prev_log_index > 0) {
        if (req->prev_log_index < node->log.snap_index) {
            /* Leader is probing before our snapshot boundary; the entries
             * it means to send overlap state we already hold durably in
             * the snapshot. Accept and let commit propagation catch up. */
            resp->success = true;
            if (req->leader_commit > node->commit_index) {
                raft_index_t last_idx = raft_log_last_index(&node->log);
                if (req->leader_commit < last_idx) {
                    last_idx = req->leader_commit;
                }
                node->commit_index = last_idx;
                raft_status_t st = apply_committed(node);
                if (st != RAFT_OK) {
                    return st;
                }
            }
            return RAFT_OK;
        }
        if (!raft_log_term_at(&node->log, req->prev_log_index, &local_prev_term)) {
            resp->conflict_index = raft_log_last_index(&node->log) + 1;
            return RAFT_OK;
        }
        if (local_prev_term != req->prev_log_term) {
            resp->conflict_term = local_prev_term;
            raft_index_t idx = req->prev_log_index;
            raft_term_t t = local_prev_term;
            while (idx > node->log.base_index && t == local_prev_term) {
                idx -= 1;
                if (!raft_log_term_at(&node->log, idx, &t)) {
                    break;
                }
            }
            resp->conflict_index = (t == local_prev_term) ? node->log.base_index : idx + 1;
            return RAFT_OK;
        }
    }

    /* Merge with IO rollback: deep-copy the pre-merge tail first so a
     * persist failure can undo both the truncation and the appends
     * (memory must not run ahead of storage — see raft_propose). The
     * undo is in-memory only: storage agrees with the pre-merge state
     * because the failed persist wrote nothing durable. */
    /* Deep copies: borrowing log payloads here would dangle the moment
     * the conflict truncate frees them (ASan-verified in scenario 40). */
    struct {
        raft_index_t index;
        raft_term_t term;
        raft_entry_type_t type;
        uint8_t *data;
        size_t data_len;
    } *undo = nullptr;
    size_t undo_count = 0;
    raft_index_t insert_idx = req->prev_log_index + 1;
    raft_index_t last_before = raft_log_last_index(&node->log);
    if (last_before >= insert_idx && insert_idx > node->log.snap_index) {
        undo_count = (size_t)(last_before - insert_idx + 1);
        undo = calloc(undo_count, sizeof(*undo));
        if (undo == nullptr) {
            return RAFT_ERR_NO_MEMORY;
        }
        for (size_t k = 0; k < undo_count; ++k) {
            const raft_entry_t *old = raft_log_get(&node->log, insert_idx + (raft_index_t)k);
            if (old != nullptr && old->data_len > 0 && old->data != nullptr) {
                undo[k].data = malloc(old->data_len);
                if (undo[k].data == nullptr) {
                    for (size_t j = 0; j < k; ++j) {
                        free(undo[j].data);
                    }
                    free(undo);
                    return RAFT_ERR_NO_MEMORY;
                }
                memcpy(undo[k].data, old->data, old->data_len);
            }
            if (old != nullptr) {
                undo[k].index = old->index;
                undo[k].term = old->term;
                undo[k].type = old->type;
                undo[k].data_len = old->data_len;
            }
        }
    }

    size_t i = 0;
    while (i < req->entry_count) {
        raft_index_t cur_idx = insert_idx + i;
        if (cur_idx <= node->log.snap_index) {
            i += 1;
            continue;
        }
        raft_term_t cur_term = 0;
        if (cur_idx <= raft_log_last_index(&node->log) &&
            raft_log_term_at(&node->log, cur_idx, &cur_term)) {
            if (cur_term != req->entries[i].term) {
                raft_status_t st = raft_log_truncate_from(&node->log, cur_idx);
                if (st != RAFT_OK) {
                    for (size_t k = 0; k < undo_count; ++k) { free(undo[k].data); }
                    free(undo);
                    return st;
                }
                if (node->env.persist_truncate_from != nullptr) {
                    st = node->env.persist_truncate_from(node->env.ctx, cur_idx);
                    if (st != RAFT_OK) {
                        /* Undo the in-memory truncation from the snapshot
                         * of the pre-merge tail (leader's slice data is
                         * borrowed, valid for this call). */
                        for (size_t k = undo_count; k > 0; --k) {
                            raft_entry_t restore = {
                                .term = undo[k - 1].term, .index = undo[k - 1].index,
                                .type = undo[k - 1].type, .data = undo[k - 1].data,
                                .data_len = undo[k - 1].data_len
                            };
                            (void)raft_log_append(&node->log, &restore);
                        }
                        for (size_t k = 0; k < undo_count; ++k) { free(undo[k].data); }
                        free(undo);
                        return st;
                    }
                }
                break;
            }
            i += 1;
        } else {
            break;
        }
    }

    if (i < req->entry_count) {
        size_t start_i = i;
        for (; i < req->entry_count; ++i) {
            raft_status_t st = raft_log_append(&node->log, &req->entries[i]);
            if (st != RAFT_OK) {
                for (size_t k = 0; k < undo_count; ++k) { free(undo[k].data); }
                free(undo);
                return st;
            }
        }
        if (node->env.persist_append_entries != nullptr) {
            const raft_entry_t *first_new =
                raft_log_get(&node->log, insert_idx + start_i);
            if (first_new != nullptr) {
                raft_status_t st = node->env.persist_append_entries(
                    node->env.ctx, first_new, req->entry_count - start_i);
                if (st != RAFT_OK) {
                    /* Undo truncation+appends back to the pre-merge tail. */
                    (void)raft_log_truncate_from(&node->log, insert_idx);
                    for (size_t k = 0; k < undo_count; ++k) {
                        raft_entry_t restore = {
                            .term = undo[k].term, .index = undo[k].index,
                            .type = undo[k].type, .data = undo[k].data,
                            .data_len = undo[k].data_len
                        };
                        (void)raft_log_append(&node->log, &restore);
                    }
                    for (size_t k = 0; k < undo_count; ++k) { free(undo[k].data); }
                    free(undo);
                    return st;
                }
            }
        }
    }
    for (size_t k = 0; k < undo_count; ++k) { free(undo[k].data); }
    free(undo);

    if (req->leader_commit > node->commit_index) {
        raft_index_t last_idx = raft_log_last_index(&node->log);
        node->commit_index = req->leader_commit < last_idx ? req->leader_commit : last_idx;
        raft_status_t st = apply_committed(node);
        if (st != RAFT_OK) {
            return st;
        }
        if (node->last_applied > 0 && node->last_applied <= raft_log_last_index(&node->log)) {
            const raft_entry_t *applied =
                raft_log_get(&node->log, node->last_applied);
            if (applied != nullptr) {
                apply_config_final_if_present(node, applied);
            }
        }
    }

    resp->success = true;
    return RAFT_OK;
}

/**
 * @brief Handle an AppendEntries reply as leader.
 *
 * Success translates the in-flight record into matchIndex (prev + count,
 * never regressing, never exceeding our own log tail), advances nextIndex,
 * then re-evaluates commit — and pipelines the next batch immediately when
 * the follower is still behind, instead of waiting for the heartbeat.
 * Failure applies the conflict hint (or decrements) and retries at once.
 * A higher reply term demotes this node to follower.
 */
raft_status_t raft_handle_append_entries_response(
    raft_node_t *node, raft_node_id_t from, const raft_append_entries_resp_t *resp) {
    if (node == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (resp->term > node->current_term) {
        return become_follower(node, resp->term, 0);
    }
    if (node->role != RAFT_ROLE_LEADER || resp->term < node->current_term) {
        return RAFT_OK;
    }

    raft_peer_state_t *peer = find_peer(node, from);
    if (peer == nullptr) {
        return RAFT_OK;
    }

    raft_index_t last_idx = raft_log_last_index(&node->log);
    if (resp->success) {
        raft_index_t proved = last_idx;
        if (peer->inflight_valid) {
            proved = peer->inflight_prev_index + (raft_index_t)peer->inflight_count;
            peer->inflight_valid = false;
        }
        if (proved > last_idx) {
            proved = last_idx;
        }
        if (proved > peer->match_index) {
            peer->match_index = proved;
        }
        peer->next_index = peer->match_index + 1;

        raft_status_t st = advance_commit_index(node);
        if (st != RAFT_OK) {
            return st;
        }
        if (node->role != RAFT_ROLE_LEADER) {
            return RAFT_OK;
        }
        /* advance_commit_index may finalize joint consensus and rebuild
         * the peer table (freeing the array `peer` points into); re-find
         * the record before touching it again. */
        peer = find_peer(node, from);
        if (peer != nullptr && peer->next_index <= last_idx) {
            return send_peer_replication(node, peer);
        }
        return RAFT_OK;
    }

    if (resp->conflict_index > 0) {
        peer->next_index = resp->conflict_index;
    } else if (peer->next_index > 1) {
        peer->next_index -= 1;
    }
    peer->inflight_valid = false;
    if (peer->next_index <= node->log.snap_index) {
        /* The overlap fix on the follower already accepted prev <
         * snap_index; but nextIndex at/below our snapshot means the
         * follower needs entries we compacted — send the snapshot. */
        return send_peer_replication(node, peer);
    }
    return send_peer_replication(node, peer);
}

/**
 * @brief Handle an inbound InstallSnapshot RPC.
 *
 * A transfer is a *staging epoch* opened by an offset-0 chunk and bound
 * to (leader_id, leader term, last_included_index/term). Continuation
 * chunks (offset > 0) must match the active epoch exactly and be
 * contiguous (offset ≤ bytes staged) — anything else is rejected with
 * RAFT_ERR_INVALID_ARG before any memcpy, so a new leader can never
 * splice its tail onto the previous leader's partial bytes, and a gap
 * can never leave an uninitialized hole. A term increase discards the
 * epoch via become_follower()/reset_snapshot_staging().
 *
 * On the final chunk (done) the staged bytes persist, the log compacts
 * through lastIncludedIndex (a term-matching suffix survives — section
 * 7), commitIndex/lastApplied rise to the boundary, the state machine is
 * restored, and the completed bytes move to the installed retention for
 * onward serving; staging is then reset so no transfer state leaks into
 * the next leader's stream. Snapshots at or below the existing boundary
 * are stale and acknowledged without touching state.
 */
raft_status_t raft_handle_install_snapshot(
    raft_node_t *node, const raft_install_snapshot_req_t *req, raft_install_snapshot_resp_t *resp) {
    if (node == nullptr || req == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (req->data_len > 0 && req->data == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }

    if (req->term > node->current_term) {
        /* Term bump discards any staging epoch from the old leader. */
        raft_status_t st = become_follower(node, req->term, req->leader_id);
        if (st != RAFT_OK) {
            return st;
        }
    }
    *resp = (raft_install_snapshot_resp_t){ .term = node->current_term };
    if (req->term < node->current_term) {
        return RAFT_OK;
    }

    node->leader_id = req->leader_id;
    node->election_elapsed_ms = 0;

    if (req->offset == 0) {
        if (req->last_included_index <= node->log.snap_index) {
            /* Already installed at or past this boundary: ack, touch nothing. */
            return RAFT_OK;
        }
        /* Open a fresh staging epoch for this leader/term/boundary. */
        reset_snapshot_staging(node);
        node->snap_buf_index = req->last_included_index;
        node->snap_buf_term = req->last_included_term;
        node->snap_buf_leader_id = req->leader_id;
        node->snap_buf_leader_term = req->term;
        node->snap_buf_active = true;
    } else {
        /* Continuation must belong to the active epoch and be contiguous.
         * Validated BEFORE the stale-boundary ack below: a stray
         * continuation after done=true (epoch cleared) must be rejected
         * even when its boundary is already installed (scenario 17),
         * whereas an offset-0 retry of an installed snapshot acks OK
         * (scenario 12). */
        if (!node->snap_buf_active ||
            node->snap_buf_leader_id != req->leader_id ||
            node->snap_buf_leader_term != req->term ||
            node->snap_buf_index != req->last_included_index ||
            node->snap_buf_term != req->last_included_term ||
            req->offset > node->snap_buf_len) {
            return RAFT_ERR_INVALID_ARG;
        }
        if (req->last_included_index <= node->log.snap_index) {
            return RAFT_OK;
        }
    }

    if (req->data_len > 0) {
        size_t off = (size_t)req->offset;
        if (SIZE_MAX - req->data_len < off) {
            return RAFT_ERR_INVALID_ARG;
        }
        size_t end = off + req->data_len;
        if (end > node->snap_buf_len) {
            uint8_t *grown = realloc(node->snap_buf, end);
            if (grown == nullptr) {
                return RAFT_ERR_NO_MEMORY;
            }
            node->snap_buf = grown;
            node->snap_buf_len = end;
        }
        memcpy(node->snap_buf + off, req->data, req->data_len);
    }

    if (req->done) {
        if (node->env.persist_snapshot != nullptr) {
            raft_status_t st = node->env.persist_snapshot(
                node->env.ctx, req->last_included_index, req->last_included_term,
                node->snap_buf, node->snap_buf_len, nullptr);
            if (st != RAFT_OK) {
                return st;
            }
        }
        raft_status_t st = raft_log_compact(
            &node->log, req->last_included_index, req->last_included_term);
        if (st != RAFT_OK) {
            return st;
        }

        if (node->commit_index < req->last_included_index) {
            node->commit_index = req->last_included_index;
        }
        if (node->last_applied < req->last_included_index) {
            node->last_applied = req->last_included_index;
        }
        /* Retain the completed bytes for onward serving, then clear the
         * staging epoch so no transfer state leaks into the next stream.
         * (done with data_len==0 and nothing staged installs an empty
         * snapshot — snap_buf_len is 0, never the previous bytes.) */
        st = install_snapshot_bytes(
            node, req->last_included_index, req->last_included_term,
            node->snap_buf, node->snap_buf_len);
        if (st != RAFT_OK) {
            return st;
        }
        if (node->env.restore_snapshot != nullptr) {
            st = node->env.restore_snapshot(
                node->env.ctx, req->last_included_index, req->last_included_term,
                node->installed_snap, node->installed_snap_len);
            if (st != RAFT_OK) {
                return st;
            }
        }
        reset_snapshot_staging(node);
    }
    return RAFT_OK;
}

/**
 * @brief Handle an InstallSnapshot reply as leader.
 *
 * The acknowledging follower now provably holds everything through the
 * snapshot boundary: matchIndex rises to snap_index (never regresses),
 * nextIndex resumes at boundary+1, the outstanding flag clears, commit
 * advancement re-runs (this peer may have been the blocking quorum member),
 * and normal AppendEntries replication resumes for any remaining suffix.
 */
raft_status_t raft_handle_install_snapshot_response(
    raft_node_t *node, raft_node_id_t from, const raft_install_snapshot_resp_t *resp) {
    if (node == nullptr || resp == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (resp->term > node->current_term) {
        return become_follower(node, resp->term, 0);
    }
    if (node->role != RAFT_ROLE_LEADER) {
        return RAFT_OK;
    }

    raft_peer_state_t *peer = find_peer(node, from);
    if (peer == nullptr) {
        return RAFT_OK;
    }
    if (peer->match_index < node->log.snap_index) {
        peer->match_index = node->log.snap_index;
    }
    peer->next_index = peer->match_index + 1;
    peer->sent_snapshot = false;

    raft_status_t st = advance_commit_index(node);
    if (st != RAFT_OK) {
        return st;
    }
    if (node->role != RAFT_ROLE_LEADER) {
        return RAFT_OK;
    }
    /* As in raft_handle_append_entries_response: finalization may have
     * rebuilt (and freed) the peer array, so `peer` must be re-found. */
    peer = find_peer(node, from);
    if (peer != nullptr && peer->next_index <= raft_log_last_index(&node->log)) {
        return send_peer_replication(node, peer);
    }
    return RAFT_OK;
}

/**
 * @brief Current role (NULL reads as follower).
 */
raft_role_t raft_get_role(const raft_node_t *node) {
    return node == nullptr ? RAFT_ROLE_FOLLOWER : node->role;
}

/**
 * @brief Current term (NULL reads as 0).
 */
raft_term_t raft_get_current_term(const raft_node_t *node) {
    return node == nullptr ? 0 : node->current_term;
}

/**
 * @brief Highest committed index (NULL reads as 0).
 */
raft_index_t raft_get_commit_index(const raft_node_t *node) {
    return node == nullptr ? 0 : node->commit_index;
}

/**
 * @brief Known leader id, 0 when unknown (NULL reads as 0).
 */
raft_node_id_t raft_get_leader_id(const raft_node_t *node) {
    return node == nullptr ? 0 : node->leader_id;
}
