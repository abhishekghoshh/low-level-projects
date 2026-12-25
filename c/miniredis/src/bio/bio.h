#ifndef MINIRedis_BIO_H
#define MINIRedis_BIO_H

#include <stddef.h>

/*
 * bio — background I/O thread(s) with a bounded FIFO job queue.
 *
 * The ONLY things BIO workers touch are fully detached allocations:
 *   - BIO_FSYNC:     an open fd (the AOF fd) to fsync()/fdatasync().
 *     The fd is dup()'d before enqueue so the worker never aliases
 *     mutable loop-thread state.
 *   - BIO_LAZY_FREE: a detached allocation (e.g. a freed FLUSHALL
 *     keyspace) whose free() is deferred off the loop thread.
 * RDB snapshots are NOT BIO jobs: they fork() in the persist layer so
 * the child writes a true point-in-time image (documented decision;
 * see docs/05-persistence-rdb-aof.md).
 *
 * Queue is bounded (BIO_QUEUE_MAX): enqueue returns BIO_ERR_FULL when
 * full instead of silently dropping (callers fall back to inline work).
 */
typedef enum {
    BIO_FSYNC = 0,
    BIO_LAZY_FREE
} bio_job_type_t;

#define BIO_OK 0
#define BIO_ERR_FULL (-1)
#define BIO_ERR_NOTINIT (-2)
#define BIO_QUEUE_MAX 256

typedef struct bio_job {
    int type;        /* bio_job_type_t */
    int fd;          /* FSYNC: dup'ed fd to fsync then close (worker-owned) */
    void *ptr;       /* LAZY_FREE: detached heap block to free() */
    size_t size;     /* informational */
    struct bio_job *next;
} bio_job_t;

int bio_init(void);
void bio_shutdown(void);
int bio_submit_fsync(int fd);
int bio_submit_lazy_free(void *ptr, size_t size);
int bio_pending(void);

#endif /* MINIRedis_BIO_H */
