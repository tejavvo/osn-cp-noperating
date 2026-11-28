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
    if (payload == NULL || message == NULL) return fail(EINVAL);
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
    if (payload == NULL || message == NULL) return fail(EINVAL);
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
    if (payload == NULL || message == NULL) return fail(EINVAL);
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
    if (payload == NULL || message == NULL) return fail(EINVAL);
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
