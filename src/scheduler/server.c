#define _POSIX_C_SOURCE 200809L /* clock_gettime, localtime_r, nanosleep */

#include "scheduler/server.h"

#include "common/messages.h"
#include "common/protocol.h"
#include "scheduler/jobs.h"
#include "scheduler/queue.h"
#include "scheduler/scheduling.h"
#include "scheduler/session.h"
#include "scheduler/workers.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LISTEN_BACKLOG 64
#define MAX_DECISIONS 64 /* Per pass; the rest go in the next pass. */

enum peer_role { PEER_UNKNOWN, PEER_CLIENT, PEER_WORKER };

/* One accepted connection. Linked into the server while its thread runs. */
struct peer {
    struct server *server;
    struct session *session;
    enum peer_role role;
    struct peer *next;
};

struct server {
    int listen_fd;
    uint16_t port;
    int stop_pipe[2];       /* Wakes the accept loop on server_stop(). */
    pthread_mutex_t lock;   /* The scheduler state lock; guards everything below. */
    pthread_cond_t wake;    /* The scheduling thread waits here. */
    pthread_cond_t idle;    /* server_run() waits here for connections to end. */
    struct job_table *jobs;
    struct job_queue *queue;
    struct worker_table *workers;
    enum scheduling_algorithm algorithm;
    struct peer *peers;
    unsigned peer_count;
    uint64_t passes;
    bool wake_requested;
    bool stopping;
};

/* Timestamped log line. Swap for the shared log_line() once it lands. */
static void server_log(const char *format, ...)
{
    char line[1400];
    time_t now = time(NULL);
    struct tm local;
    size_t used = 0;
    va_list args;

    if (localtime_r(&now, &local) != NULL)
        used = strftime(line, sizeof(line), "[%H:%M:%S] ", &local);
    va_start(args, format);
    vsnprintf(line + used, sizeof(line) - used, format, args);
    va_end(args);
    printf("%s\n", line);
    fflush(stdout);
}

static uint64_t monotonic_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* END for request, with the same request and job IDs (PROTOCOL.md 7). */
static int send_end(struct session *session, const struct frame_header *request,
                    uint16_t status, const char *detail)
{
    struct end_message end;
    struct frame_header header = {CLUSTER_TCP_MAGIC, CLUSTER_PROTOCOL_VERSION, MSG_END,
                                  0, request->request_id, request->job_id, 0};
    uint8_t payload[CLUSTER_END_MAX_BYTES];
    size_t length;

    end.status = status;
    snprintf(end.detail, sizeof(end.detail), "%s", detail);
    if (message_encode_end(&end, payload, sizeof(payload), &length) < 0)
        return -1;
    header.payload_length = (uint32_t)length;
    return session_post(session, &header, payload);
}

static int handle_frame(struct session *session, const struct frame_header *header,
                        const uint8_t *payload, void *context)
{
    struct peer *peer = context;
    enum peer_role role;

    (void)payload;
    pthread_mutex_lock(&peer->server->lock);
    role = peer->role;
    pthread_mutex_unlock(&peer->server->lock);
    if (role == PEER_UNKNOWN && header->type != MSG_CLIENT_LOGIN &&
        header->type != MSG_WORKER_REGISTER)
        return -1; /* Must greet first; closing it is logged once, in serve_peer(). */
    /* Valid but not handled yet: greetings and commands come in later commits. */
    return send_end(session, header, STATUS_UNSUPPORTED, "Not supported yet.") < 0 ? -1 : 0;
}

static void unlink_peer(struct server *server, struct peer *peer)
{
    for (struct peer **link = &server->peers; *link != NULL; link = &(*link)->next) {
        if (*link == peer) {
            *link = peer->next;
            break;
        }
    }
    if (--server->peer_count == 0)
        pthread_cond_broadcast(&server->idle);
}

static void *serve_peer(void *argument)
{
    struct peer *peer = argument;
    struct server *server = peer->server;
    int end = session_run(peer->session);

    if (end == SESSION_END_ERROR && errno == EPROTO)
        server_log("[SCHEDULER] Closed a connection that sent a malformed or unexpected frame.");
    else if (end == SESSION_END_ERROR)
        server_log("[SCHEDULER] Connection failed: %s.", strerror(errno));
    else if (end == SESSION_END_OVERFLOW)
        server_log("[SCHEDULER] Dropped a connection that stopped reading.");
    pthread_mutex_lock(&server->lock);
    unlink_peer(server, peer); /* After this, server may be destroyed. */
    pthread_mutex_unlock(&server->lock);
    session_destroy(peer->session);
    free(peer);
    return NULL;
}

