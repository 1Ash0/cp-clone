// Worker health: the heartbeat ladder (ALIVE -> SUSPECTED -> DEAD and back),
// the acknowledgement, and what the owners of the worker's jobs are told.
// Time is passed in, so the test just says "it is now 6 s".

#include "fixture.h"
#include "health.h"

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
    j->charged = attempt;
}

/* A heartbeat carrying figures for `n` jobs. */
static int heartbeat_with(worker_t *w, time_t now, const job_telemetry_t *jobs, size_t n)
{
    uint8_t buf[sizeof(heartbeat_t) + 8 * sizeof(job_telemetry_t)];
    heartbeat_t hb = {.cpu_load_pct = 0, .running_jobs = htons((uint16_t)n), .n_jobs = htons((uint16_t)n)};
    memcpy(buf, &hb, sizeof hb);
    memcpy(buf + sizeof hb, jobs, n * sizeof *jobs);
    msg_hdr_t hdr = {.type = MSG_HEARTBEAT, .req_id = 7, .length = (uint32_t)(sizeof hb + n * sizeof *jobs)};
    return handle_heartbeat(&s, w->conn, &hdr, buf, now);
}

static job_telemetry_t figures(const job_t *j, uint32_t ram_mb, uint64_t faults, uint64_t cpu_ms)
{
    job_telemetry_t t = {.job_id = htonl(j->id), .page_faults = pack64(faults),
                         .cpu_time_ms = pack64(cpu_ms), .ram_mb = htonl(ram_mb)};
    return t;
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

static void test_live_figures(void)
{
    worker_t *w1 = add_worker(4, 1024), *w2 = add_worker(4, 1024);
    job_t *mine = add_job(1, 100), *theirs = add_job(1, 100);
    make_running(mine, w1, 1);
    make_running(theirs, w2, 1);

    job_telemetry_t t = figures(mine, 45, 142, 2100);
    CHECK(heartbeat_with(w1, 1, &t, 1) == 0);
    CHECK(mine->ram_used_mb == 45 && mine->page_faults == 142 && mine->cpu_time_ms == 2100);
    CHECK(mine->peak_ram_mb == 45);

    t = figures(mine, 30, 200, 3000); /* memory went down: the peak stays */
    CHECK(heartbeat_with(w1, 3, &t, 1) == 0);
    CHECK(mine->ram_used_mb == 30 && mine->peak_ram_mb == 45 && mine->cpu_time_ms == 3000);

    t = figures(theirs, 999, 1, 1); /* w1 claims a job that runs on w2: ignored */
    CHECK(heartbeat_with(w1, 4, &t, 1) == 0);
    CHECK(theirs->ram_used_mb == 0 && theirs->cpu_time_ms == 0);
    puts("ok  heartbeat figures are stored per job, the peak is kept, strangers ignored");
}

static void test_heartbeat_length_is_checked(void)
{
    worker_t *w = add_worker(2, 512);
    heartbeat_t hb = {.n_jobs = htons(3)}; /* claims 3 jobs, carries none */
    msg_hdr_t hdr = {.type = MSG_HEARTBEAT, .length = sizeof hb};
    CHECK(handle_heartbeat(&s, w->conn, &hdr, (const uint8_t *)&hb, 1) == -1);
    puts("ok  a heartbeat whose length does not match its job count is refused");
}

static void test_final_figures(void)
{
    worker_t *w = add_worker(2, 512);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    j->ram_used_mb = 10; /* a live figure, to be replaced by the exact one */

    job_result_t res;
    memset(&res, 0, sizeof res);
    res.job_id = htonl(j->id);
    res.attempt = 1;
    res.outcome = JOB_COMPLETED;
    res.peak_ram_mb = htonl(123);
    res.page_faults = pack64(777);
    res.cpu_time_ms = pack64(4200);
    msg_hdr_t hdr = {.type = MSG_JOB_RESULT, .length = sizeof res};
    CHECK(handle_job_result(&s, w->conn, &hdr, (const uint8_t *)&res, 5) == 0);

    CHECK(j->state == JOB_COMPLETED);
    CHECK(j->peak_ram_mb == 123 && j->ram_used_mb == 123 && j->page_faults == 777 && j->cpu_time_ms == 4200);
    puts("ok  a job's final report replaces the live figures with the exact ones");
}

/* ---- draining ---- */

/* A message with no payload from worker w (DRAIN_NOTIFY, BYE). */
static int send_empty(worker_t *w, uint16_t type, time_t now)
{
    msg_hdr_t hdr = {.type = type, .req_id = 5, .length = 0};
    return type == MSG_BYE ? handle_bye(&s, w->conn, &hdr, NULL, now)
                           : handle_drain_notify(&s, w->conn, &hdr, NULL, now);
}

static void test_drain_stops_new_jobs(void)
{
    worker_t *draining = add_worker(4, 1024);
    int draining_peer = peer;
    worker_t *other = add_worker(4, 1024);

    CHECK(send_empty(draining, MSG_DRAIN_NOTIFY, 1) == 0);
    CHECK(draining->state == WORKER_DRAINING);
    msg_hdr_t hdr;
    CHECK(recv_msg(draining_peer, &hdr, NULL, 0) == 0);
    CHECK(hdr.type == MSG_DRAIN_ACK && hdr.req_id == 5); /* it is told the drain is registered */

    job_t *j = add_job(1, 100);
    sched_pass(&s, 2);
    CHECK(j->state == JOB_RUNNING && j->worker_id == other->id); /* never the draining one */
    puts("ok  a draining worker is acknowledged and gets no new jobs");
}

static void test_drain_lets_running_jobs_finish(void)
{
    worker_t *w = add_worker(4, 1024);
    job_t *j = add_job(1, 100);
    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING);

    CHECK(send_empty(w, MSG_DRAIN_NOTIFY, 2) == 0);
    CHECK(heartbeat(w, 3, 0) == 0); /* it keeps sending heartbeats */
    CHECK(w->state == WORKER_DRAINING && j->state == JOB_RUNNING); /* neither changes */

    sched_check_workers(&s, 4);
    CHECK(w->state == WORKER_DRAINING); /* a draining worker is not "SUSPECTED" either */
    puts("ok  draining: the job keeps running, heartbeats keep it DRAINING");
}

