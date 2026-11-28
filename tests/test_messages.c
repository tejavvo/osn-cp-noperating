#include "common/messages.h"
#include "common/connection.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s (errno=%d)\n", \
                __FILE__, __LINE__, #condition, errno); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

union message {
    struct client_login_message login;
    struct worker_register_message registration;
    struct welcome_message welcome;
    struct end_message end;
};

typedef int (*encoder)(const union message *, uint8_t *, size_t, size_t *);
typedef int (*decoder)(const uint8_t *, size_t, union message *);

#define ADAPTER(name, field) \
static int encode_##name(const union message *message, uint8_t *output, \
                          size_t capacity, size_t *length) \
{ \
    return message_encode_##name(message == NULL ? NULL : &message->field, \
                                 output, capacity, length); \
} \
static int decode_##name(const uint8_t *payload, size_t length, union message *message) \
{ \
    return message_decode_##name(payload, length, message == NULL ? NULL : &message->field); \
}

ADAPTER(client_login, login)
ADAPTER(worker_register, registration)
ADAPTER(welcome, welcome)
ADAPTER(end, end)

struct codec_case {
    union message message;
    encoder encode;
    decoder decode;
    size_t length;
    uint8_t golden[32];
};

static const struct codec_case cases[] = {
    {
        .message.login = {.username = "alice", .features = FEATURE_CORE},
        .encode = encode_client_login, .decode = decode_client_login, .length = 13,
        .golden = {0,0,0,5, 'a','l','i','c','e', 0,0,0,1}
    },
    {
        .message.registration = {.capacity = {2,512,0}, .features = FEATURE_CORE},
        .encode = encode_worker_register, .decode = decode_worker_register, .length = 16,
        .golden = {0,0,0,2, 0,0,2,0, 0,0,0,0, 0,0,0,1}
    },
    {
        .message.welcome = {.worker_id = 1001, .features = FEATURE_CORE, .heartbeat_ms = 2000},
        .encode = encode_welcome, .decode = decode_welcome, .length = 12,
        .golden = {0,0,3,0xe9, 0,0,0,1, 0,0,7,0xd0}
    },
    {
        .message.end = {.status = STATUS_QUEUE_FULL, .detail = "full"},
        .encode = encode_end, .decode = decode_end, .length = 10,
        .golden = {0,3, 0,0,0,4, 'f','u','l','l'}
    }
};

static void rejected_payload(const struct codec_case *test, const uint8_t *bytes, size_t length)
{
    union message decoded, previous;
    memset(&decoded, 0x5a, sizeof(decoded));
    memcpy(&previous, &decoded, sizeof(previous));
    CHECK(test->decode(bytes, length, &decoded) == -1 && errno == EPROTO);
    CHECK(memcmp(&decoded, &previous, sizeof(decoded)) == 0);
}

static void rejected_record(const struct codec_case *test, const union message *message,
                            size_t capacity, int error)
{
    uint8_t bytes[CLUSTER_END_MAX_BYTES + 1];
    memset(bytes, 0xa5, sizeof(bytes));
    size_t length = SIZE_MAX;
    CHECK(test->encode(message, bytes, capacity, &length) == -1 && errno == error);
    CHECK(length == SIZE_MAX);
    for (size_t i = 0; i < sizeof(bytes); ++i) CHECK(bytes[i] == 0xa5);
}

static void test_vectors_and_sizes(void)
{
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const struct codec_case *test = &cases[i];
        uint8_t bytes[CLUSTER_END_MAX_BYTES + 1];
        size_t length = 0;
        memset(bytes, 0xa5, sizeof(bytes));
        CHECK(test->encode(&test->message, bytes, test->length, &length) == 0);
        CHECK(length == test->length && bytes[length] == 0xa5);
        CHECK(memcmp(bytes, test->golden, length) == 0);
        union message decoded = {0};
        CHECK(test->decode(test->golden, test->length, &decoded) == 0);
        CHECK(test->encode(&decoded, bytes, sizeof(bytes), &length) == 0);
        CHECK(length == test->length && memcmp(bytes, test->golden, length) == 0);
        for (size_t cut = 0; cut < test->length; ++cut) {
            rejected_payload(test, test->golden, cut);
        }
        memcpy(bytes, test->golden, test->length);
        bytes[test->length] = 0;
        rejected_payload(test, bytes, test->length + 1);
        for (size_t capacity = 0; capacity < test->length; ++capacity) {
            rejected_record(test, &test->message, capacity, EMSGSIZE);
        }
        CHECK(test->encode(NULL, bytes, sizeof(bytes), &length) == -1 && errno == EINVAL);
        CHECK(test->encode(&test->message, NULL, sizeof(bytes), &length) == -1 && errno == EINVAL);
        CHECK(test->encode(&test->message, bytes, sizeof(bytes), NULL) == -1 && errno == EINVAL);
        CHECK(test->decode(NULL, test->length, &decoded) == -1 && errno == EINVAL);
        CHECK(test->decode(bytes, test->length, NULL) == -1 && errno == EINVAL);
    }
    puts("PASS four fixed wire examples, every truncation, trailing bytes, and buffer failures");
}

