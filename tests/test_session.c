#define _POSIX_C_SOURCE 200809L /* alarm */

#include "scheduler/session.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* The session runs on its own thread, as it will in the scheduler. */
struct runner {
    struct session *session;
    pthread_t thread;
    int end;
    int error;
};

struct seen {
    unsigned count;
    int reject_type;  /* Reject frames of this type. */
    int close_type;   /* session_close() on frames of this type. */
};

static struct frame_header make_header(uint16_t type, uint32_t length, uint32_t request)
{
    struct frame_header header = {CLUSTER_TCP_MAGIC, CLUSTER_PROTOCOL_VERSION, type,
                                  length, request, 0, 0};

    return header;
}

/* Echo each frame back with request_id + 1000. */
static int echo(struct session *session, const struct frame_header *header,
                const uint8_t *payload, void *context)
{
    struct seen *seen = context;
    struct frame_header reply = *header;

    seen->count++;
    if (header->type == seen->reject_type)
        return -1;
    if (header->type == seen->close_type) {
        session_close(session);
        return 0;
    }
    reply.request_id += 1000;
    CHECK(session_post(session, &reply, payload) == 0);
    return 0;
}

static void *run(void *argument)
{
    struct runner *runner = argument;

    runner->end = session_run(runner->session);
    runner->error = errno;
    return NULL;
}

static int start(struct runner *runner, int fds[2], struct seen *seen)
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0)
        abort();
    runner->session = session_create(fds[0], echo, seen);
    if (runner->session == NULL ||
        pthread_create(&runner->thread, NULL, run, runner) != 0)
        abort();
    return fds[1];
}

static int stop(struct runner *runner, int peer)
{
    struct frame_header late = make_header(MSG_END, 0, 1);

    pthread_join(runner->thread, NULL);
    /* Once the session has ended, nothing more can be queued on it. */
    CHECK(session_post(runner->session, &late, NULL) == -1 && errno == EPIPE);
    session_destroy(runner->session);
    close(peer);
    return runner->end;
}

static void write_all(int fd, const void *data, size_t length)
{
    const uint8_t *bytes = data;

    while (length > 0) {
        ssize_t count = write(fd, bytes, length);

        if (count <= 0)
            abort();
        bytes += count;
        length -= (size_t)count;
    }
}

static int read_all(int fd, void *data, size_t length)
{
    uint8_t *bytes = data;

    while (length > 0) {
        ssize_t count = read(fd, bytes, length);

        if (count <= 0)
            return -1;
        bytes += count;
        length -= (size_t)count;
    }
    return 0;
}

static size_t encode(uint8_t *out, uint16_t type, uint32_t request, const char *text)
{
    struct frame_header header = make_header(type, (uint32_t)strlen(text), request);

    protocol_encode_header(&header, out);
    memcpy(out + CLUSTER_HEADER_BYTES, text, strlen(text));
    return CLUSTER_HEADER_BYTES + strlen(text);
}

static int read_frame(int fd, struct frame_header *header, uint8_t *payload)
{
    uint8_t raw[CLUSTER_HEADER_BYTES];

    if (read_all(fd, raw, sizeof(raw)) < 0 || protocol_decode_header(raw, header) < 0)
        return -1;
    return read_all(fd, payload, header->payload_length);
}

static void test_echo_and_split(void)
{
    struct runner runner;
    struct seen seen = {0, -1, -1};
    struct frame_header header;
    uint8_t buffer[512], payload[64];
    size_t used = 0, one;
    int fds[2], peer = start(&runner, fds, &seen);

    /* Three frames in one write, then one frame a byte at a time. */
    used += encode(buffer + used, MSG_NODES, 1, "");
    used += encode(buffer + used, MSG_STATUS, 2, "abc");
    used += encode(buffer + used, MSG_LOGS, 3, "x");
    write_all(peer, buffer, used);
    one = encode(buffer, MSG_SUBMIT, 4, "split");
    for (size_t i = 0; i < one; i++)
        write_all(peer, buffer + i, 1);

    for (uint32_t i = 1; i <= 4; i++) {
        CHECK(read_frame(peer, &header, payload) == 0);
        CHECK(header.request_id == 1000 + i);
    }
    CHECK(header.type == MSG_SUBMIT && header.payload_length == 5 &&
          memcmp(payload, "split", 5) == 0);
    shutdown(peer, SHUT_WR);
    CHECK(stop(&runner, peer) == SESSION_END_EOF && seen.count == 4);
}

