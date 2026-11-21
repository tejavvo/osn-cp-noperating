#define _POSIX_C_SOURCE 200809L /* rand_r */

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

static struct job_spec make_spec(uint8_t priority)
{
    struct job_spec spec;

    memset(&spec, 0, sizeof(spec));
    strcpy(spec.command, "ls");
    spec.resources.cores = 1;
    spec.resources.ram_mb = 64;
    spec.time_sec = 5;
    spec.priority = priority;
    return spec;
}

static struct job *add(struct job_table *table, struct job_queue *queue,
                       uint8_t priority, uint64_t now_ms)
{
    struct job_spec spec = make_spec(priority);
    struct job *job = job_table_add(table, "lordz", &spec, JOB_QUEUED, now_ms);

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
    struct job_spec spec = make_spec(1);
    struct job *extra, *late;

    for (unsigned i = 0; i < CLUSTER_QUEUE_CAPACITY; i++) {
        queued[i] = add(table, queue, 1, 0);
        CHECK(queued[i] != NULL);
    }
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);
    extra = job_table_add(table, "lordz", &spec, JOB_QUEUED, 0);
    late = job_table_add(table, "lordz", &spec, JOB_QUEUED, 0);
    CHECK(extra != NULL && late != NULL);
    CHECK(job_queue_admit(queue, extra) == -1 && errno == EAGAIN);
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);

    /* A recovery requeue is never dropped, and it blocks new admission. */
    CHECK(job_queue_remove(queue, queued[0]) == 1);
    CHECK(job_queue_requeue(queue, queued[0]) == 0);
    CHECK(job_queue_requeue(queue, extra) == 0); /* Queue is full: backlog. */
    CHECK(job_queue_backlog(queue) == 1);
    CHECK(job_queue_length(queue) == CLUSTER_QUEUE_CAPACITY);
    CHECK(job_queue_admit(queue, late) == -1 && errno == EAGAIN); /* Backlog blocks. */
    CHECK(job_queue_requeue(queue, extra) == -1 && errno == EEXIST);
    CHECK(job_queue_requeue(queue, queued[4]) == -1 && errno == EEXIST);
    CHECK(job_queue_admit(queue, queued[4]) == -1 && errno == EEXIST);
    CHECK(job_queue_backlog(queue) == 1);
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

static void test_order_truncation(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *low1 = add(table, queue, 3, 0);
    struct job *low2 = add(table, queue, 3, 0);
    struct job *high = add(table, queue, 1, 0);
    struct job *mid = add(table, queue, 2, 0);
    struct job *out[2];

    /* A short buffer must hold the best jobs, not the first stored. */
    CHECK(job_queue_order(queue, SCHEDULING_PRIORITY, 0, out, 1) == 1);
    CHECK(out[0] == high);
    CHECK(job_queue_order(queue, SCHEDULING_PRIORITY, 0, out, 2) == 2);
    CHECK(out[0] == high && out[1] == mid);
    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 0, out, 2) == 2);
    CHECK(out[0] == low1 && out[1] == low2);
    CHECK(job_queue_order(queue, SCHEDULING_FIFO, 0, out, 0) == 0);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_spec_validation(void)
{
    struct job_table *table = job_table_create();
    static struct dependency deps[CLUSTER_MAX_DEPENDENCIES + 1];
    struct job_spec spec = make_spec(2);
    struct job *job;

    CHECK(job_table_add(table, "", &spec, JOB_QUEUED, 0) == NULL && errno == EINVAL);
    CHECK(job_table_add(table, "a-name-that-is-thirty-two-bytes!", &spec, JOB_QUEUED,
                        0) == NULL && errno == EINVAL);
    CHECK(job_table_add(table, "lordz", &spec, JOB_RUNNING, 0) == NULL);
    spec.priority = 0;
    CHECK(!job_spec_valid(&spec));
    spec.priority = 4;
    CHECK(!job_spec_valid(&spec));
    spec = make_spec(2);
    spec.resources.cores = 0;
    CHECK(!job_spec_valid(&spec));
    spec = make_spec(2);
    spec.resources.ram_mb = 0;
    CHECK(!job_spec_valid(&spec));
    spec = make_spec(2);
    spec.time_sec = 0;
    CHECK(!job_spec_valid(&spec));
    spec = make_spec(2);
    spec.command[0] = '\0';
    CHECK(!job_spec_valid(&spec));
    spec = make_spec(2);
    memset(spec.command, 'A', sizeof(spec.command)); /* No terminator. */
    CHECK(job_table_add(table, "lordz", &spec, JOB_QUEUED, 0) == NULL);
    spec.command[CLUSTER_MAX_COMMAND_BYTES] = '\0'; /* Longest legal command. */
    CHECK(job_spec_valid(&spec));
    spec = make_spec(2);
    spec.resources.gpu = 0; /* GPU may be zero. */
    spec.dependencies = deps;
    spec.dependency_count = CLUSTER_MAX_DEPENDENCIES;
    CHECK(job_spec_valid(&spec));
    spec.dependency_count = CLUSTER_MAX_DEPENDENCIES + 1;
    CHECK(!job_spec_valid(&spec));
    CHECK(job_table_count(table) == 0); /* Rejected specs consume no ID. */

    spec = make_spec(3);
    job = job_table_add(table, "lordz", &spec, JOB_WAITING, 0);
    CHECK(job != NULL && job->id == 1 && job->attempt == 1 && job->run_id == 0);
    CHECK(job_queued_wait_ms(job, 50000) == 0); /* WAITING time is not wait. */
    job_table_destroy(table);
}

