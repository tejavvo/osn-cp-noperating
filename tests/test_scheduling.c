#define _POSIX_C_SOURCE 200809L /* rand_r */

#include "scheduler/jobs.h"
#include "scheduler/queue.h"
#include "scheduler/scheduling.h"
#include "scheduler/workers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A real monotonic clock is far from zero; wait times must still start at 0. */
#define T0 UINT64_C(5000000000)

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

struct fixture {
    struct job_table *jobs;
    struct job_queue *queue;
    struct worker_table *workers;
};

static void setup(struct fixture *f)
{
    f->jobs = job_table_create();
    f->queue = job_queue_create();
    f->workers = worker_table_create();
    if (f->jobs == NULL || f->queue == NULL || f->workers == NULL)
        abort();
}

static void teardown(struct fixture *f)
{
    job_queue_destroy(f->queue);
    job_table_destroy(f->jobs);
    worker_table_destroy(f->workers);
}

static struct worker *add_worker(struct fixture *f, uint32_t cores, uint32_t ram_mb,
                                 uint32_t gpu)
{
    struct resources capacity = {cores, ram_mb, gpu};

    return worker_table_add(f->workers, &capacity, FEATURE_CORE, NULL);
}

static struct job *submit(struct fixture *f, uint32_t cores, uint32_t ram_mb,
                          uint32_t gpu, uint8_t priority, uint64_t now_ms)
{
    struct job_spec spec;
    struct job *job;

    memset(&spec, 0, sizeof(spec));
    strcpy(spec.command, "./job");
    spec.resources.cores = cores;
    spec.resources.ram_mb = ram_mb;
    spec.resources.gpu = gpu;
    spec.time_sec = 10;
    spec.priority = priority;
    job = job_table_add(f->jobs, "lordz", &spec, JOB_QUEUED, now_ms);
    if (job == NULL || job_queue_admit(f->queue, job) != 0)
        return NULL;
    return job;
}

static size_t pass(struct fixture *f, enum scheduling_algorithm algorithm,
                   uint64_t now_ms, struct dispatch *out, size_t max)
{
    size_t count = 99;

    CHECK(schedule_pass(f->queue, f->workers, algorithm, now_ms, out, max, &count) == 0);
    return count;
}

static void test_fifo_head_blocks(void)
{
    struct fixture f;
    struct dispatch out[8];
    struct job *big, *small, *gpu_job;

    setup(&f);
    add_worker(&f, 2, 4096, 0);
    big = submit(&f, 4, 100, 0, 2, T0); /* Oldest; needs more than is free. */
    small = submit(&f, 1, 100, 0, 2, T0);
    CHECK(pass(&f, SCHEDULING_FIFO, T0, out, 8) == 0);
    CHECK(!big->dispatch_pending && !small->dispatch_pending);
    /* PRIORITY moves past the unmatched job. */
    CHECK(pass(&f, SCHEDULING_PRIORITY, T0, out, 8) == 1);
    CHECK(out[0].job == small && small->dispatch_pending && small->run_id == 1);
    CHECK(!big->dispatch_pending && big->run_id == 0);
    teardown(&f);

    /* A job no worker can fit still waits: a GPU worker may join later. */
    setup(&f);
    add_worker(&f, 2, 4096, 0);
    gpu_job = submit(&f, 1, 100, 1, 1, T0);
    submit(&f, 1, 100, 0, 1, T0);
    CHECK(pass(&f, SCHEDULING_FIFO, T0, out, 8) == 0);
    add_worker(&f, 1, 100, 1);
    CHECK(pass(&f, SCHEDULING_FIFO, T0, out, 8) == 2);
    CHECK(out[0].job == gpu_job && out[0].worker->id == 1002 && out[0].qualifying == 1);
    CHECK(out[1].worker->id == 1001 && out[1].qualifying == 1);
    teardown(&f);
}

