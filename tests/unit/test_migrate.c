// Migrate: a RUNNING job is stopped on its worker and moves to another one without
// costing an attempt; the old worker is passed over unless nobody else qualifies.

#include "fixture.h"
#include "checkpoints.h"
#include "migrate.h"

static int send_migrate(conn_t *client, uint32_t job_id, time_t now)
{
    migrate_req_t rq = {.job_id = htonl(job_id)};
    msg_hdr_t hdr = {.type = MSG_MIGRATE_REQ, .req_id = 9, .length = sizeof rq};
    return handle_migrate(&s, client, &hdr, (const uint8_t *)&rq, now);
}

static generic_resp_t next_reply(int fd)
{
    msg_hdr_t hdr;
    generic_resp_t r;
    CHECK(recv_msg(fd, &hdr, &r, sizeof r) == 0);
    CHECK(hdr.type == MSG_GENERIC_RESP && hdr.req_id == 9);
    return r;
}

/* What the worker sends when the job it was told to move has stopped. */
static void worker_reports_migrated(worker_t *w, job_t *j, time_t now)
{
    job_result_t res;
    memset(&res, 0, sizeof res);
    res.job_id = htonl(j->id);
    res.attempt = j->attempt;
    res.outcome = JOB_FAILED;
    res.reason = END_MIGRATED;
    msg_hdr_t rh = {.type = MSG_JOB_RESULT, .req_id = 0, .length = sizeof res};
    CHECK(handle_job_result(&s, w->conn, &rh, (const uint8_t *)&res, now) == 0);
}

static void give_checkpoint(worker_t *w, job_t *j, uint32_t number, const char *text, time_t now)
{
    uint8_t buf[sizeof(checkpoint_hdr_t) + 16];
    checkpoint_hdr_t ch = {.job_id = htonl(j->id), .number = htonl(number)};
    size_t n = strlen(text);
    memcpy(buf, &ch, sizeof ch);
    memcpy(buf + sizeof ch, text, n);
    msg_hdr_t hdr = {.type = MSG_CHECKPOINT_DATA, .req_id = 0, .length = (uint32_t)(sizeof ch + n)};
    CHECK(handle_checkpoint_data(&s, w->conn, &hdr, buf, now) == 0);
}

static void test_the_whole_move(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w1 = add_worker(1, 512);
    int peer1 = peer;
    job_t *j = add_job(1, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w1->id);
    msg_hdr_t hdr;
    assign_job_t first;
    CHECK(recv_msg(peer1, &hdr, &first, sizeof first) == 0 && hdr.type == MSG_ASSIGN_JOB);
    give_checkpoint(w1, j, 5, "55", 3);

    worker_t *w2 = add_worker(1, 512); /* somewhere to go */
    int peer2 = peer;

    CHECK(send_migrate(c, j->id, 4) == 0);
    generic_resp_t r = next_reply(fd);
    CHECK(r.err == ERR_OK && ntohl(r.value) == 5);
    CHECK(strstr(r.message, "Migrating Job 1 off Worker 1001. It will resume from checkpoint #5.") != NULL);
    kill_job_t k;
    CHECK(recv_msg(peer1, &hdr, &k, sizeof k) == 0 && hdr.type == MSG_KILL_JOB && k.reason == KILL_MIGRATE);
    CHECK(j->state == JOB_RUNNING && w1->cores_free == 0); /* nothing moves until the worker confirms */
    puts("ok  migrate: the worker is told KILL_MIGRATE, the job stays RUNNING until it confirms");

    worker_reports_migrated(w1, j, 6);
    event_t ev = next_event(fd);
    CHECK(ev.kind == EV_JOB_REQUEUED);
    CHECK(strstr(ev.text, "Job 1 stopped on Worker 1001 and moved back to QUEUED; it resumes from checkpoint #5.") != NULL);
    CHECK(w1->cores_free == 1 && w1->running_jobs == 0); /* the old worker's core is free again */
    puts("ok  the stopped job leaves its worker and goes back to QUEUED");

    /* the pass in handle_job_result already placed it: on the OTHER worker, with its checkpoint */
    CHECK(j->state == JOB_RUNNING && j->worker_id == w2->id);
    assign_job_t again;
    CHECK(recv_msg(peer2, &hdr, &again, sizeof again) == 0 && hdr.type == MSG_ASSIGN_JOB && again.has_checkpoint == 1);
    uint8_t buf[sizeof(checkpoint_hdr_t) + 16];
    CHECK(recv_msg(peer2, &hdr, buf, sizeof buf) == 0 && hdr.type == MSG_CHECKPOINT_PUSH);
    CHECK(j->excluded_worker == 0); /* the avoidance lasted for one placement */
    CHECK(j->charged == 1);         /* only the new run counts: the first one was given back */
    puts("ok  it restarts on the other worker, which is sent the checkpoint first");
}

static void test_back_to_the_same_worker_when_alone(void)
{
    add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w1 = add_worker(1, 512);
    job_t *j = add_job(1, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING);
    CHECK(send_migrate(c, j->id, 2) == 0);
    worker_reports_migrated(w1, j, 3);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w1->id); /* no other worker qualifies */
    puts("ok  with no other worker, the job returns to the one it left");
}

static void test_other_worker_too_small(void)
{
    add_client("lordz");
    conn_t *c = last_conn();
    worker_t *w1 = add_worker(4, 512);
    add_worker(1, 512); /* cannot hold a 2 core job */
    job_t *j = add_job(2, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w1->id);
    CHECK(send_migrate(c, j->id, 2) == 0);
    worker_reports_migrated(w1, j, 3);
    CHECK(j->state == JOB_RUNNING && j->worker_id == w1->id); /* the other one does not qualify */
    puts("ok  a worker that cannot hold the job does not count as somewhere else");
}

static void test_refusals(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *theirs = add_job(1, 100);
    snprintf(theirs->owner, sizeof theirs->owner, "mdot");
    job_t *queued = add_job(1, 100);

    CHECK(send_migrate(c, 99, 1) == 0);
    CHECK(next_reply(fd).err == ERR_NO_SUCH_JOB);
    CHECK(send_migrate(c, theirs->id, 1) == 0);
    CHECK(next_reply(fd).err == ERR_NOT_OWNER);
    CHECK(send_migrate(c, queued->id, 1) == 0);
    generic_resp_t r = next_reply(fd);
    CHECK(r.err == ERR_NOT_RUNNING && strstr(r.message, "QUEUED") != NULL);

    worker_t *w = add_worker(1, 512);
    int wpeer = peer;
    sched_pass(&s, 2);
    CHECK(queued->state == JOB_RUNNING || theirs->state == JOB_RUNNING);
    job_t *running = queued->state == JOB_RUNNING ? queued : theirs;
    snprintf(running->owner, sizeof running->owner, "lordz");
    CHECK(send_migrate(c, running->id, 3) == 0);
    CHECK(next_reply(fd).err == ERR_OK);
    CHECK(send_migrate(c, running->id, 4) == 0); /* a second request while the first is being carried out */
    CHECK(next_reply(fd).err == ERR_BAD_STATE);
    (void)w;
    (void)wpeer;
    add_worker(1, 100);
    CHECK(send_migrate(last_conn(), 1, 5) == -1); /* a worker may not ask */
    puts("ok  refused: unknown job, someone else's, not RUNNING, already migrating, not from a worker");
}

int main(void)
{
    void (*tests[])(void) = {test_the_whole_move, test_back_to_the_same_worker_when_alone,
                             test_other_worker_too_small, test_refusals};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