static void pause_briefly(void)
{
    struct timespec delay = {0, 100000000L};

    nanosleep(&delay, NULL);
}

static void accept_one(struct server *server)
{
    int fd = accept(server->listen_fd, NULL, NULL);
    int enabled = 1;
    pthread_attr_t attributes;
    struct peer *peer;
    int error;

    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
            server_log("[SCHEDULER] Cannot accept a connection: %s.", strerror(errno));
            pause_briefly(); /* Do not spin while out of descriptors. */
        }
        return; /* EAGAIN, ECONNABORTED and EINTR are harmless. */
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
    peer = calloc(1, sizeof(*peer));
    if (peer == NULL || (peer->session = session_create(fd, handle_frame, peer)) == NULL) {
        server_log("[SCHEDULER] Cannot set up a connection: %s.", strerror(errno));
        close(fd);
        free(peer);
        return;
    }
    peer->server = server;
    pthread_mutex_lock(&server->lock);
    if (server->stopping) {
        pthread_mutex_unlock(&server->lock);
        session_destroy(peer->session);
        free(peer);
        return;
    }
    peer->next = server->peers;
    server->peers = peer;
    server->peer_count++;
    pthread_mutex_unlock(&server->lock);

    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    error = pthread_create(&(pthread_t){0}, &attributes, serve_peer, peer);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        server_log("[SCHEDULER] Cannot start a connection thread: %s.", strerror(error));
        pthread_mutex_lock(&server->lock);
        unlink_peer(server, peer);
        pthread_mutex_unlock(&server->lock);
        session_destroy(peer->session);
        free(peer);
    }
}

/* One pass (4B) under the state lock; log the decisions after unlocking. */
static void run_pass(struct server *server)
{
    struct dispatch decisions[MAX_DECISIONS];
    uint32_t jobs[MAX_DECISIONS], workers[MAX_DECISIONS];
    size_t count = 0;

    if (schedule_pass(server->queue, server->workers, server->algorithm, monotonic_ms(),
                      decisions, MAX_DECISIONS, &count) < 0)
        count = 0;
    server->passes++;
    for (size_t i = 0; i < count; i++) {
        jobs[i] = decisions[i].job->id;
        workers[i] = decisions[i].worker->id;
    }
    pthread_mutex_unlock(&server->lock);
    for (size_t i = 0; i < count; i++)
        server_log("[SCHEDULER] Job %u -> Worker %u", (unsigned)jobs[i], (unsigned)workers[i]);
    pthread_mutex_lock(&server->lock);
}

static void *schedule_loop(void *argument)
{
    struct server *server = argument;

    pthread_mutex_lock(&server->lock);
    while (!server->stopping) {
        if (!server->wake_requested) {
            struct timespec deadline;

#if defined(__APPLE__)
            clock_gettime(CLOCK_REALTIME, &deadline); /* No condattr clock on macOS. */
#else
            clock_gettime(CLOCK_MONOTONIC, &deadline);
#endif
            deadline.tv_sec += 1; /* Schedule at least once a second (4A). */
            pthread_cond_timedwait(&server->wake, &server->lock, &deadline);
            if (server->stopping)
                break;
        }
        server->wake_requested = false;
        run_pass(server);
    }
    pthread_mutex_unlock(&server->lock);
    return NULL;
}

