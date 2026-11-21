#define _POSIX_C_SOURCE 200809L /* rand_r */

#include "scheduler/workers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static struct resources res(uint32_t cores, uint32_t ram_mb, uint32_t gpu)
{
    struct resources r = {cores, ram_mb, gpu};

    return r;
}

static struct worker *add(struct worker_table *table, uint32_t cores, uint32_t ram_mb,
                          uint32_t gpu)
{
    struct resources capacity = res(cores, ram_mb, gpu);

    return worker_table_add(table, &capacity, FEATURE_CORE, NULL);
}

static void test_table(void)
{
    struct worker_table *table = worker_table_create();
    struct resources zero_cores = res(0, 100, 0), zero_ram = res(1, 0, 0);
    struct worker *a, *b;
    int connection;

    CHECK(worker_table_add(table, &zero_cores, FEATURE_CORE, NULL) == NULL &&
          errno == EINVAL);
    CHECK(worker_table_add(table, &zero_ram, FEATURE_CORE, NULL) == NULL &&
          errno == EINVAL);
    CHECK(worker_table_add(table, NULL, FEATURE_CORE, NULL) == NULL && errno == EINVAL);
    CHECK(worker_table_add(NULL, &zero_ram, FEATURE_CORE, NULL) == NULL);
    CHECK(worker_table_count(table) == 0); /* Rejections consume no ID. */

    a = add(table, 4, 2048, 0); /* GPU may be zero. */
    b = worker_table_add(table, &(struct resources){8, 8192, 2}, FEATURE_CORE, &connection);
    CHECK(a != NULL && b != NULL);
    CHECK(a->id == CLUSTER_FIRST_WORKER_ID && b->id == CLUSTER_FIRST_WORKER_ID + 1);
    CHECK(a->state == WORKER_ALIVE && a->cpu_load == CLUSTER_UNKNOWN_CPU_LOAD);
    CHECK(a->free.cores == 4 && a->free.ram_mb == 2048 && b->free.gpu == 2);
    CHECK(a->pending_jobs == 0 && a->running_jobs == 0);
    CHECK(b->connection == &connection && a->connection == NULL);

    CHECK(worker_table_find(table, 1002) == b);
    CHECK(worker_table_find(table, 1000) == NULL);
    CHECK(worker_table_find(table, 1003) == NULL);
    CHECK(worker_table_find(table, 0) == NULL);
    CHECK(worker_table_find(table, UINT32_MAX) == NULL);
    CHECK(worker_table_find(NULL, 1001) == NULL);
    CHECK(worker_table_at(table, 1) == b && worker_table_at(table, 2) == NULL);
    CHECK(worker_table_at(NULL, 0) == NULL && worker_table_count(NULL) == 0);

    /* A departed worker keeps its record; the next one gets a fresh ID. */
    a->state = WORKER_DEAD;
    CHECK(add(table, 1, 1, 0)->id == 1003);
    CHECK(worker_table_find(table, 1001) == a && worker_table_count(table) == 3);
    worker_table_destroy(table);
    worker_table_destroy(NULL);
}

static void test_features(void)
{
    struct worker_table *table = worker_table_create();
    struct resources capacity = res(1, 1, 0);
    const uint32_t valid[] = {1, 3, 7, 15};
    const uint32_t invalid[] = {0, 2, 4, 5, 6, 8, 9, 11, 13, 14, 16, 31, UINT32_MAX};

    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        struct worker *worker = worker_table_add(table, &capacity, valid[i], NULL);

        CHECK(worker != NULL && worker->features == valid[i]);
    }
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        CHECK(worker_table_add(table, &capacity, invalid[i], NULL) == NULL &&
              errno == EINVAL);
    CHECK(worker_table_count(table) == 4);
    worker_table_destroy(table);
}

