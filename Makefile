CC = cc
CPPFLAGS += -Iinclude
CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -O2

PROGRAMS = scheduler worker client
COMMON_OBJECTS = build/common/cli.o build/common/protocol.o build/common/connection.o \
                 build/common/messages.o
SCHEDULER_OBJECTS = build/scheduler/jobs.o build/scheduler/queue.o build/scheduler/workers.o \
                    build/scheduler/scheduling.o
SERVER_OBJECTS = build/scheduler/session.o build/scheduler/server.o
WORKER_OBJECTS = build/worker/runner.o build/worker/limits.o

OBJECTS = $(COMMON_OBJECTS) $(SCHEDULER_OBJECTS) $(SERVER_OBJECTS) $(WORKER_OBJECTS) $(foreach program,$(PROGRAMS),build/$(program)/main.o)
TEST_BINARY = build/tests/test_transport
TEST_OBJECT = build/tests/test_transport.o
QUEUE_TEST_BINARY = build/tests/test_queue
QUEUE_TEST_OBJECT = build/tests/test_queue.o
WORKERS_TEST_BINARY = build/tests/test_workers
WORKERS_TEST_OBJECT = build/tests/test_workers.o
SCHEDULING_TEST_BINARY = build/tests/test_scheduling
SCHEDULING_TEST_OBJECT = build/tests/test_scheduling.o
SESSION_TEST_BINARY = build/tests/test_session
SESSION_TEST_OBJECT = build/tests/test_session.o
SERVER_TEST_BINARY = build/tests/test_server
SERVER_TEST_OBJECT = build/tests/test_server.o
MESSAGES_TEST_BINARY = build/tests/test_messages
MESSAGES_TEST_OBJECT = build/tests/test_messages.o
JOB_MESSAGES_TEST_BINARY = build/tests/test_job_messages
JOB_MESSAGES_TEST_OBJECT = build/tests/test_job_messages.o

.PHONY: all clean test
all: $(PROGRAMS)

$(PROGRAMS): %: build/%/main.o $(COMMON_OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

worker: $(WORKER_OBJECTS)

scheduler: $(SCHEDULER_OBJECTS) $(SERVER_OBJECTS)
scheduler: LDLIBS += -pthread

build/%.o: src/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(TEST_OBJECT): tests/test_transport.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(TEST_BINARY): $(TEST_OBJECT) build/common/protocol.o build/common/connection.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(MESSAGES_TEST_OBJECT): tests/test_messages.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(MESSAGES_TEST_BINARY): $(MESSAGES_TEST_OBJECT) build/common/messages.o build/common/protocol.o \
                         build/common/connection.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(JOB_MESSAGES_TEST_OBJECT): tests/test_job_messages.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(JOB_MESSAGES_TEST_BINARY): $(JOB_MESSAGES_TEST_OBJECT) build/common/messages.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(QUEUE_TEST_OBJECT): tests/test_queue.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(QUEUE_TEST_BINARY): $(QUEUE_TEST_OBJECT) $(SCHEDULER_OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(WORKERS_TEST_OBJECT): tests/test_workers.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(WORKERS_TEST_BINARY): $(WORKERS_TEST_OBJECT) $(SCHEDULER_OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(SCHEDULING_TEST_OBJECT): tests/test_scheduling.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(SCHEDULING_TEST_BINARY): $(SCHEDULING_TEST_OBJECT) $(SCHEDULER_OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(SESSION_TEST_OBJECT): tests/test_session.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(SESSION_TEST_BINARY): $(SESSION_TEST_OBJECT) build/scheduler/session.o build/common/protocol.o \
                        build/common/connection.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -pthread -o $@

$(SERVER_TEST_OBJECT): tests/test_server.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(SERVER_TEST_BINARY): $(SERVER_TEST_OBJECT) $(SERVER_OBJECTS) $(SCHEDULER_OBJECTS) \
                       $(COMMON_OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -pthread -o $@

test: $(TEST_BINARY) $(QUEUE_TEST_BINARY) $(WORKERS_TEST_BINARY) $(SCHEDULING_TEST_BINARY) \
      $(SESSION_TEST_BINARY) $(MESSAGES_TEST_BINARY) $(JOB_MESSAGES_TEST_BINARY) \
      $(SERVER_TEST_BINARY)
	./$(TEST_BINARY)
	./$(QUEUE_TEST_BINARY)
	./$(WORKERS_TEST_BINARY)
	./$(SCHEDULING_TEST_BINARY)
	./$(SESSION_TEST_BINARY)
	./$(MESSAGES_TEST_BINARY)
	./$(JOB_MESSAGES_TEST_BINARY)
	./$(SERVER_TEST_BINARY)

clean:
	rm -rf build $(PROGRAMS)

-include $(OBJECTS:.o=.d) $(TEST_OBJECT:.o=.d) $(QUEUE_TEST_OBJECT:.o=.d) \
         $(WORKERS_TEST_OBJECT:.o=.d) $(SCHEDULING_TEST_OBJECT:.o=.d) \
         $(SESSION_TEST_OBJECT:.o=.d) $(MESSAGES_TEST_OBJECT:.o=.d) \
         $(JOB_MESSAGES_TEST_OBJECT:.o=.d) $(SERVER_TEST_OBJECT:.o=.d)