static int open_listener(struct server *server, uint16_t port)
{
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int enabled = 1, flags;

    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->listen_fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    flags = fcntl(server->listen_fd, F_GETFL, 0);
    if (setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0 ||
        flags < 0 || fcntl(server->listen_fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        bind(server->listen_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(server->listen_fd, LISTEN_BACKLOG) < 0 ||
        getsockname(server->listen_fd, (struct sockaddr *)&address, &length) < 0)
        return -1;
    server->port = ntohs(address.sin_port);
    return 0;
}

static int init_sync(struct server *server)
{
    pthread_condattr_t attributes;
    int error = pthread_condattr_init(&attributes);

#if !defined(__APPLE__)
    if (error == 0)
        error = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
#endif
    if (error == 0)
        error = pthread_cond_init(&server->wake, &attributes);
    pthread_condattr_destroy(&attributes);
    if (error == 0 && (error = pthread_cond_init(&server->idle, NULL)) != 0)
        pthread_cond_destroy(&server->wake);
    if (error == 0 && (error = pthread_mutex_init(&server->lock, NULL)) != 0) {
        pthread_cond_destroy(&server->wake);
        pthread_cond_destroy(&server->idle);
    }
    errno = error;
    return error == 0 ? 0 : -1;
}

struct server *server_create(uint16_t port, enum scheduling_algorithm algorithm)
{
    struct server *server;
    int error;

    if (algorithm != SCHEDULING_FIFO && algorithm != SCHEDULING_PRIORITY) {
        errno = EINVAL;
        return NULL;
    }
    server = calloc(1, sizeof(*server));
    if (server == NULL)
        return NULL;
    if (init_sync(server) < 0) {
        error = errno;
        free(server);
        errno = error;
        return NULL;
    }
    server->listen_fd = server->stop_pipe[0] = server->stop_pipe[1] = -1;
    server->algorithm = algorithm;
    server->jobs = job_table_create();
    server->queue = job_queue_create();
    server->workers = worker_table_create();
    if (server->jobs == NULL || server->queue == NULL || server->workers == NULL ||
        pipe(server->stop_pipe) < 0 || open_listener(server, port) < 0) {
        error = errno;
        server_destroy(server);
        errno = error;
        return NULL;
    }
    return server;
}

void server_destroy(struct server *server)
{
    if (server == NULL)
        return;
    if (server->listen_fd >= 0)
        close(server->listen_fd);
    if (server->stop_pipe[0] >= 0)
        close(server->stop_pipe[0]);
    if (server->stop_pipe[1] >= 0)
        close(server->stop_pipe[1]);
    job_queue_destroy(server->queue); /* Borrows job records, so goes first. */
    job_table_destroy(server->jobs);
    worker_table_destroy(server->workers);
    pthread_mutex_destroy(&server->lock);
    pthread_cond_destroy(&server->wake);
    pthread_cond_destroy(&server->idle);
    free(server);
}

uint16_t server_port(const struct server *server)
{
    return server->port;
}

int server_run(struct server *server)
{
    pthread_t scheduler;
    int error = pthread_create(&scheduler, NULL, schedule_loop, server);

    if (error != 0) {
        errno = error;
        return -1;
    }
    for (;;) {
        struct pollfd fds[2] = {{server->listen_fd, POLLIN, 0},
                                {server->stop_pipe[0], POLLIN, 0}};

        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            error = errno;
            break;
        }
        if (fds[1].revents != 0)
            break;
        if (fds[0].revents & POLLIN)
            accept_one(server);
    }
    server_stop(server);
    pthread_mutex_lock(&server->lock);
    while (server->peer_count > 0)
        pthread_cond_wait(&server->idle, &server->lock);
    pthread_mutex_unlock(&server->lock);
    pthread_join(scheduler, NULL);
    errno = error;
    return error == 0 ? 0 : -1;
}

void server_stop(struct server *server)
{
    pthread_mutex_lock(&server->lock);
    if (server->stopping) {
        pthread_mutex_unlock(&server->lock);
        return;
    }
    server->stopping = true;
    for (struct peer *peer = server->peers; peer != NULL; peer = peer->next)
        session_close(peer->session);
    pthread_cond_signal(&server->wake);
    pthread_mutex_unlock(&server->lock);
    if (write(server->stop_pipe[1], "", 1) < 0)
        server_log("[SCHEDULER] Cannot wake the accept loop: %s.", strerror(errno));
}

void server_wake(struct server *server)
{
    pthread_mutex_lock(&server->lock);
    server->wake_requested = true;
    pthread_cond_signal(&server->wake);
    pthread_mutex_unlock(&server->lock);
}

uint64_t server_passes(struct server *server)
{
    uint64_t passes;

    pthread_mutex_lock(&server->lock);
    passes = server->passes;
    pthread_mutex_unlock(&server->lock);
    return passes;
}

unsigned server_connections(struct server *server)
{
    unsigned count;

    pthread_mutex_lock(&server->lock);
    count = server->peer_count;
    pthread_mutex_unlock(&server->lock);
    return count;
}
