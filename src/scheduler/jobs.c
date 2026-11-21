#include "scheduler/jobs.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct job_table {
    struct job **jobs; /* jobs[i] has ID CLUSTER_FIRST_JOB_ID + i. */
    size_t count;
    size_t capacity;
    uint64_t next_seq;
};

bool job_spec_valid(const struct job_spec *spec)
{
    return spec != NULL &&
           memchr(spec->command, '\0', sizeof(spec->command)) != NULL &&
           spec->command[0] != '\0' && spec->resources.cores > 0 &&
           spec->resources.ram_mb > 0 && spec->time_sec > 0 &&
           spec->priority >= 1 && spec->priority <= 3 &&
           spec->dependency_count <= CLUSTER_MAX_DEPENDENCIES &&
           (spec->dependency_count == 0 || spec->dependencies != NULL);
}

struct job_table *job_table_create(void)
{
    struct job_table *table = calloc(1, sizeof(*table));

    if (table != NULL)
        table->next_seq = 1;
    return table;
}

static void job_free(struct job *job)
{
    if (job == NULL)
        return;
    free(job->spec.dependencies);
    free(job->output);
    free(job);
}

void job_table_destroy(struct job_table *table)
{
    if (table == NULL)
        return;
    for (size_t i = 0; i < table->count; i++)
        job_free(table->jobs[i]);
    free(table->jobs);
    free(table);
}

struct job *job_table_add(struct job_table *table, const char *owner,
                          const struct job_spec *spec, enum job_state state,
                          uint64_t now_ms)
{
    struct job *job;

    if (table == NULL || owner == NULL || spec == NULL ||
        (state != JOB_QUEUED && state != JOB_WAITING) || owner[0] == '\0' ||
        strlen(owner) > CLUSTER_MAX_USERNAME_BYTES || !job_spec_valid(spec)) {
        errno = EINVAL;
        return NULL;
    }
    if (table->count > UINT32_MAX - CLUSTER_FIRST_JOB_ID) { /* IDs exhausted. */
        errno = EOVERFLOW;
        return NULL;
    }
    if (table->count == table->capacity) {
        size_t capacity = table->capacity == 0 ? 64 : table->capacity * 2;
        struct job **grown = realloc(table->jobs, capacity * sizeof(*grown));

        if (grown == NULL)
            return NULL;
        table->jobs = grown;
        table->capacity = capacity;
    }
    job = calloc(1, sizeof(*job));
    if (job == NULL)
        return NULL;
    job->spec = *spec;
    job->spec.dependencies = NULL;
    if (spec->dependency_count > 0) {
        size_t bytes = (size_t)spec->dependency_count * sizeof(struct dependency);

        job->spec.dependencies = malloc(bytes);
        if (job->spec.dependencies == NULL) {
            free(job);
            return NULL;
        }
        memcpy(job->spec.dependencies, spec->dependencies, bytes);
    }
    job->id = CLUSTER_FIRST_JOB_ID + (uint32_t)table->count;
    job->submit_seq = table->next_seq++;
    job->attempt = 1;
    strcpy(job->owner, owner);
    if (state == JOB_QUEUED)
        job_enter_queued(job, now_ms); /* Sets the state and starts the stint. */
    else
        job->state = state;
    table->jobs[table->count++] = job;
    return job;
}

struct job *job_table_find(struct job_table *table, uint32_t id)
{
    if (table == NULL || id < CLUSTER_FIRST_JOB_ID ||
        id - CLUSTER_FIRST_JOB_ID >= table->count)
        return NULL;
    return table->jobs[id - CLUSTER_FIRST_JOB_ID];
}

size_t job_table_count(const struct job_table *table)
{
    return table == NULL ? 0 : table->count;
}

void job_enter_queued(struct job *job, uint64_t now_ms)
{
    if (job->state == JOB_QUEUED) /* Already accruing; keep the current stint. */
        return;
    job->state = JOB_QUEUED;
    job->queued_since_ms = now_ms;
}

void job_leave_queued(struct job *job, uint64_t now_ms)
{
    job->queued_wait_ms = job_queued_wait_ms(job, now_ms);
    job->queued_since_ms = now_ms;
}

uint64_t job_queued_wait_ms(const struct job *job, uint64_t now_ms)
{
    uint64_t total = job->queued_wait_ms;

    if (job->state == JOB_QUEUED && now_ms > job->queued_since_ms)
        total += now_ms - job->queued_since_ms;
    return total;
}

unsigned job_effective_priority(const struct job *job, uint64_t now_ms)
{
    uint64_t steps = job_queued_wait_ms(job, now_ms) / CLUSTER_AGING_INTERVAL_MS;

    if (steps >= job->spec.priority || job->spec.priority <= 1)
        return 1;
    return job->spec.priority - (unsigned)steps;
}

int job_append_output(struct job *job, const uint8_t *data, size_t length)
{
    const size_t keep = CLUSTER_RETAINED_OUTPUT_BYTES;
    size_t total;
    uint8_t *grown;

    if (length == 0)
        return 0;
    if (data == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (length >= keep) { /* The new data alone fills the retained window. */
        data += length - keep;
        length = keep;
        job->output_len = 0;
    }
    total = job->output_len + length;
    if (total > keep) { /* Drop the oldest bytes to make room. */
        size_t drop = total - keep;

        memmove(job->output, job->output + drop, job->output_len - drop);
        job->output_len -= drop;
        total = keep;
    }
    grown = realloc(job->output, total);
    if (grown == NULL)
        return -1;
    job->output = grown;
    memcpy(job->output + job->output_len, data, length);
    job->output_len = total;
    return 0;
}
