#ifndef MINIRedis_RDB_SCHEDULER_H
#define MINIRedis_RDB_SCHEDULER_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "net/ae.h"

/*
 * rdb_scheduler — periodic save-point evaluation (see rdb_scheduler.c).
 *
 * Delegates fork/reap to rdb.c (single child owner: manual BGSAVE and
 * the scheduler can never overlap). Dirty accounting is the config
 * module's counter: on successful reap the scheduler subtracts only
 * the count captured at fork (config_dirty_subtract), so mutations
 * made while the child ran remain dirty for the next cycle.
 */
typedef struct {
    pid_t child_pid;        /* scheduler-started child, -1 = none */
    time_t last_save_time;  /* last successful scheduler snapshot */
    int64_t dirty_at_fork;  /* dirty counter captured at fork */
    uint64_t saves_completed;
    uint64_t saves_failed;
} rdb_scheduler_t;

void rdb_scheduler_init(rdb_scheduler_t *sched);

/* Ask the scheduler to re-evaluate rules on its next timer tick
 * (mutations already bump config_dirty(); this is an explicit nudge
 * used by tests/admin paths). */
void rdb_scheduler_mark_dirty(rdb_scheduler_t *sched, int64_t delta);

/* Register the 1000ms periodic timer. Returns timer id (>=0) or -1. */
long long rdb_scheduler_attach(rdb_scheduler_t *sched, ae_event_loop_t *el);

/* ae_time_proc-compatible callback (also callable directly in tests). */
int rdb_save_timer_cb(ae_event_loop_t *el, long long id, void *client_data);

#endif /* MINIRedis_RDB_SCHEDULER_H */
