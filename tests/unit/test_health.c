// Worker health: the heartbeat ladder (ALIVE -> SUSPECTED -> DEAD and back),
// the acknowledgement, and what the owners of the worker's jobs are told.
// Time is passed in, so the test just says "it is now 6 s".

#include "fixture.h"
#include "health.h"

/* Next event frame the scheduler sent to this client socket. */
static event_t next_event(int fd)
{
    msg_hdr_t hdr;
    event_t ev;
    CHECK(recv_msg(fd, &hdr, &ev, sizeof ev) == 0);
    CHECK(hdr.type == MSG_EVENT && hdr.length == sizeof ev);
    return ev;
}

/* Deliver a heartbeat from worker w as the scheduler's event loop would. */
static int heartbeat(worker_t *w, time_t now, uint8_t load)
{
    heartbeat_t hb = {.cpu_load_pct = load, .running_jobs = 0, .n_jobs = 0};
    msg_hdr_t hdr = {.type = MSG_HEARTBEAT, .req_id = 7, .length = sizeof hb};
    return handle_heartbeat(&s, w->conn, &hdr, (const uint8_t *)&hb, now);
}

static void make_running(job_t *j, worker_t *w, uint8_t attempt)
{
    CHECK(job_set_state(j, JOB_RUNNING, 0) == 0);
    j->worker_id = w->id;
    j->attempt = attempt;
}

static void test_ladder(void)
{
    worker_t *w = add_worker(2, 512); /* last heartbeat: t = 0 */

    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_ALIVE); /* 2 s is just the normal gap between beats: no miss yet */

    sched_check_workers(&s, 3);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 1);
    sched_check_workers(&s, 5);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 2); /* still waiting */
    sched_check_workers(&s, 6);
    CHECK(w->state == WORKER_SUSPECTED);

    sched_check_workers(&s, 7);
    CHECK(w->state == WORKER_DEAD);
    CHECK(w->conn == NULL); /* its connection was handed back for closing */
    puts("ok  silence: SUSPECTED after one missed beat, DEAD after three");
}

static void test_heartbeat_revives(void)
{
    worker_t *w = add_worker(2, 512);
    sched_check_workers(&s, 3);
    CHECK(w->state == WORKER_SUSPECTED);

    CHECK(heartbeat(w, 4, 37) == 0);
    CHECK(w->state == WORKER_ALIVE);
    CHECK(w->last_heartbeat == 4 && w->missed_heartbeats == 0 && w->cpu_load_pct == 37);

    msg_hdr_t hdr;
    CHECK(recv_msg(peer, &hdr, NULL, 0) == 0); /* the acknowledgement, empty */
    CHECK(hdr.type == MSG_HEARTBEAT_ACK && hdr.length == 0 && hdr.req_id == 7);

    sched_check_workers(&s, 5); /* the clock restarted at the heartbeat */
    CHECK(w->state == WORKER_ALIVE);
    puts("ok  a heartbeat revives a SUSPECTED worker and is acknowledged");
}

static void test_suspected_gets_no_jobs(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    sched_check_workers(&s, 3);
    CHECK(w->state == WORKER_SUSPECTED);

    sched_pass(&s, 3);
    CHECK(j->state == JOB_QUEUED);
    puts("ok  only ALIVE workers get new jobs");
}

static void test_owners_are_warned(void)
{
    int lordz = add_client("lordz");
    int mdot = add_client("mdot");
    worker_t *w = add_worker(4, 1024);
    job_t *a = add_job(1, 100), *b = add_job(1, 100);
    make_running(a, w, 1);
    make_running(b, w, 1); /* two jobs, one owner: one warning, not two */

    sched_check_workers(&s, 3);
    event_t ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_SUSPECTED);
    CHECK(strstr(ev.text, "WARNING: Worker 1001 SUSPECTED (missed heartbeat).") != NULL);

    sched_check_workers(&s, 7);
    ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_DEAD && strstr(ev.text, "Worker 1001 DEAD") != NULL);

    /* The two jobs are then rescued: one "moved back to QUEUED" notice each. */
    CHECK(next_event(lordz).kind == EV_JOB_REQUEUED);
    CHECK(next_event(lordz).kind == EV_JOB_REQUEUED);

    char c;
    CHECK(recv(lordz, &c, 1, MSG_PEEK | MSG_DONTWAIT) < 0); /* nothing more for lordz */
    CHECK(recv(mdot, &c, 1, MSG_PEEK | MSG_DONTWAIT) < 0);  /* and mdot owns nothing there */
    puts("ok  each owner is warned once, others are not bothered");
}

