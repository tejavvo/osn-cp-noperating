#include "common/cli.h"
#include "common/protocol.h"
#include "worker/runner.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(const char *program) {
    fprintf(stderr, "usage: %s [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> [-gpu <num>] [-discovery-port <port>]\n", program);
    fprintf(stderr, "       %s -local <command>\n", program);
}

static void printoutput(const char *directory) {
    char path[RUN_DIRECTORY_BYTES + sizeof RUN_OUTPUT_NAME + 1];
    snprintf(path, sizeof path, "%s/%s", directory, RUN_OUTPUT_NAME);

    FILE *file = fopen(path, "r");
    if (file == NULL) {
        printf("[WORKER] could not open %s\n", path);
        return;
    }

    printf("----- %s -----\n", path);
    char buffer[4096];
    size_t read_count;
    while ((read_count = fread(buffer, 1, sizeof buffer, file)) > 0) {
        fwrite(buffer, 1, read_count, stdout);
    }
    printf("----- end of %s -----\n", path);
    fclose(file);
}

static const char *reasonname(enum finish_reason reason) {
    switch (reason) {
    case FINISH_EXITED: return "EXITED";
    case FINISH_SIGNALLED: return "SIGNALLED";
    case FINISH_TIMEOUT: return "TIMEOUT";
    case FINISH_MEMORY_LIMIT: return "MEMORY_LIMIT";
    case FINISH_CANCELLED: return "CANCELLED";
    case FINISH_PREEMPTED: return "PREEMPTED";
    case FINISH_MIGRATED: return "MIGRATED";
    case FINISH_START_ERROR: return "START_ERROR";
    }
    return "UNKNOWN";
}

static int runlocal(const char *command) {
    char directory[RUN_DIRECTORY_BYTES];
    if (runprepare(1, directory, sizeof directory) != 0) {
        return EXIT_FAILURE;
    }

    printf("[WORKER] running %s locally in %s\n", command, directory);

    run_result_t result;
    if (runcommand(directory, command, &result) != 0) {
        printf("[WORKER] %s could not be started\n", command);
        runcleanup(directory);
        return EXIT_FAILURE;
    }

    const char *state = result.reason == FINISH_EXITED && result.exit_code == 0 ? "COMPLETED" : "FAILED";
    printf("[WORKER] %s %s. reason: %s, exit code: %d, signal: %d. %s\n", command, state, reasonname(result.reason), result.exit_code, result.signal_number, result.detail);
    printoutput(directory);

    runcleanup(directory);
    return EXIT_SUCCESS;
}

static void clampcapacity(struct resources *capacity) {
    long cpu_count = sysconf(_SC_NPROCESSORS_ONLN); // active cpu cores (the liek same count as nproc)
    long page_count = sysconf(_SC_PHYS_PAGES); // # of physical ram pages
    long page_size = sysconf(_SC_PAGESIZE); // size of page bruh 

    // lol we dont use gpu its js a count according to the specification, why're we taking it

    // oh and using PRIu32/64 since lu wont work accross different systems using differnt 32, 64 bit devices. like windows 64 bit and linux 32 bit longs are defined differntly
    // not that deep tho https://www.open-std.org/jtc1/sc22/wg14/www/docs/n1570.pdf

    if (cpu_count < 1) {
        fprintf(stderr, "[WORKER] warning: couldnt fetch system using %" PRIu32 " cores as given.\n", capacity->cores);
    } else if (capacity->cores > (unsigned long)cpu_count) {
        fprintf(stderr, "[WORKER] warning: requested %" PRIu32 " cores but only %ld are available. clamping to %ld.\n", capacity->cores, cpu_count, cpu_count);
        capacity->cores = (uint32_t)cpu_count;
    }

    if (page_count < 1 || page_size < 1) {
        fprintf(stderr, "[WORKER] warning: couldnt fetch RAM. Using %" PRIu32 " MB as given.\n", capacity->ram_mb);
        return;
    }
    uint64_t ram_mb = (uint64_t)page_count * (uint64_t)page_size / CLUSTER_BYTES_PER_MB;
    if (capacity->ram_mb > ram_mb) {
        fprintf(stderr, "[WORKER] warning: requested %" PRIu32 " MB RAM but only %" PRIu64 " MB is available. clamping to %" PRIu64 " MB.\n", capacity->ram_mb, ram_mb, ram_mb);
        capacity->ram_mb = (uint32_t)ram_mb;
    }
}

int main(int argc, char **argv) {
    const char *fallback_ip = NULL;
    uint16_t fallback_port = 0;
    uint16_t discovery_port = CLUSTER_DEFAULT_DISCOVERY_PORT;
    struct resources capacity = {0};

    bool have_cores = false, have_ram = false, have_gpu = false;
    bool have_discovery_port = false;
    int i = 1;

    if (argc == 3 && strcmp(argv[1], "-local") == 0) {
        return runlocal(argv[2]);
    }

    if (i < argc && argv[i][0] != '-') {
        if (i + 1 >= argc || !cli_valid_ipv4(argv[i]) || !cli_parse_port(argv[i + 1], &fallback_port)) {
            fprintf(stderr, "Invalid fallback. Expected an IPv4 address and port 1..65535.\n");
            goto invalid;
        }
        fallback_ip = argv[i];
        i += 2;
    }

    for (; i < argc; i += 2) {
        if (i + 1 >= argc) {
            fprintf(stderr, "Missing value for %s.\n", argv[i]);
            goto invalid;
        }

        const char *option = argv[i];
        const char *value = argv[i + 1];

        if (strcmp(option, "-cores") == 0 && !have_cores && cli_parse_u32(value, 1u, UINT32_MAX, &capacity.cores)) {
            have_cores = true;
        } else if (strcmp(option, "-ram") == 0 && !have_ram && cli_parse_u32(value, 1u, UINT32_MAX, &capacity.ram_mb)) {
            have_ram = true;
        } else if (strcmp(option, "-gpu") == 0 && !have_gpu && cli_parse_u32(value, 0u, UINT32_MAX, &capacity.gpu)) {
            have_gpu = true;
        } else if (strcmp(option, "-discovery-port") == 0 && !have_discovery_port && cli_parse_port(value, &discovery_port)) {
            have_discovery_port = true;
        } else {
            fprintf(stderr, "Unknown, repeated, or invalid option: %s %s.\n", option, value);
            goto invalid;
        }
    }

    if (!have_cores || !have_ram) {
        fprintf(stderr, "Both -cores and -ram require positive integer values.\n");
        goto invalid;
    }

    clampcapacity(&capacity);

    printf("[WORKER] Advertised capacity: %" PRIu32 " cores, %" PRIu32
           " MB RAM, %" PRIu32 " GPUs. Discovery port: %u.\n",
           capacity.cores, capacity.ram_mb, capacity.gpu, (unsigned)discovery_port);
    if (fallback_ip != NULL) {
        printf("[WORKER] Configured fallback: %s:%u.\n", fallback_ip, (unsigned)fallback_port);
    } else {
        printf("[WORKER] No fallback address configured.\n");
    }
    printf("[WORKER] Configuration validated. Networking is not implemented yet.\n");
    return EXIT_SUCCESS;

invalid:
    usage(argv[0]);
    return EXIT_FAILURE;
}