static void test_many_workers(void)
{
    struct worker_table *table = worker_table_create();

    /* Lookups just past a full allocation (16, then 32 records) find nothing. */
    for (uint32_t i = 0; i < 32; i++) {
        CHECK(add(table, 1, 1, 0) != NULL);
        CHECK(worker_table_find(table, CLUSTER_FIRST_WORKER_ID + i + 1) == NULL);
        CHECK(worker_table_at(table, i + 1) == NULL);
    }
    worker_table_destroy(table);
    table = worker_table_create();

    /* Growth past the initial allocation keeps IDs dense and ordered. */
    for (uint32_t i = 0; i < 5000; i++) {
        struct worker *worker = add(table, 1 + i % 64, 1 + i, i % 3);

        CHECK(worker != NULL && worker->id == CLUSTER_FIRST_WORKER_ID + i);
        if (worker == NULL)
            break;
    }
    for (size_t i = 0; i < worker_table_count(table); i++) {
        struct worker *worker = worker_table_at(table, i);

        CHECK(worker_table_find(table, worker->id) == worker);
        CHECK(worker->total.ram_mb == 1 + i);
    }
    worker_table_destroy(table);
}

static void test_qualifies(void)
{
    struct worker_table *table = worker_table_create();
    struct worker *worker = add(table, 4, 1000, 1);
    struct resources fit = res(4, 1000, 1), zero = res(0, 0, 0);
    struct resources more_cores = res(5, 1, 0), more_ram = res(1, 1001, 0);
    struct resources more_gpu = res(1, 1, 2), one_core = res(1, 0, 0);

    CHECK(worker_qualifies(worker, &fit) && worker_qualifies(worker, &zero));
    CHECK(!worker_qualifies(worker, &more_cores));
    CHECK(!worker_qualifies(worker, &more_ram));
    CHECK(!worker_qualifies(worker, &more_gpu));
    CHECK(!worker_qualifies(NULL, &fit) && !worker_qualifies(worker, NULL));
    /* Only ALIVE workers take new jobs (brief 4C, Section 9). */
    worker->state = WORKER_SUSPECTED;
    CHECK(!worker_qualifies(worker, &zero));
    worker->state = WORKER_DEAD;
    CHECK(!worker_qualifies(worker, &zero));
    worker->state = WORKER_DRAINING;
    CHECK(!worker_qualifies(worker, &zero));
    worker->state = WORKER_ALIVE;
    CHECK(worker_reserve(worker, &fit) == 0);
    CHECK(!worker_qualifies(worker, &one_core) && worker_qualifies(worker, &zero));
    worker_table_destroy(table);
}

static void test_reservations(void)
{
    struct worker_table *table = worker_table_create();
    struct worker *w = add(table, 4, 1000, 1);
    struct resources all = res(4, 1000, 1), half = res(2, 500, 0), over = res(5, 1, 0);
    struct resources big = res(UINT32_MAX, UINT32_MAX, UINT32_MAX);
    struct resources one_gpu = res(0, 0, 1), one_each = res(1, 1, 1);

    CHECK(worker_reserve(w, &over) == -1 && errno == EBUSY);
    CHECK(w->free.cores == 4 && w->pending_jobs == 0);
    CHECK(worker_reserve(NULL, &half) == -1 && worker_reserve(w, NULL) == -1);
    CHECK(worker_start(w) == -1 && worker_start(NULL) == -1); /* Nothing pending. */
    CHECK(worker_release(w, &half, false) == -1 && errno == EINVAL); /* Nothing held. */
    CHECK(worker_release(NULL, &half, false) == -1 && worker_release(w, NULL, true) == -1);

    CHECK(worker_reserve(w, &half) == 0 && worker_reserve(w, &half) == 0);
    CHECK(w->free.cores == 0 && w->free.ram_mb == 0 && w->free.gpu == 1);
    CHECK(w->pending_jobs == 2);
    CHECK(worker_reserve(w, &half) == -1 && errno == EBUSY); /* Two cannot share. */
    CHECK(w->pending_jobs == 2);
    CHECK(worker_start(w) == 0 && worker_start(w) == 0);
    CHECK(w->pending_jobs == 0 && w->running_jobs == 2);
    CHECK(worker_start(w) == -1 && w->running_jobs == 2);
    /* Resources are held, but no pending job exists to release them from. */
    CHECK(worker_release(w, &half, false) == -1 && w->pending_jobs == 0);
    CHECK(worker_release(w, &all, true) == -1); /* More than was reserved. */
    CHECK(w->free.cores == 0 && w->running_jobs == 2);
    CHECK(worker_release(w, &half, true) == 0 && worker_release(w, &half, true) == 0);
    CHECK(w->free.cores == 4 && w->free.ram_mb == 1000 && w->free.gpu == 1);
    CHECK(w->pending_jobs == 0 && w->running_jobs == 0);
    CHECK(worker_release(w, &half, true) == -1); /* Double release refused. */
    CHECK(w->free.cores == 4);

    /* Each resource is checked on its own: too much RAM or GPU alone fails. */
    CHECK(worker_reserve(w, &half) == 0);
    CHECK(worker_release(w, &(const struct resources){2, 501, 0}, false) == -1);
    CHECK(worker_release(w, &(const struct resources){2, 500, 1}, false) == -1);
    CHECK(worker_release(w, &(const struct resources){3, 500, 0}, false) == -1);
    CHECK(w->free.cores == 2 && w->free.ram_mb == 500 && w->free.gpu == 1);
    CHECK(worker_release(w, &half, false) == 0 && w->free.ram_mb == 1000);

    /* Extreme capacities must not overflow. */
    w = add(table, UINT32_MAX, UINT32_MAX, UINT32_MAX);
    CHECK(worker_reserve(w, &big) == 0 && w->free.cores == 0 && w->free.gpu == 0);
    CHECK(worker_reserve(w, &one_gpu) == -1);
    CHECK(worker_release(w, &big, false) == 0 && w->free.ram_mb == UINT32_MAX);
    CHECK(worker_release(w, &big, false) == -1);
    CHECK(worker_reserve(w, &one_each) == 0);
    CHECK(worker_release(w, &big, false) == -1 && w->pending_jobs == 1);
    worker_table_destroy(table);
}

