#ifndef CLUSTER_MESSAGES_H
#define CLUSTER_MESSAGES_H

#include <stddef.h>
#include <stdint.h>

#include "common/protocol.h"

#define CLUSTER_CLIENT_LOGIN_MAX_BYTES (4u + CLUSTER_MAX_USERNAME_BYTES + 4u)
#define CLUSTER_WORKER_REGISTER_BYTES 16u
#define CLUSTER_WELCOME_BYTES 12u
#define CLUSTER_END_MAX_BYTES (2u + 4u + CLUSTER_MAX_DIAGNOSTIC_BYTES)

/* Host-side payload records. C strings include a local terminator; the wire
 * carries a byte length and no terminator. No record is sent as a raw struct.
 */
struct client_login_message {
    char username[CLUSTER_MAX_USERNAME_BYTES + 1u];
    uint32_t features;
};

struct worker_register_message {
    struct resources capacity;
    uint32_t features;
};

struct welcome_message {
    uint32_t worker_id;
    uint32_t features;
    uint32_t heartbeat_ms;
};

struct end_message {
    uint16_t status;
    char detail[CLUSTER_MAX_DIAGNOSTIC_BYTES + 1u];
};

/* All functions return 0 on success, -1 on failure with errno set.
 * Encoders use EINVAL for invalid records/arguments and EMSGSIZE for too little
 * output capacity. Decoders use EINVAL for NULL arguments and EPROTO for invalid
 * wire data. Outputs, including *length, change only on success.
 *
 * Encode buffers must not overlap records or length pointers. The caller owns
 * every record/buffer. Decode copies strings, so records outlive input payloads.
 * These functions handle payloads only. Pass the encoded length in frame_header
 * and match the frame type to the decoder in the connection's frame handler.
 *
 * Feature masks are 1, 3, 7, or 15. WELCOME allows worker_id=0 for clients or
 * >=1001 for workers and requires heartbeat_ms=2000. The application checks the
 * role-specific ID and negotiated feature subset. Actual resource clamping,
 * request IDs, and greeting/reply ordering are also application responsibilities.
 */
int message_encode_client_login(const struct client_login_message *message,
                                uint8_t *output, size_t capacity, size_t *length);
int message_decode_client_login(const uint8_t *payload, size_t length,
                                struct client_login_message *message);

int message_encode_worker_register(const struct worker_register_message *message,
                                   uint8_t *output, size_t capacity, size_t *length);
int message_decode_worker_register(const uint8_t *payload, size_t length,
                                   struct worker_register_message *message);

int message_encode_welcome(const struct welcome_message *message,
                           uint8_t *output, size_t capacity, size_t *length);
int message_decode_welcome(const uint8_t *payload, size_t length,
                           struct welcome_message *message);

int message_encode_end(const struct end_message *message,
                       uint8_t *output, size_t capacity, size_t *length);
int message_decode_end(const uint8_t *payload, size_t length,
                       struct end_message *message);

#endif
