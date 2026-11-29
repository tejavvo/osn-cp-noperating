#ifndef CLUSTER_MESSAGES_H
#define CLUSTER_MESSAGES_H

#include <stdbool.h>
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

/* ---- Milestone 1 job, query, and execution payloads ---------------------
 *
 * Same conventions as above. Additional rules:
 *
 * - Enumerated wire fields are stored as uint8_t/uint16_t and validated
 *   against the enums in common/types.h and common/protocol.h.
 * - JobSpec is encoded with its full layout, but until later milestones the
 *   codec rejects nondefault later fields: preemptible must be false and
 *   group_id, every_sec, and dependency_count must be 0. Decoded specs always
 *   have dependencies == NULL, so they own no memory.
 * - `bytes` fields (LOG_DATA, FILE_CHUNK, JOB_OUTPUT) are NOT copied. The
 *   decoded `data` pointer borrows the payload buffer and is valid only as long
 *   as that buffer is, normally the frame handler call. Copy what you retain.
 *   Chunks carry 1..CLUSTER_MAX_CHUNK_BYTES bytes and offset + length must not
 *   overflow u64.
 * - Empty payloads (NODES, STATUS, JOB_READY, JOB_START, JOB_STARTED) carry no
 *   bytes: send a header with payload_length 0 and check received frames with
 *   message_decode_empty().
 */
#define CLUSTER_JOB_SPEC_MAX_BYTES (4u + CLUSTER_MAX_COMMAND_BYTES + 12u + 4u + 1u + 1u + 4u + 4u + 4u)
#define CLUSTER_TELEMETRY_BYTES 32u
#define CLUSTER_SUBMIT_MAX_BYTES CLUSTER_JOB_SPEC_MAX_BYTES
#define CLUSTER_SUBMIT_REPLY_BYTES 6u
#define CLUSTER_NODE_ITEM_BYTES 41u
#define CLUSTER_STATUS_REPLY_MAX_BYTES \
    ((4u + CLUSTER_MAX_USERNAME_BYTES) + 1u + 4u + 4u + 1u + 1u + CLUSTER_JOB_SPEC_MAX_BYTES + \
     CLUSTER_TELEMETRY_BYTES + 8u + 4u + 8u + (4u + CLUSTER_MAX_DIAGNOSTIC_BYTES))
#define CLUSTER_LOGS_BYTES 1u
#define CLUSTER_LOG_DATA_MAX_BYTES (8u + 4u + CLUSTER_MAX_CHUNK_BYTES)
#define CLUSTER_EVENT_MAX_BYTES (1u + 4u + 1u + 1u + 4u + 4u + CLUSTER_MAX_DIAGNOSTIC_BYTES)
#define CLUSTER_JOB_PREPARE_MAX_BYTES \
    ((4u + CLUSTER_MAX_USERNAME_BYTES) + 4u + CLUSTER_JOB_SPEC_MAX_BYTES + 1u + \
     (4u + CLUSTER_MAX_COMMAND_BYTES) + (4u + CLUSTER_SHA256_HEX_BYTES) + 8u)
#define CLUSTER_FILE_BEGIN_MAX_BYTES (1u + 8u + 4u + CLUSTER_SHA256_HEX_BYTES)
#define CLUSTER_FILE_CHUNK_MAX_BYTES (1u + 8u + 4u + CLUSTER_MAX_CHUNK_BYTES)
#define CLUSTER_FILE_END_BYTES 1u
#define CLUSTER_JOB_OUTPUT_MAX_BYTES CLUSTER_LOG_DATA_MAX_BYTES
#define CLUSTER_JOB_FINISHED_MAX_BYTES \
    (1u + 4u + 4u + CLUSTER_TELEMETRY_BYTES + 4u + CLUSTER_MAX_DIAGNOSTIC_BYTES)
#define CLUSTER_JOB_REJECTED_MAX_BYTES CLUSTER_END_MAX_BYTES

/* SUBMIT_REPLY: entity_kind JOB=1 with state QUEUED/WAITING, or CRON=2 with
 * state 0. entity_id is positive.
 */
struct submit_reply_message {
    uint8_t entity_kind;
    uint32_t entity_id;
    uint8_t state;
};

/* NODE_ITEM: worker_id >= 1001, free amounts <= total, cpu_load 0..10000 or
 * CLUSTER_UNKNOWN_CPU_LOAD.
 */
struct node_item_message {
    uint32_t worker_id;
    uint8_t state;
    struct resources total;
    uint32_t free_cores;
    uint32_t free_ram_mb;
    uint32_t free_gpu;
    uint32_t running_jobs;
    uint32_t reserved_jobs;
    uint32_t cpu_load;
};

/* STATUS_REPLY: worker_id is 0 or >= 1001; priority and effective_priority
 * are 1..3 with effective_priority <= priority. Absent checkpoint values are
 * 0, except checkpoint_age_ms which is CLUSTER_UNKNOWN_MEASUREMENT.
 */
struct status_reply_message {
    char owner[CLUSTER_MAX_USERNAME_BYTES + 1u];
    uint8_t state;
    uint32_t worker_id;
    uint32_t attempt;
    uint8_t priority;
    uint8_t effective_priority;
    struct job_spec spec;
    struct telemetry telemetry;
    uint64_t checkpoint_number;
    uint32_t checkpoint_size;
    uint64_t checkpoint_age_ms;
    char detail[CLUSTER_MAX_DIAGNOSTIC_BYTES + 1u];
};

struct logs_message {
    bool follow;
};

/* LOG_DATA (stream_offset, job-wide) and JOB_OUTPUT (offset in this run's
 * output file). `data` is borrowed; see the rules above.
 */
struct output_chunk_message {
    uint64_t offset;
    const uint8_t *data;
    uint32_t data_length;
};