static void test_features_and_values(void)
{
    const size_t feature_offsets[] = {9, 12, 4};
    for (size_t i = 0; i < 3; ++i) {
        for (uint32_t mask = 0; mask < 32; ++mask) {
            bool valid = mask == 1 || mask == 3 || mask == 7 || mask == 15;
            union message record = cases[i].message;
            if (i == 0) record.login.features = mask;
            if (i == 1) record.registration.features = mask;
            if (i == 2) record.welcome.features = mask;
            uint8_t bytes[32];
            memcpy(bytes, cases[i].golden, cases[i].length);
            bytes[feature_offsets[i] + 3] = (uint8_t)mask;
            if (valid) {
                size_t length;
                union message decoded;
                CHECK(cases[i].encode(&record, bytes, sizeof(bytes), &length) == 0);
                CHECK(cases[i].decode(bytes, length, &decoded) == 0);
            } else {
                rejected_record(&cases[i], &record, sizeof(bytes), EINVAL);
                rejected_payload(&cases[i], bytes, cases[i].length);
            }
        }
        uint8_t bytes[32];
        memcpy(bytes, cases[i].golden, cases[i].length);
        bytes[feature_offsets[i]] = 0x80; /* Unknown high feature bit. */
        rejected_payload(&cases[i], bytes, cases[i].length);
    }
    for (unsigned field = 0; field < 2; ++field) {
        union message record = cases[1].message;
        if (field == 0) record.registration.capacity.cores = 0;
        else record.registration.capacity.ram_mb = 0;
        rejected_record(&cases[1], &record, 16, EINVAL);
        uint8_t bytes[16];
        memcpy(bytes, cases[1].golden, sizeof(bytes));
        memset(bytes + field * 4, 0, 4);
        rejected_payload(&cases[1], bytes, sizeof(bytes));
    }
    union message record = cases[1].message, decoded;
    record.registration.capacity = (struct resources){UINT32_MAX, UINT32_MAX, UINT32_MAX};
    uint8_t bytes[CLUSTER_END_MAX_BYTES];
    size_t length;
    CHECK(encode_worker_register(&record, bytes, sizeof(bytes), &length) == 0);
    CHECK(decode_worker_register(bytes, length, &decoded) == 0);
    CHECK(decoded.registration.capacity.cores == UINT32_MAX);
    CHECK(decoded.registration.capacity.ram_mb == UINT32_MAX);
    CHECK(decoded.registration.capacity.gpu == UINT32_MAX);
    const uint32_t ids[] = {0, 1001, UINT32_MAX, 1, 1000};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        record = cases[2].message;
        record.welcome.worker_id = ids[i];
        if (i < 3) {
            CHECK(encode_welcome(&record, bytes, sizeof(bytes), &length) == 0);
            CHECK(decode_welcome(bytes, length, &decoded) == 0);
            CHECK(decoded.welcome.worker_id == ids[i]);
        } else {
            rejected_record(&cases[2], &record, sizeof(bytes), EINVAL);
        }
    }
    record = cases[2].message;
    record.welcome.heartbeat_ms = 0;
    rejected_record(&cases[2], &record, sizeof(bytes), EINVAL);
    memcpy(bytes, cases[2].golden, cases[2].length);
    memset(bytes + 8, 0, 4);
    rejected_payload(&cases[2], bytes, cases[2].length);
    memset(bytes, 0, 4); bytes[3] = 1;
    bytes[8] = 0; bytes[9] = 0; bytes[10] = 7; bytes[11] = 0xd0;
    rejected_payload(&cases[2], bytes, cases[2].length);
    puts("PASS feature dependencies, unknown bits, resource bounds, worker IDs, and heartbeat interval");
}