static void test_drain_then_bye_is_clean(void)
{
    int lordz = add_client("lordz");
    worker_t *w = add_worker(4, 1024);
    conn_t *wc = w->conn;
    CHECK(send_empty(w, MSG_DRAIN_NOTIFY, 1) == 0);

    CHECK(send_empty(w, MSG_BYE, 2) == 0);
    CHECK(w->state == WORKER_DEAD && w->conn == NULL && wc->dead);

    char b;
    CHECK(recv(lordz, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0); /* nobody is warned: this is no failure */
    puts("ok  a drained worker leaving raises no alarm");
}

static void test_silent_draining_worker_still_dies(void)
{
    worker_t *w = add_worker(4, 1024);
    CHECK(send_empty(w, MSG_DRAIN_NOTIFY, 1) == 0);
    sched_check_workers(&s, 8); /* no heartbeats for 8 s */
    CHECK(w->state == WORKER_DEAD);
    puts("ok  a draining worker that goes silent is declared DEAD like any other");
}

static void test_suspected_worker_can_drain(void)
{
    worker_t *w = add_worker(4, 1024);
    sched_check_workers(&s, 3);
    CHECK(w->state == WORKER_SUSPECTED);
    CHECK(send_empty(w, MSG_DRAIN_NOTIFY, 4) == 0);
    CHECK(w->state == WORKER_DRAINING);
    puts("ok  a SUSPECTED worker that asks to drain is alive, and drains");
}

static void test_grace_is_under_a_second(void)
{
    worker_t *w = add_worker(4, 1024); /* last heartbeat at t = 0 */

    s.now_ms = 2400; /* the loop's millisecond clock: a beat is 'missed' 0.5 s after it was due */
    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_ALIVE); /* 2.4 s of silence: a late beat, not a missed one */
    s.now_ms = 2600;
    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 1);
    s.now_ms = 6400;
    sched_check_workers(&s, 6);
    CHECK(w->state == WORKER_SUSPECTED && w->missed_heartbeats == 2);
    s.now_ms = 6600;
    sched_check_workers(&s, 6);
    CHECK(w->state == WORKER_DEAD);
    s.now_ms = 0;
    puts("ok  silence is judged in milliseconds: SUSPECTED at 2.5 s, DEAD at 6.5 s");
}

static void test_a_late_beat_does_not_flap(void)
{
    worker_t *w = add_worker(4, 1024);
    s.now_ms = 2300; /* a beat that is 0.3 s late */
    sched_check_workers(&s, 2);
    CHECK(w->state == WORKER_ALIVE);
    CHECK(heartbeat(w, 2, 0) == 0);
    CHECK(w->last_heartbeat_ms == 2300);
    s.now_ms = 4200; /* the next one is on time, measured from the last */
    sched_check_workers(&s, 4);
    CHECK(w->state == WORKER_ALIVE);
    s.now_ms = 0;
    puts("ok  a beat that is a few hundred milliseconds late never raises a warning");
}

static void test_bye_without_drain_is_a_loss(void)
{
    worker_t *w = add_worker(4, 1024);
    job_t *j = add_job(1, 100);
    make_running(j, w, 1);
    CHECK(send_empty(w, MSG_BYE, 1) == 0);
    CHECK(w->state == WORKER_DEAD && j->state == JOB_QUEUED); /* its job is rescued */
    puts("ok  goodbye without draining counts as losing the worker");
}

int main(void)
{
    void (*tests[])(void) = {test_drain_stops_new_jobs, test_drain_lets_running_jobs_finish,
                             test_drain_then_bye_is_clean, test_silent_draining_worker_still_dies,
                             test_suspected_worker_can_drain, test_grace_is_under_a_second, test_a_late_beat_does_not_flap, test_bye_without_drain_is_a_loss, test_live_figures, test_heartbeat_length_is_checked, test_final_figures, test_ladder, test_heartbeat_revives, test_suspected_gets_no_jobs,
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