/* EVENT: JOB_STATE uses job states (old may be 0) and worker_id 0 or >= 1001;
 * WORKER_STATE uses worker states (old may be 0) and worker_id >= 1001;
 * CRON_INJECTED uses template_id > 0 with states and worker_id 0. Only
 * CRON_INJECTED has a nonzero template_id.
 */
struct event_message {
    uint8_t event_kind;
    uint32_t worker_id;
    uint8_t old_state;
    uint8_t new_state;
    uint32_t template_id;
    char detail[CLUSTER_MAX_DIAGNOSTIC_BYTES + 1u];
};

/* JOB_PREPARE: attempt >= 1. PATH requires executable_name == spec.command and
 * an empty sha256. TRANSFER and CACHED require a safe basename (nonempty, no
 * '/', '\\', or ".."); TRANSFER's sha256 is empty or 64 lowercase hex bytes,
 * CACHED's must be present.
 */
struct job_prepare_message {
    char owner[CLUSTER_MAX_USERNAME_BYTES + 1u];
    uint32_t attempt;
    struct job_spec spec;
    uint8_t execution_mode;
    char executable_name[CLUSTER_MAX_COMMAND_BYTES + 1u];
    char sha256[CLUSTER_SHA256_HEX_BYTES + 1u];
    uint64_t checkpoint_number;
};

/* FILE_BEGIN: kind EXECUTABLE=1 or CHECKPOINT=2; checkpoints are at most
 * CLUSTER_MAX_CHECKPOINT_BYTES. sha256 is empty or 64 lowercase hex bytes.
 */
struct file_begin_message {
    uint8_t kind;
    uint64_t size;
    char sha256[CLUSTER_SHA256_HEX_BYTES + 1u];
};

struct file_chunk_message {
    uint8_t kind;
    uint64_t offset;
    const uint8_t *data;
    uint32_t data_length;
};

struct file_end_message {
    uint8_t kind;
};

/* JOB_FINISHED: EXITED requires exit_code <= 255 and signal_number 0;
 * SIGNALLED requires a nonzero signal_number. Telemetry fields that are
 * unavailable use CLUSTER_UNKNOWN_MEASUREMENT.
 */
struct job_finished_message {
    uint8_t reason;
    uint32_t exit_code;
    uint32_t signal_number;
    struct telemetry telemetry;
    char detail[CLUSTER_MAX_DIAGNOSTIC_BYTES + 1u];
};

/* For frames whose payload must be empty. payload may be NULL. */
int message_decode_empty(const uint8_t *payload, size_t length);

/* SUBMIT payload is a single JobSpec. */
int message_encode_submit(const struct job_spec *spec,
                          uint8_t *output, size_t capacity, size_t *length);
int message_decode_submit(const uint8_t *payload, size_t length, struct job_spec *spec);

int message_encode_submit_reply(const struct submit_reply_message *message,
                                uint8_t *output, size_t capacity, size_t *length);
int message_decode_submit_reply(const uint8_t *payload, size_t length,
                                struct submit_reply_message *message);

int message_encode_node_item(const struct node_item_message *message,
                             uint8_t *output, size_t capacity, size_t *length);
int message_decode_node_item(const uint8_t *payload, size_t length,
                             struct node_item_message *message);

int message_encode_status_reply(const struct status_reply_message *message,
                                uint8_t *output, size_t capacity, size_t *length);
int message_decode_status_reply(const uint8_t *payload, size_t length,
                                struct status_reply_message *message);

int message_encode_logs(const struct logs_message *message,
                        uint8_t *output, size_t capacity, size_t *length);
int message_decode_logs(const uint8_t *payload, size_t length, struct logs_message *message);

int message_encode_log_data(const struct output_chunk_message *message,
                            uint8_t *output, size_t capacity, size_t *length);
int message_decode_log_data(const uint8_t *payload, size_t length,
                            struct output_chunk_message *message);

int message_encode_event(const struct event_message *message,
                         uint8_t *output, size_t capacity, size_t *length);
int message_decode_event(const uint8_t *payload, size_t length, struct event_message *message);

int message_encode_job_prepare(const struct job_prepare_message *message,
                               uint8_t *output, size_t capacity, size_t *length);
int message_decode_job_prepare(const uint8_t *payload, size_t length,
                               struct job_prepare_message *message);

int message_encode_file_begin(const struct file_begin_message *message,
                              uint8_t *output, size_t capacity, size_t *length);
int message_decode_file_begin(const uint8_t *payload, size_t length,
                              struct file_begin_message *message);

int message_encode_file_chunk(const struct file_chunk_message *message,
                              uint8_t *output, size_t capacity, size_t *length);
int message_decode_file_chunk(const uint8_t *payload, size_t length,
                              struct file_chunk_message *message);

int message_encode_file_end(const struct file_end_message *message,
                            uint8_t *output, size_t capacity, size_t *length);
int message_decode_file_end(const uint8_t *payload, size_t length,
                            struct file_end_message *message);

int message_encode_job_output(const struct output_chunk_message *message,
                              uint8_t *output, size_t capacity, size_t *length);
int message_decode_job_output(const uint8_t *payload, size_t length,
                              struct output_chunk_message *message);

int message_encode_job_finished(const struct job_finished_message *message,
                                uint8_t *output, size_t capacity, size_t *length);
int message_decode_job_finished(const uint8_t *payload, size_t length,
                                struct job_finished_message *message);

/* JOB_REJECTED has END's layout (status, detail) but status must not be OK. */
int message_encode_job_rejected(const struct end_message *message,
                                uint8_t *output, size_t capacity, size_t *length);
int message_decode_job_rejected(const uint8_t *payload, size_t length,
                                struct end_message *message);

#endif
