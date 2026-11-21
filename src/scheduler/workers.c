#include "scheduler/workers.h"

#include <errno.h>
#include <stdlib.h>

#define ALL_FEATURES \
    (FEATURE_CORE | FEATURE_RESILIENCE | FEATURE_ADVANCED | FEATURE_CHECKPOINTS)

struct worker_table {
    struct worker **workers; /* workers[i] has ID CLUSTER_FIRST_WORKER_ID + i. */
    size_t count;
    size_t capacity;
};

struct worker_table *worker_table_create(void)
{
    return calloc(1, sizeof(struct worker_table));
}

void worker_table_destroy(struct worker_table *table)
{
    if (table == NULL)
        return;
    for (size_t i = 0; i < table->count; i++)
        free(table->workers[i]);
    free(table->workers);
    free(table);
}

struct worker *worker_table_add(struct worker_table *table,
                                const struct resources *capacity,
                                uint32_t features, void *connection)
{
    struct worker *worker;

    /* CORE is required and each later feature needs all earlier ones. */
    if (table == NULL || capacity == NULL || capacity->cores == 0 ||
        capacity->ram_mb == 0 || features == 0 || features > ALL_FEATURES ||
        (features & (features + 1)) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (table->count > UINT32_MAX - CLUSTER_FIRST_WORKER_ID) { /* IDs exhausted. */
        errno = EOVERFLOW;
        return NULL;
    }
    if (table->count == table->capacity) {
        size_t slots = table->capacity == 0 ? 16 : table->capacity * 2;
        struct worker **grown = realloc(table->workers, slots * sizeof(*grown));

        if (grown == NULL)
            return NULL;
        table->workers = grown;
        table->capacity = slots;
    }
    worker = calloc(1, sizeof(*worker));
    if (worker == NULL)
        return NULL;
    worker->id = CLUSTER_FIRST_WORKER_ID + (uint32_t)table->count;
    worker->state = WORKER_ALIVE;
    worker->features = features;
    worker->total = *capacity;
    worker->free = *capacity;
    worker->cpu_load = CLUSTER_UNKNOWN_CPU_LOAD;
    worker->connection = connection;
    table->workers[table->count++] = worker;
    return worker;
}

struct worker *worker_table_find(struct worker_table *table, uint32_t id)
{
    if (table == NULL || id < CLUSTER_FIRST_WORKER_ID ||
        id - CLUSTER_FIRST_WORKER_ID >= table->count)
        return NULL;
    return table->workers[id - CLUSTER_FIRST_WORKER_ID];
}

size_t worker_table_count(const struct worker_table *table)
{
    return table == NULL ? 0 : table->count;
}

struct worker *worker_table_at(struct worker_table *table, size_t index)
{
    if (table == NULL || index >= table->count)
        return NULL;
    return table->workers[index];
}

static bool fits(const struct resources *free, const struct resources *request)
{
    return request->cores <= free->cores && request->ram_mb <= free->ram_mb &&
           request->gpu <= free->gpu;
}

bool worker_qualifies(const struct worker *worker, const struct resources *request)
{
    return worker != NULL && request != NULL && worker->state == WORKER_ALIVE &&
           fits(&worker->free, request);
}

int worker_reserve(struct worker *worker, const struct resources *request)
{
    if (worker == NULL || request == NULL || worker->pending_jobs == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!fits(&worker->free, request)) {
        errno = EBUSY;
        return -1;
    }
    worker->free.cores -= request->cores;
    worker->free.ram_mb -= request->ram_mb;
    worker->free.gpu -= request->gpu;
    worker->pending_jobs++;
    return 0;
}

int worker_start(struct worker *worker)
{
    if (worker == NULL || worker->pending_jobs == 0 ||
        worker->running_jobs == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    worker->pending_jobs--;
    worker->running_jobs++;
    return 0;
}

int worker_release(struct worker *worker, const struct resources *request,
                   bool was_running)
{
    uint32_t *jobs;

    if (worker == NULL || request == NULL) {
        errno = EINVAL;
        return -1;
    }
    jobs = was_running ? &worker->running_jobs : &worker->pending_jobs;
    /* Compare against the remaining headroom so the sums cannot overflow. */
    if (*jobs == 0 || request->cores > worker->total.cores - worker->free.cores ||
        request->ram_mb > worker->total.ram_mb - worker->free.ram_mb ||
        request->gpu > worker->total.gpu - worker->free.gpu) {
        errno = EINVAL;
        return -1;
    }
    worker->free.cores += request->cores;
    worker->free.ram_mb += request->ram_mb;
    worker->free.gpu += request->gpu;
    (*jobs)--;
    return 0;
}