static void test_aging_with_real_clock(void)
{
    /* Monotonic clocks are large (uptime in ms); a new job has waited 0 ms. */
    const uint64_t base = UINT64_C(5000000000);
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *old_low = add(table, queue, 3, base);
    struct job *new_high = add(table, queue, 1, base + 5000);
    struct job *out[2];

    CHECK(old_low->queued_since_ms == base);
    CHECK(job_queued_wait_ms(old_low, base) == 0);
    CHECK(job_effective_priority(old_low, base) == 3);
    CHECK(job_effective_priority(old_low, base + 9999) == 3);
    CHECK(job_effective_priority(old_low, base + 10000) == 2);
    CHECK(job_queue_order(queue, SCHEDULING_PRIORITY, base + 6000, out, 2) == 2);
    CHECK(out[0] == new_high && out[1] == old_low);
    CHECK(job_queue_order(queue, SCHEDULING_PRIORITY, base + 20000, out, 2) == 2);
    CHECK(out[0] == old_low); /* Aged to 1 and older. */
    job_queue_destroy(queue);
    job_table_destroy(table);
}

static void test_reenter_keeps_wait(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *job = add(table, queue, 3, 0);

    /* A redundant enter (failed dispatch, say) must not restart the stint. */
    job_enter_queued(job, 15000);
    CHECK(job_queued_wait_ms(job, 20000) == 20000);
    CHECK(job_effective_priority(job, 20000) == 1);
    CHECK(job_queued_wait_ms(job, 0) == 0); /* Clock earlier than stint start. */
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

static void test_output_edges(void)
{
    struct job_table *table = job_table_create();
    struct job_queue *queue = job_queue_create();
    struct job *job = add(table, queue, 1, 0);
    uint8_t *exact = malloc(CLUSTER_RETAINED_OUTPUT_BYTES);

    CHECK(job_append_output(job, NULL, 0) == 0 && job->output_len == 0);
    CHECK(job_append_output(job, NULL, 1) == -1 && errno == EINVAL);
    CHECK(job->output_len == 0);
    CHECK(job_append_output(job, (const uint8_t *)"\0bin\0", 5) == 0);
    CHECK(job->output_len == 5 && job->output[0] == '\0'); /* Bytes, not text. */

    /* Exactly the window replaces everything; one more byte drops the oldest. */
    for (size_t i = 0; i < CLUSTER_RETAINED_OUTPUT_BYTES; i++)
        exact[i] = (uint8_t)i;
    CHECK(job_append_output(job, exact, CLUSTER_RETAINED_OUTPUT_BYTES) == 0);
    CHECK(job->output_len == CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(memcmp(job->output, exact, CLUSTER_RETAINED_OUTPUT_BYTES) == 0);
    CHECK(job_append_output(job, (const uint8_t *)"Z", 1) == 0);
    CHECK(job->output[0] == exact[1] && job->output[job->output_len - 1] == 'Z');

    /* Many tiny appends keep the newest bytes in order. */
    for (unsigned i = 0; i < 3 * CLUSTER_RETAINED_OUTPUT_BYTES; i++) {
        uint8_t byte = (uint8_t)(i % 251);

        CHECK(job_append_output(job, &byte, 1) == 0);
    }
    CHECK(job->output_len == CLUSTER_RETAINED_OUTPUT_BYTES);
    CHECK(job->output[job->output_len - 1] ==
          (uint8_t)((3 * CLUSTER_RETAINED_OUTPUT_BYTES - 1) % 251));
    CHECK(job->output[0] == (uint8_t)((2 * CLUSTER_RETAINED_OUTPUT_BYTES) % 251));
    free(exact);
    job_queue_destroy(queue);
    job_table_destroy(table);
}

/* Compare job_queue_order() with a plain reference sort on random queues. */
static void test_randomized_order(void)
{
    enum { JOBS = 1300 };
    unsigned seed = 7;
    struct job **all = malloc(sizeof(*all) * JOBS);
    struct job **got = malloc(sizeof(*got) * JOBS);
    struct job **want = malloc(sizeof(*want) * JOBS);

    for (int round = 0; round < 100 && failures == 0; round++) {
        struct job_table *table = job_table_create();
        struct job_queue *queue = job_queue_create();
        enum scheduling_algorithm algorithm =
            round % 2 ? SCHEDULING_PRIORITY : SCHEDULING_FIFO;
        uint64_t now = 40000 + (uint64_t)(rand_r(&seed) % 30000);
        size_t max = 1 + (size_t)rand_r(&seed) % JOBS, count, eligible = 0;

        /* More jobs than the admission queue holds, so some go to the backlog. */
        for (int i = 0; i < JOBS; i++) {
            struct job_spec spec = make_spec((uint8_t)(1 + rand_r(&seed) % 3));

            all[i] = job_table_add(table, "lordz", &spec, JOB_QUEUED,
                                   (uint64_t)(rand_r(&seed) % 40000));
            if (job_queue_admit(queue, all[i]) != 0)
                CHECK(job_queue_requeue(queue, all[i]) == 0);
            all[i]->dispatch_pending = rand_r(&seed) % 5 == 0;
        }
        for (int i = 0; i < JOBS; i++) {
            size_t pos;

            if (all[i]->dispatch_pending)
                continue;
            for (pos = eligible; pos > 0; pos--) {
                unsigned a = job_effective_priority(all[i], now);
                unsigned b = job_effective_priority(want[pos - 1], now);

                if (algorithm == SCHEDULING_PRIORITY && a != b) {
                    if (a > b)
                        break;
                } else if (all[i]->submit_seq > want[pos - 1]->submit_seq) {
                    break;
                }
                want[pos] = want[pos - 1];
            }
            want[pos] = all[i];
            eligible++;
        }
        count = job_queue_order(queue, algorithm, now, got, max);
        CHECK(count == (eligible < max ? eligible : max));
        CHECK(job_queue_order(queue, algorithm, now, NULL, 0) == eligible);
        for (size_t i = 0; i < count; i++)
            CHECK(got[i] == want[i]);
        job_queue_destroy(queue);
        job_table_destroy(table);
    }
    free(all);
    free(got);
    free(want);
}

int main(void)
{
    test_table();
    test_capacity();
    test_ordering();
    test_order_truncation();
    test_spec_validation();
    test_reenter_keeps_wait();
    test_aging_with_real_clock();
    test_wait_accumulates();
    test_output_retention();
    test_output_edges();
    test_randomized_order();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("queue tests passed");
    return EXIT_SUCCESS;
}
