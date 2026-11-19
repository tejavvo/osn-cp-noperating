#define _POSIX_C_SOURCE 200809L

#include "worker/runner.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int runcommand(const char *command) {
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[WORKER] fork failed: %s\n", strerror(errno));
        return -1;
    }

    if (pid == 0) {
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
