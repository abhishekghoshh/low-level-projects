#include "raft_internal.h"

#include <stdlib.h>
#include <string.h>

/**
 * @file raft_membership.c
 * @brief Cluster membership and joint-consensus quorum arithmetic (paper section 6).
 *
 * Owns the voter sets (C_old and, during a transition, C_new) and answers
 * the only two questions raft_core.c asks of them: "do we have a quorum
 * under predicate P?" and "what is the highest index a quorum holds?". All
 * arrays are deep-copied on the way in and freed on replacement/destroy.
 */

/**
 * @brief Linear membership test; voter sets are small (tens at most).
 * @return true when `id` appears in list[0..count).
 */
static bool id_in_list(const raft_node_id_t *list, size_t count, raft_node_id_t id) {
    for (size_t i = 0; i < count; ++i) {
        if (list[i] == id) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Heap-duplicate an id array (NULL when count is 0 or allocation fails).
 */
static raft_node_id_t *dup_ids(const raft_node_id_t *src, size_t count) {
    if (count == 0) {
        return nullptr;
    }
    raft_node_id_t *dst = malloc(count * sizeof(raft_node_id_t));
    if (dst != nullptr) {
        memcpy(dst, src, count * sizeof(raft_node_id_t));
    }
    return dst;
}

/**
 * @brief Initialise an empty (voter-less) membership.
 * @param m Membership to initialise (overwritten wholesale).
 */
void raft_membership_init(raft_membership_t *m) {
    *m = (raft_membership_t){0};
}

/**
 * @brief Free owned voter arrays and re-initialise.
 * @param m Membership to destroy; NULL is a no-op.
 */
void raft_membership_destroy(raft_membership_t *m) {
    if (m == nullptr) {
        return;
    }
    free(m->voters);
    free(m->next_voters);
    raft_membership_init(m);
}

/**
 * @brief Replace the membership with a deep copy of `cfg`.
 *
 * joint_active follows directly from next_voter_count > 0. The previous
 * arrays are freed only after both new copies succeed, so a failed call
 * leaves the old membership fully intact. pending_config_index is the
 * caller's concern and is deliberately not touched here.
 *
 * @param m Membership to replace.
 * @param cfg New configuration; voters borrowed during the call.
 * @return RAFT_OK, RAFT_ERR_INVALID_ARG (NULL cfg, no voters, a zero voter
 *         ID, or a duplicate within either set), RAFT_ERR_NO_MEMORY.
 */
static bool voters_valid(const raft_node_id_t *ids, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (ids[i] == 0) {
            return false;
        }
        for (size_t j = i + 1; j < count; ++j) {
            if (ids[i] == ids[j]) {
                return false;
            }
        }
    }
    return true;
}

raft_status_t raft_membership_set_config(
    raft_membership_t *m, const raft_cluster_config_t *cfg) {
    if (cfg == nullptr || cfg->voter_count == 0 || cfg->voters == nullptr) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (!voters_valid(cfg->voters, cfg->voter_count)) {
        return RAFT_ERR_INVALID_ARG;
    }
    if (cfg->next_voter_count > 0 &&
        (cfg->next_voters == nullptr || !voters_valid(cfg->next_voters, cfg->next_voter_count))) {
        return RAFT_ERR_INVALID_ARG;
    }
    raft_node_id_t *v = dup_ids(cfg->voters, cfg->voter_count);
    if (v == nullptr) {
        return RAFT_ERR_NO_MEMORY;
    }
    raft_node_id_t *nv = nullptr;
    if (cfg->next_voter_count > 0) {
        if (cfg->next_voters == nullptr) {
            free(v);
            return RAFT_ERR_INVALID_ARG;
        }
        nv = dup_ids(cfg->next_voters, cfg->next_voter_count);
        if (nv == nullptr) {
            free(v);
            return RAFT_ERR_NO_MEMORY;
        }
    }
    free(m->voters);
    free(m->next_voters);
    m->voters = v;
    m->voter_count = cfg->voter_count;
    m->next_voters = nv;
    m->next_voter_count = cfg->next_voter_count;
    m->joint_active = (cfg->next_voter_count > 0);
    return RAFT_OK;
}

/**
 * @brief Whether `id` may vote under the active configuration.
 *
 * During joint consensus both sets vote (paper section 6: majorities of
 * both C_old and C_new are required), so membership is the union.
 */
bool raft_membership_is_voter(const raft_membership_t *m, raft_node_id_t id) {
    if (id_in_list(m->voters, m->voter_count, id)) {
        return true;
    }
    return m->joint_active && id_in_list(m->next_voters, m->next_voter_count, id);
}

/**
 * @brief Majority test for one voter group under caller predicate `pred`.
 *
 * Self counts when it belongs to the group (the caller asserts its own
 * vote/match implicitly). An empty group is vacuously a quorum, which
 * keeps single-group configurations uniform with the joint path.
 */
static bool group_has_quorum(
    const raft_node_id_t *voters, size_t voter_count,
    const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, bool (*pred)(const raft_peer_state_t *p, void *ctx), void *ctx) {
    if (voter_count == 0) {
        return true;
    }
    size_t votes = 0;
    if (id_in_list(voters, voter_count, self_id)) {
        votes += 1;
    }
    for (size_t i = 0; i < peer_count; ++i) {
        if (id_in_list(voters, voter_count, peers[i].id) && pred(&peers[i], ctx)) {
            votes += 1;
        }
    }
    return votes > (voter_count / 2);
}

/**
 * @brief Joint-aware quorum test (majority of C_old and of C_new when joint).
 * @param m Active membership.
 * @param peers Leader peer records (self excluded).
 * @param peer_count Number of peer records.
 * @param self_id This node's id.
 * @param pred Qualifies a peer (e.g. vote_granted, or match_index >= target).
 * @param ctx Opaque predicate context.
 * @return true when every governing group holds a majority.
 */
bool raft_membership_has_quorum(
    const raft_membership_t *m, const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, bool (*pred)(const raft_peer_state_t *p, void *ctx), void *ctx) {
    bool ok_old = group_has_quorum(
        m->voters, m->voter_count, peers, peer_count, self_id, pred, ctx);
    if (!m->joint_active) {
        return ok_old;
    }
    bool ok_new = group_has_quorum(
        m->next_voters, m->next_voter_count, peers, peer_count, self_id, pred, ctx);
    return ok_old && ok_new;
}

/** @brief Predicate context for group_agreed_index: peers holding `target`. */
typedef struct {
    raft_index_t target;
} match_ctx_t;

/**
 * @brief Peer predicate: match_index has reached the candidate target.
 */
static bool peer_matches(const raft_peer_state_t *p, void *raw) {
    const match_ctx_t *c = raw;
    return p->match_index >= c->target;
}

/**
 * @brief Highest index held by a majority of one voter group.
 *
 * Every peer matchIndex — and the leader's own self_match — is tried as a
 * candidate; a candidate wins when a strict majority of the group holds
 * at least it. Including self_match is what lets a single-voter cluster
 * commit at all (there are no peers to nominate the index).
 */
static raft_index_t group_agreed_index(
    const raft_node_id_t *voters, size_t voter_count,
    const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, raft_index_t self_match, raft_index_t floor_idx) {
    raft_index_t best = floor_idx;
    const bool self_votes = id_in_list(voters, voter_count, self_id);
    for (size_t pass = 0; pass <= peer_count; ++pass) {
        raft_index_t cand = (pass == peer_count)
            ? self_match
            : peers[pass].match_index;
        if (cand <= best) {
            continue;
        }
        match_ctx_t ctx = { .target = cand };
        size_t count = (self_votes && self_match >= cand) ? 1 : 0;
        for (size_t j = 0; j < peer_count; ++j) {
            if (id_in_list(voters, voter_count, peers[j].id) && peer_matches(&peers[j], &ctx)) {
                count += 1;
            }
        }
        if (voter_count > 0 && count > (voter_count / 2)) {
            best = cand;
        }
    }
    return best;
}

/**
 * @brief Highest index a quorum is known to hold (joint-aware).
 *
 * Under joint consensus the result is the minimum of the per-group
 * indices, because both majorities must hold the entry before it may be
 * committed (paper section 6).
 *
 * @param m Active membership.
 * @param peers Leader peer records (self excluded).
 * @param peer_count Number of peer records.
 * @param self_id Leader id.
 * @param self_match_index Leader's own last log index.
 * @return Agreed commit candidate, never exceeding any peer's matchIndex
 *         unless self alone forms the quorum.
 */
raft_index_t raft_membership_commit_index(
    const raft_membership_t *m, const raft_peer_state_t *peers, size_t peer_count,
    raft_node_id_t self_id, raft_index_t self_match_index) {
    raft_index_t old_idx = group_agreed_index(
        m->voters, m->voter_count, peers, peer_count, self_id, self_match_index, 0);
    if (!m->joint_active) {
        return old_idx;
    }
    raft_index_t new_idx = group_agreed_index(
        m->next_voters, m->next_voter_count, peers, peer_count, self_id, self_match_index, 0);
    return old_idx < new_idx ? old_idx : new_idx;
}
