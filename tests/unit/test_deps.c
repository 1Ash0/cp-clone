// Dependencies and groups on the scheduler: what -depends-on may name, how groups are
// resolved, what a waiting job waits for, and (below) how it wakes up or is cancelled.

#include "fixture.h"
#include "cancel.h"
#include "deps.h"
#include "health.h"

/* A SUBMIT as the event loop would hand it over. */
static submit_resp_t submit_job(int fd, conn_t *c, const uint32_t *jobs, size_t nj,
                                const uint32_t *groups, size_t ng, uint32_t group_id)
{
    submit_t rq;
    memset(&rq, 0, sizeof rq);
    snprintf(rq.binary, sizeof rq.binary, "ls");
    rq.cores = htonl(1);
    rq.ram_mb = htonl(100);
    rq.time_sec = htonl(5);
    rq.prio = 2;
    rq.group_id = htonl(group_id);
    rq.n_deps = (uint8_t)nj;
    rq.n_dep_groups = (uint8_t)ng;
    for (size_t i = 0; i < nj; i++)
        rq.dep_job[i] = htonl(jobs[i]);
    for (size_t i = 0; i < ng; i++)
        rq.dep_group[i] = htonl(groups[i]);

    msg_hdr_t hdr = {.type = MSG_SUBMIT, .req_id = 3, .length = sizeof rq};
    CHECK(handle_submit(&s, c, &hdr, (const uint8_t *)&rq, 1) == 0);

    for (;;) /* the reply; events that come before it are skipped here */
    {
        msg_hdr_t rh;
        uint8_t buf[sizeof(submit_resp_t) > sizeof(event_t) ? sizeof(submit_resp_t) : sizeof(event_t)];
        CHECK(recv_msg(fd, &rh, buf, sizeof buf) == 0);
        if (rh.type == MSG_EVENT)
            continue;
        CHECK(rh.type == MSG_SUBMIT_RESP && rh.req_id == 3);
        submit_resp_t r;
        memcpy(&r, buf, sizeof r);
        return r;
    }
}

static job_t *job_by_id(uint32_t id) { return sched_find_job(&s, id); }

static void test_waiting_on_a_job(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    add_worker(4, 1024);
    job_t *first = add_job(1, 100);
    sched_pass(&s, 1); /* job 1 is running */

    uint32_t dep[] = {first->id};
    submit_resp_t r = submit_job(fd, c, dep, 1, NULL, 0, 0);
    CHECK(r.err == ERR_OK && r.state == JOB_WAITING);
    CHECK(ntohl(r.waiting_total) == 1 && r.n_waiting_on == 1 && ntohl(r.waiting_on[0]) == first->id);

    job_t *j = job_by_id(ntohl(r.id));
    CHECK(j->state == JOB_WAITING && j->n_deps == 1 && j->deps[0] == first->id);
    sched_pass(&s, 2);
    CHECK(j->state == JOB_WAITING); /* scheduling ignores it */
    puts("ok  a job with dependencies starts WAITING, the reply names what it waits for");
}

static void test_groups_resolve_at_submit_time(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *a = add_job(1, 100), *b = add_job(1, 100), *outsider = add_job(1, 100);
    a->group_id = b->group_id = 3;
    outsider->group_id = 4;

    uint32_t groups[] = {3};
    submit_resp_t r = submit_job(fd, c, NULL, 0, groups, 1, 0);
    job_t *j = job_by_id(ntohl(r.id));
    CHECK(r.err == ERR_OK && j->n_deps == 2 && ntohl(r.waiting_total) == 2);
    CHECK((j->deps[0] == a->id && j->deps[1] == b->id) || (j->deps[0] == b->id && j->deps[1] == a->id));

    job_t *late = add_job(1, 100); /* joins group 3 after the dependency was set */
    late->group_id = 3;
    CHECK(j->n_deps == 2 && j->deps[0] != late->id && j->deps[1] != late->id);
    puts("ok  g<id> means the jobs in that group right now; later joiners do not count");
}

static void test_duplicates_are_dropped(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *a = add_job(1, 100), *b = add_job(1, 100);
    a->group_id = 3;
    b->group_id = 3;

    uint32_t jobs[] = {a->id, a->id}, groups[] = {3}; /* a: twice by id, once through the group */
    submit_resp_t r = submit_job(fd, c, jobs, 2, groups, 1, 0);
    CHECK(job_by_id(ntohl(r.id))->n_deps == 2); /* a and b, each once */
    puts("ok  a job named twice (directly and through a group) is waited for once");
}

