#include "scheduler/jobs.h"
#include "scheduler/queue.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static struct job *add(struct job_table *table, struct job_queue *queue,
                       uint8_t priority, uint64_t now_ms)
{
    struct job_spec spec;
    struct job *job;

    memset(&spec, 0, sizeof(spec));
    strcpy(spec.command, "ls");
    spec.resources.cores = 1;
    spec.resources.ram_mb = 64;
    spec.time_sec = 5;
    spec.priority = priority;
    job = job_table_add(table, "lordz", &spec, JOB_QUEUED, now_ms);
    if (job != NULL && job_queue_admit(queue, job) != 0)
        return NULL;
    return job;
}

static void test_table(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *first = add(table, queue, 2, 0);
    struct job *second = add(table, queue, 2, 0);
    struct job_spec bad;

    CHECK(first != NULL && second != NULL);
    CHECK(first->id == 1 && second->id == 2);
    CHECK(second->submit_seq > first->submit_seq);
    CHECK(job_table_find(table, 2) == second);
    CHECK(job_table_find(table, 0) == NULL && job_table_find(table, 3) == NULL);
    memset(&bad, 0, sizeof(bad));
    bad.dependency_count = 1; /* Dependencies pointer missing. */
    CHECK(job_table_add(table, "x", &bad, JOB_QUEUED, 0) == NULL && errno == EINVAL);
    CHECK(job_table_count(table) == 2);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_capacity(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *queued[CLUSTER_QUEUE_CAPACITY];
    struct job_spec spec;
    struct job *extra;

    for (unsigned i = 0; i < CLUSTER_QUEUE_CAPACITY; i++) {
        queued[i] = add(table, queue, 1, 0);
        CHECK(queued[i] != NULL);
    }
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);
    memset(&spec, 0, sizeof(spec));
    spec.priority = 1;
    extra = job_table_add(table, "lordz", &spec, JOB_QUEUED, 0);
    CHECK(job_queue_admit(queue, extra) == -1 && errno == EAGAIN);
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);

    /* A recovery requeue is never dropped, and it blocks new admission. */
    CHECK(job_queue_remove(queue, queued[0]) == 1);
    CHECK(job_queue_requeue(queue, queued[0]) == 0);
    CHECK(job_queue_requeue(queue, extra) == 0); /* Queue is full: backlog. */
    CHECK(job_queue_backlog(queue) == 1);
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);
    CHECK(job_queue_admit(queue, queued[1]) == -1); /* Backlog blocks admission. */
    CHECK(job_queue_remove(queue, queued[2]) == 1);
    CHECK(job_queue_backlog(queue) == 0); /* Backlog moved into the free slot. */
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);
    CHECK(job_queue_remove(queue, queued[3]) == 1);
    CHECK(job_queue_admit(queue, queued[3]) == 0); /* Admission reopens. */
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_ordering(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *a = add(table, queue, 3, 0);      /* Oldest, lowest priority. */
    struct job *b = add(table, queue, 1, 1000);
    struct job *c = add(table, queue, 2, 2000);
    struct job *out[8];

    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 3000, out, 8) == 3);
    CHECK(out[0] == a && out[1] == b && out[2] == c);
    CHECK(job_queue_order(queue, SCHEDULING_PRIORITY, 3000, out, 8) == 3);
    CHECK(out[0] == b && out[1] == c && out[2] == a);

    /* After 20 s a has aged from 3 to 1 and wins on submission order. */
    CHECK(job_effective_priority(a, 20000) == 1);
    CHECK(job_effective_priority(a, 10000) == 2);
    CHECK(job_effective_priority(a, 9999) == 3);
    job_queue_order(queue, SCHEDULING_PRIORITY, 20000, out, 8);
    CHECK(out[0] == a && out[1] == b);

    /* Reserved jobs are skipped. */
    b->dispatch_pending = 1;
    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 3000, out, 8) == 2);
    CHECK(out[0] == a && out[1] == c);
    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 3000, NULL, 0) == 2);
    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 3000, out, 1) == 1);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_wait_accumulates(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *job = add(table, queue, 3, 0);

    job_leave_queued(job, 8000);
    job->state = JOB_RUNNING; /* Running time must not count as waiting. */
    job_enter_queued(job, 50000);
    CHECK(job_queued_wait_ms(job, 52000) == 10000);
    CHECK(job_effective_priority(job, 52000) == 2);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_output_retention(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *job = add(table, queue, 1, 0);
    uint8_t *big = malloc(CLUSTER_RETAINED_OUTPUT_BYTES + 100);

    CHECK(job_append_output(job, (const uint8_t *)"hello ", 6) == 0);
    CHECK(job_append_output(job, (const uint8_t *)"world", 5) == 0);
    CHECK(job->output_len == 11 && memcmp(job->output, "hello world", 11) == 0);

    memset(big, 'a', CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(job_append_output(job, big, CLUSTER_RETAINED_OUTPUT_BYTES - 5) == 0);
    CHECK(job->output_len == CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(job_append_output(job, (const uint8_t *)"END", 3) == 0);
    CHECK(job->output_len == CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(memcmp(job->output + job->output_len - 3, "END", 3) == 0);

    memset(big, 'b', CLUSTER_RETAINED_OUTPUT_BYTES + 100);
    CHECK(job_append_output(job, big, CLUSTER_RETAINED_OUTPUT_BYTES + 100) == 0);
    CHECK(job->output_len == CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(job->output[0] == 'b' && job->output[job->output_len - 1] == 'b');
    free(big);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

int main(void)
{
    test_table();
    test_capacity();
    test_ordering();
    test_wait_accumulates();
    test_output_retention();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("queue tests passed");
    return EXIT_SUCCESS;
}
