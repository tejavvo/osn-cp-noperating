#ifndef SCHEDULER_SESSION_H
#define SCHEDULER_SESSION_H

#include <stddef.h>
#include <stdint.h>

#include "common/protocol.h"

/* Frames waiting for the connection's own queue. Past this the peer is not
 * keeping up, so the session is failed instead of growing (PROTOCOL.md 9).
 */
#define SESSION_OUTBOX_BYTES (4u * 1024u * 1024u)

/* Why session_run() returned. */
enum session_end {
    SESSION_END_EOF = 1,      /* Peer closed its side. */
    SESSION_END_ERROR = 2,    /* Socket error or bad frame; errno says which. */
    SESSION_END_CLOSED = 3,   /* session_close() was called. */
    SESSION_END_OVERFLOW = 4  /* The outbox passed SESSION_OUTBOX_BYTES. */
};

/* One accepted TCP connection on the scheduler. Exactly one thread runs
 * session_run() and is the only one that touches the socket. Any thread may
 * post frames or close it; posts are delivered in the order they were made and
 * frames never interleave.
 *
 * Lifetime: destroy only after session_run() has returned and no other thread
 * can still post (the server unregisters it under the state lock first).
 */
struct session;

/* Called on the session's own thread for each complete frame. payload is
 * borrowed for the call and NULL when empty. Return nonzero to reject the frame,
 * which ends the session with SESSION_END_ERROR and errno EPROTO.
 */
typedef int (*session_frame_handler)(struct session *session,
                                     const struct frame_header *header,
                                     const uint8_t *payload, void *context);

/* On success the session owns fd. On failure fd stays open and caller-owned. */
struct session *session_create(int fd, session_frame_handler handler, void *context);
void session_destroy(struct session *session);

/* Copy a frame into the outbox and wake the session thread. Thread-safe and
 * never blocks on the network. Returns 0, or -1 with errno: EINVAL for a bad
 * header or missing payload, EPIPE once the session has ended or is closing,
 * EAGAIN when this post overflowed the outbox (the session then ends with
 * SESSION_END_OVERFLOW), or ENOMEM.
 */
int session_post(struct session *session, const struct frame_header *header,
                 const uint8_t *payload);

/* Ask the session to stop. Thread-safe and idempotent; frames not yet sent are
 * dropped. A handler may call it on its own session.
 */
void session_close(struct session *session);

/* Serve the connection until it ends; returns an enum session_end value. */
int session_run(struct session *session);

#endif
