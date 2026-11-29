#define _XOPEN_SOURCE 700

#include "worker/limits.h"
#include "common/types.h"

#include <sys/resource.h>

static int setlimit(int resource, rlim_t soft_limit, rlim_t hard_limit) {
    struct rlimit current;

    if (getrlimit(resource, &current) != 0) {
        return -1;
    }

    if (current.rlim_max != RLIM_INFINITY && hard_limit > current.rlim_max) {
        hard_limit = current.rlim_max;
    }
    if (soft_limit > hard_limit) {
        soft_limit = hard_limit;
    }

    struct rlimit wanted = {soft_limit, hard_limit};
    return setrlimit(resource, &wanted);
}

int applylimits(uint32_t time_sec, uint32_t ram_mb, const char **failed_step) {
    if (setlimit(RLIMIT_CPU, (rlim_t)time_sec, (rlim_t)time_sec + 1) != 0) {
        *failed_step = "setrlimit RLIMIT_CPU";
        return -1;
    }

    rlim_t ram_bytes = (rlim_t)ram_mb * CLUSTER_BYTES_PER_MB;
    if (setlimit(RLIMIT_AS, ram_bytes, ram_bytes) != 0) {
        *failed_step = "setrlimit RLIMIT_AS";
        return -1;
    }

    if (setlimit(RLIMIT_NPROC, LIMITS_PROCESS_COUNT, LIMITS_PROCESS_COUNT) != 0) {
        *failed_step = "setrlimit RLIMIT_NPROC";
        return -1;
    }

    return 0;
}