static void test_priority_aging(void)
{
    static const struct {
        enum scheduling_algorithm algorithm;
        uint64_t at;
        int old_wins;
    } cases[] = {
        {SCHEDULING_PRIORITY, T0, 0},
        {SCHEDULING_PRIORITY, T0 + 9999, 0},   /* Still priority 3. */
        {SCHEDULING_PRIORITY, T0 + 19999, 0},  /* 2 still loses to 1. */
        {SCHEDULING_PRIORITY, T0 + 20000, 1},  /* Aged to 1; older wins. */
        {SCHEDULING_PRIORITY, UINT64_MAX, 1},  /* No overflow at the clock's end. */
        {SCHEDULING_FIFO, T0 + 6000, 1},       /* FIFO ignores priority. */
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct fixture f;
        struct dispatch out[4];
        struct job *old_low, *new_high;

        setup(&f);
        old_low = submit(&f, 1, 100, 0, 3, T0);
        new_high = submit(&f, 1, 100, 0, 1, T0 + 5000);
        add_worker(&f, 1, 100, 0); /* Room for exactly one job. */
        CHECK(pass(&f, cases[i].algorithm, cases[i].at, out, 4) == 1);
        CHECK(out[0].job == (cases[i].old_wins ? old_low : new_high));
        teardown(&f);
    }
}

static void test_no_double_reservation(void)
{
    struct fixture f;
    struct dispatch out[8];
    struct job *a, *b, *c;
    struct worker *w;

    setup(&f);
    w = add_worker(&f, 4, 1000, 0);
    a = submit(&f, 2, 100, 0, 2, 0);
    b = submit(&f, 2, 100, 0, 2, 0);
    c = submit(&f, 2, 100, 0, 2, 0);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 8) == 2);
    CHECK(out[0].job == a && out[1].job == b);
    CHECK(w->free.cores == 0 && w->pending_jobs == 2 && !c->dispatch_pending);
    /* Pending jobs never re-enter a pass; nothing else fits. */
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 8) == 0);
    CHECK(pass(&f, SCHEDULING_PRIORITY, 0, out, 8) == 0);
    CHECK(a->run_id == 1 && b->run_id == 1);

    CHECK(schedule_started(f.queue, f.workers, a, w->id, 1, 100) == 0);
    /* A job requeued while still holding its run is skipped, not booked twice. */
    a->state = JOB_COMPLETED;
    job_enter_queued(a, 200);
    CHECK(job_queue_requeue(f.queue, a) == 0);
    /* A late JOB_STARTED for that run cannot start it a second time. */
    CHECK(schedule_started(f.queue, f.workers, a, w->id, 1, 250) == -1);
    CHECK(w->running_jobs == 1 && w->pending_jobs == 1);
    CHECK(schedule_release(f.workers, b, w->id, 1) == 1); /* b is still QUEUED. */
    CHECK(pass(&f, SCHEDULING_FIFO, 300, out, 8) == 1 && out[0].job == b);
    CHECK(b->run_id == 2 && !c->dispatch_pending);
    CHECK(a->run_id == 1 && w->running_jobs == 1 && w->pending_jobs == 1);
    teardown(&f);
}

static void test_worker_choice(void)
{
    struct fixture f;
    struct dispatch out[8];
    struct worker *small, *suspected, *dead, *draining, *gpu, *roomy;
    struct job *job;

    setup(&f);
    small = add_worker(&f, 1, 64, 0);
    suspected = add_worker(&f, 64, 65536, 4);
    dead = add_worker(&f, 64, 65536, 4);
    draining = add_worker(&f, 64, 65536, 4);
    gpu = add_worker(&f, 2, 512, 1);
    roomy = add_worker(&f, 16, 8192, 0);
    suspected->state = WORKER_SUSPECTED;
    dead->state = WORKER_DEAD;
    draining->state = WORKER_DRAINING;

    job = submit(&f, 2, 100, 0, 2, 0); /* Too many cores for small. */
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 8) == 1);
    CHECK(out[0].job == job && out[0].worker == gpu && out[0].qualifying == 2);
    CHECK(job->worker_id == gpu->id && job->reserved);

    submit(&f, 1, 100, 1, 2, 0); /* gpu is full; only non-ALIVE workers have GPUs. */
    CHECK(pass(&f, SCHEDULING_PRIORITY, 0, out, 8) == 0);
    submit(&f, 1, 65, 0, 2, 0); /* One MB too much RAM for small. */
    CHECK(pass(&f, SCHEDULING_PRIORITY, 0, out, 8) == 1 && out[0].worker == roomy);
    submit(&f, 1, 64, 0, 2, 0); /* Exact fit on the lowest ID. */
    CHECK(pass(&f, SCHEDULING_PRIORITY, 0, out, 8) == 1 && out[0].worker == small);
    CHECK(small->free.cores == 0 && small->free.ram_mb == 0);
    CHECK(suspected->pending_jobs == 0 && dead->pending_jobs == 0 &&
          draining->pending_jobs == 0);
    teardown(&f);
}

