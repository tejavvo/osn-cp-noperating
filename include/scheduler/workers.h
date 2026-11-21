#ifndef SCHEDULER_WORKERS_H
#define SCHEDULER_WORKERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/protocol.h"
#include "common/types.h"

/* One registered worker. Records stay in the table after the worker leaves so
 * IDs are never reused. Callers serialize access with the scheduler state lock.
 */
struct worker {
    uint32_t id;
    enum worker_state state;
    uint32_t features;
    struct resources total;
    struct resources free;  /* total minus pending and running reservations. */
    uint32_t pending_jobs;  /* Reserved, not yet RUNNING. */
    uint32_t running_jobs;
    uint32_t cpu_load;      /* Hundredths of a percent, or CLUSTER_UNKNOWN_CPU_LOAD. */
    void *connection;       /* Owned by the server layer; never freed here. */
};

struct worker_table;

struct worker_table *worker_table_create(void);
void worker_table_destroy(struct worker_table *table);

/* Register an ALIVE worker with the next ID (starting at CLUSTER_FIRST_WORKER_ID)
 * and all of capacity free. Returns NULL with errno EINVAL for zero cores or
 * RAM or a feature mask that lacks CORE or skips a bit, EOVERFLOW when IDs
 * run out, or ENOMEM.
 */
struct worker *worker_table_add(struct worker_table *table,
                                const struct resources *capacity,
                                uint32_t features, void *connection);
struct worker *worker_table_find(struct worker_table *table, uint32_t id);
size_t worker_table_count(const struct worker_table *table);
/* Workers in ascending ID order; index < worker_table_count(). */
struct worker *worker_table_at(struct worker_table *table, size_t index);

/* True when the worker is ALIVE and has enough free cores, RAM and GPUs. */
bool worker_qualifies(const struct worker *worker, const struct resources *request);

/* Reservation accounting. reserve fails (-1/EBUSY) when the request does not
 * fit the free resources, leaving the worker unchanged. start moves one
 * reservation from pending to running. release returns resources from a
 * pending (was_running false) or running reservation; it fails (-1/EINVAL)
 * without changes if that would exceed total or underflow a job count.
 */
int worker_reserve(struct worker *worker, const struct resources *request);
int worker_start(struct worker *worker);
int worker_release(struct worker *worker, const struct resources *request,
                   bool was_running);

#endif
