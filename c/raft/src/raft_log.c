#include "raft_internal.h"

#include <stdlib.h>
#include <string.h>

/**
 * @file raft_log.c
 * @brief In-memory replicated log with snapshot compaction (paper section 7).
 *
 * The log stores absolute-indexed entries after a compacted prefix. It
 * owns deep copies of all payloads and knows nothing about durability:
 * raft_core.c invokes the caller's persist_* hooks around every mutation
 * here, so this module stays a pure, easily unit-testable container.
 */

/**
 * @brief Deep-copy one entry's payload into `dst` (header copied by value).
 * @return RAFT_OK, or RAFT_ERR_NO_MEMORY leaving dst->data NULL.
 */
static raft_status_t clone_entry_data(raft_entry_t *dst, const raft_entry_t *src) {
    *dst = *src;
    dst->data = nullptr;
    if (src->data_len > 0) {
        if (src->data == nullptr) {
            dst->data_len = 0;
            return RAFT_OK;
        }
        uint8_t *copy = malloc(src->data_len);
        if (copy == nullptr) {
            return RAFT_ERR_NO_MEMORY;
        }
        memcpy(copy, src->data, src->data_len);
        dst->data = copy;
    }
    return RAFT_OK;
}

/**
 * @brief Free the payloads of items[start..end) and NULL their pointers.
 *
 * Header fields are left intact so a failed clone or a truncate never
 * leaves a dangling data pointer behind.
 */
static void free_entries_range(raft_entry_t *items, size_t start, size_t end) {
    for (size_t i = start; i < end; ++i) {
        free((void *)items[i].data);
        items[i].data = nullptr;
    }
}

/**
 * @brief Initialise an empty log whose first index will be 1.
 * @param log Log to initialise (overwritten wholesale).
 */
void raft_log_init(raft_log_t *log) {
    *log = (raft_log_t){
        .items = nullptr,
        .count = 0,
        .capacity = 0,
        .base_index = 1,
        .snap_term = 0,
        .snap_index = 0
    };
}

/**
 * @brief Free all owned payloads and storage, then re-initialise.
 * @param log Log to destroy; NULL is a no-op.
 */
void raft_log_destroy(raft_log_t *log) {
    if (log == nullptr) {
        return;
    }
    free_entries_range(log->items, 0, log->count);
    free(log->items);
    raft_log_init(log);
}

/**
 * @brief Index of the last entry the log holds.
 * @return snap_index when the log is empty (the snapshot is the tail).
 */
raft_index_t raft_log_last_index(const raft_log_t *log) {
    if (log->count == 0) {
        return log->snap_index;
    }
    return log->base_index + log->count - 1;
}

/**
 * @brief Term of the last entry the log holds.
 * @return snap_term when the log is empty.
 */
raft_term_t raft_log_last_term(const raft_log_t *log) {
    if (log->count == 0) {
        return log->snap_term;
    }
    return log->items[log->count - 1].term;
}

/**
 * @brief Look up the term at an absolute log index.
 *
 * Index 0 (the imaginary start-of-log entry) and snap_index resolve to
 * their boundary terms; anything compacted away or past the tail fails.
 *
 * @param log Log to query.
 * @param index Absolute index.
 * @param out_term Receives the term on success.
 * @return true when the term is known, false otherwise.
 */
bool raft_log_term_at(const raft_log_t *log, raft_index_t index, raft_term_t *out_term) {
    if (out_term == nullptr) {
        return false;
    }
    if (index == 0) {
        *out_term = 0;
        return true;
    }
    if (index == log->snap_index) {
        *out_term = log->snap_term;
        return true;
    }
    if (index < log->base_index || index > raft_log_last_index(log)) {
        return false;
    }
    *out_term = log->items[index - log->base_index].term;
    return true;
}

/**
 * @brief Borrowed pointer to the entry at an absolute index.
 * @return Entry pointer (valid until the next mutation), or NULL when absent.
 */
