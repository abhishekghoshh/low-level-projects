/*
 * ae_epoll.c — Linux backend: epoll(7) (see ae.h).
 *
 * File events are level-triggered (Redis-compatible simplicity);
 * timers share the same list-based scheduler as the kqueue backend
 * (drift-ok rescheduling from "now"; proc >0 re-arms, <=0 disables).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "net/ae.h"
#include "mem/mem.h"

#define AE_MAX_EVENTS 1024
#define AE_NUM_FOR_EVENT 2 /* slot 0 = read proc, 1 = write proc */

typedef struct ae_file_event {
    int mask;
    ae_file_proc rfile_proc;
    ae_file_proc wfile_proc;
    void *client_data;
} ae_file_event_t;

struct ae_event_loop {
    int epfd;
    ae_file_event_t *events; /* indexed by fd, lazily grown */
    int set_size;
    int maxfd;
    int stop;
    long long next_timer_id;
    ae_timer_event_t *timers;
    ae_file_event_t *fired; /* scratch */
    struct epoll_event *ep_events;
};

/** @brief Monotonic milliseconds (CLOCK_MONOTONIC). */
long long ae_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/** @brief Add milliseconds to a timeval (in place). */
void ae_add_ms_to(struct timeval *tv, long long ms)
{
    time_t sec = (time_t)(ms / 1000);
    long usec = (long)((ms % 1000) * 1000);
    tv->tv_sec += sec;
    tv->tv_usec += usec;
    while (tv->tv_usec >= 1000000) {
        tv->tv_usec -= 1000000;
        tv->tv_sec++;
    }
}

/** @brief Grow the fd-indexed array so `fd` is addressable. */
static int ensure_fd_capacity(ae_event_loop_t *el, int fd)
{
    if (fd < el->set_size)
        return 1;
    {
        int newsize = el->set_size ? el->set_size : 64;
        ae_file_event_t *nevents;
        while (newsize <= fd)
            newsize *= 2;
        nevents = (ae_file_event_t *)zrealloc(
            el->events, sizeof(ae_file_event_t) * (size_t)newsize);
        memset(nevents + el->set_size, 0,
               sizeof(ae_file_event_t) * (size_t)(newsize - el->set_size));
        el->events = nevents;
        el->set_size = newsize;
        return 1;
    }
}

/** @brief Create an event loop (epoll backend). */
ae_event_loop_t *ae_create(void)
{
    ae_event_loop_t *el = (ae_event_loop_t *)zcalloc(sizeof(ae_event_loop_t));
    el->epfd = epoll_create1(0);
    if (el->epfd < 0) {
        zfree(el);
        return NULL;
    }
    el->set_size = 0;
    el->events = NULL;
    el->maxfd = -1;
    el->stop = 0;
    el->next_timer_id = 1;
    el->timers = NULL;
    el->ep_events =
        (struct epoll_event *)zmalloc(sizeof(struct epoll_event) * AE_MAX_EVENTS);
    return el;
}

/** @brief Destroy an event loop, freeing all registrations. */
void ae_delete(ae_event_loop_t *el)
{
    if (!el)
        return;
    close(el->epfd);
    /* free timers */
    while (el->timers) {
        ae_timer_event_t *t = el->timers;
        el->timers = t->next;
        zfree(t);
    }
    zfree(el->events);
    zfree(el->ep_events);
    zfree(el);
}

/** @brief Whether ae_stop() was requested. */
int ae_stop_flag(ae_event_loop_t *el)
{
    return el ? el->stop : 1;
}

/** @brief Request loop exit at the next poll boundary. */
void ae_stop(ae_event_loop_t *el)
{
    if (el)
        el->stop = 1;
}

/** @brief Register/modify a file event (mask bits AE_READABLE/AE_WRITABLE). */
int ae_create_file_event(ae_event_loop_t *el, int fd, int mask,
                         ae_file_proc proc, void *client_data)
{
    ae_file_event_t *fe;
    struct epoll_event ee;
    int op;
    if (fd < 0)
        return AE_ERR;
    (void)ensure_fd_capacity(el, fd);
    fe = &el->events[fd];
    if (mask & AE_READABLE)
        fe->rfile_proc = proc;
    if (mask & AE_WRITABLE)
        fe->wfile_proc = proc;
    fe->mask = fe->mask | mask;
    if (client_data)
        fe->client_data = client_data;
    if (fd > el->maxfd)
        el->maxfd = fd;

    memset(&ee, 0, sizeof(ee));
    ee.data.fd = fd;
    ee.events = 0;
    if (fe->mask & AE_READABLE)
        ee.events |= EPOLLIN;
    if (fe->mask & AE_WRITABLE)
        ee.events |= EPOLLOUT;
    ee.events |= EPOLLERR | EPOLLHUP;
    op = fe->mask == mask ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    /* if this fd was previously deleted (mask was 0) op ADD; the check
     * above is approximate — EPOLL_CTL_MOD on a fresh fd fails, so
     * fall back to ADD on ENOENT. */
    if (epoll_ctl(el->epfd, op, fd, &ee) == -1) {
        if (op == EPOLL_CTL_MOD && epoll_ctl(el->epfd, EPOLL_CTL_ADD, fd, &ee) == -1)
            return AE_ERR;
        if (op == EPOLL_CTL_ADD && errno == EEXIST &&
            epoll_ctl(el->epfd, EPOLL_CTL_MOD, fd, &ee) == -1)
            return AE_ERR;
    }
    return AE_OK;
}

