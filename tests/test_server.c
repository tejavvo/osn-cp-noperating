#define _POSIX_C_SOURCE 200809L /* nanosleep, clock_gettime */

#include "common/messages.h"
#include "common/protocol.h"
#include "scheduler/server.h"

#include <arpa/inet.h>
#include <errno.h>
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

static void send_register(int fd, uint32_t request)
{
    struct worker_register_message hello = {{4, 2048, 0}, FEATURE_CORE};
    uint8_t payload[CLUSTER_WORKER_REGISTER_BYTES];
    size_t length;

    if (message_encode_worker_register(&hello, payload, sizeof(payload), &length) < 0)
        abort();
    send_frame(fd, MSG_WORKER_REGISTER, request, payload, length);
}

static void send_login(int fd, uint32_t request, const char *username)
{
    struct client_login_message login = {"", FEATURE_CORE};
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

/* Read one END frame; returns its status, or -1. */
static int read_end(int fd, uint32_t request)
{
    uint8_t raw[CLUSTER_HEADER_BYTES], payload[CLUSTER_END_MAX_BYTES];
    struct frame_header header;
    struct end_message end;

    if (read_all(fd, raw, sizeof(raw)) < 0 || protocol_decode_header(raw, &header) < 0 ||
        header.type != MSG_END || header.request_id != request || header.run_id != 0 ||
        header.payload_length > sizeof(payload) ||
        read_all(fd, payload, header.payload_length) < 0 ||
        message_decode_end(payload, header.payload_length, &end) < 0)
        return -1;
    return end.status;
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

    /* Greetings are answered (not yet supported) and the connection stays. */
    fd = dial(running.server);
    send_login(fd, 7, "lordz");
    CHECK(read_end(fd, 7) == STATUS_UNSUPPORTED);
    send_login(fd, 8, "lordz");
    CHECK(read_end(fd, 8) == STATUS_UNSUPPORTED);
    CHECK(connections_become(running.server, 1)); /* The two closed ones are gone. */
    close(fd);

    /* A worker's registration is a valid first frame too. */
    fd = dial(running.server);
    send_register(fd, 3);
    CHECK(read_end(fd, 3) == STATUS_UNSUPPORTED);

    /* Hanging up halfway through a frame only affects that connection. */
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
        send_login(fds[i], (uint32_t)i + 1, "kg");
    for (int i = 0; i < PEERS; i++)
        CHECK(read_end(fds[i], (uint32_t)i + 1) == STATUS_UNSUPPORTED);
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
    signal(SIGPIPE, SIG_IGN); /* Tests write to sockets the server closed. */
    alarm(60);
    test_ticks_and_wake();
    test_first_frame_rules();
    test_many_connections();
    test_create_and_stop();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("server tests passed");
    return EXIT_SUCCESS;
}