const raft_entry_t *raft_log_get(const raft_log_t *log, raft_index_t index) {
    if (index < log->base_index || index > raft_log_last_index(log)) {
        return nullptr;
    }
    return &log->items[index - log->base_index];
}

/**
 * @brief Append a deep copy of `entry` at the next index.
 *
 * The caller-supplied index field is ignored: the log position is the
 * authority, which keeps leaders and followers consistent even if a peer
 * sends a stale index hint. On allocation failure the log is unchanged.
 *
 * @param log Log to extend.
 * @param entry Entry to copy (payload borrowed during the call).
 * @return RAFT_OK or RAFT_ERR_NO_MEMORY.
 */
raft_status_t raft_log_append(raft_log_t *log, const raft_entry_t *entry) {
    if (log->count == log->capacity) {
        size_t new_cap = log->capacity == 0 ? 64 : log->capacity * 2;
        if (new_cap < log->capacity) {
            return RAFT_ERR_NO_MEMORY;
        }
        raft_entry_t *grown = realloc(log->items, new_cap * sizeof(raft_entry_t));
        if (grown == nullptr) {
            return RAFT_ERR_NO_MEMORY;
        }
        log->items = grown;
        log->capacity = new_cap;
    }
    raft_entry_t copy = {0};
    raft_status_t st = clone_entry_data(&copy, entry);
    if (st != RAFT_OK) {
        return st;
    }
    copy.index = raft_log_last_index(log) + 1;
    log->items[log->count++] = copy;
    return RAFT_OK;
}

/**
 * @brief Discard every entry from `index` onward.
 *
 * Used when AppendEntries proves a suffix conflicts with the leader's log
 * (paper section 5.3): the suffix is uncommitted by construction, so
 * discarding it cannot lose committed state.
 *
 * @param log Log to truncate.
 * @param index First discarded index.
 * @return RAFT_OK (also when already past the tail), RAFT_ERR_LOG_COMPACTED
 *         when `index` is at or below the snapshot boundary.
 */
raft_status_t raft_log_truncate_from(raft_log_t *log, raft_index_t index) {
    if (index <= log->snap_index) {
        return RAFT_ERR_LOG_COMPACTED;
    }
    if (index > raft_log_last_index(log)) {
        return RAFT_OK;
    }
    size_t keep = (size_t)(index - log->base_index);
    free_entries_range(log->items, keep, log->count);
    log->count = keep;
    return RAFT_OK;
}

/**
 * @brief Discard the prefix through `new_snap_index`, moving the boundary.
 *
 * Entries after the boundary are retained verbatim (paper section 7: a
 * follower receiving a snapshot keeps a matching suffix). No-op when the
 * boundary would not advance, which makes stale/filtered snapshot
 * receipts safe to pass straight through.
 *
 * @param log Log to compact.
 * @param new_snap_index Last index covered by the snapshot.
 * @param new_snap_term Term of new_snap_index.
 * @return RAFT_OK always (compaction is total over the covered prefix).
 */
raft_status_t raft_log_compact(
    raft_log_t *log, raft_index_t new_snap_index, raft_term_t new_snap_term) {
    if (new_snap_index <= log->snap_index) {
        return RAFT_OK;
    }
    raft_index_t last = raft_log_last_index(log);
    if (new_snap_index >= last) {
        free_entries_range(log->items, 0, log->count);
        log->count = 0;
        log->snap_index = new_snap_index;
        log->snap_term = new_snap_term;
        log->base_index = new_snap_index + 1;
        return RAFT_OK;
    }
    size_t drop = (size_t)(new_snap_index - log->base_index + 1);
    free_entries_range(log->items, 0, drop);
    size_t remaining = log->count - drop;
    memmove(log->items, log->items + drop, remaining * sizeof(raft_entry_t));
    log->count = remaining;
    log->snap_index = new_snap_index;
    log->snap_term = new_snap_term;
    log->base_index = new_snap_index + 1;
    return RAFT_OK;
}
