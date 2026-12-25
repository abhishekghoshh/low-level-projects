#ifndef MINIRedis_AE_H
#define MINIRedis_AE_H

#include <sys/time.h>

/*
 * ae — tiny event-loop abstraction with two backends:
 *   ae_epoll.c  (Linux)  : epoll(7)
 *   ae_kqueue.c (macOS/BSD): kqueue(2)
 * Both implement this exact API surface; the Makefile picks one by
 * UNAME_S. Starter semantics preserved: a file-event proc returning
 * <=0 disables the event; a timer proc returning >0 reschedules from
 * "now" after that interval (drift tolerated, documented).
 *
 * Timers: milliseconds; proc context is the same `client_data` void*.
 * ae_poll() returns after processing ready events and due timers.
 * The loop is stoppable via ae_stop() which wakes the poll.
 */
#define AE_OK 0
#define AE_ERR (-1)

#define AE_NONE 0
#define AE_READABLE 1
#define AE_WRITABLE 2
#define AE_BARRIER 4

typedef struct ae_event_loop ae_event_loop_t;

/* file proc: mask = AE_READABLE|AE_WRITABLE fired; return >0 keep, <=0 disable */
typedef void (*ae_file_proc)(ae_event_loop_t *el, int fd, void *client_data,
                             int mask);
typedef int (*ae_time_proc)(ae_event_loop_t *el, long long id,
                            void *client_data);

struct ae_fired_event {
    int fd;
    int mask;
};

typedef struct ae_timer_event {
    long long id;
    struct timeval when;
    ae_time_proc proc;
    void *client_data;
    struct ae_timer_event *next;
} ae_timer_event_t;

ae_event_loop_t *ae_create(void);
void ae_delete(ae_event_loop_t *el);
int ae_stop_flag(ae_event_loop_t *el); /* 1 when stop requested */
void ae_stop(ae_event_loop_t *el);
int ae_create_file_event(ae_event_loop_t *el, int fd, int mask,
                         ae_file_proc proc, void *client_data);
void ae_delete_file_event(ae_event_loop_t *el, int fd, int mask);
long long ae_create_timer_event(ae_event_loop_t *el, long long milliseconds,
                                ae_time_proc proc, void *client_data);
int ae_delete_timer_event(ae_event_loop_t *el, long long id);
int ae_poll(ae_event_loop_t *el, struct timeval *tvp);
void ae_process_timers(ae_event_loop_t *el);

/* Internal shared helpers (defined in each backend identically). */
long long ae_now_ms(void);
void ae_add_ms_to(struct timeval *tv, long long ms);

#endif /* MINIRedis_AE_H */