static void test_unknown_dependencies_are_refused(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *real = add_job(1, 100);
    real->group_id = 1;
    size_t before = s.njobs;

    uint32_t no_job[] = {real->id, 99};
    submit_resp_t r = submit_job(fd, c, no_job, 2, NULL, 0, 0);
    CHECK(r.err == ERR_NO_SUCH_JOB && strstr(r.message, "Job 99") != NULL);

    uint32_t no_group[] = {7};
    r = submit_job(fd, c, NULL, 0, no_group, 1, 0);
    CHECK(r.err == ERR_NO_SUCH_GROUP && strstr(r.message, "Group 7") != NULL);

    CHECK(s.njobs == before); /* refused submissions create nothing */
    puts("ok  a dependency on an unknown job or group is refused, and nothing is created");
}

static void test_finished_dependencies_at_submit(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *done = add_job(1, 100), *broken = add_job(1, 100);
    done->state = JOB_COMPLETED;
    broken->state = JOB_FAILED;

    uint32_t ok_dep[] = {done->id};
    submit_resp_t r = submit_job(fd, c, ok_dep, 1, NULL, 0, 0);
    CHECK(r.err == ERR_OK && r.state == JOB_QUEUED); /* nothing to wait for: straight to QUEUED */

    uint32_t bad_dep[] = {broken->id};
    r = submit_job(fd, c, bad_dep, 1, NULL, 0, 0);
    CHECK(r.err == ERR_OK && r.state == JOB_CANCELLED); /* it can never run */
    CHECK(job_by_id(ntohl(r.id))->state == JOB_CANCELLED);
    puts("ok  dependencies that are already done start the job, already failed ones cancel it");
}

static void test_status_lists_what_it_waits_on(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *a = add_job(1, 100), *b = add_job(1, 100);
    b->state = JOB_COMPLETED;
    uint32_t deps[] = {a->id, b->id};
    submit_resp_t r = submit_job(fd, c, deps, 2, NULL, 0, 0);
    CHECK(r.state == JOB_WAITING && ntohl(r.waiting_total) == 1); /* only a is still pending */

    status_req_t rq = {.job_id = r.id};
    msg_hdr_t hdr = {.type = MSG_STATUS_REQ, .req_id = 4, .length = sizeof rq};
    CHECK(handle_status(&s, c, &hdr, (const uint8_t *)&rq, 2) == 0);
    msg_hdr_t rh;
    status_resp_t st;
    CHECK(recv_msg(fd, &rh, &st, sizeof st) == 0 && rh.type == MSG_STATUS_RESP);
    CHECK(st.state == JOB_WAITING && ntohl(st.waiting_total) == 1 && ntohl(st.waiting_on[0]) == a->id);
    puts("ok  status of a WAITING job lists the dependencies still pending");
}

/* A WAITING job on the given dependencies (ids), made directly. */
static job_t *waiting_on(const uint32_t *ids, uint32_t n)
{
    job_t *j = add_job(1, 100);
    j->state = JOB_WAITING;
    j->deps = malloc(n * sizeof *ids);
    memcpy(j->deps, ids, n * sizeof *ids);
    j->n_deps = n;
    return j;
}

/* Run a job through to a final state the way the worker's report would. */
static void ends(job_t *j, job_state_t final, time_t now)
{
    j->state = JOB_RUNNING;
    CHECK(job_set_state(j, final, now) == 0);
    sched_job_finished(&s, j, now);
}

static void test_wakes_when_all_done(void)
{
    int fd = add_client("lordz");
    job_t *a = add_job(1, 100), *b = add_job(1, 100);
    uint32_t ids[] = {a->id, b->id};
    job_t *w = waiting_on(ids, 2);

    ends(a, JOB_COMPLETED, 1);
    CHECK(w->state == JOB_WAITING); /* b is still out */
    ends(b, JOB_COMPLETED, 2);
    CHECK(w->state == JOB_QUEUED);

    event_t ev = next_event(fd);
    CHECK(ev.kind == EV_JOB_WAITING_TO_QUEUED);
    CHECK(strstr(ev.text, "Job 3 moved from WAITING to QUEUED (dependency satisfied).") != NULL);
    puts("ok  a WAITING job becomes QUEUED once every dependency is COMPLETED");
}

