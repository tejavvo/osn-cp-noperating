#include "common/cli.h"
#include "common/protocol.h"
#include "worker/runner.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <getopt.h>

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
    struct in_addr fallback_addr = {0};
    uint16_t fallback_port = 0;
    uint16_t discovery_port = CLUSTER_DEFAULT_DISCOVERY_PORT;
    struct resources capacity = {0};

    struct option opts[] = {
        {"cores", required_argument, NULL, 1}, // required
        {"ram", required_argument, NULL, 2}, // required
        {"gpu", required_argument, NULL, 3},
        {"discovery-port", required_argument, NULL, 4},
        {0, 0, 0, 0}
    };

    if (argc == 3 && strcmp(argv[1], "-local") == 0) {
        return runlocal(argv[2]);
    }

    do {
        // "+" makes getopt stop at the first non-option instead of permuting, so the
        // optional <scheduler_ip> <scheduler_port> pair is handled in default below.
        int c = getopt_long_only(argc, argv, "+", opts, NULL);

        switch (c) {
            case 1:
                if (!cli_parse_u32(optarg, 1u, UINT32_MAX, &capacity.cores)) {
                    fprintf(stderr, "[WORKER] error: could not parse cores %s as a u32 bit integer\n", optarg);
                    usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            case 2:
                if (!cli_parse_u32(optarg, 1u, UINT32_MAX, &capacity.ram_mb)) {
                    fprintf(stderr, "[WORKER] error: could not parse RAM %s as a u32 bit integer\n", optarg);
                    usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            case 3:
                if (!cli_parse_u32(optarg, 0u, UINT32_MAX, &capacity.gpu)) {
                    fprintf(stderr, "[WORKER] error: could not parse gpu %s as a u32 bit integer\n", optarg);
                    usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            case 4:
                if (!cli_parse_port(optarg, &discovery_port)) {
                    fprintf(stderr, "[WORKER] error: could not parse discovery port %s as a u32 bit integer\n", optarg);
                    usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            default:
                if (fallback_addr.s_addr == 0 && cli_valid_ipv4(argv[optind++], &fallback_addr)) {
                    if (!cli_parse_port(argv[optind++], &fallback_port)) {
                        fprintf(stderr, "[WORKER] error: on defining a fallback ip, must also define a fallback port\n");
                        usage(argv[0]);
                        return EXIT_FAILURE;
                    }
                    break;
                }

                fprintf(stderr, "[WORKER] error: bad option near '%s'\n", argv[optind - 1]);
                usage(argv[0]);
                return EXIT_FAILURE;
        }
    } while (optind < argc);

    if (!capacity.cores || !capacity.ram_mb) {
        fprintf(stderr, "[WORKER] error: both -cores and -ram require input.\n");
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    clampcapacity(&capacity);

    printf("[WORKER] Advertised capacity: %" PRIu32 " cores, %" PRIu32
           " MB RAM, %" PRIu32 " GPUs. Discovery port: %u.\n",
           capacity.cores, capacity.ram_mb, capacity.gpu, (unsigned)discovery_port);
    if (fallback_addr.s_addr != 0) {
        printf("[WORKER] Configured fallback: %s:%u.\n", inet_ntoa(fallback_addr), (unsigned)fallback_port);
    } else {
        printf("[WORKER] No fallback address configured.\n");
    }
    printf("[WORKER] Configuration validated. Networking is not implemented yet.\n");
    return EXIT_SUCCESS;
}
