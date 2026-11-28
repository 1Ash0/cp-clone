// State machine tests: every valid transition is accepted, every other
// (from,to) pair is rejected and leaves the state untouched.
// The expected sets are written out here as plain pair lists, independent of
// the table in state.c.

#include "state.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(c)                                \
    do                                          \
    {                                           \
        if (!(c))                               \
        {                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", \
                    __FILE__, __LINE__, #c);    \
            exit(1);                            \
        }                                       \
    } while (0)

typedef struct
{
    int from, to;
} pair_t;

static const pair_t worker_valid[] = {
    {WORKER_ALIVE, WORKER_SUSPECTED},
    {WORKER_SUSPECTED, WORKER_ALIVE},
    {WORKER_SUSPECTED, WORKER_DEAD},
    {WORKER_ALIVE, WORKER_DRAINING},
    {WORKER_DRAINING, WORKER_DEAD},
};

static const pair_t job_valid[] = {
    {JOB_WAITING, JOB_QUEUED},
    {JOB_WAITING, JOB_CANCELLED},
    {JOB_QUEUED, JOB_RUNNING},
    {JOB_QUEUED, JOB_CANCELLED},
    {JOB_RUNNING, JOB_COMPLETED},
    {JOB_RUNNING, JOB_FAILED},
    {JOB_RUNNING, JOB_CANCELLED},
    {JOB_RUNNING, JOB_LOST},
    {JOB_RUNNING, JOB_QUEUED},
    {JOB_LOST, JOB_QUEUED},
    {JOB_LOST, JOB_FAILED_PERMANENT},
};

#define N(a) (sizeof(a) / sizeof((a)[0]))

static int in_list(const pair_t *l, size_t n, int from, int to)
{
    for (size_t i = 0; i < n; i++)
        if (l[i].from == from && l[i].to == to)
            return 1;
    return 0;
}

static void test_worker_matrix(void)
{
    for (int f = WORKER_ALIVE; f <= WORKER_DRAINING; f++)
        for (int t = WORKER_ALIVE; t <= WORKER_DRAINING; t++)
        {
            int want = in_list(worker_valid, N(worker_valid), f, t);
            CHECK(worker_transition_valid(f, t) == want);

            worker_t w;
            worker_init(&w, 1001, 4, 2048, 1, 100);
            w.state = f;
            int rc = worker_set_state(&w, t, 200);
            CHECK((rc == 0) == want);
            CHECK((int)w.state == (want ? t : f));
            CHECK(w.state_since == (want ? 200 : 100));
        }
    /* out-of-range values never validate */
    CHECK(!worker_transition_valid(-1, WORKER_ALIVE));
    CHECK(!worker_transition_valid(WORKER_ALIVE, 99));
    puts("ok  worker transition matrix");
}

static void test_job_matrix(void)
{
    for (int f = JOB_QUEUED; f <= JOB_FAILED_PERMANENT; f++)
        for (int t = JOB_QUEUED; t <= JOB_FAILED_PERMANENT; t++)
        {
            int want = in_list(job_valid, N(job_valid), f, t);
            CHECK(job_transition_valid(f, t) == want);

            job_t j;
            job_init(&j, 7, JOB_QUEUED, 100);
            j.state = f;
            int rc = job_set_state(&j, t, 200);
            CHECK((rc == 0) == want);
            CHECK((int)j.state == (want ? t : f));
        }
    CHECK(!job_transition_valid(-1, JOB_QUEUED));
    CHECK(!job_transition_valid(JOB_QUEUED, 99));
    puts("ok  job transition matrix");
}

static void test_dead_is_terminal(void)
{
    worker_t w;
    worker_init(&w, 1001, 1, 1, 0, 0);
    CHECK(worker_set_state(&w, WORKER_SUSPECTED, 1) == 0);
    CHECK(worker_set_state(&w, WORKER_DEAD, 2) == 0);
    for (int t = WORKER_ALIVE; t <= WORKER_DRAINING; t++)
        CHECK(worker_set_state(&w, t, 3) == -1 && w.state == WORKER_DEAD);
    puts("ok  DEAD is terminal");
}

static void test_init(void)
{
    worker_t w;
    worker_init(&w, 1002, 4, 2048, 1, 50);
    CHECK(w.id == 1002 && w.state == WORKER_ALIVE && w.conn == NULL);
    CHECK(w.cores_free == 4 && w.ram_free_mb == 2048 && w.gpu_free == 1);

    job_t j;
    job_init(&j, 5, JOB_WAITING, 60);
    CHECK(j.state == JOB_WAITING && j.attempt == 0 && j.deps == NULL);
    job_init(&j, 6, JOB_RUNNING, 60); /* only QUEUED / WAITING allowed */
    CHECK(j.state == JOB_QUEUED);
    job_free(&j);
    puts("ok  init");
}

int main(void)
{
    test_worker_matrix();
    test_job_matrix();
    test_dead_is_terminal();
    test_init();
    puts("ALL PASSED");
    return 0;
}
