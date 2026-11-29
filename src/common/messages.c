#include "common/messages.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>

static int fail(int error)
{
    errno = error;
    return -1;
}

static void write_u16(uint8_t *output, uint16_t value)
{
    output[0] = (uint8_t)(value >> 8);
    output[1] = (uint8_t)value;
}

static void write_u32(uint8_t *output, uint32_t value)
{
    output[0] = (uint8_t)(value >> 24);
    output[1] = (uint8_t)(value >> 16);
    output[2] = (uint8_t)(value >> 8);
    output[3] = (uint8_t)value;
}

static uint16_t read_u16(const uint8_t *input)
{
    return (uint16_t)(((uint16_t)input[0] << 8) | input[1]);
}

static uint32_t read_u32(const uint8_t *input)
{
    return ((uint32_t)input[0] << 24) | ((uint32_t)input[1] << 16) |
           ((uint32_t)input[2] << 8) | input[3];
}

static bool valid_features(uint32_t features)
{
    return features == FEATURE_CORE ||
           features == (FEATURE_CORE | FEATURE_RESILIENCE) ||
           features == (FEATURE_CORE | FEATURE_RESILIENCE | FEATURE_ADVANCED) ||
           features == (FEATURE_CORE | FEATURE_RESILIENCE | FEATURE_ADVANCED | FEATURE_CHECKPOINTS);
}

static bool string_length(const char *text, size_t maximum, size_t *length)
{
    for (size_t i = 0; i <= maximum; ++i) {
        if (text[i] == '\0') {
            *length = i;
            return true;
        }
    }
    return false;
}