static void test_strings_and_status(void)
{
    uint8_t bytes[CLUSTER_END_MAX_BYTES + 1];
    size_t length;
    union message record = cases[0].message, decoded;
    memset(record.login.username, 'a', CLUSTER_MAX_USERNAME_BYTES);
    record.login.username[CLUSTER_MAX_USERNAME_BYTES] = '\0';
    CHECK(encode_client_login(&record, bytes, sizeof(bytes), &length) == 0);
    CHECK(length == CLUSTER_CLIENT_LOGIN_MAX_BYTES);
    CHECK(decode_client_login(bytes, length, &decoded) == 0);
    CHECK(strcmp(record.login.username, decoded.login.username) == 0);
    memset(record.login.username, 'a', sizeof(record.login.username));
    rejected_record(&cases[0], &record, sizeof(bytes), EINVAL);
    const char *bad_names[] = {"", "two words", "a/b", "\xc3\xa9"};
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i) {
        record = cases[0].message;
        strcpy(record.login.username, bad_names[i]);
        rejected_record(&cases[0], &record, sizeof(bytes), EINVAL);
    }
    record = cases[0].message;
    strcpy(record.login.username, "A_z-0.");
    CHECK(encode_client_login(&record, bytes, sizeof(bytes), &length) == 0);
    CHECK(decode_client_login(bytes, length, &decoded) == 0);
    CHECK(strcmp(decoded.login.username, "A_z-0.") == 0);
    const uint8_t invalid_characters[] = {0, ' ', '/', 0xff};
    for (size_t i = 0; i < sizeof(invalid_characters); ++i) {
        memcpy(bytes, cases[0].golden, cases[0].length);
        bytes[4] = invalid_characters[i];
        rejected_payload(&cases[0], bytes, cases[0].length);
    }
    memcpy(bytes, cases[0].golden, cases[0].length);
    memset(bytes, 0xff, 4);
    rejected_payload(&cases[0], bytes, cases[0].length);

    record = cases[3].message;
    record.end.detail[0] = '\0';
    for (uint16_t status = STATUS_OK; status <= STATUS_PERMISSION_DENIED; ++status) {
        record.end.status = status;
        CHECK(encode_end(&record, bytes, sizeof(bytes), &length) == 0 && length == 6);
        CHECK(decode_end(bytes, length, &decoded) == 0);
        CHECK(decoded.end.status == status && decoded.end.detail[0] == '\0');
    }
    record.end.status = UINT16_MAX;
    rejected_record(&cases[3], &record, sizeof(bytes), EINVAL);
    memcpy(bytes, cases[3].golden, cases[3].length);
    bytes[1] = 9;
    rejected_payload(&cases[3], bytes, cases[3].length);
    memcpy(bytes, cases[3].golden, cases[3].length);
    memset(bytes + 2, 0xff, 4);
    rejected_payload(&cases[3], bytes, cases[3].length);
    memcpy(bytes, cases[3].golden, cases[3].length);
    bytes[7] = 0;
    rejected_payload(&cases[3], bytes, cases[3].length);
    record = cases[3].message;
    memset(record.end.detail, 'x', CLUSTER_MAX_DIAGNOSTIC_BYTES);
    record.end.detail[CLUSTER_MAX_DIAGNOSTIC_BYTES] = '\0';
    CHECK(encode_end(&record, bytes, CLUSTER_END_MAX_BYTES, &length) == 0);
    CHECK(length == CLUSTER_END_MAX_BYTES);
    CHECK(decode_end(bytes, length, &decoded) == 0);
    CHECK(strcmp(record.end.detail, decoded.end.detail) == 0);
    rejected_record(&cases[3], &record, length - 1, EMSGSIZE);
    memset(record.end.detail, 'x', sizeof(record.end.detail));
    rejected_record(&cases[3], &record, sizeof(bytes), EINVAL);
    puts("PASS username rules, string boundaries, embedded NUL, forged lengths, and status codes");
}