static void test_pass_limits_and_arguments(void)
{
    struct fixture f;
    struct dispatch out[2];
    size_t count = 7;
    struct job *a, *b;

    setup(&f);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 2) == 0); /* Empty queue. */
    a = submit(&f, 1, 1, 0, 2, 0);
    b = submit(&f, 1, 1, 0, 2, 0);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 2) == 0); /* No workers. */
    add_worker(&f, 8, 8, 0);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 0) == 0); /* No room for decisions. */
    CHECK(pass(&f, SCHEDULING_FIFO, 0, NULL, 0) == 0);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 1) == 1 && out[0].job == a);
    CHECK(!b->dispatch_pending); /* Left for the next pass. */
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 1) == 1 && out[0].job == b);

    CHECK(schedule_pass(NULL, f.workers, SCHEDULING_FIFO, 0, out, 2, &count) == -1 &&
          errno == EINVAL && count == 0);
    CHECK(schedule_pass(f.queue, NULL, SCHEDULING_FIFO, 0, out, 2, &count) == -1);
    CHECK(schedule_pass(f.queue, f.workers, SCHEDULING_FIFO, 0, NULL, 2, &count) == -1);
    CHECK(schedule_pass(f.queue, f.workers, SCHEDULING_FIFO, 0, out, 2, NULL) == -1);
    CHECK(schedule_pass(f.queue, f.workers, 0, 0, out, 2, &count) == -1);
    CHECK(schedule_pass(f.queue, f.workers, 3, 0, out, 2, &count) == -1);
    teardown(&f);
}

static void test_started_and_stale_reports(void)
{
    struct fixture f;
    struct dispatch out[2];
    struct worker *w, *other;
    struct job *job;

    setup(&f);
    w = add_worker(&f, 2, 100, 0);
    other = add_worker(&f, 2, 100, 0);
    job = submit(&f, 2, 100, 0, 2, T0);
    CHECK(pass(&f, SCHEDULING_FIFO, T0 + 1000, out, 2) == 1 && out[0].worker == w);
    CHECK(job_queue_length(f.queue) == 1); /* Pending jobs keep their slot. */

    CHECK(schedule_started(f.queue, f.workers, job, w->id, 2, T0 + 3000) == -1 &&
          errno == ESTALE);
    CHECK(schedule_started(f.queue, f.workers, job, other->id, 1, T0 + 3000) == -1);
    CHECK(schedule_started(f.queue, f.workers, job, w->id, 0, T0 + 3000) == -1);
    CHECK(schedule_started(f.queue, f.workers, job, 0, 1, T0 + 3000) == -1);
    CHECK(schedule_started(f.queue, f.workers, NULL, w->id, 1, T0 + 3000) == -1);
    CHECK(job->state == JOB_QUEUED && w->pending_jobs == 1);
    CHECK(schedule_started(f.queue, f.workers, job, w->id, 1, T0 + 3000) == 0);
    CHECK(job->state == JOB_RUNNING && !job->dispatch_pending && job->reserved);
    CHECK(job_queue_length(f.queue) == 0);
    CHECK(w->pending_jobs == 0 && w->running_jobs == 1);
    CHECK(job_queued_wait_ms(job, T0 + 99000) == 3000); /* Running time excluded. */
    /* A duplicate JOB_STARTED changes nothing. */
    CHECK(schedule_started(f.queue, f.workers, job, w->id, 1, T0 + 4000) == -1);
    CHECK(w->running_jobs == 1);

    /* Stale and repeated releases are ignored; the real one happens once. */
    CHECK(schedule_release(f.workers, job, w->id, 2) == 0);
    CHECK(schedule_release(f.workers, job, other->id, 1) == 0);
    CHECK(schedule_release(f.workers, job, w->id, 0) == 0);
    CHECK(schedule_release(f.workers, NULL, w->id, 1) == 0);
    CHECK(w->free.cores == 0);
    CHECK(schedule_release(f.workers, job, w->id, 1) == 1);
    CHECK(schedule_release(f.workers, job, w->id, 1) == 0);
    CHECK(w->free.cores == 2 && w->free.ram_mb == 100 && w->running_jobs == 0);
    CHECK(other->free.cores == 2 && !job->reserved);
    teardown(&f);
}

