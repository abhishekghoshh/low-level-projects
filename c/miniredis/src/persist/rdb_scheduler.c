/*
 * rdb_scheduler.c — periodic save-point evaluation (see rdb_scheduler.h).
 *
 * Ownership: rdb.c owns the actual BGSAVE child (bg_child_pid /
 * bg_save_in_progress) and the last-save timestamp. This scheduler
 * only decides *when* to ask for a background snapshot and performs
 * dirty-counter bookkeeping around fork/reap:
 *   - fork:  dirty_at_fork = config_dirty()
 *   - reap ok: config_dirty_subtract(dirty_at_fork)
 *              (mutations during the snapshot stay dirty)
 *   - reap fail: dirty untouched (next tick retries the rule)
 * Manual BGSAVE interop: if a snapshot is already running (started
 * manually), the tick simply waits — rdb_save_background's own guard
 * is the single-overlap guarantee.
 */
#include <stdio.h>
#include <string.h>

#include "persist/rdb_scheduler.h"
#include "cmd/commands.h"
#include "config.h"
#include "stats/stats.h"
#include "persist/rdb.h"

/** @brief Initialize scheduler state (last save = now, no child). */
void rdb_scheduler_init(rdb_scheduler_t *sched)
{
    if (!sched)
        return;
    memset(sched, 0, sizeof(*sched));
    sched->child_pid = -1;
    sched->last_save_time = time(NULL);
}

/** @brief Nudge the dirty counter (mutations normally do this centrally). */
void rdb_scheduler_mark_dirty(rdb_scheduler_t *sched, int64_t delta)
{
    (void)sched;
    if (delta != 0)
        config_dirty_add((long long)delta);
}

/** @brief Whether one save rule (parallel save_seconds/changes arrays) fires. */
static int rule_triggered(const rdb_scheduler_t *sched, int idx, time_t now)
{
    long secs = server_config.save_seconds[idx];
    long changes = server_config.save_changes[idx];
    if (secs <= 0 || changes <= 0)
        return 0;
    if (config_dirty() < (long long)changes)
        return 0;
    if (now < sched->last_save_time)
        return 0;
    return (uint64_t)(now - sched->last_save_time) >= (uint64_t)secs;
}

/**
 * @brief Periodic timer callback (ae_time_proc): reap, then evaluate.
 * @return Reschedule interval ms (>0 keeps the timer alive).
 */
int rdb_save_timer_cb(ae_event_loop_t *el, long long id, void *client_data)
{
    rdb_scheduler_t *sched = (rdb_scheduler_t *)client_data;
    int exit_status = 0;
    int polled;
    (void)el;
    (void)id;
    if (!sched)
        return 1000;

    /* 1. Completion check for a scheduler-started child.
     * Either poller (100ms cron or this tick) may reap via
     * rdb_poll_child2, which bumps g_stats.rdb_saves and stamps
     * rdb_last_save_time — so completion is detected by that
     * timestamp advancing past our fork-time baseline, not by
     * winning the reap ourselves. */
    if (sched->child_pid > 0) {
        time_t rdb_last = rdb_last_save_time();
        polled = rdb_poll_child2(&exit_status);
        if (polled == 0 && rdb_save_in_progress())
            return 1000; /* still running */
        if (rdb_last > sched->last_save_time) {
            sched->last_save_time = rdb_last;
            sched->saves_completed++;
            /* Only the fork-time mutations are cleared; anything
             * written during the snapshot remains dirty. */
            config_dirty_subtract((long long)sched->dirty_at_fork);
        } else {
            sched->saves_failed++;
        }
        sched->child_pid = -1;
        sched->dirty_at_fork = 0;
        return 1000;
    }

    /* A manual BGSAVE may be running: never overlap it. */
    if (rdb_save_in_progress())
        return 1000;

    if (!server_config.rdb_enabled || server_config.save_count <= 0)
        return 1000;

    /* 2. Evaluate save rules. */
    {
        time_t now = time(NULL);
        int should_save = 0;
        int i;
        /* Rebase last_save_time on the rdb layer's truth after manual
         * saves so rule windows stay accurate. */
        time_t rdb_last = rdb_last_save_time();
        if (rdb_last > sched->last_save_time)
            sched->last_save_time = rdb_last;
        for (i = 0; i < server_config.save_count; i++) {
            if (rule_triggered(sched, i, now)) {
                should_save = 1;
                break;
            }
        }
        if (!should_save)
            return 1000;

        /* 3. Fork the snapshot via rdb.c (single child owner). */
        sched->dirty_at_fork = (int64_t)config_dirty();
        if (rdb_save_background(server_config.dir,
                                server_config.dbfilename, g_db.dict,
                                g_db.expires)) {
            /* rdb.c tracks the pid internally; mark activity so the
             * next tick waits instead of re-firing. The exact pid is
             * recovered via rdb_save_in_progress() on later ticks. */
            sched->child_pid = 1; /* sentinel: child owned by rdb.c */
        } else {
            sched->dirty_at_fork = 0;
            sched->saves_failed++;
            return 1000;
        }
    }
    return 1000;
}

/** @brief Register the 1000ms periodic timer. @return Timer id or -1. */
long long rdb_scheduler_attach(rdb_scheduler_t *sched, ae_event_loop_t *el)
{
    if (!sched || !el)
        return -1;
    return ae_create_timer_event(el, 1000, rdb_save_timer_cb, sched);
}