static void test_utf8(void)
{
    uint8_t bytes[CLUSTER_END_MAX_BYTES];
    size_t length;
    union message record = cases[3].message, decoded;
    strcpy(record.end.detail, "\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80");
    CHECK(encode_end(&record, bytes, sizeof(bytes), &length) == 0);
    CHECK(decode_end(bytes, length, &decoded) == 0);
    CHECK(strcmp(record.end.detail, decoded.end.detail) == 0);
    const char *invalid[] = {"\x80", "\xc0\xaf", "\xc2", "\xe2\x82", "\xe2\x28\xa1",
                             "\xe0\x80\xaf", "\xed\xa0\x80", "\xf0\x80\x80\xaf",
                             "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xff"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        strcpy(record.end.detail, invalid[i]);
        rejected_record(&cases[3], &record, sizeof(bytes), EINVAL);
        size_t n = strlen(invalid[i]);
        memset(bytes, 0, 6);
        bytes[5] = (uint8_t)n;
        memcpy(bytes + 6, invalid[i], n);
        rejected_payload(&cases[3], bytes, n + 6);
    }
    puts("PASS UTF-8 diagnostics and rejection of malformed/overlong Unicode sequences");
}

struct greeting_state { unsigned responses; bool logged_in; };

static int scheduler_handler(struct connection *connection, const struct frame_header *header,
                             const uint8_t *payload, void *context)
{
    (void)context;
    CHECK(header->type == MSG_CLIENT_LOGIN && header->request_id == 7);
    struct client_login_message login;
    CHECK(message_decode_client_login(payload, header->payload_length, &login) == 0);
    CHECK(strcmp(login.username, "alice") == 0);
    uint8_t bytes[CLUSTER_END_MAX_BYTES];
    size_t length;
    struct welcome_message welcome = {0, login.features, CLUSTER_HEARTBEAT_MS};
    CHECK(message_encode_welcome(&welcome, bytes, sizeof(bytes), &length) == 0);
    struct frame_header reply = {CLUSTER_TCP_MAGIC, 1, MSG_WELCOME, (uint32_t)length, 7, 0, 0};
    CHECK(connection_queue_frame(connection, &reply, bytes) == 0);
    struct end_message end = {.status = STATUS_OK, .detail = "logged in"};
    CHECK(message_encode_end(&end, bytes, sizeof(bytes), &length) == 0);
    reply.type = MSG_END;
    reply.payload_length = (uint32_t)length;
    CHECK(connection_queue_frame(connection, &reply, bytes) == 0);
    return 0;
}

static int client_handler(struct connection *connection, const struct frame_header *header,
                          const uint8_t *payload, void *context)
{
    (void)connection;
    struct greeting_state *state = context;
    CHECK(header->request_id == 7);
    if (state->responses == 0) {
        struct welcome_message welcome;
        CHECK(header->type == MSG_WELCOME);
        CHECK(message_decode_welcome(payload, header->payload_length, &welcome) == 0);
        CHECK(welcome.worker_id == 0 && welcome.features == FEATURE_CORE);
    } else {
        struct end_message end;
        CHECK(state->responses == 1 && header->type == MSG_END);
        CHECK(message_decode_end(payload, header->payload_length, &end) == 0);
        CHECK(end.status == STATUS_OK && strcmp(end.detail, "logged in") == 0);
        state->logged_in = true;
    }
    ++state->responses;
    return 0;
}

static void test_transport_integration(void)
{
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct greeting_state state = {0};
    struct connection *client = connection_create(sockets[0], client_handler, &state);
    struct connection *scheduler = connection_create(sockets[1], scheduler_handler, NULL);
    CHECK(client != NULL && scheduler != NULL);
    uint8_t bytes[CLUSTER_CLIENT_LOGIN_MAX_BYTES];
    size_t length;
    CHECK(message_encode_client_login(&cases[0].message.login, bytes, sizeof(bytes), &length) == 0);
    struct frame_header header = {CLUSTER_TCP_MAGIC, 1, MSG_CLIENT_LOGIN, (uint32_t)length, 7, 0, 0};
    CHECK(connection_queue_frame(client, &header, bytes) == 0);
    for (unsigned i = 0; i < 10 && !state.logged_in; ++i) {
        CHECK(connection_flush(client) >= CONNECTION_AGAIN);
        CHECK(connection_receive(scheduler) >= CONNECTION_AGAIN);
        CHECK(connection_flush(scheduler) >= CONNECTION_AGAIN);
        CHECK(connection_receive(client) >= CONNECTION_AGAIN);
    }
    CHECK(state.logged_in && state.responses == 2);
    connection_destroy(client);
    connection_destroy(scheduler);
    puts("PASS CLIENT_LOGIN/WELCOME/END exchange through shared buffered connections");
}

int main(void)
{
    test_vectors_and_sizes();
    test_features_and_values();
    test_strings_and_status();
    test_utf8();
    test_transport_integration();
    puts("All message tests passed.");
    return EXIT_SUCCESS;
}