static void test_failure_cascades_down_a_chain(void)
{
    int fd = add_client("lordz");
    job_t *first = add_job(1, 100);
    uint32_t d1[] = {first->id};
    job_t *second = waiting_on(d1, 1);
    uint32_t d2[] = {second->id};
    job_t *third = waiting_on(d2, 1);
    uint32_t d3[] = {third->id};
    job_t *fourth = waiting_on(d3, 1);

    ends(first, JOB_FAILED, 1);
    CHECK(second->state == JOB_CANCELLED && third->state == JOB_CANCELLED && fourth->state == JOB_CANCELLED);

    event_t ev = next_event(fd);
    CHECK(strstr(ev.text, "Job 2 WAITING -> CANCELLED (dependency Job 1 FAILED).") != NULL);
    ev = next_event(fd);
    CHECK(strstr(ev.text, "Job 3 WAITING -> CANCELLED (dependency Job 2 CANCELLED).") != NULL);
    ev = next_event(fd);
    CHECK(strstr(ev.text, "Job 4 WAITING -> CANCELLED (dependency Job 3 CANCELLED).") != NULL);
    puts("ok  a failed dependency cancels the waiting job, and everything waiting on that, down the chain");
}

static void test_any_failed_dependency_is_enough(void)
{
    add_client("lordz");
    job_t *bad = add_job(1, 100), *still_running = add_job(1, 100);
    still_running->state = JOB_RUNNING;
    uint32_t ids[] = {bad->id, still_running->id};
    job_t *w = waiting_on(ids, 2);

    ends(bad, JOB_CANCELLED, 1); /* a cancelled dependency counts as failed */
    CHECK(w->state == JOB_CANCELLED); /* no point waiting for the other one */
    puts("ok  one failed or cancelled dependency is enough, even if another is still running");
}

static void test_user_cancel_cascades(void)
{
    int fd = add_client("lordz");
    conn_t *c = last_conn();
    job_t *first = add_job(1, 100);
    uint32_t d[] = {first->id};
    job_t *dependent = waiting_on(d, 1);

    cancel_req_t rq = {.job_id = htonl(first->id)};
    msg_hdr_t hdr = {.type = MSG_CANCEL_REQ, .req_id = 9, .length = sizeof rq};
    CHECK(handle_cancel(&s, c, &hdr, (const uint8_t *)&rq, 1) == 0);
    CHECK(first->state == JOB_CANCELLED && dependent->state == JOB_CANCELLED);
    (void)fd;
    puts("ok  cancelling a job cancels the jobs waiting for it");
}

static void test_giving_up_cascades(void)
{
    add_client("lordz");
    worker_t *w = add_worker(2, 512);
    job_t *job = add_job(1, 100);
    CHECK(job_set_state(job, JOB_RUNNING, 0) == 0);
    job->worker_id = w->id;
    job->attempt = job->charged = MAX_ATTEMPTS;
    uint32_t d[] = {job->id};
    job_t *dependent = waiting_on(d, 1);

    sched_worker_lost(&s, w, "test", 1); /* last attempt lost: FAILED_PERMANENT */
    CHECK(job->state == JOB_FAILED_PERMANENT && dependent->state == JOB_CANCELLED);
    puts("ok  FAILED_PERMANENT cascades as well");
}

static void test_wake_through_a_real_report(void)
{
    int fd = add_client("lordz");
    worker_t *w = add_worker(4, 1024);
    job_t *first = add_job(1, 100);
    sched_pass(&s, 1);
    uint32_t d[] = {first->id};
    job_t *next = waiting_on(d, 1);

    job_result_t res;
    memset(&res, 0, sizeof res);
    res.job_id = htonl(first->id);
    res.attempt = first->attempt;
    res.outcome = JOB_COMPLETED;
    msg_hdr_t hdr = {.type = MSG_JOB_RESULT, .length = sizeof res};
    CHECK(handle_job_result(&s, w->conn, &hdr, (const uint8_t *)&res, 5) == 0);

    CHECK(strstr(next_event(fd).text, "Job 1 COMPLETED successfully.") != NULL); /* this first... */
    CHECK(strstr(next_event(fd).text, "Job 2 moved from WAITING to QUEUED") != NULL); /* ...then this */
    CHECK(next->state == JOB_RUNNING); /* and the pass that follows starts it */
    puts("ok  through a real JOB_RESULT: COMPLETED event, then the wake-up, then the job starts");
}

int main(void)
{
    void (*tests[])(void) = {test_wakes_when_all_done, test_failure_cascades_down_a_chain,
                             test_any_failed_dependency_is_enough, test_user_cancel_cascades,
                             test_giving_up_cascades, test_wake_through_a_real_report,
                             test_waiting_on_a_job, test_groups_resolve_at_submit_time,
                             test_duplicates_are_dropped, test_unknown_dependencies_are_refused,
                             test_finished_dependencies_at_submit, test_status_lists_what_it_waits_on};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
