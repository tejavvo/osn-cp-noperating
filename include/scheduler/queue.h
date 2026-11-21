#ifndef SCHEDULER_QUEUE_H
#define SCHEDULER_QUEUE_H

#include <stddef.h>
#include <stdint.h>

#include "scheduler/jobs.h"

/* Bounded submission queue plus an internal recovery backlog. Entries are
 * borrowed job pointers owned by the job table. Not thread-safe: callers hold
 * the scheduler state lock.
 */
struct job_queue;

struct job_queue *job_queue_create(void);
void job_queue_destroy(struct job_queue *queue);

/* Admit a new submission. Fails with -1/EAGAIN (QUEUE_FULL) when the admission
 * queue holds CLUSTER_QUEUE_CAPACITY entries or the recovery backlog is
 * nonempty. Never blocks. The queue is unchanged on failure. A job that is
 * already queued fails with EEXIST, here and in job_queue_requeue().
 */
int job_queue_admit(struct job_queue *queue, struct job *job);

/* Put an already accepted job back. Never drops it: when the admission queue is
 * full it goes to the recovery backlog and moves in as space frees up.
 * Returns 0, or -1 with errno ENOMEM or EEXIST.
 */
int job_queue_requeue(struct job_queue *queue, struct job *job);

/* Remove a job (dispatched, cancelled...). Returns 1 if it was queued, else 0.
 * Backlog entries move into freed admission slots in order.
 */
int job_queue_remove(struct job_queue *queue, const struct job *job);

size_t job_queue_length(const struct job_queue *queue);  /* Admission only. */
size_t job_queue_backlog(const struct job_queue *queue);

/* Fill out with the QUEUED jobs without dispatch reservations in try order and
 * return the count (at most max). FIFO: submission sequence. PRIORITY:
 * effective priority, then submission sequence. Admission and backlog entries
 * are merged. When more than max jobs are eligible, the best max are returned.
 * out may be NULL to count only (max is then ignored).
 */
size_t job_queue_order(const struct job_queue *queue,
                       enum scheduling_algorithm algorithm, uint64_t now_ms,
                       struct job **out, size_t max);

#endif
