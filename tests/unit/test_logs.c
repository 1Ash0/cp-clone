// Job output on the scheduler: pieces from the worker land in the job's ring
// buffer (the newest 64 KB), and only the right worker's current attempt counts.

#include "fixture.h"
#include "cancel.h"
#include "health.h"
#include "logs.h"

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
    j->charged = attempt;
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

/* ---- `logs <job_id>` ---- */

/* Ask for a job's logs as a client would (`logs <id>`, or `logs <id> -f`). */
static void ask_logs_mode(conn_t *client, uint32_t job_id, uint8_t follow)
{
    logs_req_t rq = {.job_id = htonl(job_id), .follow = follow};
    msg_hdr_t hdr = {.type = MSG_LOGS_REQ, .req_id = 11, .length = sizeof rq};
    CHECK(handle_logs_req(&s, client, &hdr, (const uint8_t *)&rq, 1) == 0);
}

static void ask_logs(conn_t *client, uint32_t job_id) { ask_logs_mode(client, job_id, 0); }
static void ask_follow(conn_t *client, uint32_t job_id) { ask_logs_mode(client, job_id, 1); }

/* The next frame must be LOG_DATA with exactly this text. */
static void expect_text(int fd, const char *text)
{
    msg_hdr_t hdr;
    uint8_t buf[OUTPUT_CHUNK_SIZE + 64];
    CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
    CHECK(hdr.type == MSG_LOG_DATA && hdr.req_id == 11);
    CHECK(hdr.length == sizeof(log_data_hdr_t) + strlen(text));
    CHECK(memcmp(buf + sizeof(log_data_hdr_t), text, strlen(text)) == 0);
}

/* The next frame must be LOG_END with this error code. */
static void expect_end(int fd, err_code_t err)
{
    msg_hdr_t hdr;
    log_end_t e;
    CHECK(recv_msg(fd, &hdr, &e, sizeof e) == 0);
    CHECK(hdr.type == MSG_LOG_END && hdr.req_id == 11 && e.err == err);
}

static int nothing_waiting(int fd)
{
    char b;
    return recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0;
}

/* The worker reports the job over, as handle_job_result sees it. */
static void job_ends(worker_t *w, const job_t *j, uint8_t outcome)
{
    job_result_t res;
    memset(&res, 0, sizeof res);
    res.job_id = htonl(j->id);
    res.attempt = j->attempt;
    res.outcome = outcome;
    msg_hdr_t hdr = {.type = MSG_JOB_RESULT, .length = sizeof res};
    CHECK(handle_job_result(&s, w->conn, &hdr, (const uint8_t *)&res, 9) == 0);
}

/* Read the reply: all LOG_DATA text into `text`, up to the LOG_END. Returns the
 * LOG_END's error code; *frames counts the data frames, *biggest the largest one. */
static int read_logs(int fd, char *text, size_t cap, int *frames, size_t *biggest)
{
    size_t used = 0;
    *frames = 0;
    *biggest = 0;
    for (;;)
    {
        msg_hdr_t hdr;
        uint8_t buf[OUTPUT_CHUNK_SIZE + 64];
        CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
        CHECK(hdr.req_id == 11); /* every frame answers the request */
        if (hdr.type == MSG_LOG_END)
        {
            log_end_t e;
            memcpy(&e, buf, sizeof e);
            text[used] = '\0';
            return e.err;
        }
        CHECK(hdr.type == MSG_LOG_DATA && hdr.length > sizeof(log_data_hdr_t));
        size_t n = hdr.length - sizeof(log_data_hdr_t);
        CHECK(used + n < cap);
        memcpy(text + used, buf + sizeof(log_data_hdr_t), n);
        used += n;
        (*frames)++;
        if (n > *biggest)
            *biggest = n;
    }
}

static void test_logs_shows_the_output(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    CHECK(send_output(w, j, 1, "line one\n", 1) == 0);
    CHECK(send_output(w, j, 1, "line two\n", 1) == 0);

    ask_logs(c, j->id);
    char text[100000];
    int frames;
    size_t biggest;
    CHECK(read_logs(fd, text, sizeof text, &frames, &biggest) == ERR_OK);
    CHECK(strcmp(text, "line one\nline two\n") == 0 && frames == 1);
    puts("ok  logs: what the job wrote so far, then LOG_END");
}

static void test_logs_edge_cases(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *quiet = add_job(1, 100);
    char text[100000];
    int frames;
    size_t biggest;

    ask_logs(c, quiet->id); /* a job that has written nothing */
    CHECK(read_logs(fd, text, sizeof text, &frames, &biggest) == ERR_OK && frames == 0);

    ask_logs(c, 4242); /* a job that does not exist */
    CHECK(read_logs(fd, text, sizeof text, &frames, &biggest) == ERR_NO_SUCH_JOB && frames == 0);
    puts("ok  logs: silent job gives just LOG_END, unknown job says NO_SUCH_JOB");
}

static void test_logs_big_output(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);

    char chunk[1001];
    memset(chunk, 'x', 1000);
    chunk[1000] = '\0';
    for (int i = 0; i < 100; i++) /* 100 KB: more than is kept */
        CHECK(send_output(w, j, 1, chunk, 1) == 0);

    ask_logs(c, j->id);
    static char text[100000];
    int frames;
    size_t biggest;
    CHECK(read_logs(fd, text, sizeof text, &frames, &biggest) == ERR_OK);
    CHECK(strncmp(text, "[... earlier output is no longer kept ...]\n", 10) == 0); /* it says so */
    CHECK(strlen(text) > LOG_BUFFER_BYTES);                                            /* note + 64 KB */
    CHECK(frames >= 5 && biggest <= OUTPUT_CHUNK_SIZE);                                /* in pieces */
    puts("ok  logs: long output is sent in pieces, with a note that the start is gone");
}

