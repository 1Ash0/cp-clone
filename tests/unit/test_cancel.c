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

int main(void)
{
    void (*tests[])(void) = {test_queued, test_waiting, test_refusals, test_only_clients_may_cancel};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