/* Random reserve/start/release against a simple model of the books. */
static void test_randomized_books(void)
{
    enum { SLOTS = 64 };
    unsigned seed = 2026;

    for (int round = 0; round < 50 && failures == 0; round++) {
        struct worker_table *table = worker_table_create();
        struct worker *w = add(table, 1 + (uint32_t)rand_r(&seed) % 32,
                               1 + (uint32_t)rand_r(&seed) % 8192,
                               (uint32_t)rand_r(&seed) % 4);
        struct resources held[SLOTS];
        int status[SLOTS] = {0}; /* 0 none, 1 pending, 2 running. */

        for (int step = 0; step < 5000 && failures == 0; step++) {
            int slot = rand_r(&seed) % SLOTS;
            struct resources request = res((uint32_t)rand_r(&seed) % 6,
                                           (uint32_t)rand_r(&seed) % 2048,
                                           (uint32_t)rand_r(&seed) % 2);
            uint64_t cores = w->free.cores, ram = w->free.ram_mb, gpu = w->free.gpu;
            uint32_t pending = 0, running = 0;

            if (status[slot] == 0) {
                int fits = request.cores <= w->free.cores &&
                           request.ram_mb <= w->free.ram_mb && request.gpu <= w->free.gpu;

                CHECK((worker_reserve(w, &request) == 0) == fits);
                if (fits) {
                    held[slot] = request;
                    status[slot] = 1;
                }
            } else if (status[slot] == 1 && rand_r(&seed) % 2) {
                CHECK(worker_start(w) == 0);
                status[slot] = 2;
            } else {
                CHECK(worker_release(w, &held[slot], status[slot] == 2) == 0);
                status[slot] = 0;
            }
            cores = w->free.cores;
            ram = w->free.ram_mb;
            gpu = w->free.gpu;
            for (int i = 0; i < SLOTS; i++) {
                if (status[i] == 0)
                    continue;
                cores += held[i].cores;
                ram += held[i].ram_mb;
                gpu += held[i].gpu;
                pending += status[i] == 1;
                running += status[i] == 2;
            }
            CHECK(cores == w->total.cores && ram == w->total.ram_mb &&
                  gpu == w->total.gpu);
            CHECK(pending == w->pending_jobs && running == w->running_jobs);
        }
        worker_table_destroy(table);
    }
}

int main(void)
{
    test_table();
    test_features();
    test_many_workers();
    test_qualifies();
    test_reservations();
    test_randomized_books();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("worker tests passed");
    return EXIT_SUCCESS;
}
