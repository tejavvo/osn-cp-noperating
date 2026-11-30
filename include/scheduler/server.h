#ifndef SCHEDULER_SERVER_H
#define SCHEDULER_SERVER_H

#include <stdint.h>

#include "common/types.h"

/* The scheduler process: one shared state (jobs, queue, workers) behind one
 * lock, a TCP listener with a thread per connection, and a scheduling thread
 * that runs a pass whenever it is woken and at least once a second (4A).
 */
struct server;

/* Bind and listen on port on every IPv4 interface; port 0 picks a free one.
 * Returns NULL with errno set on failure.
 */
struct server *server_create(uint16_t port, enum scheduling_algorithm algorithm);

/* Free everything. Only after server_run() has returned (or was never called). */
void server_destroy(struct server *server);

/* The bound TCP port. */
uint16_t server_port(const struct server *server);

/* Accept connections and schedule until server_stop(). Returns 0 once every
 * connection thread and the scheduling thread have finished, or -1 with errno
 * set if a thread could not be started.
 */
int server_run(struct server *server);

/* Thread-safe and idempotent: stop accepting, close every connection, and make
 * server_run() return.
 */
void server_stop(struct server *server);

/* Thread-safe: ask for a scheduling pass now instead of at the next tick. */
void server_wake(struct server *server);

/* Thread-safe counters, mainly for tests. */
uint64_t server_passes(struct server *server);
unsigned server_connections(struct server *server);
/* The worker's enum worker_state, or 0 for an ID never assigned. */
int server_worker_state(struct server *server, uint32_t id);

#endif
