#define _XOPEN_SOURCE 700

#include "worker/runner.h"
#include "worker/limits.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <signal.h>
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

typedef struct start_report {
    char step[32];
    int error_number;
} start_report_t;

typedef struct signal_description {
    int number;
    const char *name;
    const char *meaning;
} signal_description_t;

static const signal_description_t signal_descriptions[] = {
    {SIGSEGV, "SIGSEGV", "segmentation fault"},
    {SIGFPE, "SIGFPE", "floating point exception"},
    {SIGABRT, "SIGABRT", "aborted"},
    {SIGBUS, "SIGBUS", "bus error"},
    {SIGILL, "SIGILL", "illegal instruction"},
    {SIGKILL, "SIGKILL", "killed"},
    {SIGTERM, "SIGTERM", "terminated"},
    {SIGINT, "SIGINT", "interrupted"},
    {SIGHUP, "SIGHUP", "hangup"},
    {SIGQUIT, "SIGQUIT", "quit"},
    {SIGPIPE, "SIGPIPE", "broken pipe"},
    {SIGXCPU, "SIGXCPU", "cpu time limit exceeded"},
    {SIGXFSZ, "SIGXFSZ", "file size limit exceeded"},
};

static void reportfailure(int report_fd, const char *step) {
    start_report_t report;
    int error_number = errno;

    memset(&report, 0, sizeof report);
    snprintf(report.step, sizeof report.step, "%s", step);
    report.error_number = error_number;

    ssize_t written = write(report_fd, &report, sizeof report);
    (void)written;

    _exit(strcmp(step, "exec") == 0 && error_number == ENOENT ? 127 : 126); // the conventional "command not found" error, also _exit and not exit cuz its faster
}

static void redirectjob(const char *directory, int report_fd) {
    if (chdir(directory) != 0) {
        reportfailure(report_fd, "chdir");
    }

    int input = open("/dev/null", O_RDONLY);
    int output = open(RUN_OUTPUT_NAME, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (input < 0 || output < 0 || dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0 || dup2(output, STDERR_FILENO) < 0) {
        reportfailure(report_fd, "redirect");
    }

    if (input > STDERR_FILENO) {
        close(input);
    }
    if (output > STDERR_FILENO) {
        close(output);
    }
}

static ssize_t readreport(int fd, start_report_t *report) {
    size_t total = 0;

    while (total < sizeof *report) {
        ssize_t read_count = read(fd, (char *)report + total, sizeof *report - total);
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (read_count == 0) {
            break;
        }
        total += (size_t)read_count;
    }
    return (ssize_t)total;
}

static void describestatus(int status, uint32_t time_sec, run_result_t *result) {
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU) {
        result->reason = FINISH_TIMEOUT;
        result->signal_number = SIGXCPU;
        snprintf(result->detail, sizeof result->detail, "wall-clock timeout exceeded (%" PRIu32 "s limit)", time_sec);
        return;
    }

    if (WIFEXITED(status)) {
        result->reason = FINISH_EXITED;
        result->exit_code = WEXITSTATUS(status);
        snprintf(result->detail, sizeof result->detail, "exited with code %d", result->exit_code);
        return;
    }

    result->reason = FINISH_SIGNALLED;
    result->signal_number = WTERMSIG(status);
    for (size_t i = 0; i < sizeof signal_descriptions / sizeof signal_descriptions[0]; i++) {
        if (signal_descriptions[i].number == result->signal_number) {
            snprintf(result->detail, sizeof result->detail, "terminated by signal %d (%s - %s)", result->signal_number, signal_descriptions[i].name, signal_descriptions[i].meaning);
            return;
        }
    }
    snprintf(result->detail, sizeof result->detail, "terminated by signal %d", result->signal_number);
}

static void describefailure(const start_report_t *report, const char *command, run_result_t *result) {
    result->reason = FINISH_START_ERROR;

    if (strcmp(report->step, "exec") == 0 && report->error_number == ENOENT) {
        result->exit_code = 127;
        snprintf(result->detail, sizeof result->detail, "exited with code 127 (command not found: %.100s)", command);
    } else if (strcmp(report->step, "exec") == 0) {
        result->exit_code = 126;
        snprintf(result->detail, sizeof result->detail, "exited with code 126 (could not execute %.100s: %s)", command, strerror(report->error_number));
    } else {
        snprintf(result->detail, sizeof result->detail, "could not start job: %s failed: %s", report->step, strerror(report->error_number));
    }
}

int runcommand(const char *directory, const char *command, uint32_t time_sec, uint32_t ram_mb, run_result_t *result) {
    memset(result, 0, sizeof *result);

    int report_pipe[2];
    if (pipe(report_pipe) != 0) {
        fprintf(stderr, "[WORKER] pipe failed: %s\n", strerror(errno));
        return -1;
    }
    if (fcntl(report_pipe[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(report_pipe[1], F_SETFD, FD_CLOEXEC) != 0) {
        fprintf(stderr, "[WORKER] fcntl failed: %s\n", strerror(errno));
        close(report_pipe[0]);
        close(report_pipe[1]);
        return -1;
    }

    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[WORKER] fork failed: %s\n", strerror(errno));
        close(report_pipe[0]);
        close(report_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        close(report_pipe[0]);
        redirectjob(directory, report_pipe[1]);

        const char *failed_step = NULL;
        if (applylimits(time_sec, ram_mb, &failed_step) != 0) {
            reportfailure(report_pipe[1], failed_step);
        }

        // the protocol defines no arguments so ..
        char *arguments[] = {(char *)command, NULL};
        execvp(command, arguments);
        reportfailure(report_pipe[1], "exec");
    }

    close(report_pipe[1]);
    start_report_t report;
    ssize_t report_size = readreport(report_pipe[0], &report);
    close(report_pipe[0]);

    int status;
    while (waitpid(pid, &status, 0) < 0) {
        // EINTR = signal interrupted the wait before the child finished, js a qick check :P
        if (errno != EINTR) {
            fprintf(stderr, "[WORKER] waitpid failed: %s\n", strerror(errno));
            return -1;
        }
    }

    if (report_size == (ssize_t)sizeof report) {
        report.step[sizeof report.step - 1] = '\0';
        describefailure(&report, command, result);
    } else {
        describestatus(status, time_sec, result);
    }
    return 0;
}
