#ifndef SCHEDULER_SCHEDULING_H
#define SCHEDULER_SCHEDULING_H

#include <stddef.h>
#include <stdint.h>

#include "scheduler/jobs.h"
#include "scheduler/queue.h"
#include "scheduler/workers.h"

/* One decision made by a pass. The job stays QUEUED with dispatch_pending set
 * and its resources reserved on worker until it starts or is released.
 */
struct dispatch {
    struct job *job;
    struct worker *worker;
    uint32_t run_id;
    size_t qualifying; /* ALIVE workers with room; the lowest ID won. */
};

/* Run one scheduling pass (brief Section 4B) under the scheduler state lock:
 * order eligible QUEUED jobs (FIFO: submission order; PRIORITY: effective
 * priority, then submission order), match each against ALIVE workers with
 * enough free cores, RAM and GPUs, pick the lowest worker ID, and reserve.
 * With no match FIFO stops the pass and PRIORITY moves on. The pass also stops
 * once max decisions are made; the rest wait for the next pass.
 * Stores the number of decisions in *count. Returns 0, or -1 with errno set
 * (ENOMEM, or EINVAL for bad arguments) having made no decisions.
 */
int schedule_pass(struct job_queue *queue, struct worker_table *workers,
                  enum scheduling_algorithm algorithm, uint64_t now_ms,
                  struct dispatch *out, size_t max, size_t *count);

/* Apply JOB_STARTED: the pending run_id on worker_id becomes RUNNING and
 * leaves the queue. Returns 0, or -1/ESTALE (nothing changed) when worker_id
 * and run_id do not name the job's pending dispatch.
 */
int schedule_started(struct job_queue *queue, struct worker_table *workers,
                     struct job *job, uint32_t worker_id, uint32_t run_id,
                     uint64_t now_ms);

/* Return the reservation held by run_id on worker_id, exactly once. Clears
 * dispatch_pending so a still-QUEUED job is eligible again; the caller then
 * sets the job's outcome (finish, fail, or leave queued). Returns 1 when
 * released, 0 for a stale or repeated release (ignored), or -1/EINVAL if the
 * worker's accounting would be corrupted.
 */
int schedule_release(struct worker_table *workers, struct job *job,
                     uint32_t worker_id, uint32_t run_id);

#endif
