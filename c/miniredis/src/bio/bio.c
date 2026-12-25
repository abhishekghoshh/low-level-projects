/*
 * bio.c — one worker thread draining a bounded FIFO queue (see bio.h).
 *
 * Synchronization: mutex + condition variables guarding the queue.
 * Workers NEVER touch the keyspace, used_memory counters, or any
 * loop-thread state; jobs carry only detached fds/allocations.
 * bio_shutdown() drains the queue (jobs are fast) then joins.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bio/bio.h"

static pthread_mutex_t bio_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bio_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t bio_not_full = PTHREAD_COND_INITIALIZER;
static bio_job_t *bio_head = NULL;
static bio_job_t *bio_tail = NULL;
static int bio_count = 0;
static int bio_running = 0;
static pthread_t bio_thread;
static int bio_inited = 0;

/** @brief Execute one job (worker thread). */
static void bio_run_job(bio_job_t *job)
{
    if (job->type == BIO_FSYNC) {
        if (job->fd >= 0) {
            (void)fsync(job->fd);
            (void)close(job->fd);
        }
    } else if (job->type == BIO_LAZY_FREE) {
        free(job->ptr);
    }
}

/** @brief Worker loop: wait for jobs, run them FIFO, exit on shutdown. */
static void *bio_worker(void *arg)
{
    (void)arg;
    for (;;) {
        bio_job_t *job;
        pthread_mutex_lock(&bio_mutex);
        while (bio_running && bio_count == 0)
            pthread_cond_wait(&bio_not_empty, &bio_mutex);
        if (!bio_running && bio_count == 0) {
            pthread_mutex_unlock(&bio_mutex);
            break;
        }
        job = bio_head;
        bio_head = job->next;
        if (!bio_head)
            bio_tail = NULL;
        bio_count--;
        pthread_cond_signal(&bio_not_full);
        pthread_mutex_unlock(&bio_mutex);
        bio_run_job(job);
        free(job);
    }
    return NULL;
}

/** @brief Start the BIO worker thread. @return 1 on success, 0 on failure. */
int bio_init(void)
{
    if (bio_inited)
        return 1;
    bio_running = 1;
    if (pthread_create(&bio_thread, NULL, bio_worker, NULL) != 0) {
        bio_running = 0;
        return 0;
    }
    bio_inited = 1;
    return 1;
}

/** @brief Stop the worker after draining queued jobs; join it. */
void bio_shutdown(void)
{
    if (!bio_inited)
        return;
    pthread_mutex_lock(&bio_mutex);
    bio_running = 0;
    pthread_cond_broadcast(&bio_not_empty);
    pthread_mutex_unlock(&bio_mutex);
    pthread_join(bio_thread, NULL);
    /* drain any stragglers (should be none: worker exits when empty) */
    pthread_mutex_lock(&bio_mutex);
    while (bio_head) {
        bio_job_t *job = bio_head;
        bio_head = job->next;
        bio_count--;
        pthread_mutex_unlock(&bio_mutex);
        bio_run_job(job);
        free(job);
        pthread_mutex_lock(&bio_mutex);
    }
    bio_tail = NULL;
    pthread_mutex_unlock(&bio_mutex);
    bio_inited = 0;
}

/** @brief Enqueue an fsync job for a dup'ed fd (caller transfers ownership). */
static int bio_enqueue(bio_job_t *job)
{
    int rc = BIO_OK;
    pthread_mutex_lock(&bio_mutex);
    if (!bio_inited) {
        pthread_mutex_unlock(&bio_mutex);
        return BIO_ERR_NOTINIT;
    }
    if (bio_count >= BIO_QUEUE_MAX) {
        pthread_mutex_unlock(&bio_mutex);
        return BIO_ERR_FULL;
    }
    if (bio_tail)
        bio_tail->next = job;
    else
        bio_head = job;
    bio_tail = job;
    job->next = NULL;
    bio_count++;
    pthread_cond_signal(&bio_not_empty);
    pthread_mutex_unlock(&bio_mutex);
    return rc;
}

/**
 * @brief Submit an fsync job. The fd is dup()'d synchronously (loop
 *        thread) so the worker owns an independent descriptor.
 * @return BIO_OK, BIO_ERR_FULL (queue full — caller should fsync inline),
 *         or BIO_ERR_NOTINIT.
 */
int bio_submit_fsync(int fd)
{
    bio_job_t *job;
    int dupfd;
    if (fd < 0)
        return BIO_ERR_NOTINIT;
    dupfd = dup(fd);
    if (dupfd < 0)
        return BIO_ERR_NOTINIT;
    job = (bio_job_t *)calloc(1, sizeof(bio_job_t));
    if (!job) {
        close(dupfd);
        return BIO_ERR_NOTINIT;
    }
    job->type = BIO_FSYNC;
    job->fd = dupfd;
    if (bio_enqueue(job) != BIO_OK) {
        /* queue full: caller falls back; we keep the dup for them? No —
         * safest is to fsync+close inline here is wrong-thread-of-fd...
         * fdatasync on the dup is safe from any thread (independent
         * descriptor), so do it inline and report FULL. */
        (void)fsync(dupfd);
        (void)close(dupfd);
        free(job);
        return BIO_ERR_FULL;
    }
    return BIO_OK;
}

/**
 * @brief Submit a lazy-free job for a detached (non-zmalloc) block.
 *        On failure the caller retains ownership and must free it.
 */
int bio_submit_lazy_free(void *ptr, size_t size)
{
    bio_job_t *job = (bio_job_t *)calloc(1, sizeof(bio_job_t));
    int rc;
    if (!job)
        return BIO_ERR_NOTINIT;
    job->type = BIO_LAZY_FREE;
    job->ptr = ptr;
    job->size = size;
    rc = bio_enqueue(job);
    if (rc != BIO_OK)
        free(job);
    return rc;
}

/** @brief Number of jobs currently queued (diagnostic). */
int bio_pending(void)
{
    int n;
    pthread_mutex_lock(&bio_mutex);
    n = bio_count;
    pthread_mutex_unlock(&bio_mutex);
    return n;
}
