// Checkpoints: the scheduler keeps the latest one a running job's worker sends,
// ignores stale or foreign ones, and `status` can report it.

#include "fixture.h"
#include "checkpoints.h"

/* Hand a CHECKPOINT_DATA frame to the scheduler as if `from` (a worker connection) sent it. */
static int send_ckpt(conn_t *from, uint32_t job_id, uint32_t number, const char *text, time_t now)
{
    uint8_t buf[sizeof(checkpoint_hdr_t) + 64];
    checkpoint_hdr_t ch = {.job_id = htonl(job_id), .number = htonl(number)};
    size_t n = strlen(text);
    memcpy(buf, &ch, sizeof ch);
    memcpy(buf + sizeof ch, text, n);
    msg_hdr_t hdr = {.type = MSG_CHECKPOINT_DATA, .req_id = 0, .length = (uint32_t)(sizeof ch + n)};
    return handle_checkpoint_data(&s, from, &hdr, buf, now);
}

/* A job that is RUNNING on a fresh worker. */
static job_t *running_job(worker_t **wout)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w->id);
    *wout = w;
    return j;
}

static void test_keeps_latest(void)
{
    worker_t *w;
    job_t *j = running_job(&w);
    CHECK(j->ckpt == NULL);

    CHECK(send_ckpt(w->conn, j->id, 1, "7", 10) == 0);
    CHECK(j->ckpt_number == 1 && j->ckpt_size == 1 && memcmp(j->ckpt, "7", 1) == 0 && j->ckpt_at == 10);

    CHECK(send_ckpt(w->conn, j->id, 2, "12", 14) == 0);
    CHECK(j->ckpt_number == 2 && j->ckpt_size == 2 && memcmp(j->ckpt, "12", 2) == 0);
    CHECK(checkpoint_age(j, 20) == 6);
    puts("ok  the newest checkpoint replaces the older one");
}

static void test_stale_and_foreign_ignored(void)
{
    worker_t *w;
    job_t *j = running_job(&w);
    CHECK(send_ckpt(w->conn, j->id, 5, "50", 10) == 0);

    CHECK(send_ckpt(w->conn, j->id, 4, "40", 11) == 0); /* older number: ignored */
    CHECK(j->ckpt_number == 5 && memcmp(j->ckpt, "50", 2) == 0);

    worker_t *other = add_worker(2, 512); /* a worker that does not run this job */
    CHECK(send_ckpt(other->conn, j->id, 9, "90", 12) == 0);
    CHECK(j->ckpt_number == 5);

    CHECK(send_ckpt(w->conn, 999, 1, "x", 12) == 0); /* unknown job: nothing happens */

    j->state = JOB_QUEUED; /* not running any more */
    CHECK(send_ckpt(w->conn, j->id, 6, "60", 13) == 0);
    CHECK(j->ckpt_number == 5);
    puts("ok  stale, foreign, unknown and not-running checkpoints are ignored");
}

static void test_protocol_errors(void)
{
    int fd = add_client("lordz");
    (void)fd;
    CHECK(send_ckpt(last_conn(), 1, 1, "x", 1) == -1); /* a client may not send checkpoints */

    worker_t *w = add_worker(1, 100);
    msg_hdr_t hdr = {.type = MSG_CHECKPOINT_DATA, .req_id = 0, .length = 2}; /* too short for its header */
    uint8_t two[2] = {0, 0};
    CHECK(handle_checkpoint_data(&s, w->conn, &hdr, two, 1) == -1);
    puts("ok  clients and malformed frames are refused");
}

/* A job that comes back to the queue is assigned again: the new worker gets ASSIGN_JOB
 * (has_checkpoint set) and then the saved checkpoint, nothing in between. */
static void test_pushed_when_the_job_starts_again(void)
{
    worker_t *w;
    job_t *j = running_job(&w);
    CHECK(send_ckpt(w->conn, j->id, 4, "42", 10) == 0);
    msg_hdr_t hdr;
    assign_job_t first;
    CHECK(recv_msg(peer, &hdr, &first, sizeof first) == 0 && hdr.type == MSG_ASSIGN_JOB);
    CHECK(first.has_checkpoint == 0); /* nothing was saved yet on the first run */

    /* the worker dies; the job is retried on another one */
    worker_t *w2 = add_worker(2, 512);
    int peer2 = peer;
    CHECK(job_set_state(j, JOB_QUEUED, 20) == 0);
    w->cores_free = 2;
    w->ram_free_mb = 512;
    w->running_jobs = 0;
    w->state = WORKER_DEAD;
    sched_pass(&s, 21);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w2->id);

    assign_job_t again;
    CHECK(recv_msg(peer2, &hdr, &again, sizeof again) == 0 && hdr.type == MSG_ASSIGN_JOB);
    CHECK(again.has_checkpoint == 1);
    uint8_t buf[sizeof(checkpoint_hdr_t) + 8];
    CHECK(recv_msg(peer2, &hdr, buf, sizeof buf) == 0 && hdr.type == MSG_CHECKPOINT_PUSH);
    CHECK(hdr.length == sizeof(checkpoint_hdr_t) + 2);
    checkpoint_hdr_t ch;
    memcpy(&ch, buf, sizeof ch);
    CHECK(ntohl(ch.job_id) == j->id && ntohl(ch.number) == 4 && memcmp(buf + sizeof ch, "42", 2) == 0);
    puts("ok  a job that starts again is sent its saved checkpoint right after ASSIGN_JOB");
}

int main(void)
{
    void (*tests[])(void) = {test_keeps_latest, test_stale_and_foreign_ignored, test_protocol_errors,
                             test_pushed_when_the_job_starts_again};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
