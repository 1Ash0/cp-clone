// Job output on the scheduler: pieces from the worker land in the job's ring
// buffer (the newest 64 KB), and only the right worker's current attempt counts.

#include "fixture.h"
#include "health.h"

/* A JOB_OUTPUT frame from worker w for `j`, as the event loop would hand it over. */
static int send_output(worker_t *w, const job_t *j, uint8_t attempt, const char *text, time_t now)
{
    uint8_t buf[sizeof(output_hdr_t) + 70000];
    size_t n = strlen(text);
    output_hdr_t oh = {.job_id = htonl(j->id), .attempt = attempt};
    memcpy(buf, &oh, sizeof oh);
    memcpy(buf + sizeof oh, text, n);
    msg_hdr_t hdr = {.type = MSG_JOB_OUTPUT, .req_id = 0, .length = (uint32_t)(sizeof oh + n)};
    return handle_job_output(&s, w->conn, &hdr, buf, now);
}

/* What the job's ring buffer holds. */
static const char *kept(const job_t *j)
{
    static char buf[70000];
    size_t n = ring_read(&j->log, buf, sizeof buf - 1);
    buf[n] = '\0';
    return buf;
}

static void make_running(job_t *j, worker_t *w, uint8_t attempt)
{
    CHECK(job_set_state(j, JOB_RUNNING, 0) == 0);
    j->worker_id = w->id;
    j->attempt = attempt;
}

static void test_output_is_kept(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);

    CHECK(send_output(w, j, 1, "hello ", 1) == 0);
    CHECK(send_output(w, j, 1, "world\n", 2) == 0);
    CHECK(strcmp(kept(j), "hello world\n") == 0);
    puts("ok  pieces of output are kept, in order");
}

static void test_wrong_senders_are_ignored(void)
{
    worker_t *w1 = add_worker(2, 512), *w2 = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w1, 2);

    CHECK(send_output(w1, j, 1, "from an older attempt", 1) == 0);
    CHECK(send_output(w2, j, 2, "from a worker that does not have the job", 1) == 0);
    CHECK(strcmp(kept(j), "") == 0);

    job_t ghost = {.id = 999}; /* a job the scheduler never heard of */
    CHECK(send_output(w1, &ghost, 1, "who?", 1) == 0);

    CHECK(send_output(w1, j, 2, "the real thing", 1) == 0);
    CHECK(strcmp(kept(j), "the real thing") == 0);
    puts("ok  output from an old attempt, another worker or an unknown job is ignored");
}

static void test_only_workers_send_output(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    add_client("lordz");
    output_hdr_t oh = {.job_id = htonl(j->id), .attempt = 1};
    msg_hdr_t hdr = {.type = MSG_JOB_OUTPUT, .length = sizeof oh};
    CHECK(handle_job_output(&s, last_conn(), &hdr, (const uint8_t *)&oh, 1) == -1);
    puts("ok  a client cannot inject output");
}

static void test_new_attempt_starts_a_new_log(void)
{
    worker_t *w1 = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && j->attempt == 1);
    CHECK(send_output(w1, j, 1, "attempt one output", 2) == 0);
    CHECK(strcmp(kept(j), "attempt one output") == 0);

    sched_worker_lost(&s, w1, "test", 3); /* the job goes back to QUEUED */
    add_worker(2, 512);
    sched_pass(&s, 3);
    CHECK(j->state == JOB_RUNNING && j->attempt == 2);
    CHECK(strcmp(kept(j), "") == 0);
    puts("ok  every attempt starts with an empty log");
}

static void test_only_the_newest_64k(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);

    char chunk[1001];
    memset(chunk, 'a', 1000);
    chunk[1000] = '\0';
    for (int i = 0; i < 100; i++) /* 100 KB in all */
        CHECK(send_output(w, j, 1, chunk, 1) == 0);
    CHECK(send_output(w, j, 1, "THE END", 1) == 0);

    CHECK(j->log.len == LOG_BUFFER_BYTES);
    const char *tail = kept(j);
    CHECK(strcmp(tail + LOG_BUFFER_BYTES - 7, "THE END") == 0);
    CHECK(j->log.dropped > 0);
    puts("ok  only the newest 64 KB of a long output is kept");
}

int main(void)
{
    void (*tests[])(void) = {test_output_is_kept, test_wrong_senders_are_ignored,
                             test_only_workers_send_output, test_new_attempt_starts_a_new_log,
                             test_only_the_newest_64k};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
