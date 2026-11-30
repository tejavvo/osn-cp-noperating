#define _POSIX_C_SOURCE 200809L /* nanosleep, clock_gettime */

#include "common/messages.h"
#include "common/protocol.h"
#include "scheduler/server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

struct running {
    struct server *server;
    pthread_t thread;
    int result;
};

static void *run(void *argument)
{
    struct running *running = argument;

    running->result = server_run(running->server);
    return NULL;
}

static void start(struct running *running, enum scheduling_algorithm algorithm)
{
    running->server = server_create(0, algorithm);
    if (running->server == NULL || pthread_create(&running->thread, NULL, run, running) != 0)
        abort();
}

static int finish(struct running *running)
{
    server_stop(running->server);
    pthread_join(running->thread, NULL);
    /* run returned, so every connection thread is done with the server. */
    CHECK(server_connections(running->server) == 0);
    server_destroy(running->server);
    return running->result;
}

static uint64_t now_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static void sleep_ms(long ms)
{
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};

    nanosleep(&delay, NULL);
}

/* Wait up to 3 s for the server to hold exactly want connections. */
static bool connections_become(struct server *server, unsigned want)
{
    for (uint64_t end = now_ms() + 3000; now_ms() < end; sleep_ms(5)) {
        if (server_connections(server) == want)
            return true;
    }
    return false;
}

static int dial(struct server *server)
{
    struct sockaddr_in address;
    struct timeval timeout = {5, 0};
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(server_port(server));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0)
        abort();
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

static void send_frame(int fd, uint16_t type, uint32_t request, const uint8_t *payload,
                       size_t length)
{
    struct frame_header header = {CLUSTER_TCP_MAGIC, CLUSTER_PROTOCOL_VERSION, type,
                                  (uint32_t)length, request, 0, 0};
    uint8_t frame[CLUSTER_HEADER_BYTES + 256];

    protocol_encode_header(&header, frame);
    if (length > 0)
        memcpy(frame + CLUSTER_HEADER_BYTES, payload, length);
    CHECK(write(fd, frame, CLUSTER_HEADER_BYTES + length) ==
          (ssize_t)(CLUSTER_HEADER_BYTES + length));
}

static void send_register(int fd, uint32_t request, uint32_t features)
{
    struct worker_register_message hello = {{4, 2048, 1}, features};
    uint8_t payload[CLUSTER_WORKER_REGISTER_BYTES];
    size_t length;

    if (message_encode_worker_register(&hello, payload, sizeof(payload), &length) < 0)
        abort();
    send_frame(fd, MSG_WORKER_REGISTER, request, payload, length);
}

static void send_login(int fd, uint32_t request, const char *username, uint32_t features)
{
    struct client_login_message login = {"", features};
    uint8_t payload[CLUSTER_CLIENT_LOGIN_MAX_BYTES];
    size_t length;

    snprintf(login.username, sizeof(login.username), "%s", username);
    if (message_encode_client_login(&login, payload, sizeof(payload), &length) < 0)
        abort();
    send_frame(fd, MSG_CLIENT_LOGIN, request, payload, length);
}

static int read_all(int fd, uint8_t *data, size_t length)
{
    while (length > 0) {
        ssize_t count = read(fd, data, length);

        if (count <= 0)
            return -1;
        data += count;
        length -= (size_t)count;
    }
    return 0;
}

/* Read one frame that must be a type reply to request; returns its length. */
static long read_reply(int fd, uint16_t type, uint32_t request, uint8_t *payload,
                       size_t capacity)
{
    uint8_t raw[CLUSTER_HEADER_BYTES];
    struct frame_header header;

    if (read_all(fd, raw, sizeof(raw)) < 0 || protocol_decode_header(raw, &header) < 0 ||
        header.type != type || header.request_id != request || header.run_id != 0 ||
        header.payload_length > capacity || read_all(fd, payload, header.payload_length) < 0)
        return -1;
    return (long)header.payload_length;
}