enum { THREADS = 4, PER_THREAD = 3000, BODY = 100 };

struct poster {
    struct session *session;
    uint8_t id;
};

static void *post_many(void *argument)
{
    struct poster *poster = argument;
    uint8_t body[BODY];

    memset(body, poster->id, sizeof(body));
    for (uint32_t i = 0; i < PER_THREAD; i++) {
        struct frame_header header = make_header(MSG_EVENT, BODY, i);

        header.job_id = poster->id;
        CHECK(session_post(poster->session, &header, body) == 0);
    }
    return NULL;
}

/* Many threads post at once; every frame arrives whole and in per-thread order. */
static void test_concurrent_posts(void)
{
    struct runner runner;
    struct seen seen = {0, -1, -1};
    struct poster posters[THREADS];
    pthread_t threads[THREADS];
    uint32_t next[THREADS] = {0};
    int fds[2], peer = start(&runner, fds, &seen);

    for (int i = 0; i < THREADS; i++) {
        posters[i].session = runner.session;
        posters[i].id = (uint8_t)i;
        pthread_create(&threads[i], NULL, post_many, &posters[i]);
    }
    for (int n = 0; n < THREADS * PER_THREAD && failures == 0; n++) {
        struct frame_header header;
        uint8_t payload[BODY];
        int whole = 1;

        CHECK(read_frame(peer, &header, payload) == 0);
        CHECK(header.payload_length == BODY && header.job_id < THREADS);
        if (failures != 0)
            break;
        for (int i = 0; i < BODY; i++)
            whole &= payload[i] == header.job_id;
        CHECK(whole);
        CHECK(header.request_id == next[header.job_id]++);
    }
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);
    session_close(runner.session);
    session_close(runner.session); /* Idempotent. */
    CHECK(stop(&runner, peer) == SESSION_END_CLOSED);
}

/* A peer that keeps reading is never dropped, however much it is sent in total. */
static void test_long_stream(void)
{
    static uint8_t body[CLUSTER_MAX_CHUNK_BYTES], got[CLUSTER_MAX_CHUNK_BYTES];
    struct runner runner;
    struct seen seen = {0, -1, -1};
    int fds[2], peer = start(&runner, fds, &seen);

    for (uint32_t i = 0; i < 2 * SESSION_OUTBOX_BYTES / sizeof(body) && failures == 0; i++) {
        struct frame_header header = make_header(MSG_LOG_DATA, sizeof(body), i), seen_header;

        body[0] = (uint8_t)i;
        CHECK(session_post(runner.session, &header, body) == 0);
        CHECK(read_frame(peer, &seen_header, got) == 0);
        CHECK(seen_header.request_id == i && got[0] == (uint8_t)i);
    }
    session_close(runner.session);
    CHECK(stop(&runner, peer) == SESSION_END_CLOSED);
}

/* A peer that never reads is dropped instead of growing memory. */
static void test_overflow(void)
{
    static uint8_t body[CLUSTER_MAX_CHUNK_BYTES];
    struct runner runner;
    struct seen seen = {0, -1, -1};
    struct frame_header header = make_header(MSG_LOG_DATA, sizeof(body), 0);
    size_t accepted = 0;
    int fds[2], peer = start(&runner, fds, &seen);

    while (session_post(runner.session, &header, body) == 0)
        accepted++;
    CHECK(errno == EAGAIN);
    CHECK(accepted >= SESSION_OUTBOX_BYTES / sizeof(body));
    CHECK(stop(&runner, peer) == SESSION_END_OVERFLOW);
}

