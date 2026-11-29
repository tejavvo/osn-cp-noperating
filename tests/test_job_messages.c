#include "common/messages.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s (errno=%d)\n", \
                __FILE__, __LINE__, #condition, errno); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

/* ---- Independent big-endian builder for expected wire bytes ------------- */

struct bytes {
    uint8_t data[CLUSTER_MAX_PAYLOAD_BYTES + 16];
    size_t length;
};

static void b_u8(struct bytes *b, uint8_t v) { b->data[b->length++] = v; }
static void b_u16(struct bytes *b, uint16_t v) { b_u8(b, (uint8_t)(v >> 8)); b_u8(b, (uint8_t)v); }
static void b_u32(struct bytes *b, uint32_t v) { b_u16(b, (uint16_t)(v >> 16)); b_u16(b, (uint16_t)v); }
static void b_u64(struct bytes *b, uint64_t v) { b_u32(b, (uint32_t)(v >> 32)); b_u32(b, (uint32_t)v); }
static void b_raw(struct bytes *b, const void *p, size_t n) { memcpy(b->data + b->length, p, n); b->length += n; }
static void b_str(struct bytes *b, const char *s) { b_u32(b, (uint32_t)strlen(s)); b_raw(b, s, strlen(s)); }

/* Default Milestone 1 spec "ls", 2 cores, 256 MB, 0 GPU, 30 s, priority 2. */
static void b_spec(struct bytes *b, const char *command)
{
    b_str(b, command);
    b_u32(b, 2); b_u32(b, 256); b_u32(b, 0);
    b_u32(b, 30);
    b_u8(b, 2);
    b_u8(b, 0);
    b_u32(b, 0); b_u32(b, 0); b_u32(b, 0);
}

static struct job_spec spec_ls(void)
{
    struct job_spec spec = {0};
    strcpy(spec.command, "ls");
    spec.resources = (struct resources){2, 256, 0};
    spec.time_sec = 30;
    spec.priority = 2;
    return spec;
}

static const struct telemetry NO_TELEMETRY = {
    CLUSTER_UNKNOWN_MEASUREMENT, CLUSTER_UNKNOWN_MEASUREMENT,
    CLUSTER_UNKNOWN_MEASUREMENT, CLUSTER_UNKNOWN_MEASUREMENT
};

/* ---- Type-erased codec driver ------------------------------------------- */

union record {
    struct job_spec spec;
    struct submit_reply_message submit_reply;
    struct node_item_message node;
    struct status_reply_message status;
    struct logs_message logs;
    struct output_chunk_message chunk;
    struct event_message event;
    struct job_prepare_message prepare;
    struct file_begin_message file_begin;
    struct file_chunk_message file_chunk;
    struct file_end_message file_end;
    struct job_finished_message finished;
    struct end_message rejected;
};

typedef int (*encoder)(const union record *, uint8_t *, size_t, size_t *);
typedef int (*decoder)(const uint8_t *, size_t, union record *);

