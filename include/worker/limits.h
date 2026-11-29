#ifndef WORKER_LIMITS_H
#define WORKER_LIMITS_H

#include <stdint.h>

#define LIMITS_PROCESS_COUNT 64u

int applylimits(uint32_t time_sec, uint32_t ram_mb, const char **failed_step);

#endif