static bool valid_username(const uint8_t *text, size_t length)
{
    if (length == 0 || length > CLUSTER_MAX_USERNAME_BYTES) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        uint8_t c = text[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

/* Reject embedded NUL, overlong sequences, surrogates and values above U+10FFFF. */
static bool valid_utf8(const uint8_t *text, size_t length)
{
    size_t i = 0;
    while (i < length) {
        uint8_t first = text[i++];
        if (first > 0 && first <= 0x7f) {
            continue;
        }
        unsigned continuation;
        uint32_t codepoint, minimum;
        if (first >= 0xc2 && first <= 0xdf) {
            continuation = 1; codepoint = first & 0x1fu; minimum = 0x80;
        } else if (first >= 0xe0 && first <= 0xef) {
            continuation = 2; codepoint = first & 0x0fu; minimum = 0x800;
        } else if (first >= 0xf0 && first <= 0xf4) {
            continuation = 3; codepoint = first & 0x07u; minimum = 0x10000;
        } else {
            return false;
        }
        if (continuation > length - i) {
            return false;
        }
        for (unsigned j = 0; j < continuation; ++j) {
            uint8_t next = text[i++];
            if ((next & 0xc0u) != 0x80u) {
                return false;
            }
            codepoint = (codepoint << 6) | (next & 0x3fu);
        }
        if (codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
            return false;
        }
    }
    return true;
}

static int output_ready(uint8_t *output, size_t capacity, size_t required, size_t *length)
{
    if (output == NULL || length == NULL) {
        return fail(EINVAL);
    }
    if (capacity < required) {
        return fail(EMSGSIZE);
    }
    return 0;
}

int message_encode_client_login(const struct client_login_message *message,
                                uint8_t *output, size_t capacity, size_t *length)
{
    size_t username_length;
    if (message == NULL ||
        !string_length(message->username, CLUSTER_MAX_USERNAME_BYTES, &username_length) ||
        !valid_username((const uint8_t *)message->username, username_length) ||
        !valid_features(message->features)) {
        return fail(EINVAL);
    }
    size_t required = 8 + username_length;
    if (output_ready(output, capacity, required, length) < 0) return -1;
    write_u32(output, (uint32_t)username_length);
    memcpy(output + 4, message->username, username_length);
    write_u32(output + 4 + username_length, message->features);
    *length = required;
    return 0;
}

int message_decode_client_login(const uint8_t *payload, size_t length,
                                struct client_login_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    if (length < 8 || length > CLUSTER_CLIENT_LOGIN_MAX_BYTES) return fail(EPROTO);
    uint32_t username_length = read_u32(payload);
    if (username_length != length - 8 || !valid_username(payload + 4, username_length)) {
        return fail(EPROTO);
    }
    uint32_t features = read_u32(payload + 4 + username_length);
    if (!valid_features(features)) return fail(EPROTO);
    struct client_login_message decoded = {0};
    memcpy(decoded.username, payload + 4, username_length);
    decoded.features = features;
    *message = decoded;
    return 0;
}

int message_encode_worker_register(const struct worker_register_message *message,
                                   uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || message->capacity.cores == 0 || message->capacity.ram_mb == 0 ||
        !valid_features(message->features)) return fail(EINVAL);
    if (output_ready(output, capacity, CLUSTER_WORKER_REGISTER_BYTES, length) < 0) return -1;
    write_u32(output, message->capacity.cores);
    write_u32(output + 4, message->capacity.ram_mb);
    write_u32(output + 8, message->capacity.gpu);
    write_u32(output + 12, message->features);
    *length = CLUSTER_WORKER_REGISTER_BYTES;
    return 0;
}

int message_decode_worker_register(const uint8_t *payload, size_t length,
                                   struct worker_register_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    if (length != CLUSTER_WORKER_REGISTER_BYTES) return fail(EPROTO);
    struct worker_register_message decoded = {
        .capacity = {read_u32(payload), read_u32(payload + 4), read_u32(payload + 8)},
        .features = read_u32(payload + 12)
    };
    if (decoded.capacity.cores == 0 || decoded.capacity.ram_mb == 0 ||
        !valid_features(decoded.features)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

static bool valid_welcome(const struct welcome_message *message)
{
    return (message->worker_id == 0 || message->worker_id >= CLUSTER_FIRST_WORKER_ID) &&
           valid_features(message->features) && message->heartbeat_ms == CLUSTER_HEARTBEAT_MS;
}

int message_encode_welcome(const struct welcome_message *message,
                           uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_welcome(message)) return fail(EINVAL);
    if (output_ready(output, capacity, CLUSTER_WELCOME_BYTES, length) < 0) return -1;
    write_u32(output, message->worker_id);
    write_u32(output + 4, message->features);
    write_u32(output + 8, message->heartbeat_ms);
    *length = CLUSTER_WELCOME_BYTES;
    return 0;
}

int message_decode_welcome(const uint8_t *payload, size_t length,
                           struct welcome_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    if (length != CLUSTER_WELCOME_BYTES) return fail(EPROTO);
    struct welcome_message decoded = {
        .worker_id = read_u32(payload),
        .features = read_u32(payload + 4),
        .heartbeat_ms = read_u32(payload + 8)
    };
    if (!valid_welcome(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

int message_encode_end(const struct end_message *message,
                       uint8_t *output, size_t capacity, size_t *length)
{
    size_t detail_length;
    if (message == NULL || message->status > STATUS_PERMISSION_DENIED ||
        !string_length(message->detail, CLUSTER_MAX_DIAGNOSTIC_BYTES, &detail_length) ||
        !valid_utf8((const uint8_t *)message->detail, detail_length)) return fail(EINVAL);
    size_t required = 6 + detail_length;
    if (output_ready(output, capacity, required, length) < 0) return -1;
    write_u16(output, message->status);
    write_u32(output + 2, (uint32_t)detail_length);
    memcpy(output + 6, message->detail, detail_length);
    *length = required;
    return 0;
}

int message_decode_end(const uint8_t *payload, size_t length, struct end_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    if (length < 6 || length > CLUSTER_END_MAX_BYTES) return fail(EPROTO);
    uint16_t status = read_u16(payload);
    uint32_t detail_length = read_u32(payload + 2);
    if (status > STATUS_PERMISSION_DENIED || detail_length != length - 6 ||
        !valid_utf8(payload + 6, detail_length)) return fail(EPROTO);
    struct end_message decoded = {0};
    decoded.status = status;
    memcpy(decoded.detail, payload + 6, detail_length);
    *message = decoded;
    return 0;
}

/* ---- Milestone 1 job, query, and execution payloads --------------------- */

_Static_assert(CLUSTER_STATUS_REPLY_MAX_BYTES <= CLUSTER_MAX_PAYLOAD_BYTES, "STATUS_REPLY too large");
_Static_assert(CLUSTER_JOB_PREPARE_MAX_BYTES <= CLUSTER_MAX_PAYLOAD_BYTES, "JOB_PREPARE too large");
_Static_assert(CLUSTER_FILE_CHUNK_MAX_BYTES <= CLUSTER_MAX_PAYLOAD_BYTES, "FILE_CHUNK too large");

/* A writer with data == NULL only counts bytes. Each encoder validates its
 * record, runs its writer once to size the payload, checks capacity, and only
 * then writes, so the output buffer is untouched on failure.
 */
struct writer {
    uint8_t *data;
    size_t used;
};

static void put_raw(struct writer *writer, const void *bytes, size_t count)
{
    if (writer->data != NULL && count > 0) {
        memcpy(writer->data + writer->used, bytes, count);
    }
    writer->used += count;
}

static void put_u8(struct writer *writer, uint8_t value)
{
    put_raw(writer, &value, 1);
}

static void put_u32(struct writer *writer, uint32_t value)
{
    uint8_t bytes[4];
    write_u32(bytes, value);
    put_raw(writer, bytes, sizeof(bytes));
}

static void put_u64(struct writer *writer, uint64_t value)
{
    uint8_t bytes[8];
    write_u32(bytes, (uint32_t)(value >> 32));
    write_u32(bytes + 4, (uint32_t)value);
    put_raw(writer, bytes, sizeof(bytes));
}

/* Callers have validated that text is terminated within its field. */
static void put_str(struct writer *writer, const char *text)
{
    size_t length = strlen(text);
    put_u32(writer, (uint32_t)length);
    put_raw(writer, text, length);
}

static void put_data(struct writer *writer, const uint8_t *data, uint32_t length)
{
    put_u32(writer, length);
    put_raw(writer, data, length);
}

static void put_resources(struct writer *writer, const struct resources *resources)
{
    put_u32(writer, resources->cores);
    put_u32(writer, resources->ram_mb);
    put_u32(writer, resources->gpu);
}

static void put_job_spec(struct writer *writer, const struct job_spec *spec)
{
    put_str(writer, spec->command);
    put_resources(writer, &spec->resources);
    put_u32(writer, spec->time_sec);
    put_u8(writer, spec->priority);
    put_u8(writer, spec->preemptible ? 1 : 0);
    put_u32(writer, spec->group_id);
    put_u32(writer, spec->every_sec);
    put_u32(writer, spec->dependency_count); /* Always 0 until dependencies land. */
}

static void put_telemetry(struct writer *writer, const struct telemetry *telemetry)
{
    put_u64(writer, telemetry->ram_bytes);
    put_u64(writer, telemetry->peak_ram_bytes);
    put_u64(writer, telemetry->page_faults);
    put_u64(writer, telemetry->cpu_usec);
}

typedef void (*payload_writer)(struct writer *, const void *);

static int encode_with(payload_writer write, const void *record,
                       uint8_t *output, size_t capacity, size_t *length)
{
    struct writer counter = {NULL, 0};
    write(&counter, record);
    if (output_ready(output, capacity, counter.used, length) < 0) return -1;
    struct writer writer = {output, 0};
    write(&writer, record);
    *length = writer.used;
    return 0;
}

/* Reader: any short read or invalid field sets `bad`; later reads return 0. */
struct reader {
    const uint8_t *next;
    size_t left;
    bool bad;
};

static const uint8_t *take(struct reader *reader, size_t count)
{
    if (reader->bad || count > reader->left) {
        reader->bad = true;
        return NULL;
    }
    const uint8_t *start = reader->next;
    reader->next += count;
    reader->left -= count;
    return start;
}

static uint8_t get_u8(struct reader *reader)
{
    const uint8_t *bytes = take(reader, 1);
    return bytes == NULL ? 0 : bytes[0];
}

static uint16_t get_u16(struct reader *reader)
{
    const uint8_t *bytes = take(reader, 2);
    return bytes == NULL ? 0 : read_u16(bytes);
}

static uint32_t get_u32(struct reader *reader)
{
    const uint8_t *bytes = take(reader, 4);
    return bytes == NULL ? 0 : read_u32(bytes);
}

static uint64_t get_u64(struct reader *reader)
{
    const uint8_t *bytes = take(reader, 8);
    return bytes == NULL ? 0 : ((uint64_t)read_u32(bytes) << 32) | read_u32(bytes + 4);
}

static bool get_bool(struct reader *reader)
{
    uint8_t value = get_u8(reader);
    if (value > 1) reader->bad = true;
    return value == 1;
}

/* Copies a length-prefixed string into a field of maximum + 1 bytes. The
 * record validator checks content rules; UTF-8 and NUL are checked here.
 */
static void get_str(struct reader *reader, char *field, size_t maximum)
{
    uint32_t length = get_u32(reader);
    if (!reader->bad && length > maximum) reader->bad = true;
    const uint8_t *bytes = take(reader, length);
    if (bytes == NULL) return;
    if (!valid_utf8(bytes, length)) {
        reader->bad = true;
        return;
    }
    memcpy(field, bytes, length);
    field[length] = '\0';
}

static const uint8_t *get_data(struct reader *reader, uint32_t *length)
{
    *length = get_u32(reader);
    if (!reader->bad && (*length == 0 || *length > CLUSTER_MAX_CHUNK_BYTES)) reader->bad = true;
    return take(reader, *length);
}

static void get_resources(struct reader *reader, struct resources *resources)
{
    resources->cores = get_u32(reader);
    resources->ram_mb = get_u32(reader);
    resources->gpu = get_u32(reader);
}

static void get_job_spec(struct reader *reader, struct job_spec *spec)
{
    get_str(reader, spec->command, CLUSTER_MAX_COMMAND_BYTES);
    get_resources(reader, &spec->resources);
    spec->time_sec = get_u32(reader);
    spec->priority = get_u8(reader);
    spec->preemptible = get_bool(reader);
    spec->group_id = get_u32(reader);
    spec->every_sec = get_u32(reader);
    spec->dependency_count = get_u32(reader);
    spec->dependencies = NULL;
}

static void get_telemetry(struct reader *reader, struct telemetry *telemetry)
{
    telemetry->ram_bytes = get_u64(reader);
    telemetry->peak_ram_bytes = get_u64(reader);
    telemetry->page_faults = get_u64(reader);
    telemetry->cpu_usec = get_u64(reader);
}

static bool reader_finished(const struct reader *reader)
{
    return !reader->bad && reader->left == 0;
}

/* ---- Record validation, shared by encoders (EINVAL) and decoders (EPROTO) */

static bool valid_text(const char *text, size_t maximum)
{
    size_t length;
    return string_length(text, maximum, &length) &&
           valid_utf8((const uint8_t *)text, length);
}

static bool valid_owner(const char *owner)
{
    size_t length;
    return string_length(owner, CLUSTER_MAX_USERNAME_BYTES, &length) &&
           valid_username((const uint8_t *)owner, length);
}

static bool valid_sha256(const char *hash, bool required)
{
    size_t length;
    if (!string_length(hash, CLUSTER_SHA256_HEX_BYTES, &length)) return false;
    if (length == 0) return !required;
    if (length != CLUSTER_SHA256_HEX_BYTES) return false;
    for (size_t i = 0; i < length; ++i) {
        char c = hash[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static bool valid_basename(const char *name)
{
    size_t length;
    return valid_text(name, CLUSTER_MAX_COMMAND_BYTES) &&
           string_length(name, CLUSTER_MAX_COMMAND_BYTES, &length) && length > 0 &&
           strchr(name, '/') == NULL && strchr(name, '\\') == NULL && strstr(name, "..") == NULL;
}

static bool valid_job_state(uint8_t state)
{
    return state >= JOB_QUEUED && state <= JOB_FAILED_PERMANENT;
}

static bool valid_worker_state(uint8_t state)
{
    return state >= WORKER_ALIVE && state <= WORKER_DRAINING;
}

static bool valid_assigned_worker(uint32_t worker_id)
{
    return worker_id == 0 || worker_id >= CLUSTER_FIRST_WORKER_ID;
}

static bool valid_priority(uint8_t priority)
{
    return priority >= 1 && priority <= 3;
}

static bool valid_job_spec(const struct job_spec *spec)
{
    size_t length;
    return valid_text(spec->command, CLUSTER_MAX_COMMAND_BYTES) &&
           string_length(spec->command, CLUSTER_MAX_COMMAND_BYTES, &length) && length > 0 &&
           spec->resources.cores > 0 && spec->resources.ram_mb > 0 && spec->time_sec > 0 &&
           valid_priority(spec->priority) &&
           /* Milestone 1 defaults; later milestones relax these. */
           !spec->preemptible && spec->group_id == 0 && spec->every_sec == 0 &&
           spec->dependency_count == 0;
}

static bool valid_chunk(uint64_t offset, const uint8_t *data, uint32_t length)
{
    return data != NULL && length > 0 && length <= CLUSTER_MAX_CHUNK_BYTES &&
           offset <= UINT64_MAX - length;
}

static bool valid_file_kind(uint8_t kind)
{
    return kind == FILE_EXECUTABLE || kind == FILE_CHECKPOINT;
}

/* ---- Empty payloads ------------------------------------------------------ */

int message_decode_empty(const uint8_t *payload, size_t length)
{
    (void)payload;
    return length == 0 ? 0 : fail(EPROTO);
}

/* ---- SUBMIT -------------------------------------------------------------- */

static void write_submit(struct writer *writer, const void *record)
{
    put_job_spec(writer, record);
}

int message_encode_submit(const struct job_spec *spec,
                          uint8_t *output, size_t capacity, size_t *length)
{
    if (spec == NULL || !valid_job_spec(spec)) return fail(EINVAL);
    return encode_with(write_submit, spec, output, capacity, length);
}

int message_decode_submit(const uint8_t *payload, size_t length, struct job_spec *spec)
{
    if ((payload == NULL && length != 0) || spec == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct job_spec decoded = {0};
    get_job_spec(&reader, &decoded);
    if (!reader_finished(&reader) || !valid_job_spec(&decoded)) return fail(EPROTO);
    *spec = decoded;
    return 0;
}

/* ---- SUBMIT_REPLY -------------------------------------------------------- */

static bool valid_submit_reply(const struct submit_reply_message *message)
{
    if (message->entity_id == 0) return false;
    if (message->entity_kind == ENTITY_JOB) {
        return message->state == JOB_QUEUED || message->state == JOB_WAITING;
    }
    return message->entity_kind == ENTITY_CRON && message->state == 0;
}

static void write_submit_reply(struct writer *writer, const void *record)
{
    const struct submit_reply_message *message = record;
    put_u8(writer, message->entity_kind);
    put_u32(writer, message->entity_id);
    put_u8(writer, message->state);
}

int message_encode_submit_reply(const struct submit_reply_message *message,
                                uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_submit_reply(message)) return fail(EINVAL);
    return encode_with(write_submit_reply, message, output, capacity, length);
}

int message_decode_submit_reply(const uint8_t *payload, size_t length,
                                struct submit_reply_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct submit_reply_message decoded;
    decoded.entity_kind = get_u8(&reader);
    decoded.entity_id = get_u32(&reader);
    decoded.state = get_u8(&reader);
    if (!reader_finished(&reader) || !valid_submit_reply(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- NODE_ITEM ----------------------------------------------------------- */

static bool valid_node_item(const struct node_item_message *message)
{
    return message->worker_id >= CLUSTER_FIRST_WORKER_ID && valid_worker_state(message->state) &&
           message->total.cores > 0 && message->total.ram_mb > 0 &&
           message->free_cores <= message->total.cores &&
           message->free_ram_mb <= message->total.ram_mb &&
           message->free_gpu <= message->total.gpu &&
           (message->cpu_load <= 10000u || message->cpu_load == CLUSTER_UNKNOWN_CPU_LOAD);
}

static void write_node_item(struct writer *writer, const void *record)
{
    const struct node_item_message *message = record;
    put_u32(writer, message->worker_id);
    put_u8(writer, message->state);
    put_resources(writer, &message->total);
    put_u32(writer, message->free_cores);
    put_u32(writer, message->free_ram_mb);
    put_u32(writer, message->free_gpu);
    put_u32(writer, message->running_jobs);
    put_u32(writer, message->reserved_jobs);
    put_u32(writer, message->cpu_load);
}

int message_encode_node_item(const struct node_item_message *message,
                             uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_node_item(message)) return fail(EINVAL);
    return encode_with(write_node_item, message, output, capacity, length);
}

int message_decode_node_item(const uint8_t *payload, size_t length,
                             struct node_item_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct node_item_message decoded;
    decoded.worker_id = get_u32(&reader);
    decoded.state = get_u8(&reader);
    get_resources(&reader, &decoded.total);
    decoded.free_cores = get_u32(&reader);
    decoded.free_ram_mb = get_u32(&reader);
    decoded.free_gpu = get_u32(&reader);
    decoded.running_jobs = get_u32(&reader);
    decoded.reserved_jobs = get_u32(&reader);
    decoded.cpu_load = get_u32(&reader);
    if (!reader_finished(&reader) || !valid_node_item(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- STATUS_REPLY -------------------------------------------------------- */

static bool valid_status_reply(const struct status_reply_message *message)
{
    return valid_owner(message->owner) && valid_job_state(message->state) &&
           valid_assigned_worker(message->worker_id) &&
           valid_priority(message->priority) && valid_priority(message->effective_priority) &&
           message->effective_priority <= message->priority &&
           valid_job_spec(&message->spec) &&
           valid_text(message->detail, CLUSTER_MAX_DIAGNOSTIC_BYTES);
}

static void write_status_reply(struct writer *writer, const void *record)
{
    const struct status_reply_message *message = record;
    put_str(writer, message->owner);
    put_u8(writer, message->state);
    put_u32(writer, message->worker_id);
    put_u32(writer, message->attempt);
    put_u8(writer, message->priority);
    put_u8(writer, message->effective_priority);
    put_job_spec(writer, &message->spec);
    put_telemetry(writer, &message->telemetry);
    put_u64(writer, message->checkpoint_number);
    put_u32(writer, message->checkpoint_size);
    put_u64(writer, message->checkpoint_age_ms);
    put_str(writer, message->detail);
}

int message_encode_status_reply(const struct status_reply_message *message,
                                uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_status_reply(message)) return fail(EINVAL);
    return encode_with(write_status_reply, message, output, capacity, length);
}

int message_decode_status_reply(const uint8_t *payload, size_t length,
                                struct status_reply_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct status_reply_message decoded = {0};
    get_str(&reader, decoded.owner, CLUSTER_MAX_USERNAME_BYTES);
    decoded.state = get_u8(&reader);
    decoded.worker_id = get_u32(&reader);
    decoded.attempt = get_u32(&reader);
    decoded.priority = get_u8(&reader);
    decoded.effective_priority = get_u8(&reader);
    get_job_spec(&reader, &decoded.spec);
    get_telemetry(&reader, &decoded.telemetry);
    decoded.checkpoint_number = get_u64(&reader);
    decoded.checkpoint_size = get_u32(&reader);
    decoded.checkpoint_age_ms = get_u64(&reader);
    get_str(&reader, decoded.detail, CLUSTER_MAX_DIAGNOSTIC_BYTES);
    if (!reader_finished(&reader) || !valid_status_reply(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- LOGS ---------------------------------------------------------------- */

static void write_logs(struct writer *writer, const void *record)
{
    const struct logs_message *message = record;
    put_u8(writer, message->follow ? 1 : 0);
}

int message_encode_logs(const struct logs_message *message,
                        uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL) return fail(EINVAL);
    return encode_with(write_logs, message, output, capacity, length);
}

int message_decode_logs(const uint8_t *payload, size_t length, struct logs_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct logs_message decoded;
    decoded.follow = get_bool(&reader);
    if (!reader_finished(&reader)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- LOG_DATA and JOB_OUTPUT (same layout) ------------------------------- */

static void write_output_chunk(struct writer *writer, const void *record)
{
    const struct output_chunk_message *message = record;
    put_u64(writer, message->offset);
    put_data(writer, message->data, message->data_length);
}

static int encode_output_chunk(const struct output_chunk_message *message,
                               uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_chunk(message->offset, message->data, message->data_length)) {
        return fail(EINVAL);
    }
    return encode_with(write_output_chunk, message, output, capacity, length);
}

static int decode_output_chunk(const uint8_t *payload, size_t length,
                               struct output_chunk_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct output_chunk_message decoded;
    decoded.offset = get_u64(&reader);
    decoded.data = get_data(&reader, &decoded.data_length);
    if (!reader_finished(&reader) ||
        !valid_chunk(decoded.offset, decoded.data, decoded.data_length)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

int message_encode_log_data(const struct output_chunk_message *message,
                            uint8_t *output, size_t capacity, size_t *length)
{
    return encode_output_chunk(message, output, capacity, length);
}

int message_decode_log_data(const uint8_t *payload, size_t length,
                            struct output_chunk_message *message)
{
    return decode_output_chunk(payload, length, message);
}

int message_encode_job_output(const struct output_chunk_message *message,
                              uint8_t *output, size_t capacity, size_t *length)
{
    return encode_output_chunk(message, output, capacity, length);
}

int message_decode_job_output(const uint8_t *payload, size_t length,
                              struct output_chunk_message *message)
{
    return decode_output_chunk(payload, length, message);
}

/* ---- EVENT --------------------------------------------------------------- */

static bool valid_event(const struct event_message *message)
{
    if (!valid_text(message->detail, CLUSTER_MAX_DIAGNOSTIC_BYTES)) return false;
    switch (message->event_kind) {
    case EVENT_JOB_STATE:
        return valid_assigned_worker(message->worker_id) && message->template_id == 0 &&
               (message->old_state == 0 || valid_job_state(message->old_state)) &&
               valid_job_state(message->new_state);
    case EVENT_WORKER_STATE:
        return message->worker_id >= CLUSTER_FIRST_WORKER_ID && message->template_id == 0 &&
               (message->old_state == 0 || valid_worker_state(message->old_state)) &&
               valid_worker_state(message->new_state);
    case EVENT_CRON_INJECTED:
        return message->worker_id == 0 && message->template_id > 0 &&
               message->old_state == 0 && message->new_state == 0;
    default:
        return false;
    }
}

static void write_event(struct writer *writer, const void *record)
{
    const struct event_message *message = record;
    put_u8(writer, message->event_kind);
    put_u32(writer, message->worker_id);
    put_u8(writer, message->old_state);
    put_u8(writer, message->new_state);
    put_u32(writer, message->template_id);
    put_str(writer, message->detail);
}

int message_encode_event(const struct event_message *message,
                         uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_event(message)) return fail(EINVAL);
    return encode_with(write_event, message, output, capacity, length);
}

int message_decode_event(const uint8_t *payload, size_t length, struct event_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct event_message decoded = {0};
    decoded.event_kind = get_u8(&reader);
    decoded.worker_id = get_u32(&reader);
    decoded.old_state = get_u8(&reader);
    decoded.new_state = get_u8(&reader);
    decoded.template_id = get_u32(&reader);
    get_str(&reader, decoded.detail, CLUSTER_MAX_DIAGNOSTIC_BYTES);
    if (!reader_finished(&reader) || !valid_event(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- JOB_PREPARE --------------------------------------------------------- */

static bool valid_job_prepare(const struct job_prepare_message *message)
{
    if (!valid_owner(message->owner) || message->attempt == 0 ||
        !valid_job_spec(&message->spec)) return false;
    switch (message->execution_mode) {
    case EXECUTION_PATH:
        return valid_text(message->executable_name, CLUSTER_MAX_COMMAND_BYTES) &&
               strcmp(message->executable_name, message->spec.command) == 0 &&
               valid_sha256(message->sha256, false) && message->sha256[0] == '\0';
    case EXECUTION_TRANSFER:
        return valid_basename(message->executable_name) && valid_sha256(message->sha256, false);
    case EXECUTION_CACHED:
        return valid_basename(message->executable_name) && valid_sha256(message->sha256, true);
    default:
        return false;
    }
}

static void write_job_prepare(struct writer *writer, const void *record)
{
    const struct job_prepare_message *message = record;
    put_str(writer, message->owner);
    put_u32(writer, message->attempt);
    put_job_spec(writer, &message->spec);
    put_u8(writer, message->execution_mode);
    put_str(writer, message->executable_name);
    put_str(writer, message->sha256);
    put_u64(writer, message->checkpoint_number);
}

int message_encode_job_prepare(const struct job_prepare_message *message,
                               uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_job_prepare(message)) return fail(EINVAL);
    return encode_with(write_job_prepare, message, output, capacity, length);
}

int message_decode_job_prepare(const uint8_t *payload, size_t length,
                               struct job_prepare_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct job_prepare_message decoded = {0};
    get_str(&reader, decoded.owner, CLUSTER_MAX_USERNAME_BYTES);
    decoded.attempt = get_u32(&reader);
    get_job_spec(&reader, &decoded.spec);
    decoded.execution_mode = get_u8(&reader);
    get_str(&reader, decoded.executable_name, CLUSTER_MAX_COMMAND_BYTES);
    get_str(&reader, decoded.sha256, CLUSTER_SHA256_HEX_BYTES);
    decoded.checkpoint_number = get_u64(&reader);
    if (!reader_finished(&reader) || !valid_job_prepare(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- FILE_BEGIN / FILE_CHUNK / FILE_END ---------------------------------- */

static bool valid_file_begin(const struct file_begin_message *message)
{
    return valid_file_kind(message->kind) && valid_sha256(message->sha256, false) &&
           (message->kind != FILE_CHECKPOINT || message->size <= CLUSTER_MAX_CHECKPOINT_BYTES);
}

static void write_file_begin(struct writer *writer, const void *record)
{
    const struct file_begin_message *message = record;
    put_u8(writer, message->kind);
    put_u64(writer, message->size);
    put_str(writer, message->sha256);
}

int message_encode_file_begin(const struct file_begin_message *message,
                              uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_file_begin(message)) return fail(EINVAL);
    return encode_with(write_file_begin, message, output, capacity, length);
}

int message_decode_file_begin(const uint8_t *payload, size_t length,
                              struct file_begin_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct file_begin_message decoded = {0};
    decoded.kind = get_u8(&reader);
    decoded.size = get_u64(&reader);
    get_str(&reader, decoded.sha256, CLUSTER_SHA256_HEX_BYTES);
    if (!reader_finished(&reader) || !valid_file_begin(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

static void write_file_chunk(struct writer *writer, const void *record)
{
    const struct file_chunk_message *message = record;
    put_u8(writer, message->kind);
    put_u64(writer, message->offset);
    put_data(writer, message->data, message->data_length);
}

int message_encode_file_chunk(const struct file_chunk_message *message,
                              uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_file_kind(message->kind) ||
        !valid_chunk(message->offset, message->data, message->data_length)) return fail(EINVAL);
    return encode_with(write_file_chunk, message, output, capacity, length);
}

int message_decode_file_chunk(const uint8_t *payload, size_t length,
                              struct file_chunk_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct file_chunk_message decoded;
    decoded.kind = get_u8(&reader);
    decoded.offset = get_u64(&reader);
    decoded.data = get_data(&reader, &decoded.data_length);
    if (!reader_finished(&reader) || !valid_file_kind(decoded.kind) ||
        !valid_chunk(decoded.offset, decoded.data, decoded.data_length)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

static void write_file_end(struct writer *writer, const void *record)
{
    const struct file_end_message *message = record;
    put_u8(writer, message->kind);
}

int message_encode_file_end(const struct file_end_message *message,
                            uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_file_kind(message->kind)) return fail(EINVAL);
    return encode_with(write_file_end, message, output, capacity, length);
}

int message_decode_file_end(const uint8_t *payload, size_t length,
                            struct file_end_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct file_end_message decoded;
    decoded.kind = get_u8(&reader);
    if (!reader_finished(&reader) || !valid_file_kind(decoded.kind)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- JOB_FINISHED -------------------------------------------------------- */

static bool valid_job_finished(const struct job_finished_message *message)
{
    if (message->reason < FINISH_EXITED || message->reason > FINISH_START_ERROR ||
        !valid_text(message->detail, CLUSTER_MAX_DIAGNOSTIC_BYTES)) return false;
    if (message->reason == FINISH_EXITED) {
        return message->exit_code <= 255u && message->signal_number == 0;
    }
    if (message->reason == FINISH_SIGNALLED) return message->signal_number != 0;
    return true;
}

static void write_job_finished(struct writer *writer, const void *record)
{
    const struct job_finished_message *message = record;
    put_u8(writer, message->reason);
    put_u32(writer, message->exit_code);
    put_u32(writer, message->signal_number);
    put_telemetry(writer, &message->telemetry);
    put_str(writer, message->detail);
}

int message_encode_job_finished(const struct job_finished_message *message,
                                uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || !valid_job_finished(message)) return fail(EINVAL);
    return encode_with(write_job_finished, message, output, capacity, length);
}

int message_decode_job_finished(const uint8_t *payload, size_t length,
                                struct job_finished_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct job_finished_message decoded = {0};
    decoded.reason = get_u8(&reader);
    decoded.exit_code = get_u32(&reader);
    decoded.signal_number = get_u32(&reader);
    get_telemetry(&reader, &decoded.telemetry);
    get_str(&reader, decoded.detail, CLUSTER_MAX_DIAGNOSTIC_BYTES);
    if (!reader_finished(&reader) || !valid_job_finished(&decoded)) return fail(EPROTO);
    *message = decoded;
    return 0;
}

/* ---- JOB_REJECTED (END layout, non-OK status) ---------------------------- */

int message_encode_job_rejected(const struct end_message *message,
                                uint8_t *output, size_t capacity, size_t *length)
{
    if (message == NULL || message->status == STATUS_OK) return fail(EINVAL);
    return message_encode_end(message, output, capacity, length);
}

int message_decode_job_rejected(const uint8_t *payload, size_t length,
                                struct end_message *message)
{
    if ((payload == NULL && length != 0) || message == NULL) return fail(EINVAL);
    struct reader reader = {payload, length, false};
    struct end_message decoded = {0};
    decoded.status = get_u16(&reader);
    get_str(&reader, decoded.detail, CLUSTER_MAX_DIAGNOSTIC_BYTES);
    if (!reader_finished(&reader) || decoded.status == STATUS_OK ||
        decoded.status > STATUS_PERMISSION_DENIED) return fail(EPROTO);
    *message = decoded;
    return 0;
}
