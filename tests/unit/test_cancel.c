// Cancel: a job leaves the queue, only its owner may cancel it, finished jobs
// cannot be cancelled, and the answer and the event say what happened.

#include "fixture.h"
#include "cancel.h"

/* Hand a CANCEL_REQ to the scheduler as its event loop would. */
static void send_cancel(conn_t *client, uint32_t job_id, time_t now)
{
    cancel_req_t rq = {.job_id = htonl(job_id)};
    msg_hdr_t hdr = {.type = MSG_CANCEL_REQ, .req_id = 9, .length = sizeof rq};
    CHECK(handle_cancel(&s, client, &hdr, (const uint8_t *)&rq, now) == 0);
}

/* The reply frame (GENERIC_RESP) waiting on the client's socket. */
static generic_resp_t next_reply(int fd)
{
    msg_hdr_t hdr;
    generic_resp_t r;
    CHECK(recv_msg(fd, &hdr, &r, sizeof r) == 0);
    CHECK(hdr.type == MSG_GENERIC_RESP && hdr.req_id == 9);
    return r;
}

static void test_queued(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *j = add_job(1, 100);

    send_cancel(c, j->id, 5);
    CHECK(j->state == JOB_CANCELLED);
    event_t ev = next_event(fd);
    CHECK(ev.kind == EV_JOB_CANCELLED);
    CHECK(strstr(ev.text, "Job 1 QUEUED -> CANCELLED (requested by lordz).") != NULL);
    CHECK(next_reply(fd).err == ERR_OK);

    add_worker(2, 512); /* a worker that could run it, if it were still queued */
    sched_pass(&s, 6);
    CHECK(j->state == JOB_CANCELLED);
    puts("ok  a QUEUED job is cancelled, the owner is told, it never runs");
}

static void test_waiting(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *j = add_job(1, 100);
    j->state = JOB_WAITING; /* blocked on dependencies */

    send_cancel(c, j->id, 5);
    CHECK(j->state == JOB_CANCELLED);
    CHECK(strstr(next_event(fd).text, "Job 1 WAITING -> CANCELLED") != NULL);
    puts("ok  a WAITING job can be cancelled too");
}

static void test_refusals(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *theirs = add_job(1, 100);
    snprintf(theirs->owner, sizeof theirs->owner, "mdot");
    job_t *done = add_job(1, 100), *failed = add_job(1, 100), *cancelled = add_job(1, 100);
    done->state = JOB_COMPLETED;
    failed->state = JOB_FAILED;
    cancelled->state = JOB_CANCELLED;

    send_cancel(c, 99, 1);
    CHECK(next_reply(fd).err == ERR_NO_SUCH_JOB);

    send_cancel(c, theirs->id, 1);
    CHECK(next_reply(fd).err == ERR_NOT_OWNER);
    CHECK(theirs->state == JOB_QUEUED); /* untouched */

    send_cancel(c, done->id, 1);
    CHECK(next_reply(fd).err == ERR_BAD_STATE);
    send_cancel(c, failed->id, 1);
    CHECK(next_reply(fd).err == ERR_BAD_STATE);
    send_cancel(c, cancelled->id, 1);
    CHECK(next_reply(fd).err == ERR_ALREADY_CANCELLED);
    CHECK(done->state == JOB_COMPLETED && failed->state == JOB_FAILED);

    char b;
    CHECK(recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0); /* no stray events */
    puts("ok  refused: unknown job, someone else's job, finished job, already cancelled");
}

static void test_only_clients_may_cancel(void)
{
    add_worker(1, 100);
    job_t *j = add_job(1, 100);
    cancel_req_t rq = {.job_id = htonl(j->id)};
    msg_hdr_t hdr = {.type = MSG_CANCEL_REQ, .req_id = 9, .length = sizeof rq};
    CHECK(handle_cancel(&s, last_conn(), &hdr, (const uint8_t *)&rq, 1) == -1); /* a worker: closed */
    CHECK(j->state == JOB_QUEUED);
    puts("ok  a connection that is not a logged-in client cannot cancel");
}

static void test_running(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w = add_worker(4, 1024);
    job_t *j = add_job(2, 300);

    sched_pass(&s, 1); /* it starts: 2 cores and 300 MB are now taken */
    CHECK(j->state == JOB_RUNNING && w->cores_free == 2 && w->ram_free_mb == 724 && w->running_jobs == 1);
    msg_hdr_t hdr;
    assign_job_t assigned;
    CHECK(recv_msg(peer, &hdr, &assigned, sizeof assigned) == 0 && hdr.type == MSG_ASSIGN_JOB);

    send_cancel(c, j->id, 5);
    CHECK(j->state == JOB_CANCELLED);

    kill_job_t k;
    CHECK(recv_msg(peer, &hdr, &k, sizeof k) == 0); /* the worker is told to kill it */
    CHECK(hdr.type == MSG_KILL_JOB && ntohl(k.job_id) == j->id && k.reason == KILL_CANCEL);

    CHECK(w->cores_free == 4 && w->ram_free_mb == 1024 && w->running_jobs == 0); /* given back at once */
    CHECK(strstr(next_event(fd).text, "Job 1 RUNNING -> CANCELLED (requested by lordz).") != NULL);
    CHECK(next_reply(fd).err == ERR_OK);
    puts("ok  a RUNNING job: KILL_JOB goes to its worker, resources return at once");

    /* The worker then reports the job dead. That must not give the resources back twice. */
    job_result_t res;
    memset(&res, 0, sizeof res);
    res.job_id = htonl(j->id);
    res.attempt = j->attempt;
    res.outcome = JOB_FAILED;
    res.reason = END_CANCELLED;
    msg_hdr_t rh = {.type = MSG_JOB_RESULT, .req_id = 0, .length = sizeof res};
    CHECK(handle_job_result(&s, w->conn, &rh, (const uint8_t *)&res, 6) == 0);
    CHECK(j->state == JOB_CANCELLED && w->cores_free == 4 && w->ram_free_mb == 1024 && w->running_jobs == 0);
    puts("ok  the worker's confirmation changes nothing");
}

static void test_freed_resources_are_reused(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    add_worker(2, 512);
    job_t *hog = add_job(2, 500), *next = add_job(2, 500);

    sched_pass(&s, 1);
    CHECK(hog->state == JOB_RUNNING && next->state == JOB_QUEUED); /* only one fits */

    send_cancel(c, hog->id, 2); /* handle_cancel runs a pass after cancelling */
    CHECK(next->state == JOB_RUNNING);
    (void)fd;
    puts("ok  cancelling a running job lets the next queued job start");
}

int main(void)
{
    void (*tests[])(void) = {test_queued, test_waiting, test_refusals, test_only_clients_may_cancel,
                             test_running, test_freed_resources_are_reused};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
