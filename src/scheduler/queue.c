#include "scheduler/queue.h"

#include <errno.h>
#include <stdlib.h>

struct job_queue {
    struct job *admission[CLUSTER_QUEUE_CAPACITY];
    size_t admission_count;
    struct job **backlog; /* Accepted requeues that did not fit, in order. */
    size_t backlog_count;
    size_t backlog_capacity;
};

struct job_queue *job_queue_create(void)
{
    return calloc(1, sizeof(struct job_queue));
}

void job_queue_destroy(struct job_queue *queue)
{
    if (queue == NULL)
        return;
    free(queue->backlog);
    free(queue);
}

static int contains(const struct job_queue *queue, const struct job *job)
{
    for (size_t i = 0; i < queue->admission_count; i++)
        if (queue->admission[i] == job)
            return 1;
    for (size_t i = 0; i < queue->backlog_count; i++)
        if (queue->backlog[i] == job)
            return 1;
    return 0;
}

int job_queue_admit(struct job_queue *queue, struct job *job)
{
    if (queue == NULL || job == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (contains(queue, job)) {
        errno = EEXIST;
        return -1;
    }
    if (queue->admission_count >= CLUSTER_QUEUE_CAPACITY ||
        queue->backlog_count > 0) {
        errno = EAGAIN;
        return -1;
    }
    queue->admission[queue->admission_count++] = job;
    return 0;
}

static int backlog_push(struct job_queue *queue, struct job *job)
{
    if (queue->backlog_count == queue->backlog_capacity) {
        size_t capacity = queue->backlog_capacity == 0 ? 16
                                                       : queue->backlog_capacity * 2;
        struct job **grown = realloc(queue->backlog, capacity * sizeof(*grown));

        if (grown == NULL)
            return -1;
        queue->backlog = grown;
        queue->backlog_capacity = capacity;
    }
    queue->backlog[queue->backlog_count++] = job;
    return 0;
}

int job_queue_requeue(struct job_queue *queue, struct job *job)
{
    if (queue == NULL || job == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (contains(queue, job)) {
        errno = EEXIST;
        return -1;
    }
    /* Keep arrival order: only skip the backlog when it is empty. */
    if (queue->backlog_count == 0 && queue->admission_count < CLUSTER_QUEUE_CAPACITY) {
        queue->admission[queue->admission_count++] = job;
        return 0;
    }
    return backlog_push(queue, job);
}

static void refill_from_backlog(struct job_queue *queue)
{
    size_t moved = 0;

    while (moved < queue->backlog_count &&
           queue->admission_count < CLUSTER_QUEUE_CAPACITY)
        queue->admission[queue->admission_count++] = queue->backlog[moved++];
    for (size_t i = moved; i < queue->backlog_count; i++)
        queue->backlog[i - moved] = queue->backlog[i];
    queue->backlog_count -= moved;
}

int job_queue_remove(struct job_queue *queue, const struct job *job)
{
    if (queue == NULL || job == NULL)
        return 0;
    for (size_t i = 0; i < queue->admission_count; i++) {
        if (queue->admission[i] != job)
            continue;
        for (size_t j = i + 1; j < queue->admission_count; j++)
            queue->admission[j - 1] = queue->admission[j];
        queue->admission_count--;
        refill_from_backlog(queue);
        return 1;
    }
    for (size_t i = 0; i < queue->backlog_count; i++) {
        if (queue->backlog[i] != job)
            continue;
        for (size_t j = i + 1; j < queue->backlog_count; j++)
            queue->backlog[j - 1] = queue->backlog[j];
        queue->backlog_count--;
        return 1;
    }
    return 0;
}

size_t job_queue_length(const struct job_queue *queue)
{
    return queue == NULL ? 0 : queue->admission_count;
}

size_t job_queue_backlog(const struct job_queue *queue)
{
    return queue == NULL ? 0 : queue->backlog_count;
}

/* Returns true when a should be tried before b. */
static int goes_first(const struct job *a, const struct job *b,
                      enum scheduling_algorithm algorithm, uint64_t now_ms)
{
    if (algorithm == SCHEDULING_PRIORITY) {
        unsigned pa = job_effective_priority(a, now_ms);
        unsigned pb = job_effective_priority(b, now_ms);

        if (pa != pb)
            return pa < pb;
    }
    return a->submit_seq < b->submit_seq;
}

static int eligible(const struct job *job)
{
    return job->state == JOB_QUEUED && !job->dispatch_pending;
}

size_t job_queue_order(const struct job_queue *queue,
                       enum scheduling_algorithm algorithm, uint64_t now_ms,
                       struct job **out, size_t max)
{
    size_t count = 0;

    if (queue == NULL)
        return 0;
    for (size_t i = 0; i < queue->admission_count + queue->backlog_count; i++) {
        struct job *job = i < queue->admission_count
                              ? queue->admission[i]
                              : queue->backlog[i - queue->admission_count];
        size_t pos;

        if (!eligible(job))
            continue;
        if (out == NULL) {
            count++;
            continue;
        }
        if (max == 0)
            break;
        if (count == max) {
            /* Buffer full: keep only the best max jobs seen so far. */
            if (!goes_first(job, out[max - 1], algorithm, now_ms))
                continue;
            count--;
        }
        /* Insertion sort keeps the queue (at most ~2K entries) ordered. */
        for (pos = count; pos > 0 && goes_first(job, out[pos - 1], algorithm, now_ms);
             pos--)
            out[pos] = out[pos - 1];
        out[pos] = job;
        count++;
    }
    return count;
}
