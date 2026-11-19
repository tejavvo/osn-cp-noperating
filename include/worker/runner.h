#ifndef WORKER_RUNNER_H
#define WORKER_RUNNER_H

#include <stddef.h>
#include <stdint.h>

#define RUN_DIRECTORY_BYTES 64u
#define RUN_OUTPUT_NAME "output.log"

int runprepare(uint32_t job_id, char *directory, size_t directory_size);
int runcommand(const char *directory, const char *command);
int runcleanup(const char *directory);

#endif