/* Read one END frame; returns its status, or -1. */
static int read_end(int fd, uint32_t request)
{
    uint8_t payload[CLUSTER_END_MAX_BYTES];
    struct end_message end;
    long length = read_reply(fd, MSG_END, request, payload, sizeof(payload));

    if (length < 0 || message_decode_end(payload, (size_t)length, &end) < 0)
        return -1;
    return end.status;
}

/* WELCOME with the expected features, then END OK. Returns the worker ID or -1. */
static long read_welcome(int fd, uint32_t request, uint32_t features)
{
    uint8_t payload[CLUSTER_WELCOME_BYTES];
    struct welcome_message welcome;
    long length = read_reply(fd, MSG_WELCOME, request, payload, sizeof(payload));

    if (length < 0 || message_decode_welcome(payload, (size_t)length, &welcome) < 0 ||
        welcome.features != features || welcome.heartbeat_ms != CLUSTER_HEARTBEAT_MS ||
        read_end(fd, request) != STATUS_OK)
        return -1;
    return (long)welcome.worker_id;
}

/* Wait up to 3 s for worker id to reach state. */
static bool worker_becomes(struct server *server, uint32_t id, int state)
{
    for (uint64_t end = now_ms() + 3000; now_ms() < end; sleep_ms(5)) {
        if (server_worker_state(server, id) == state)
            return true;
    }
    return false;
}

/* True when the server has closed fd (EOF, not a timeout). */
static bool closed_by_server(int fd)
{
    uint8_t byte;

    return read(fd, &byte, 1) == 0;
}

static void test_ticks_and_wake(void)
{
    struct running running;
    uint64_t before;

    start(&running, SCHEDULING_FIFO);
    sleep_ms(2300);
    before = server_passes(running.server);
    /* About one pass a second, and no busy loop. */
    CHECK(before >= 2 && before <= 4);
    server_wake(running.server);
    for (uint64_t end = now_ms() + 500; now_ms() < end; sleep_ms(2)) {
        if (server_passes(running.server) > before)
            break;
    }
    CHECK(server_passes(running.server) > before);
    CHECK(finish(&running) == 0);
}

static void test_first_frame_rules(void)
{
    struct running running;
    uint8_t garbage[CLUSTER_HEADER_BYTES];
    int fd;

    start(&running, SCHEDULING_PRIORITY);
    /* A command before logging in closes the connection. */
    fd = dial(running.server);
    send_frame(fd, MSG_NODES, 1, NULL, 0);
    CHECK(closed_by_server(fd));
    close(fd);

    /* So does a frame that is not ours at all. */
    fd = dial(running.server);
    memset(garbage, 'G', sizeof(garbage));
    CHECK(write(fd, garbage, sizeof(garbage)) == (ssize_t)sizeof(garbage));
    CHECK(closed_by_server(fd));
    close(fd);

    /* A login gets WELCOME (no worker ID) then END OK; greeting twice is refused. */
    fd = dial(running.server);
    send_login(fd, 7, "lordz", FEATURE_CORE);
    CHECK(read_welcome(fd, 7, FEATURE_CORE) == 0);
    send_login(fd, 8, "lordz", FEATURE_CORE);
    CHECK(read_end(fd, 8) == STATUS_BAD_STATE);
    CHECK(connections_become(running.server, 1)); /* The two closed ones are gone. */
    close(fd);

    /* Hanging up halfway through a frame only affects that connection. */
    fd = dial(running.server);
    send_frame(fd, MSG_CLIENT_LOGIN, 9, NULL, 0);
    close(fd);
    CHECK(connections_become(running.server, 0));
    CHECK(finish(&running) == 0);
}

static void test_many_connections(void)
{
    enum { PEERS = 100 };
    struct running running;
    int fds[PEERS];

    start(&running, SCHEDULING_FIFO);
    for (int i = 0; i < PEERS; i++)
        fds[i] = dial(running.server);
    for (int i = 0; i < PEERS; i++)
        send_login(fds[i], (uint32_t)i + 1, "kg", FEATURE_CORE); /* Same name is fine. */
    for (int i = 0; i < PEERS; i++)
        CHECK(read_welcome(fds[i], (uint32_t)i + 1, FEATURE_CORE) == 0);
    CHECK(connections_become(running.server, PEERS));
    for (int i = 0; i < PEERS; i += 2)
        close(fds[i]);
    CHECK(connections_become(running.server, PEERS / 2));

    /* Stopping closes the rest and waits for their threads. */
    CHECK(finish(&running) == 0);
    for (int i = 1; i < PEERS; i += 2) {
        CHECK(closed_by_server(fds[i]));
        close(fds[i]);
    }
}