static void test_bad_input_from_peer(void)
{
    struct runner runner;
    struct seen seen = {0, MSG_STATUS, MSG_NODES};
    uint8_t buffer[256];
    size_t used;
    int fds[2], peer;

    /* Bad magic closes the connection before any handler runs. */
    peer = start(&runner, fds, &seen);
    memset(buffer, 0xee, CLUSTER_HEADER_BYTES);
    write_all(peer, buffer, CLUSTER_HEADER_BYTES);
    CHECK(stop(&runner, peer) == SESSION_END_ERROR && seen.count == 0);

    /* A handler rejection ends the session with EPROTO. */
    peer = start(&runner, fds, &seen);
    used = encode(buffer, MSG_STATUS, 1, "");
    write_all(peer, buffer, used);
    CHECK(stop(&runner, peer) == SESSION_END_ERROR && runner.error == EPROTO);

    /* EOF in the middle of a frame is an error, not a clean close. */
    seen.count = 0;
    peer = start(&runner, fds, &seen);
    used = encode(buffer, MSG_LOGS, 1, "truncated");
    write_all(peer, buffer, used - 3);
    shutdown(peer, SHUT_WR);
    CHECK(stop(&runner, peer) == SESSION_END_ERROR && seen.count == 0);

    /* A handler may close its own session; later frames in the read are dropped. */
    seen.count = 0;
    peer = start(&runner, fds, &seen);
    used = encode(buffer, MSG_NODES, 1, "");
    used += encode(buffer + used, MSG_LOGS, 2, "late");
    write_all(peer, buffer, used);
    CHECK(stop(&runner, peer) == SESSION_END_CLOSED && seen.count == 1);

    /* The peer vanishing while replies are queued must not kill the process. */
    seen.count = 0;
    seen.close_type = -1;
    peer = start(&runner, fds, &seen);
    for (uint32_t i = 0; i < 200; i++) {
        used = encode(buffer, MSG_LOGS, i, "0123456789012345678901234567890123456789");
        write_all(peer, buffer, used);
    }
    close(peer);
    pthread_join(runner.thread, NULL);
    CHECK(runner.end == SESSION_END_EOF || runner.end == SESSION_END_ERROR);
    session_destroy(runner.session);
}

static void test_arguments(void)
{
    struct seen seen = {0, -1, -1};
    struct frame_header good = make_header(MSG_END, 0, 1), bad = good;
    struct session *session;
    uint8_t byte = 0;
    int fds[2];

    CHECK(session_create(-1, echo, &seen) == NULL && errno == EINVAL);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0)
        abort();
    CHECK(session_create(fds[0], NULL, &seen) == NULL && errno == EINVAL);
    session = session_create(fds[0], echo, &seen);
    CHECK(session != NULL);

    CHECK(session_post(NULL, &good, NULL) == -1 && errno == EINVAL);
    CHECK(session_post(session, NULL, NULL) == -1 && errno == EINVAL);
    bad.magic = 0;
    CHECK(session_post(session, &bad, NULL) == -1 && errno == EINVAL);
    bad = good;
    bad.payload_length = 1;
    CHECK(session_post(session, &bad, NULL) == -1 && errno == EINVAL);
    bad.payload_length = CLUSTER_MAX_PAYLOAD_BYTES + 1;
    CHECK(session_post(session, &bad, &byte) == -1 && errno == EINVAL);
    /* Posting before the session thread starts is fine; it is sent later. */
    CHECK(session_post(session, &good, NULL) == 0);
    session_close(session);
    CHECK(session_post(session, &good, NULL) == -1 && errno == EPIPE);
    CHECK(session_run(session) == SESSION_END_CLOSED);
    CHECK(session_post(session, &good, NULL) == -1 && errno == EPIPE);
    CHECK(session_run(NULL) == SESSION_END_ERROR && errno == EINVAL);
    session_close(NULL);
    session_destroy(session);
    session_destroy(NULL);
    close(fds[1]);
}

int main(void)
{
    alarm(60); /* A hang is a failure, not a stuck build. */
    test_echo_and_split();
    test_concurrent_posts();
    test_long_stream();
    test_overflow();
    test_bad_input_from_peer();
    test_arguments();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("session tests passed");
    return EXIT_SUCCESS;
}