static void test_release_and_retry(void)
{
    struct fixture f;
    struct dispatch out[2];
    struct worker *w;
    struct job *job;

    setup(&f);
    w = add_worker(&f, 1, 100, 0);
    job = submit(&f, 1, 100, 0, 3, 0);
    CHECK(pass(&f, SCHEDULING_PRIORITY, 0, out, 2) == 1);
    /* Dispatch failed before JOB_STARTED (drain race, say): requeue in place. */
    CHECK(schedule_release(f.workers, job, w->id, 1) == 1);
    CHECK(w->pending_jobs == 0 && w->free.cores == 1 && job->state == JOB_QUEUED);
    CHECK(job_queue_length(f.queue) == 1);
    CHECK(pass(&f, SCHEDULING_PRIORITY, 12000, out, 2) == 1);
    CHECK(out[0].run_id == 2 && job->run_id == 2 && job->attempt == 1);
    /* Late reports from run 1 cannot touch run 2. */
    CHECK(schedule_started(f.queue, f.workers, job, w->id, 1, 13000) == -1);
    CHECK(schedule_release(f.workers, job, w->id, 1) == 0);
    CHECK(w->pending_jobs == 1);
    CHECK(job_effective_priority(job, 12000) == 2); /* Pending time is queued time. */

    /* After running, a recovery requeue makes the job eligible again. */
    CHECK(schedule_started(f.queue, f.workers, job, w->id, 2, 15000) == 0);
    CHECK(schedule_release(f.workers, job, w->id, 2) == 1);
    job_enter_queued(job, 60000);
    CHECK(job_queue_requeue(f.queue, job) == 0);
    CHECK(job_queued_wait_ms(job, 61000) == 16000);
    CHECK(pass(&f, SCHEDULING_FIFO, 61000, out, 2) == 1 && out[0].run_id == 3);
    CHECK(schedule_release(f.workers, job, w->id, 3) == 1);

    /* Run IDs never wrap back to a used value. */
    job->run_id = UINT32_MAX;
    CHECK(pass(&f, SCHEDULING_FIFO, 62000, out, 2) == 0);
    CHECK(job->run_id == UINT32_MAX && !job->dispatch_pending && w->pending_jobs == 0);
    teardown(&f);
}

static void test_backlog_is_scheduled(void)
{
    enum { ALL = CLUSTER_QUEUE_CAPACITY + 1 };
    struct fixture f;
    struct dispatch *out = malloc(sizeof(*out) * ALL);
    struct job *first = NULL, *late;
    struct worker *w;
    size_t count = 5;

    setup(&f);
    for (unsigned i = 0; i < CLUSTER_QUEUE_CAPACITY; i++) {
        struct job *job = submit(&f, 1, 1, 0, 2, i);

        CHECK(job != NULL);
        if (i == 0)
            first = job;
    }
    CHECK(submit(&f, 1, 1, 0, 2, 0) == NULL && errno == EAGAIN); /* 1025th refused. */
    w = add_worker(&f, ALL, ALL, 0);
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, 1) == 1 && out[0].job == first);
    CHECK(schedule_started(f.queue, f.workers, first, w->id, 1, 0) == 0);
    CHECK(job_queue_length(f.queue) == CLUSTER_QUEUE_CAPACITY - 1);
    /* Fill the freed slot with a new submission, then requeue first. */
    late = submit(&f, 1, 1, 0, 2, 0);
    CHECK(late != NULL);
    CHECK(schedule_release(f.workers, first, w->id, 1) == 1);
    job_enter_queued(first, 0);
    CHECK(job_queue_requeue(f.queue, first) == 0 && job_queue_backlog(f.queue) == 1);
    /* The backlog job is the oldest, so FIFO tries it first. */
    CHECK(pass(&f, SCHEDULING_FIFO, 0, out, ALL) == ALL);
    CHECK(out[0].job == first && first->run_id == 2 && out[ALL - 1].job == late);
    CHECK(w->free.cores == 0 && w->pending_jobs == ALL);
    CHECK(schedule_pass(f.queue, f.workers, SCHEDULING_PRIORITY, 0, out, 4, &count) == 0 &&
          count == 0);
    free(out);
    teardown(&f);
}