static void test_rescue_and_retry(void)
{
    int lordz = add_client("lordz");
    worker_t *w1 = add_worker(2, 512);
    worker_t *w2 = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w1, 1);

    CHECK(heartbeat(w2, 6, 0) == 0); /* w2 keeps talking, w1 has been silent since 0 */
    sched_check_workers(&s, 7);
    CHECK(w1->state == WORKER_DEAD && w2->state == WORKER_ALIVE);

    CHECK(j->state == JOB_QUEUED && j->attempt == 1 && j->worker_id == 0);
    event_t ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_DEAD);
    ev = next_event(lordz);
    CHECK(ev.kind == EV_JOB_REQUEUED);
    CHECK(strstr(ev.text, "Job 1 (attempt 1) moved back to QUEUED.") != NULL);

    sched_pass(&s, 7); /* the rescued job goes to the surviving worker */
    CHECK(j->state == JOB_RUNNING && j->worker_id == w2->id && j->attempt == 2);
    puts("ok  jobs of a dead worker go back to QUEUED and run elsewhere (attempt 2)");
}

static void test_retry_limit(void)
{
    int lordz = add_client("lordz");
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, MAX_ATTEMPTS); /* last attempt */

    sched_worker_lost(&s, w, "test", 1);
    CHECK(j->state == JOB_FAILED_PERMANENT);
    CHECK(j->reason[0] != '\0');

    event_t ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_DEAD);
    ev = next_event(lordz);
    CHECK(ev.kind == EV_JOB_FAILED_PERMANENT && strstr(ev.text, "FAILED_PERMANENT after 3 attempts") != NULL);

    add_worker(2, 512);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_FAILED_PERMANENT); /* never tried again */
    puts("ok  after MAX_ATTEMPTS the job is FAILED_PERMANENT, not retried");
}

static void test_only_its_running_jobs(void)
{
    worker_t *w1 = add_worker(4, 1024);
    worker_t *w2 = add_worker(4, 1024);
    job_t *mine = add_job(1, 100), *other = add_job(1, 100), *waiting = add_job(1, 100);
    job_t *done = add_job(1, 100);
    make_running(mine, w1, 1);
    make_running(other, w2, 1);
    make_running(done, w1, 1);
    CHECK(job_set_state(done, JOB_COMPLETED, 0) == 0);

    sched_worker_lost(&s, w1, "test", 1);
    CHECK(mine->state == JOB_QUEUED);
    CHECK(other->state == JOB_RUNNING && other->worker_id == w2->id); /* a different worker's job */
    CHECK(waiting->state == JOB_QUEUED);                               /* never placed */
    CHECK(done->state == JOB_COMPLETED);                               /* already over */
    puts("ok  only the dead worker's RUNNING jobs are touched");
}

static void test_rescue_ignores_full_queue(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    for (int i = 0; i < QUEUE_CAPACITY; i++)
        add_job(1, 100); /* the queue is already full */

    sched_worker_lost(&s, w, "test", 1);
    CHECK(j->state == JOB_QUEUED); /* a rescued job is never dropped */
    puts("ok  a rescued job is requeued even when the queue is full");
}

int main(void)
{
    void (*tests[])(void) = {test_ladder, test_heartbeat_revives, test_suspected_gets_no_jobs,
                             test_owners_are_warned, test_rescue_and_retry, test_retry_limit,
                             test_only_its_running_jobs, test_rescue_ignores_full_queue};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
