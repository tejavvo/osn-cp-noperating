#ifndef SCHEDULER_JOBS_H
#define SCHEDULER_JOBS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/protocol.h"
#include "common/types.h"

/* One scheduler-side job record. Records stay in the table after they finish
 * so status and logs keep working. Callers serialize access to a table and its
 * records with the scheduler state lock.
 */
struct job {
    uint32_t id;
    char owner[CLUSTER_MAX_USERNAME_BYTES + 1u];
    struct job_spec spec;
    uint64_t submit_seq;      /* Original submission order; never changes. */
    enum job_state state;
    uint32_t worker_id;       /* 0 while unassigned. */
    uint32_t attempt;         /* Starts at 1; grows only on worker-failure retry. */
    uint32_t run_id;          /* Identifies the current dispatch of this job. */
    int dispatch_pending;     /* Resources reserved, not yet RUNNING. */
    int reserved;             /* Holds resources on worker_id for run_id. */
    uint64_t queued_wait_ms;  /* Cumulative time spent QUEUED before this stint. */
    uint64_t queued_since_ms; /* Start of the current QUEUED stint. */
    uint8_t *output;          /* Last CLUSTER_RETAINED_OUTPUT_BYTES of output. */
    size_t output_len;
    enum finish_reason finish_reason;
    int exit_code;
    int has_result;
};

struct job_table;

struct job_table *job_table_create(void);
void job_table_destroy(struct job_table *table);

/* Rules every stored spec meets: a nonempty NUL-terminated command, positive
 * cores, RAM and time, priority 1..3, and a bounded dependency list.
 */
bool job_spec_valid(const struct job_spec *spec);

/* Copies the spec (including dependencies), assigns the next job ID and
 * submission sequence, and leaves the job in the given initial state (QUEUED or
 * WAITING) at time now_ms. Returns NULL with errno set on failure: EINVAL for
 * an empty or long owner or an invalid spec, EOVERFLOW when IDs run out.
 */
struct job *job_table_add(struct job_table *table, const char *owner,
                          const struct job_spec *spec, enum job_state state,
                          uint64_t now_ms);
struct job *job_table_find(struct job_table *table, uint32_t id);
size_t job_table_count(const struct job_table *table);

/* Queued-wait bookkeeping. Wait accrues only while QUEUED, across requeues.
 * Entering QUEUED again while already QUEUED keeps the current stint.
 */
void job_enter_queued(struct job *job, uint64_t now_ms);
void job_leave_queued(struct job *job, uint64_t now_ms);
uint64_t job_queued_wait_ms(const struct job *job, uint64_t now_ms);

/* max(1, priority - floor(queued_wait_ms / CLUSTER_AGING_INTERVAL_MS)). */
unsigned job_effective_priority(const struct job *job, uint64_t now_ms);

/* Append output, keeping only the newest CLUSTER_RETAINED_OUTPUT_BYTES.
 * Returns 0, or -1 with errno set on allocation failure.
 */
int job_append_output(struct job *job, const uint8_t *data, size_t length);

#endif