/* Random operations, then check every worker's books against the jobs. */
static void test_randomized_invariants(void)
{
    enum { WORKERS = 6, JOBS = 400, STEPS = 4000 };
    struct dispatch out[16];
    unsigned seed = 12345;

    for (int round = 0; round < 20 && failures == 0; round++) {
        struct fixture f;
        struct job *jobs[JOBS];
        size_t job_count = 0;
        uint64_t now = T0;
        enum scheduling_algorithm algorithm =
            round % 2 ? SCHEDULING_PRIORITY : SCHEDULING_FIFO;

        setup(&f);
        for (int i = 0; i < WORKERS; i++)
            add_worker(&f, 1 + (unsigned)rand_r(&seed) % 8,
                       64 + (unsigned)rand_r(&seed) % 4096, (unsigned)rand_r(&seed) % 3);
        for (int step = 0; step < STEPS && failures == 0; step++) {
            int op = rand_r(&seed) % 6;
            struct job *job;

            now += (unsigned)rand_r(&seed) % 3000;
            if (op == 0 && job_count < JOBS) {
                job = submit(&f, 1 + (unsigned)rand_r(&seed) % 9,
                             1 + (unsigned)rand_r(&seed) % 5000, (unsigned)rand_r(&seed) % 3,
                             (uint8_t)(1 + rand_r(&seed) % 3), now);
                if (job != NULL)
                    jobs[job_count++] = job;
            } else if (op == 1) {
                size_t count = pass(&f, algorithm, now, out, 16);
                struct job *left[JOBS];
                size_t eligible = job_queue_order(f.queue, algorithm, now, left, JOBS);

                for (size_t i = 0; i < count; i++)
                    CHECK(out[i].job->dispatch_pending && out[i].job->reserved &&
                          out[i].job->run_id == out[i].run_id &&
                          out[i].worker->state == WORKER_ALIVE);
                /* FIFO only ever dispatches a prefix of the order. */
                for (size_t i = 0; algorithm == SCHEDULING_FIFO && count > 0 && i < eligible; i++)
                    CHECK(left[i]->submit_seq > out[count - 1].job->submit_seq);
            } else if (job_count > 0) {
                job = jobs[(size_t)rand_r(&seed) % job_count];
                if (op == 2 && job->dispatch_pending) {
                    CHECK(schedule_started(f.queue, f.workers, job, job->worker_id,
                                           job->run_id, now) == 0);
                } else if (op == 3 && job->reserved) {
                    int was_running = job->state == JOB_RUNNING;

                    CHECK(schedule_release(f.workers, job, job->worker_id, job->run_id) == 1);
                    CHECK(schedule_release(f.workers, job, job->worker_id, job->run_id) == 0);
                    if (was_running && rand_r(&seed) % 2) {
                        job->state = JOB_COMPLETED;
                    } else if (was_running) {
                        job_enter_queued(job, now);
                        CHECK(job_queue_requeue(f.queue, job) == 0);
                    }
                } else if (op == 4) {
                    /* Late reports for another run must be no-ops. */
                    CHECK(schedule_release(f.workers, job, job->worker_id,
                                           job->run_id + 1) == 0);
                    CHECK(schedule_started(f.queue, f.workers, job, job->worker_id,
                                           job->run_id + 1, now) == -1);
                } else if (op == 5) {
                    struct worker *w = worker_table_at(f.workers,
                                                       (size_t)rand_r(&seed) % WORKERS);

                    w->state = w->state == WORKER_ALIVE ? WORKER_SUSPECTED : WORKER_ALIVE;
                }
            }
            for (size_t i = 0; i < WORKERS; i++) {
                struct worker *w = worker_table_at(f.workers, i);
                uint64_t cores = w->free.cores, ram = w->free.ram_mb, gpu = w->free.gpu;
                uint32_t pending = 0, running = 0;

                for (size_t j = 0; j < job_count; j++) {
                    if (!jobs[j]->reserved || jobs[j]->worker_id != w->id)
                        continue;
                    cores += jobs[j]->spec.resources.cores;
                    ram += jobs[j]->spec.resources.ram_mb;
                    gpu += jobs[j]->spec.resources.gpu;
                    if (jobs[j]->dispatch_pending)
                        pending++;
                    else
                        running++;
                    CHECK(jobs[j]->state ==
                          (jobs[j]->dispatch_pending ? JOB_QUEUED : JOB_RUNNING));
                }
                CHECK(cores == w->total.cores && ram == w->total.ram_mb &&
                      gpu == w->total.gpu);
                CHECK(pending == w->pending_jobs && running == w->running_jobs);
            }
        }
        teardown(&f);
    }
}

int main(void)
{
    test_fifo_head_blocks();
    test_priority_aging();
    test_no_double_reservation();
    test_worker_choice();
    test_pass_limits_and_arguments();
    test_started_and_stale_reports();
    test_release_and_retry();
    test_backlog_is_scheduled();
    test_randomized_invariants();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("scheduling tests passed");
    return EXIT_SUCCESS;
}
