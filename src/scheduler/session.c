#define _POSIX_C_SOURCE 200809L /* poll, pipe, fcntl */

#include "scheduler/session.h"

#include "common/connection.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct posted_frame {
    struct posted_frame *next;
    struct frame_header header;
    uint8_t payload[];
};

struct session {
    struct connection *connection; /* Touched only by the session thread. */
    session_frame_handler handler;
    void *context;
    int wake[2];                   /* Self-pipe: posts wake the poll() loop. */
    pthread_mutex_t lock;          /* Guards the fields below. */
    struct posted_frame *head;
    struct posted_frame *tail;
    size_t outbox_bytes;
    bool wake_pending;             /* A wake byte is in the pipe already. */
    bool closing;
    bool overflowed;
};

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;
    return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void free_outbox(struct session *session)
{
    while (session->head != NULL) {
        struct posted_frame *next = session->head->next;

        free(session->head);
        session->head = next;
    }
    session->tail = NULL;
    session->outbox_bytes = 0;
}

/* Caller holds the lock. One byte in the pipe is enough to wake the loop. */
static void wake_locked(struct session *session)
{
    if (session->wake_pending)
        return;
    session->wake_pending = true;
    if (write(session->wake[1], "", 1) < 0)
        session->wake_pending = false; /* Cannot happen with an empty pipe. */
}

static int deliver(struct connection *connection, const struct frame_header *header,
                   const uint8_t *payload, void *context)
{
    struct session *session = context;
    bool closing;

    (void)connection;
    pthread_mutex_lock(&session->lock);
    closing = session->closing;
    pthread_mutex_unlock(&session->lock);
    if (closing)
        return 0; /* Already ending; ignore the rest of this read. */
    return session->handler(session, header, payload, session->context);
}

struct session *session_create(int fd, session_frame_handler handler, void *context)
{
    struct session *session;

    if (fd < 0 || handler == NULL) {
        errno = EINVAL;
        return NULL;
    }
    session = calloc(1, sizeof(*session));
    if (session == NULL)
        return NULL;
    session->handler = handler;
    session->context = context;
    if (pipe(session->wake) < 0) {
        free(session);
        return NULL;
    }
    if (set_nonblocking(session->wake[0]) < 0 || set_nonblocking(session->wake[1]) < 0 ||
        (errno = pthread_mutex_init(&session->lock, NULL)) != 0)
        goto failed;
    session->connection = connection_create(fd, deliver, session);
    if (session->connection == NULL) {
        int error = errno;

        pthread_mutex_destroy(&session->lock);
        errno = error;
        goto failed;
    }
    return session;

failed: {
        int error = errno;

        close(session->wake[0]);
        close(session->wake[1]);
        free(session);
        errno = error;
        return NULL;
    }
}

void session_destroy(struct session *session)
{
    if (session == NULL)
        return;
    connection_destroy(session->connection);
    close(session->wake[0]);
    close(session->wake[1]);
    free_outbox(session);
    pthread_mutex_destroy(&session->lock);
    free(session);
}

int session_post(struct session *session, const struct frame_header *header,
                 const uint8_t *payload)
{
    uint8_t scratch[CLUSTER_HEADER_BYTES];
    struct posted_frame *frame;
    size_t size;

    if (session == NULL || header == NULL ||
        (header->payload_length != 0 && payload == NULL) ||
        protocol_encode_header(header, scratch) < 0) {
        errno = EINVAL;
        return -1;
    }
    frame = malloc(sizeof(*frame) + header->payload_length);
    if (frame == NULL)
        return -1;
    frame->next = NULL;
    frame->header = *header;
    if (header->payload_length != 0)
        memcpy(frame->payload, payload, header->payload_length);
    size = CLUSTER_HEADER_BYTES + (size_t)header->payload_length;

    pthread_mutex_lock(&session->lock);
    if (session->closing) {
        pthread_mutex_unlock(&session->lock);
        free(frame);
        errno = EPIPE;
        return -1;
    }
    if (size > SESSION_OUTBOX_BYTES - session->outbox_bytes) {
        session->overflowed = true; /* The peer is not reading; give up on it. */
        session->closing = true;
        wake_locked(session);
        pthread_mutex_unlock(&session->lock);
        free(frame);
        errno = EAGAIN;
        return -1;
    }
    if (session->tail != NULL)
        session->tail->next = frame;
    else
        session->head = frame;
    session->tail = frame;
    session->outbox_bytes += size;
    wake_locked(session);
    pthread_mutex_unlock(&session->lock);
    return 0;
}

void session_close(struct session *session)
{
    if (session == NULL)
        return;
    pthread_mutex_lock(&session->lock);
    session->closing = true;
    wake_locked(session);
    pthread_mutex_unlock(&session->lock);
}

static int finish(struct session *session, int end)
{
    int error = errno;

    pthread_mutex_lock(&session->lock);
    session->closing = true; /* Later posts fail with EPIPE. */
    free_outbox(session);
    pthread_mutex_unlock(&session->lock);
    errno = error;
    return end;
}

/* Move posted frames into the connection queue until it is full. Returns 0 to
 * keep going or the reason to stop.
 */
static int move_outbox(struct session *session)
{
    int end = 0;

    pthread_mutex_lock(&session->lock);
    if (session->closing)
        end = session->overflowed ? SESSION_END_OVERFLOW : SESSION_END_CLOSED;
    while (end == 0 && session->head != NULL) {
        struct posted_frame *frame = session->head;

        if (connection_queue_frame(session->connection, &frame->header, frame->payload) < 0) {
            if (errno != EAGAIN)
                end = SESSION_END_ERROR;
            break; /* Full: the rest waits for the socket to drain. */
        }
        session->head = frame->next;
        if (session->head == NULL)
            session->tail = NULL;
        session->outbox_bytes -= CLUSTER_HEADER_BYTES + (size_t)frame->header.payload_length;
        free(frame);
    }
    pthread_mutex_unlock(&session->lock);
    return end;
}

static void drain_wake(struct session *session)
{
    char buffer[64];

    pthread_mutex_lock(&session->lock);
    while (read(session->wake[0], buffer, sizeof(buffer)) > 0)
        continue;
    session->wake_pending = false;
    pthread_mutex_unlock(&session->lock);
}

int session_run(struct session *session)
{
    if (session == NULL) {
        errno = EINVAL;
        return SESSION_END_ERROR;
    }
    for (;;) {
        struct pollfd fds[2];
        int end = move_outbox(session);
        int result;

        if (end != 0)
            return finish(session, end);
        fds[0].fd = connection_fd(session->connection);
        fds[0].events = POLLIN;
        if (connection_pending_bytes(session->connection) > 0)
            fds[0].events |= POLLOUT;
        fds[1].fd = session->wake[0];
        fds[1].events = POLLIN;
        fds[0].revents = fds[1].revents = 0;
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            return finish(session, SESSION_END_ERROR);
        }
        if (fds[1].revents != 0)
            drain_wake(session);
        if (fds[0].revents & POLLNVAL) {
            errno = EBADF;
            return finish(session, SESSION_END_ERROR);
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            result = connection_receive(session->connection);
            if (result == CONNECTION_EOF)
                return finish(session, SESSION_END_EOF);
            if (result == CONNECTION_FATAL)
                return finish(session, SESSION_END_ERROR);
        }
        if ((fds[0].revents & POLLOUT) &&
            connection_flush(session->connection) == CONNECTION_FATAL)
            return finish(session, SESSION_END_ERROR);
    }
}