/* ---- `logs <job_id> -f` ---- */

static void test_follow_streams_until_the_end(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    CHECK(send_output(w, j, 1, "first\n", 1) == 0);

    ask_follow(c, j->id);
    expect_text(fd, "first\n"); /* what is already there... */
    CHECK(nothing_waiting(fd) && s.nfollows == 1); /* ...and no LOG_END: the job is still going */

    CHECK(send_output(w, j, 1, "second\n", 2) == 0);
    expect_text(fd, "second\n"); /* new output is forwarded at once */
    CHECK(send_output(w, j, 1, "third\n", 3) == 0);
    expect_text(fd, "third\n");

    job_ends(w, j, JOB_COMPLETED);
    CHECK(next_event(fd).kind == EV_JOB_COMPLETED); /* the owner's event... */
    expect_end(fd, ERR_OK);                         /* ...then the follow ends */
    CHECK(s.nfollows == 0);
    puts("ok  follow: existing output, then new output as it arrives, then LOG_END");
}

static void test_follow_several_clients(void)
{
    int a = add_client("lordz");
    conn_t *ca = last_conn();
    int b = add_client("mdot");
    conn_t *cb = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);

    ask_follow(ca, j->id);
    ask_follow(cb, j->id);
    CHECK(s.nfollows == 2);
    CHECK(send_output(w, j, 1, "hi\n", 1) == 0);
    expect_text(a, "hi\n");
    expect_text(b, "hi\n");
    puts("ok  follow: every follower gets the output");
}

static void test_follow_stop_and_disconnect(void)
{
    int a = add_client("lordz");
    conn_t *ca = last_conn();
    int b = add_client("mdot");
    conn_t *cb = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    ask_follow(ca, j->id);
    ask_follow(cb, j->id);

    logs_stop_t st = {.job_id = htonl(j->id)}; /* lordz presses Ctrl+C */
    msg_hdr_t hdr = {.type = MSG_LOGS_STOP, .length = sizeof st};
    CHECK(handle_logs_stop(&s, ca, &hdr, (const uint8_t *)&st, 1) == 0);
    CHECK(s.nfollows == 1);

    logs_drop_conn(&s, cb); /* mdot's connection goes away */
    CHECK(s.nfollows == 0);

    CHECK(send_output(w, j, 1, "late\n", 2) == 0);
    CHECK(nothing_waiting(a) && nothing_waiting(b));
    puts("ok  follow: stopping and disconnecting both end the subscription");
}

static void test_follow_ends_however_the_job_ends(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(2, 512);

    job_t *failed = add_job(1, 100);
    make_running(failed, w, 1);
    ask_follow(c, failed->id);
    job_ends(w, failed, JOB_FAILED);
    CHECK(next_event(fd).kind == EV_JOB_FAILED); /* the owner's event, then the end of the follow */
    expect_end(fd, ERR_OK);

    job_t *cancelled = add_job(1, 100);
    make_running(cancelled, w, 1);
    ask_follow(c, cancelled->id);
    job_cancel(&s, cancelled, "lordz", 5);
    CHECK(next_event(fd).kind == EV_JOB_CANCELLED); /* the owner's event, then the end of the follow */
    expect_end(fd, ERR_OK);

    job_t *given_up = add_job(1, 100);
    make_running(given_up, w, MAX_ATTEMPTS);
    ask_follow(c, given_up->id);
    sched_worker_lost(&s, w, "test", 6); /* last attempt, worker died: FAILED_PERMANENT */
    CHECK(next_event(fd).kind == EV_WORKER_DEAD);
    CHECK(next_event(fd).kind == EV_JOB_FAILED_PERMANENT);
    expect_end(fd, ERR_OK);
    CHECK(s.nfollows == 0);
    puts("ok  follow: ends when the job fails, is cancelled, or is given up on");
}

static void test_follow_finished_and_unknown(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(2, 512);
    job_t *done = add_job(1, 100);
    make_running(done, w, 1);
    CHECK(send_output(w, done, 1, "all of it\n", 1) == 0);
    job_ends(w, done, JOB_COMPLETED);

    CHECK(next_event(fd).kind == EV_JOB_COMPLETED); /* from job_ends above */
    ask_follow(c, done->id); /* nothing to follow: the output, then the end, no subscription */
    expect_text(fd, "all of it\n");
    expect_end(fd, ERR_OK);
    CHECK(s.nfollows == 0);

    ask_follow(c, 777);
    expect_end(fd, ERR_NO_SUCH_JOB);
    CHECK(s.nfollows == 0);
    puts("ok  follow: a finished job gets its output and an immediate end, an unknown one an error");
}

int main(void)
{
    void (*tests[])(void) = {test_follow_streams_until_the_end, test_follow_several_clients,
                             test_follow_stop_and_disconnect, test_follow_ends_however_the_job_ends,
                             test_follow_finished_and_unknown, test_logs_shows_the_output, test_logs_edge_cases, test_logs_big_output,
                             test_output_is_kept, test_wrong_senders_are_ignored,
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
