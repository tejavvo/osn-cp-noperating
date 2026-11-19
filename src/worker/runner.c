#define _XOPEN_SOURCE 700

#include "worker/runner.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define RUN_REMOVE_OPEN_DIRECTORIES 16

static int removeentry(const char *path, const struct stat *status, int type, struct FTW *walk) {
    (void)status;
    (void)walk;

    if (type == FTW_DP) {
        return rmdir(path);
    }
    return unlink(path);
}

int runcleanup(const char *directory) {
    if (nftw(directory, removeentry, RUN_REMOVE_OPEN_DIRECTORIES, FTW_DEPTH | FTW_PHYS) != 0 && errno != ENOENT) {
        fprintf(stderr, "[WORKER] could not remove %s: %s\n", directory, strerror(errno));
        return -1;
    }
    return 0;
}

int runprepare(uint32_t job_id, char *directory, size_t directory_size) {
    snprintf(directory, directory_size, "/tmp/osn_job_%" PRIu32, job_id);

    if (runcleanup(directory) != 0) {
        return -1;
    }

    if (mkdir(directory, 0700) != 0) {
        fprintf(stderr, "[WORKER] could not create %s: %s\n", directory, strerror(errno));
        return -1;
    }
    return 0;
}

static void redirectjob(const char *directory) {
    if (chdir(directory) != 0) {
        fprintf(stderr, "[WORKER] chdir %s failed: %s\n", directory, strerror(errno));
        _exit(126);
    }

    int input = open("/dev/null", O_RDONLY);
    int output = open(RUN_OUTPUT_NAME, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (input < 0 || output < 0 || dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0 || dup2(output, STDERR_FILENO) < 0) {
        fprintf(stderr, "[WORKER] could not redirect job input/output: %s\n", strerror(errno));
        _exit(126);
    }

    if (input > STDERR_FILENO) {
        close(input);
    }
    if (output > STDERR_FILENO) {
        close(output);
    }
}

int runcommand(const char *directory, const char *command) {
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[WORKER] fork failed: %s\n", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        redirectjob(directory);

        // the protocol defines no arguments so ..
        char *arguments[] = {(char *)command, NULL};
        execvp(command, arguments);

        fprintf(stderr, "[WORKER] exec %s failed: %s\n", command, strerror(errno));
        _exit(127); // the conventional "command not found" error, also _exit and not exit cuz its faster
    }

    int status;
    while (waitpid(pid, &status, 0) < 0) {
        // EINTR = signal interrupted the wait before the child finished, js a qick check :P
        if (errno != EINTR) {
            fprintf(stderr, "[WORKER] waitpid failed: %s\n", strerror(errno));
            return -1;
        }
    }

    return status;
}