/** @brief Deregister file-event bits (removes from epoll when empty). */
void ae_delete_file_event(ae_event_loop_t *el, int fd, int mask)
{
    ae_file_event_t *fe;
    struct epoll_event ee;
    if (fd < 0 || fd >= el->set_size)
        return;
    fe = &el->events[fd];
    if (fe->mask == AE_NONE)
        return;
    fe->mask = fe->mask & (~mask);
    if (fe->mask == AE_NONE) {
        (void)epoll_ctl(el->epfd, EPOLL_CTL_DEL, fd, NULL);
    } else {
        memset(&ee, 0, sizeof(ee));
        ee.data.fd = fd;
        ee.events = EPOLLERR | EPOLLHUP;
        if (fe->mask & AE_READABLE)
            ee.events |= EPOLLIN;
        if (fe->mask & AE_WRITABLE)
            ee.events |= EPOLLOUT;
        (void)epoll_ctl(el->epfd, EPOLL_CTL_MOD, fd, &ee);
    }
}

/** @brief Create a timer firing in `milliseconds` (then per proc return). */
long long ae_create_timer_event(ae_event_loop_t *el, long long milliseconds,
                                ae_time_proc proc, void *client_data)
{
    ae_timer_event_t *te = (ae_timer_event_t *)zmalloc(sizeof(ae_timer_event_t));
    long long id = el->next_timer_id++;
    te->id = id;
    te->proc = proc;
    te->client_data = client_data;
    gettimeofday(&te->when, NULL);
    ae_add_ms_to(&te->when, milliseconds);
    te->next = el->timers;
    el->timers = te;
    return id;
}

/** @brief Cancel a pending timer by id. @return 1 when found. */
int ae_delete_timer_event(ae_event_loop_t *el, long long id)
{
    ae_timer_event_t **pp = &el->timers;
    while (*pp) {
        if ((*pp)->id == id) {
            ae_timer_event_t *t = *pp;
            *pp = t->next;
            zfree(t);
            return 1;
        }
        pp = &(*pp)->next;
    }
    return 0;
}

/** @brief Fire all due timers; reschedule those returning >0 from now. */
void ae_process_timers(ae_event_loop_t *el)
{
    struct timeval nowtv;
    ae_timer_event_t *t, *next;
    gettimeofday(&nowtv, NULL);
    t = el->timers;
    while (t) {
        next = t->next;
        if (t->when.tv_sec < nowtv.tv_sec ||
            (t->when.tv_sec == nowtv.tv_sec &&
             t->when.tv_usec <= nowtv.tv_usec)) {
            int retval = t->proc(el, t->id, t->client_data);
            if (retval > 0) {
                gettimeofday(&t->when, NULL);
                ae_add_ms_to(&t->when, retval);
            } else {
                /* unlink + free */
                ae_timer_event_t **pp = &el->timers;
                while (*pp && *pp != t)
                    pp = &(*pp)->next;
                if (*pp == t)
                    *pp = t->next;
                zfree(t);
            }
        }
        t = next;
    }
}

/** @brief Milliseconds until the earliest timer (or -1 when none). */
static long long ae_next_timer_ms(ae_event_loop_t *el)
{
    ae_timer_event_t *t;
    long long now = ae_now_ms();
    long long best = -1;
    for (t = el->timers; t; t = t->next) {
        long long when =
            (long long)t->when.tv_sec * 1000LL + t->when.tv_usec / 1000;
        long long delta = when - now;
        if (best < 0 || delta < best)
            best = delta;
    }
    return best;
}

/**
 * @brief Poll once: wait via epoll (timeout = min(tvp, next timer)),
 *        dispatch ready file events, then process due timers.
 */
int ae_poll(ae_event_loop_t *el, struct timeval *tvp)
{
    int timeout_ms;
    long long call_timeout = -1;
    long long timer_ms;
    int nready, i;

    if (tvp) {
        call_timeout =
            (long long)tvp->tv_sec * 1000LL + tvp->tv_usec / 1000;
    }
    timer_ms = ae_next_timer_ms(el);
    if (timer_ms >= 0 && (call_timeout < 0 || timer_ms < call_timeout))
        call_timeout = timer_ms;
    timeout_ms = call_timeout < 0 ? -1 : (int)call_timeout;

    nready = epoll_wait(el->epfd, el->ep_events, AE_MAX_EVENTS, timeout_ms);
    for (i = 0; i < nready; i++) {
        struct epoll_event *e = &el->ep_events[i];
        int fd = e->data.fd;
        ae_file_event_t *fe;
        int mask = 0;
        if (fd < 0 || fd >= el->set_size)
            continue;
        fe = &el->events[fd];
        if (e->events & (EPOLLIN | EPOLLHUP | EPOLLERR))
            mask |= AE_READABLE;
        if (e->events & EPOLLOUT)
            mask |= AE_WRITABLE;
        if (mask & AE_READABLE && fe->rfile_proc) {
            fe->rfile_proc(el, fd, fe->client_data, mask);
        }
        /* re-fetch: the read proc may have deleted the event */
        if (fd < el->set_size) {
            fe = &el->events[fd];
            if ((mask & AE_WRITABLE) &&
                (fe->mask & AE_WRITABLE) && fe->wfile_proc)
                fe->wfile_proc(el, fd, fe->client_data, AE_WRITABLE);
        }
    }
    ae_process_timers(el);
    return nready;
}