static void test_registration(void)
{
    struct running running;
    int a, b, c, d;

    uint64_t passes;

    start(&running, SCHEDULING_FIFO);
    a = dial(running.server);
    b = dial(running.server);
    c = dial(running.server);
    /* Register just after a tick; the new worker must trigger its own pass. */
    passes = server_passes(running.server);
    while (server_passes(running.server) == passes)
        sleep_ms(1);
    passes = server_passes(running.server);
    send_register(a, 1, FEATURE_CORE);
    CHECK(read_welcome(a, 1, FEATURE_CORE) == 1001);
    for (uint64_t end = now_ms() + 400; now_ms() < end; sleep_ms(2)) {
        if (server_passes(running.server) > passes)
            break;
    }
    CHECK(server_passes(running.server) > passes);
    /* A worker offering every feature gets only what Milestone 1 supports. */
    send_register(b, 2, FEATURE_CORE | FEATURE_RESILIENCE | FEATURE_ADVANCED |
                            FEATURE_CHECKPOINTS);
    CHECK(read_welcome(b, 2, FEATURE_CORE) == 1002);
    send_register(c, 3, FEATURE_CORE | FEATURE_RESILIENCE);
    CHECK(read_welcome(c, 3, FEATURE_CORE) == 1003);
    CHECK(server_worker_state(running.server, 1002) == WORKER_ALIVE);

    /* A lost worker is DEAD; its ID is never handed out again. */
    close(b);
    CHECK(worker_becomes(running.server, 1002, WORKER_DEAD));
    CHECK(server_worker_state(running.server, 1001) == WORKER_ALIVE);
    CHECK(server_worker_state(running.server, 1003) == WORKER_ALIVE);
    d = dial(running.server);
    send_register(d, 4, FEATURE_CORE);
    CHECK(read_welcome(d, 4, FEATURE_CORE) == 1004);
    CHECK(server_worker_state(running.server, 1005) == 0);
    CHECK(server_worker_state(running.server, 1000) == 0);

    /* A client offering more features also gets CORE only. */
    close(d);
    d = dial(running.server);
    send_login(d, 5, "mdot", FEATURE_CORE | FEATURE_RESILIENCE | FEATURE_ADVANCED);
    CHECK(read_welcome(d, 5, FEATURE_CORE) == 0);
    close(a);
    close(c);
    close(d);
    CHECK(connections_become(running.server, 0));
    CHECK(server_worker_state(running.server, 1001) == WORKER_DEAD);
    CHECK(finish(&running) == 0);
}

