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

    sched_check_workers(&s, 1);
    CHECK(w->state == WORKER_ALIVE); /* one second of silence is not a miss yet */

    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 1);
    sched_check_workers(&s, 5);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 2); /* still waiting */

    sched_check_workers(&s, 6);
    CHECK(w->state == WORKER_DEAD);
    CHECK(w->conn == NULL); /* its connection was handed back for closing */
    puts("ok  silence: 2 s SUSPECTED, 6 s DEAD");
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
    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_SUSPECTED);

    sched_pass(&s, 2);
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

    sched_check_workers(&s, 2);
    event_t ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_SUSPECTED);
    CHECK(strstr(ev.text, "WARNING: Worker 1001 SUSPECTED (missed heartbeat).") != NULL);

    sched_check_workers(&s, 6);
    ev = next_event(lordz);
    CHECK(ev.kind == EV_WORKER_DEAD && strstr(ev.text, "Worker 1001 DEAD") != NULL);

    char c;
    CHECK(recv(lordz, &c, 1, MSG_PEEK | MSG_DONTWAIT) < 0); /* nothing more for lordz */
    CHECK(recv(mdot, &c, 1, MSG_PEEK | MSG_DONTWAIT) < 0);  /* and mdot owns nothing there */
    puts("ok  each owner is warned once, others are not bothered");
}

int main(void)
{
    void (*tests[])(void) = {test_ladder, test_heartbeat_revives, test_suspected_gets_no_jobs,
                             test_owners_are_warned};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
