#include "scheduler/scheduling.h"

#include <errno.h>
#include <stdlib.h>

/* Lowest-ID ALIVE worker with room for the job, counting all that qualify. */
static struct worker *choose_worker(struct worker_table *workers,
                                    const struct job *job, size_t *qualifying)
{
    struct worker *chosen = NULL;

    *qualifying = 0;
    for (size_t i = 0; i < worker_table_count(workers); i++) {
        struct worker *worker = worker_table_at(workers, i);

        if (!worker_qualifies(worker, &job->spec.resources))
            continue;
        if (chosen == NULL)
            chosen = worker; /* The table is in ascending ID order. */
        (*qualifying)++;
    }
    return chosen;
}

int schedule_pass(struct job_queue *queue, struct worker_table *workers,
                  enum scheduling_algorithm algorithm, uint64_t now_ms,
                  struct dispatch *out, size_t max, size_t *count)
{
    struct job **order;
    size_t eligible;

    if (count != NULL)
        *count = 0;
    if (queue == NULL || workers == NULL || count == NULL ||
        (out == NULL && max > 0) ||
        (algorithm != SCHEDULING_FIFO && algorithm != SCHEDULING_PRIORITY)) {
        errno = EINVAL;
        return -1;
    }
    eligible = job_queue_order(queue, algorithm, now_ms, NULL, 0);
    if (eligible == 0 || max == 0)
        return 0;
    order = malloc(eligible * sizeof(*order));
    if (order == NULL)
        return -1;
    eligible = job_queue_order(queue, algorithm, now_ms, order, eligible);

    for (size_t i = 0; i < eligible && *count < max; i++) {
        struct job *job = order[i];
        struct worker *worker;
        size_t qualifying;

        if (job->reserved)
            continue; /* Requeued before its old run was released; never double-book. */
        worker = choose_worker(workers, job, &qualifying);
        if (worker == NULL) {
            if (algorithm == SCHEDULING_FIFO)
                break; /* The oldest job blocks everything behind it. */
            continue;
        }
        if (job->run_id == UINT32_MAX || worker_reserve(worker, &job->spec.resources) != 0)
            continue; /* Run IDs exhausted; never reuse one. */
        job->run_id++;
        job->worker_id = worker->id;
        job->dispatch_pending = 1;
        job->reserved = 1;
        out[*count].job = job;
        out[*count].worker = worker;
        out[*count].run_id = job->run_id;
        out[*count].qualifying = qualifying;
        (*count)++;
    }
    free(order);
    return 0;
}

static int names_active_run(const struct job *job, uint32_t worker_id, uint32_t run_id)
{
    return job != NULL && job->reserved && job->worker_id == worker_id &&
           job->run_id == run_id && run_id != 0;
}

int schedule_started(struct job_queue *queue, struct worker_table *workers,
                     struct job *job, uint32_t worker_id, uint32_t run_id,
                     uint64_t now_ms)
{
    struct worker *worker;

    if (!names_active_run(job, worker_id, run_id) || !job->dispatch_pending ||
        job->state != JOB_QUEUED ||
        (worker = worker_table_find(workers, worker_id)) == NULL ||
        worker_start(worker) != 0) {
        errno = ESTALE;
        return -1;
    }
    job_queue_remove(queue, job);
    job_leave_queued(job, now_ms);
    job->state = JOB_RUNNING;
    job->dispatch_pending = 0;
    return 0;
}

int schedule_release(struct worker_table *workers, struct job *job,
                     uint32_t worker_id, uint32_t run_id)
{
    struct worker *worker;

    if (!names_active_run(job, worker_id, run_id))
        return 0;
    worker = worker_table_find(workers, worker_id);
    if (worker == NULL ||
        worker_release(worker, &job->spec.resources, !job->dispatch_pending) != 0) {
        errno = EINVAL;
        return -1;
    }
    job->reserved = 0;
    job->dispatch_pending = 0;
    return 1;
}