/* Each role may send only its own messages; the connection stays open. */
static void test_roles(void)
{
    static const uint8_t bad_name[] = {0, 0, 0, 3, 'a', ' ', 'b', 0, 0, 0, 1};
    static const uint8_t no_cores[] = {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1};
    static const uint8_t trailing[] = {0, 0, 0, 1, 'k', 0, 0, 0, 1, 9};
    struct running running;
    int client, worker, fd;

    start(&running, SCHEDULING_PRIORITY);
    client = dial(running.server);
    send_login(client, 1, "legz", FEATURE_CORE);
    CHECK(read_welcome(client, 1, FEATURE_CORE) == 0);
    send_frame(client, MSG_SUBMIT, 2, NULL, 0);
    CHECK(read_end(client, 2) == STATUS_UNSUPPORTED); /* Comes with the next commit. */
    send_frame(client, MSG_CANCEL, 3, NULL, 0);
    CHECK(read_end(client, 3) == STATUS_UNSUPPORTED); /* Later milestone. */
    send_frame(client, MSG_JOB_STARTED, 4, NULL, 0);
    CHECK(read_end(client, 4) == STATUS_BAD_STATE);   /* A worker's message. */
    send_frame(client, MSG_WELCOME, 5, NULL, 0);
    CHECK(read_end(client, 5) == STATUS_BAD_STATE);   /* The scheduler's own. */
    send_register(client, 6, FEATURE_CORE);
    CHECK(read_end(client, 6) == STATUS_BAD_STATE);
    send_frame(client, 999, 7, NULL, 0);
    CHECK(read_end(client, 7) == STATUS_UNSUPPORTED);

    worker = dial(running.server);
    send_register(worker, 1, FEATURE_CORE);
    CHECK(read_welcome(worker, 1, FEATURE_CORE) == 1001);
    /* Reports get no END; the next request's END proves they were skipped. */
    send_frame(worker, MSG_HEARTBEAT, 0, NULL, 0);
    send_frame(worker, MSG_JOB_STARTED, 0, NULL, 0);
    send_frame(worker, MSG_NODES, 8, NULL, 0);
    CHECK(read_end(worker, 8) == STATUS_BAD_STATE);
    send_login(worker, 9, "kg", FEATURE_CORE);
    CHECK(read_end(worker, 9) == STATUS_BAD_STATE);
    send_frame(worker, MSG_CANCEL, 10, NULL, 0); /* Known, but a client's. */
    CHECK(read_end(worker, 10) == STATUS_BAD_STATE);
    CHECK(server_worker_state(running.server, 1001) == WORKER_ALIVE);
    CHECK(connections_become(running.server, 2));

    /* Malformed greetings close the connection without registering anything. */
    fd = dial(running.server);
    send_frame(fd, MSG_CLIENT_LOGIN, 1, bad_name, sizeof(bad_name));
    CHECK(closed_by_server(fd));
    close(fd);
    fd = dial(running.server);
    send_frame(fd, MSG_CLIENT_LOGIN, 1, trailing, sizeof(trailing));
    CHECK(closed_by_server(fd));
    close(fd);
    fd = dial(running.server);
    send_frame(fd, MSG_WORKER_REGISTER, 1, no_cores, sizeof(no_cores));
    CHECK(closed_by_server(fd));
    close(fd);
    CHECK(server_worker_state(running.server, 1002) == 0);
    close(client);
    close(worker);
    CHECK(finish(&running) == 0);
}

static void test_create_and_stop(void)
{
    struct running running;
    struct server *other;
    uint64_t began;

    CHECK(server_create(0, 0) == NULL && errno == EINVAL);
    CHECK(server_create(0, 3) == NULL && errno == EINVAL);
    start(&running, SCHEDULING_FIFO);
    CHECK(server_port(running.server) != 0);
    other = server_create(server_port(running.server), SCHEDULING_FIFO);
    CHECK(other == NULL && errno == EADDRINUSE);
    sleep_ms(100); /* Let the scheduling thread settle into its 1 s wait. */
    began = now_ms();
    server_stop(running.server);
    server_stop(running.server); /* Idempotent. */
    CHECK(finish(&running) == 0);
    CHECK(now_ms() - began < 500); /* Stop wakes the scheduler; no waiting for a tick. */

    /* Stopping before running makes run return straight away. */
    running.server = server_create(0, SCHEDULING_PRIORITY);
    CHECK(running.server != NULL);
    server_stop(running.server);
    CHECK(server_run(running.server) == 0);
    server_destroy(running.server);
    server_destroy(NULL);
}

int main(void)
{
    int saved_stdout = dup(STDOUT_FILENO), quiet = open("/dev/null", O_WRONLY);

    signal(SIGPIPE, SIG_IGN); /* Tests write to sockets the server closed. */
    alarm(60);
    if (quiet >= 0)
        dup2(quiet, STDOUT_FILENO); /* Hide the scheduler's own log lines. */
    test_ticks_and_wake();
    test_first_frame_rules();
    test_many_connections();
    test_registration();
    test_roles();
    test_create_and_stop();
    fflush(stdout);
    dup2(saved_stdout, STDOUT_FILENO);
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("server tests passed");
    return EXIT_SUCCESS;
}
