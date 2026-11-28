#ifndef WORKER_RUNNER_H
#define WORKER_RUNNER_H

#include "common/types.h"

#include <stddef.h>
#include <stdint.h>

#define RUN_DIRECTORY_BYTES 64u
#define RUN_OUTPUT_NAME "output.log"
#define RUN_DETAIL_BYTES 256u

typedef struct run_result {
    enum finish_reason reason;
    int exit_code;
    int signal_number;
    char detail[RUN_DETAIL_BYTES];
} run_result_t;

int runprepare(uint32_t job_id, char *directory, size_t directory_size);
int runcommand(const char *directory, const char *command, uint32_t time_sec, uint32_t ram_mb, run_result_t *result);
int runcleanup(const char *directory);

#endif