#define ADAPTER(name, field) \
static int enc_##name(const union record *r, uint8_t *o, size_t c, size_t *l) \
{ return message_encode_##name(r == NULL ? NULL : &r->field, o, c, l); } \
static int dec_##name(const uint8_t *p, size_t l, union record *r) \
{ return message_decode_##name(p, l, r == NULL ? NULL : &r->field); }

ADAPTER(submit, spec)
ADAPTER(submit_reply, submit_reply)
ADAPTER(node_item, node)
ADAPTER(status_reply, status)
ADAPTER(logs, logs)
ADAPTER(log_data, chunk)
ADAPTER(event, event)
ADAPTER(job_prepare, prepare)
ADAPTER(file_begin, file_begin)
ADAPTER(file_chunk, file_chunk)
ADAPTER(file_end, file_end)
ADAPTER(job_output, chunk)
ADAPTER(job_finished, finished)
ADAPTER(job_rejected, rejected)

struct codec {
    const char *name;
    encoder encode;
    decoder decode;
};

static const struct codec SUBMIT = {"SUBMIT", enc_submit, dec_submit};
static const struct codec SUBMIT_REPLY = {"SUBMIT_REPLY", enc_submit_reply, dec_submit_reply};
static const struct codec NODE_ITEM = {"NODE_ITEM", enc_node_item, dec_node_item};
static const struct codec STATUS_REPLY = {"STATUS_REPLY", enc_status_reply, dec_status_reply};
static const struct codec LOGS = {"LOGS", enc_logs, dec_logs};
static const struct codec LOG_DATA = {"LOG_DATA", enc_log_data, dec_log_data};
static const struct codec EVENT = {"EVENT", enc_event, dec_event};
static const struct codec JOB_PREPARE = {"JOB_PREPARE", enc_job_prepare, dec_job_prepare};
static const struct codec FILE_BEGIN = {"FILE_BEGIN", enc_file_begin, dec_file_begin};
static const struct codec FILE_CHUNK = {"FILE_CHUNK", enc_file_chunk, dec_file_chunk};
static const struct codec FILE_END = {"FILE_END", enc_file_end, dec_file_end};
static const struct codec JOB_OUTPUT = {"JOB_OUTPUT", enc_job_output, dec_job_output};
static const struct codec JOB_FINISHED = {"JOB_FINISHED", enc_job_finished, dec_job_finished};
static const struct codec JOB_REJECTED = {"JOB_REJECTED", enc_job_rejected, dec_job_rejected};

static uint8_t out[CLUSTER_MAX_PAYLOAD_BYTES + 16];
static uint8_t scratch[CLUSTER_MAX_PAYLOAD_BYTES + 16];

/* Decoding must fail with EPROTO and leave the record untouched. */
static void reject_payload(const struct codec *codec, const uint8_t *payload, size_t length)
{
    static union record decoded, before;
    memset(&decoded, 0x5a, sizeof(decoded));
    memcpy(&before, &decoded, sizeof(before));
    errno = 0;
    int result = codec->decode(payload, length, &decoded);
    if (!(result == -1 && errno == EPROTO)) {
        fprintf(stderr, "%s accepted a malformed payload of %zu bytes\n", codec->name, length);
    }
    CHECK(result == -1 && errno == EPROTO);
    CHECK(memcmp(&decoded, &before, sizeof(decoded)) == 0);
}

/* Encoding must fail with `error` and leave output and length untouched. */
static void reject_record(const struct codec *codec, const union record *record,
                          size_t capacity, int error)
{
    memset(out, 0xa5, sizeof(out));
    size_t length = SIZE_MAX;
    errno = 0;
    CHECK(codec->encode(record, out, capacity, &length) == -1);
    if (errno != error) fprintf(stderr, "%s: expected errno %d, got %d\n", codec->name, error, errno);
    CHECK(errno == error);
    CHECK(length == SIZE_MAX);
    size_t span = capacity < sizeof(out) ? capacity : sizeof(out);
    for (size_t i = 0; i < span; ++i) CHECK(out[i] == 0xa5);
}

/* Mutate one byte of an otherwise valid payload; decoding must fail. */
static void reject_byte(const struct codec *codec, const struct bytes *valid,
                        size_t offset, uint8_t value)
{
    memcpy(scratch, valid->data, valid->length);
    scratch[offset] = value;
    reject_payload(codec, scratch, valid->length);
}

/* Exact bytes, exact capacity, round trip, every (or sampled) truncation,
 * one trailing byte, every short capacity, and NULL arguments.
 */
static void check_codec(const struct codec *codec, const union record *record,
                        const struct bytes *expected)
{
    size_t length = 0;
    memset(out, 0xa5, sizeof(out));
    CHECK(codec->encode(record, out, expected->length, &length) == 0);
    CHECK(length == expected->length);
    if (memcmp(out, expected->data, length) != 0) {
        fprintf(stderr, "%s: encoded bytes differ from the protocol layout\n", codec->name);
    }
    CHECK(memcmp(out, expected->data, length) == 0);
    CHECK(out[length] == 0xa5);

    static union record decoded;
    memset(&decoded, 0, sizeof(decoded));
    CHECK(codec->decode(expected->data, expected->length, &decoded) == 0);
    CHECK(codec->encode(&decoded, out, sizeof(out), &length) == 0);
    CHECK(length == expected->length && memcmp(out, expected->data, length) == 0);

    size_t step = expected->length <= 8192 ? 1 : 97;
    for (size_t cut = 0; cut < expected->length; cut += step) {
        reject_payload(codec, expected->data, cut);
    }
    reject_payload(codec, expected->data, expected->length - 1);
    memcpy(scratch, expected->data, expected->length);
    scratch[expected->length] = 0;
    reject_payload(codec, scratch, expected->length + 1);
    reject_payload(codec, NULL, 0);

    for (size_t capacity = 0; capacity < expected->length; capacity += step) {
        reject_record(codec, record, capacity, EMSGSIZE);
    }
    reject_record(codec, record, expected->length - 1, EMSGSIZE);

    CHECK(codec->encode(NULL, out, sizeof(out), &length) == -1 && errno == EINVAL);
    CHECK(codec->encode(record, NULL, sizeof(out), &length) == -1 && errno == EINVAL);
    CHECK(codec->encode(record, out, sizeof(out), NULL) == -1 && errno == EINVAL);
    CHECK(codec->decode(NULL, expected->length, &decoded) == -1 && errno == EINVAL);
    CHECK(codec->decode(expected->data, expected->length, NULL) == -1 && errno == EINVAL);
}

static void accept_record(const struct codec *codec, const union record *record)
{
    size_t length;
    static union record decoded;
    CHECK(codec->encode(record, out, sizeof(out), &length) == 0);
    CHECK(codec->decode(out, length, &decoded) == 0);
}

/* ---- Tests --------------------------------------------------------------- */

static void test_empty_payloads(void)
{
    uint8_t byte = 0;
    CHECK(message_decode_empty(NULL, 0) == 0);
    CHECK(message_decode_empty(&byte, 0) == 0);
    CHECK(message_decode_empty(&byte, 1) == -1 && errno == EPROTO);
    puts("PASS empty NODES/STATUS/JOB_READY/JOB_START/JOB_STARTED payloads");
}

static void test_submit(void)
{
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    r.spec = spec_ls();
    b.length = 0;
    b_spec(&b, "ls");
    CHECK(b.length == 36);
    check_codec(&SUBMIT, &r, &b);

    /* Field offsets: command 0..5, cores 6, ram 10, gpu 14, time 18,
     * priority 22, preemptible 23, group 24, every 28, dependencies 32.
     */
    reject_byte(&SUBMIT, &b, 9, 0);          /* cores = 0 */
    reject_byte(&SUBMIT, &b, 12, 0);         /* ram 256 -> 0 */
    reject_byte(&SUBMIT, &b, 21, 0);         /* time = 0 */
    reject_byte(&SUBMIT, &b, 22, 0);         /* priority 0 */
    reject_byte(&SUBMIT, &b, 22, 4);         /* priority 4 */
    reject_byte(&SUBMIT, &b, 23, 1);         /* preemptible not yet supported */
    reject_byte(&SUBMIT, &b, 23, 2);         /* bool must be 0 or 1 */
    reject_byte(&SUBMIT, &b, 27, 1);         /* group */
    reject_byte(&SUBMIT, &b, 31, 1);         /* every_sec */
    reject_byte(&SUBMIT, &b, 35, 1);         /* dependency list */
    reject_byte(&SUBMIT, &b, 4, 0);          /* embedded NUL in command */
    reject_byte(&SUBMIT, &b, 4, 0xff);       /* invalid UTF-8 */
    reject_byte(&SUBMIT, &b, 3, 3);          /* forged command length */

    union record bad = r;
    bad.spec.command[0] = '\0';
    reject_record(&SUBMIT, &bad, sizeof(out), EINVAL);
    bad = r; bad.spec.priority = 0;
    reject_record(&SUBMIT, &bad, sizeof(out), EINVAL);
    bad = r; bad.spec.time_sec = 0;
    reject_record(&SUBMIT, &bad, sizeof(out), EINVAL);
    bad = r; bad.spec.dependency_count = 1;
    reject_record(&SUBMIT, &bad, sizeof(out), EINVAL);
    bad = r; bad.spec.preemptible = true;
    reject_record(&SUBMIT, &bad, sizeof(out), EINVAL);

    /* Longest command is exactly the protocol limit; GPU may be nonzero. */
    static union record big;
    big = r;
    memset(big.spec.command, 'x', CLUSTER_MAX_COMMAND_BYTES);
    big.spec.command[CLUSTER_MAX_COMMAND_BYTES] = '\0';
    big.spec.resources.gpu = 4;
    accept_record(&SUBMIT, &big);
    size_t length;
    CHECK(message_encode_submit(&big.spec, out, sizeof(out), &length) == 0);
    CHECK(length == CLUSTER_SUBMIT_MAX_BYTES);
    out[3] = 0x01; out[2] = 0x10; /* claim 4097 command bytes */
    reject_payload(&SUBMIT, out, length);
    puts("PASS SUBMIT layout, JobSpec bounds, and later-milestone fields rejected");
}

static void test_submit_reply_and_logs(void)
{
    static union record r;
    static struct bytes b;
    r.submit_reply = (struct submit_reply_message){ENTITY_JOB, 7, JOB_QUEUED};
    b.length = 0;
    b_u8(&b, 1); b_u32(&b, 7); b_u8(&b, 1);
    check_codec(&SUBMIT_REPLY, &r, &b);
    r.submit_reply.state = JOB_WAITING;
    accept_record(&SUBMIT_REPLY, &r);
    r.submit_reply = (struct submit_reply_message){ENTITY_CRON, 3, 0};
    accept_record(&SUBMIT_REPLY, &r);
    reject_byte(&SUBMIT_REPLY, &b, 0, 0);    /* unknown entity */
    reject_byte(&SUBMIT_REPLY, &b, 0, 3);
    reject_byte(&SUBMIT_REPLY, &b, 4, 0);    /* entity id 0 */
    reject_byte(&SUBMIT_REPLY, &b, 5, JOB_RUNNING);
    reject_byte(&SUBMIT_REPLY, &b, 5, 0);
    r.submit_reply = (struct submit_reply_message){ENTITY_CRON, 3, JOB_QUEUED};
    reject_record(&SUBMIT_REPLY, &r, sizeof(out), EINVAL);

    r.logs.follow = true;
    b.length = 0;
    b_u8(&b, 1);
    check_codec(&LOGS, &r, &b);
    r.logs.follow = false;
    accept_record(&LOGS, &r);
    reject_byte(&LOGS, &b, 0, 2);
    puts("PASS SUBMIT_REPLY entity/state rules and LOGS follow flag");
}

static void test_node_item(void)
{
    static union record r;
    static struct bytes b;
    r.node = (struct node_item_message){
        .worker_id = 1001, .state = WORKER_ALIVE, .total = {4, 2048, 1},
        .free_cores = 2, .free_ram_mb = 1024, .free_gpu = 1,
        .running_jobs = 1, .reserved_jobs = 0, .cpu_load = 2550
    };
    b.length = 0;
    b_u32(&b, 1001); b_u8(&b, 1);
    b_u32(&b, 4); b_u32(&b, 2048); b_u32(&b, 1);
    b_u32(&b, 2); b_u32(&b, 1024); b_u32(&b, 1);
    b_u32(&b, 1); b_u32(&b, 0); b_u32(&b, 2550);
    CHECK(b.length == CLUSTER_NODE_ITEM_BYTES);
    check_codec(&NODE_ITEM, &r, &b);

    union record ok = r;
    ok.node.cpu_load = CLUSTER_UNKNOWN_CPU_LOAD;
    accept_record(&NODE_ITEM, &ok);
    ok.node.cpu_load = 10000;
    accept_record(&NODE_ITEM, &ok);

    reject_byte(&NODE_ITEM, &b, 2, 0);       /* worker id 1001 -> 233 */
    reject_byte(&NODE_ITEM, &b, 4, 0);       /* state 0 */
    reject_byte(&NODE_ITEM, &b, 4, 5);
    reject_byte(&NODE_ITEM, &b, 20, 9);      /* free cores 9 > 4 */
    reject_byte(&NODE_ITEM, &b, 28, 2);      /* free gpu 2 > 1 */
    union record bad = r;
    bad.node.free_ram_mb = 4096;
    reject_record(&NODE_ITEM, &bad, sizeof(out), EINVAL);
    bad = r; bad.node.cpu_load = 10001;
    reject_record(&NODE_ITEM, &bad, sizeof(out), EINVAL);
    bad = r; bad.node.total.cores = 0; bad.node.free_cores = 0;
    reject_record(&NODE_ITEM, &bad, sizeof(out), EINVAL);
    puts("PASS NODE_ITEM layout, free <= total, and CPU load bounds");
}

static void test_status_reply(void)
{
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    strcpy(r.status.owner, "alice");
    r.status.state = JOB_COMPLETED;
    r.status.worker_id = 1002;
    r.status.attempt = 1;
    r.status.priority = 2;
    r.status.effective_priority = 1;
    r.status.spec = spec_ls();
    r.status.telemetry = (struct telemetry){0, 4096, CLUSTER_UNKNOWN_MEASUREMENT, 1500};
    r.status.checkpoint_age_ms = CLUSTER_UNKNOWN_MEASUREMENT;
    strcpy(r.status.detail, "exited 0");
    b.length = 0;
    b_str(&b, "alice"); b_u8(&b, 3); b_u32(&b, 1002); b_u32(&b, 1);
    b_u8(&b, 2); b_u8(&b, 1);
    b_spec(&b, "ls");
    b_u64(&b, 0); b_u64(&b, 4096); b_u64(&b, UINT64_MAX); b_u64(&b, 1500);
    b_u64(&b, 0); b_u32(&b, 0); b_u64(&b, UINT64_MAX);
    b_str(&b, "exited 0");
    check_codec(&STATUS_REPLY, &r, &b);

    reject_byte(&STATUS_REPLY, &b, 4, '!');  /* invalid username */
    reject_byte(&STATUS_REPLY, &b, 9, 0);    /* job state 0 */
    reject_byte(&STATUS_REPLY, &b, 9, 9);
    reject_byte(&STATUS_REPLY, &b, 12, 0);   /* worker id 1002 -> 234 */
    reject_byte(&STATUS_REPLY, &b, 19, 3);   /* effective 3 > priority 2 */
    reject_byte(&STATUS_REPLY, &b, 18, 4);   /* priority 4 */

    union record ok = r;
    ok.status.worker_id = 0;
    ok.status.state = JOB_QUEUED;
    ok.status.detail[0] = '\0';
    accept_record(&STATUS_REPLY, &ok);
    union record bad = r;
    bad.status.owner[0] = '\0';
    reject_record(&STATUS_REPLY, &bad, sizeof(out), EINVAL);
    bad = r; bad.status.worker_id = 1000;
    reject_record(&STATUS_REPLY, &bad, sizeof(out), EINVAL);
    bad = r; bad.status.spec.time_sec = 0;
    reject_record(&STATUS_REPLY, &bad, sizeof(out), EINVAL);
    bad = r; strcpy(bad.status.detail, "\xc0\xaf");
    reject_record(&STATUS_REPLY, &bad, sizeof(out), EINVAL);

    /* Largest STATUS_REPLY still fits one frame and matches the constant. */
    static union record big;
    big = r;
    memset(big.status.owner, 'u', CLUSTER_MAX_USERNAME_BYTES);
    big.status.owner[CLUSTER_MAX_USERNAME_BYTES] = '\0';
    memset(big.status.spec.command, 'c', CLUSTER_MAX_COMMAND_BYTES);
    big.status.spec.command[CLUSTER_MAX_COMMAND_BYTES] = '\0';
    memset(big.status.detail, 'd', CLUSTER_MAX_DIAGNOSTIC_BYTES);
    big.status.detail[CLUSTER_MAX_DIAGNOSTIC_BYTES] = '\0';
    size_t length;
    CHECK(message_encode_status_reply(&big.status, out, sizeof(out), &length) == 0);
    CHECK(length == CLUSTER_STATUS_REPLY_MAX_BYTES);
    puts("PASS STATUS_REPLY layout, owner/state/priority rules, and maximum size");
}

static void test_event(void)
{
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    r.event.event_kind = EVENT_JOB_STATE;
    r.event.worker_id = 1001;
    r.event.old_state = JOB_QUEUED;
    r.event.new_state = JOB_RUNNING;
    strcpy(r.event.detail, "started");
    b.length = 0;
    b_u8(&b, 1); b_u32(&b, 1001); b_u8(&b, 1); b_u8(&b, 2); b_u32(&b, 0); b_str(&b, "started");
    check_codec(&EVENT, &r, &b);

    union record ok;
    memset(&ok, 0, sizeof(ok));
    ok.event = (struct event_message){EVENT_JOB_STATE, 0, 0, JOB_QUEUED, 0, ""};
    accept_record(&EVENT, &ok);
    ok.event = (struct event_message){EVENT_WORKER_STATE, 1003, 0, WORKER_ALIVE, 0, ""};
    accept_record(&EVENT, &ok);
    ok.event = (struct event_message){EVENT_CRON_INJECTED, 0, 0, 0, 5, "cron"};
    accept_record(&EVENT, &ok);

    reject_byte(&EVENT, &b, 0, 0);           /* event kind */
    reject_byte(&EVENT, &b, 0, 4);
    reject_byte(&EVENT, &b, 6, 0);           /* new state 0 */
    reject_byte(&EVENT, &b, 6, 9);
    reject_byte(&EVENT, &b, 5, 9);           /* old state out of range */
    reject_byte(&EVENT, &b, 10, 1);          /* template on a job event */
    union record bad = ok;
    bad.event.template_id = 0;               /* cron without template */
    reject_record(&EVENT, &bad, sizeof(out), EINVAL);
    bad.event = (struct event_message){EVENT_WORKER_STATE, 0, 0, WORKER_DEAD, 0, ""};
    reject_record(&EVENT, &bad, sizeof(out), EINVAL);
    bad.event = (struct event_message){EVENT_WORKER_STATE, 1001, 0, JOB_LOST, 0, ""};
    reject_record(&EVENT, &bad, sizeof(out), EINVAL);
    puts("PASS EVENT layout and per-kind state, worker, and template rules");
}

static void test_job_prepare(void)
{
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    strcpy(r.prepare.owner, "bob");
    r.prepare.attempt = 1;
    r.prepare.spec = spec_ls();
    r.prepare.execution_mode = EXECUTION_PATH;
    strcpy(r.prepare.executable_name, "ls");
    b.length = 0;
    b_str(&b, "bob"); b_u32(&b, 1); b_spec(&b, "ls");
    b_u8(&b, 1); b_str(&b, "ls"); b_str(&b, ""); b_u64(&b, 0);
    check_codec(&JOB_PREPARE, &r, &b);

    const char *hash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    static union record t;
    t = r;
    strcpy(t.prepare.spec.command, "./build/hello");
    t.prepare.execution_mode = EXECUTION_TRANSFER;
    strcpy(t.prepare.executable_name, "hello");
    accept_record(&JOB_PREPARE, &t);
    strcpy(t.prepare.sha256, hash);
    accept_record(&JOB_PREPARE, &t);
    b.length = 0;
    b_str(&b, "bob"); b_u32(&b, 1); b_spec(&b, "./build/hello");
    b_u8(&b, 2); b_str(&b, "hello"); b_str(&b, hash); b_u64(&b, 0);
    check_codec(&JOB_PREPARE, &t, &b);
    t.prepare.execution_mode = EXECUTION_CACHED;
    accept_record(&JOB_PREPARE, &t);

    static union record bad;
    bad = r; bad.prepare.attempt = 0;
    reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    bad = r; strcpy(bad.prepare.executable_name, "cat");   /* PATH name != command */
    reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    bad = r; strcpy(bad.prepare.sha256, hash);              /* PATH with a hash */
    reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    bad = r; bad.prepare.execution_mode = 4;
    reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    bad = t; bad.prepare.sha256[0] = '\0';                  /* CACHED needs a hash */
    reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    const char *unsafe[] = {"", "a/b", "a\\b", "..", "x..y", "../etc"};
    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        bad = t; bad.prepare.execution_mode = EXECUTION_TRANSFER;
        strcpy(bad.prepare.executable_name, unsafe[i]);
        reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    }
    const char *bad_hashes[] = {
        "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef",
        "0123456789abcdef",
        "g123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
    };
    for (size_t i = 0; i < sizeof(bad_hashes) / sizeof(bad_hashes[0]); ++i) {
        bad = t; bad.prepare.execution_mode = EXECUTION_TRANSFER;
        strcpy(bad.prepare.sha256, bad_hashes[i]);
        reject_record(&JOB_PREPARE, &bad, sizeof(out), EINVAL);
    }

    /* Wire-level: TRANSFER name "../x" must be refused by the worker's decoder. */
    b.length = 0;
    b_str(&b, "bob"); b_u32(&b, 1); b_spec(&b, "./x");
    b_u8(&b, 2); b_str(&b, "../x"); b_str(&b, ""); b_u64(&b, 0);
    reject_payload(&JOB_PREPARE, b.data, b.length);

    static union record big;
    big = t;
    memset(big.prepare.owner, 'o', CLUSTER_MAX_USERNAME_BYTES);
    big.prepare.owner[CLUSTER_MAX_USERNAME_BYTES] = '\0';
    memset(big.prepare.spec.command, 'c', CLUSTER_MAX_COMMAND_BYTES);
    big.prepare.spec.command[CLUSTER_MAX_COMMAND_BYTES] = '\0';
    memset(big.prepare.executable_name, 'e', CLUSTER_MAX_COMMAND_BYTES);
    big.prepare.executable_name[CLUSTER_MAX_COMMAND_BYTES] = '\0';
    size_t length;
    CHECK(message_encode_job_prepare(&big.prepare, out, sizeof(out), &length) == 0);
    CHECK(length == CLUSTER_JOB_PREPARE_MAX_BYTES);
    puts("PASS JOB_PREPARE modes, PATH name match, safe basenames, and SHA-256 format");
}

static uint8_t chunk_data[CLUSTER_MAX_CHUNK_BYTES + 1];

static void fill_chunk_data(void)
{
    for (size_t i = 0; i < sizeof(chunk_data); ++i) chunk_data[i] = (uint8_t)(i * 7u);
    chunk_data[1] = 0; /* bytes may contain NUL and invalid UTF-8 */
    chunk_data[2] = 0xff;
}

static void test_log_data(void)
{
    const uint8_t *data = chunk_data;
    static union record r;
    static struct bytes b;
    fill_chunk_data();
    r.chunk = (struct output_chunk_message){.offset = 5, .data = data, .data_length = 4};
    b.length = 0;
    b_u64(&b, 5); b_u32(&b, 4); b_raw(&b, data, 4);
    check_codec(&LOG_DATA, &r, &b);

    /* Decoded data borrows the payload buffer rather than copying it. */
    struct output_chunk_message decoded;
    CHECK(message_decode_log_data(b.data, b.length, &decoded) == 0);
    CHECK(decoded.data == b.data + 12 && decoded.data_length == 4 && decoded.offset == 5);

    r.chunk.data_length = CLUSTER_MAX_CHUNK_BYTES;
    b.length = 0;
    b_u64(&b, 5); b_u32(&b, CLUSTER_MAX_CHUNK_BYTES); b_raw(&b, data, CLUSTER_MAX_CHUNK_BYTES);
    CHECK(b.length == CLUSTER_LOG_DATA_MAX_BYTES);
    check_codec(&LOG_DATA, &r, &b);

    union record bad = r;
    bad.chunk.data_length = CLUSTER_MAX_CHUNK_BYTES + 1;
    reject_record(&LOG_DATA, &bad, sizeof(out), EINVAL);
    bad.chunk.data_length = 0;
    reject_record(&LOG_DATA, &bad, sizeof(out), EINVAL);
    bad = r; bad.chunk.data = NULL;
    reject_record(&LOG_DATA, &bad, sizeof(out), EINVAL);
    bad = r; bad.chunk.offset = UINT64_MAX;
    reject_record(&LOG_DATA, &bad, sizeof(out), EINVAL);
    b.length = 0;
    b_u64(&b, 0); b_u32(&b, CLUSTER_MAX_CHUNK_BYTES + 1); b_raw(&b, data, CLUSTER_MAX_CHUNK_BYTES + 1);
    reject_payload(&LOG_DATA, b.data, b.length);
    b.length = 0;
    b_u64(&b, 0); b_u32(&b, 0);
    reject_payload(&LOG_DATA, b.data, b.length);
    b.length = 0;
    b_u64(&b, UINT64_MAX - 1); b_u32(&b, 2); b_raw(&b, data, 2);
    reject_payload(&LOG_DATA, b.data, b.length);
    puts("PASS LOG_DATA binary data, borrowing, size and offset limits");
}

static void test_worker_chunks(void)
{
    const uint8_t *data = chunk_data;
    static union record r;
    static struct bytes b;
    fill_chunk_data();
    r.chunk = (struct output_chunk_message){.offset = 5, .data = data, .data_length = 4};
    b.length = 0;
    b_u64(&b, 5); b_u32(&b, 4); b_raw(&b, data, 4);
    check_codec(&JOB_OUTPUT, &r, &b);
    struct output_chunk_message decoded;
    CHECK(message_decode_job_output(b.data, b.length, &decoded) == 0);
    CHECK(decoded.data == b.data + 12);

    r.chunk.data_length = CLUSTER_MAX_CHUNK_BYTES;
    b.length = 0;
    b_u64(&b, 5); b_u32(&b, CLUSTER_MAX_CHUNK_BYTES); b_raw(&b, data, CLUSTER_MAX_CHUNK_BYTES);
    CHECK(b.length == CLUSTER_JOB_OUTPUT_MAX_BYTES);
    check_codec(&JOB_OUTPUT, &r, &b);
    union record bad = r;
    bad.chunk.data_length = CLUSTER_MAX_CHUNK_BYTES + 1;
    reject_record(&JOB_OUTPUT, &bad, sizeof(out), EINVAL);
    bad.chunk.data_length = 0;
    reject_record(&JOB_OUTPUT, &bad, sizeof(out), EINVAL);
    b.length = 0;
    b_u64(&b, 0); b_u32(&b, CLUSTER_MAX_CHUNK_BYTES + 1); b_raw(&b, data, CLUSTER_MAX_CHUNK_BYTES + 1);
    reject_payload(&JOB_OUTPUT, b.data, b.length);

    r.file_chunk = (struct file_chunk_message){FILE_EXECUTABLE, 60000, data, 3};
    b.length = 0;
    b_u8(&b, 1); b_u64(&b, 60000); b_u32(&b, 3); b_raw(&b, data, 3);
    check_codec(&FILE_CHUNK, &r, &b);
    reject_byte(&FILE_CHUNK, &b, 0, 0);
    reject_byte(&FILE_CHUNK, &b, 0, 3);
    struct file_chunk_message file_decoded;
    CHECK(message_decode_file_chunk(b.data, b.length, &file_decoded) == 0);
    CHECK(file_decoded.data == b.data + 13);
    bad = r; bad.file_chunk.offset = UINT64_MAX;
    reject_record(&FILE_CHUNK, &bad, sizeof(out), EINVAL);
    puts("PASS JOB_OUTPUT/FILE_CHUNK binary data, borrowing, size and offset limits");
}

static void test_file_begin_end(void)
{
    const char *hash = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    r.file_begin.kind = FILE_EXECUTABLE;
    r.file_begin.size = UINT64_C(5000000000);
    strcpy(r.file_begin.sha256, hash);
    b.length = 0;
    b_u8(&b, 1); b_u64(&b, UINT64_C(5000000000)); b_str(&b, hash);
    CHECK(b.length == CLUSTER_FILE_BEGIN_MAX_BYTES);
    check_codec(&FILE_BEGIN, &r, &b);

    union record ok = r;
    ok.file_begin.sha256[0] = '\0';
    ok.file_begin.size = 0;
    accept_record(&FILE_BEGIN, &ok);
    ok.file_begin.kind = FILE_CHECKPOINT;
    ok.file_begin.size = CLUSTER_MAX_CHECKPOINT_BYTES;
    accept_record(&FILE_BEGIN, &ok);
    union record bad = ok;
    bad.file_begin.size = CLUSTER_MAX_CHECKPOINT_BYTES + 1;
    reject_record(&FILE_BEGIN, &bad, sizeof(out), EINVAL);
    reject_byte(&FILE_BEGIN, &b, 0, 0);
    reject_byte(&FILE_BEGIN, &b, 0, 3);
    reject_byte(&FILE_BEGIN, &b, 13, 'F');   /* uppercase hex */
    reject_byte(&FILE_BEGIN, &b, 12, 63);    /* hash length 63 */

    r.file_end.kind = FILE_CHECKPOINT;
    b.length = 0;
    b_u8(&b, 2);
    check_codec(&FILE_END, &r, &b);
    reject_byte(&FILE_END, &b, 0, 0);
    puts("PASS FILE_BEGIN/FILE_END kinds, large sizes, checkpoint limit, and hashes");
}

static void test_job_finished_and_rejected(void)
{
    static union record r;
    static struct bytes b;
    memset(&r, 0, sizeof(r));
    r.finished.reason = FINISH_EXITED;
    r.finished.exit_code = 127;
    r.finished.telemetry = NO_TELEMETRY;
    strcpy(r.finished.detail, "command not found");
    b.length = 0;
    b_u8(&b, 1); b_u32(&b, 127); b_u32(&b, 0);
    b_u64(&b, UINT64_MAX); b_u64(&b, UINT64_MAX); b_u64(&b, UINT64_MAX); b_u64(&b, UINT64_MAX);
    b_str(&b, "command not found");
    check_codec(&JOB_FINISHED, &r, &b);

    union record ok = r;
    ok.finished.reason = FINISH_SIGNALLED; ok.finished.exit_code = 0; ok.finished.signal_number = 9;
    accept_record(&JOB_FINISHED, &ok);
    ok.finished.reason = FINISH_TIMEOUT; ok.finished.signal_number = 9;
    accept_record(&JOB_FINISHED, &ok);
    ok.finished.reason = FINISH_START_ERROR; ok.finished.exit_code = 127; ok.finished.signal_number = 0;
    accept_record(&JOB_FINISHED, &ok);

    reject_byte(&JOB_FINISHED, &b, 0, 0);
    reject_byte(&JOB_FINISHED, &b, 0, 9);
    reject_byte(&JOB_FINISHED, &b, 3, 1);    /* exit code 0x17f > 255 */
    reject_byte(&JOB_FINISHED, &b, 8, 9);    /* exited with a signal */
    union record bad = ok;
    bad.finished.reason = FINISH_SIGNALLED; bad.finished.signal_number = 0;
    reject_record(&JOB_FINISHED, &bad, sizeof(out), EINVAL);

    r.rejected.status = STATUS_IO_ERROR;
    strcpy(r.rejected.detail, "disk full");
    b.length = 0;
    b_u16(&b, 6); b_str(&b, "disk full");
    check_codec(&JOB_REJECTED, &r, &b);
    reject_byte(&JOB_REJECTED, &b, 1, 0);    /* OK is not a rejection */
    reject_byte(&JOB_REJECTED, &b, 1, 9);
    bad = r; bad.rejected.status = STATUS_OK;
    reject_record(&JOB_REJECTED, &bad, sizeof(out), EINVAL);
    puts("PASS JOB_FINISHED reason/exit/signal rules and JOB_REJECTED non-OK status");
}

/* Every string one byte over its limit, inside an otherwise valid payload.
 * Without the decoder's length guard these overflow into the next field of
 * the same struct, which AddressSanitizer cannot see.
 */
static void test_string_limits(void)
{
    static char text[CLUSTER_MAX_COMMAND_BYTES + 2];
    static struct bytes b;

    for (int over = 0; over <= 1; ++over) {
        size_t command = CLUSTER_MAX_COMMAND_BYTES + (size_t)over;
        size_t owner = CLUSTER_MAX_USERNAME_BYTES + (size_t)over;
        size_t detail = CLUSTER_MAX_DIAGNOSTIC_BYTES + (size_t)over;
        static union record decoded;

        memset(text, 'c', command); text[command] = '\0';
        b.length = 0; b_spec(&b, text);
        if (over) reject_payload(&SUBMIT, b.data, b.length);
        else CHECK(dec_submit(b.data, b.length, &decoded) == 0);

        memset(text, 'u', owner); text[owner] = '\0';
        b.length = 0;
        b_str(&b, text); b_u8(&b, 3); b_u32(&b, 0); b_u32(&b, 1); b_u8(&b, 2); b_u8(&b, 2);
        b_spec(&b, "ls");
        for (int i = 0; i < 4; ++i) b_u64(&b, 0);
        b_u64(&b, 0); b_u32(&b, 0); b_u64(&b, UINT64_MAX); b_str(&b, "");
        if (over) reject_payload(&STATUS_REPLY, b.data, b.length);
        else CHECK(dec_status_reply(b.data, b.length, &decoded) == 0);

        memset(text, 'd', detail); text[detail] = '\0';
        b.length = 0;
        b_u8(&b, 1); b_u32(&b, 0); b_u8(&b, 0); b_u8(&b, 1); b_u32(&b, 0); b_str(&b, text);
        if (over) reject_payload(&EVENT, b.data, b.length);
        else CHECK(dec_event(b.data, b.length, &decoded) == 0);
    }
    puts("PASS every client/scheduler string at its limit accepted and one byte over rejected");
}

static void test_worker_string_limits(void)
{
    static char text[CLUSTER_MAX_COMMAND_BYTES + 2];
    static struct bytes b;
    const char *hash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    for (int over = 0; over <= 1; ++over) {
        size_t command = CLUSTER_MAX_COMMAND_BYTES + (size_t)over;
        size_t detail = CLUSTER_MAX_DIAGNOSTIC_BYTES + (size_t)over;
        size_t sha = CLUSTER_SHA256_HEX_BYTES + (size_t)over;
        static union record decoded;

        memset(text, 'd', detail); text[detail] = '\0';
        b.length = 0;
        b_u8(&b, 1); b_u32(&b, 0); b_u32(&b, 0);
        for (int i = 0; i < 4; ++i) b_u64(&b, 0);
        b_str(&b, text);
        if (over) reject_payload(&JOB_FINISHED, b.data, b.length);
        else CHECK(dec_job_finished(b.data, b.length, &decoded) == 0);

        b.length = 0; b_u16(&b, 6); b_str(&b, text);
        if (over) reject_payload(&JOB_REJECTED, b.data, b.length);
        else CHECK(dec_job_rejected(b.data, b.length, &decoded) == 0);

        memset(text, 'e', command); text[command] = '\0';
        b.length = 0;
        b_str(&b, "bob"); b_u32(&b, 1); b_spec(&b, "./x");
        b_u8(&b, 2); b_str(&b, text); b_str(&b, ""); b_u64(&b, 0);
        if (over) reject_payload(&JOB_PREPARE, b.data, b.length);
        else CHECK(dec_job_prepare(b.data, b.length, &decoded) == 0);

        memcpy(text, hash, CLUSTER_SHA256_HEX_BYTES);
        text[CLUSTER_SHA256_HEX_BYTES] = 'a'; text[sha] = '\0';
        b.length = 0; b_u8(&b, 1); b_u64(&b, 10); b_str(&b, text);
        if (over) reject_payload(&FILE_BEGIN, b.data, b.length);
        else CHECK(dec_file_begin(b.data, b.length, &decoded) == 0);
    }
    puts("PASS every worker string at its limit accepted and one byte over rejected");
}

int main(void)
{
    test_empty_payloads();
    test_submit();
    test_submit_reply_and_logs();
    test_node_item();
    test_status_reply();
    test_event();
    test_log_data();
    test_string_limits();
    test_job_prepare();
    test_worker_chunks();
    test_file_begin_end();
    test_job_finished_and_rejected();
    test_worker_string_limits();
    puts("All job message tests passed.");
    return EXIT_SUCCESS;
}
