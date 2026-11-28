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

int main(void)
{
    void (*tests[])(void) = {test_waiting_on_a_job, test_groups_resolve_at_submit_time,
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
