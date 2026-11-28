// Fair-share quotas: how many cores a user holds, and when that is "over quota".

#include "fixture.h"
#include "quota.h"

/* ---- capturing what the scheduler logs ---- */

static int saved_stdout;
static FILE *captured;

static void capture_start(void)
{
    fflush(stdout);
    captured = tmpfile();
    saved_stdout = dup(STDOUT_FILENO);
    dup2(fileno(captured), STDOUT_FILENO);
}

/* Stop capturing; how many times `needle` was logged. */
static int capture_count(const char *needle)
{
    fflush(stdout);
    dup2(saved_stdout, STDOUT_FILENO);
    close(saved_stdout);

    char text[16384];
    rewind(captured);
    size_t n = fread(text, 1, sizeof text - 1, captured);
    text[n] = '\0';
    fclose(captured);

    int count = 0;
    for (const char *at = text; (at = strstr(at, needle)) != NULL; at += strlen(needle))
        count++;
    return count;
}

/* A job of `user` taking `cores`, already RUNNING. */
static job_t *running_job(const char *user, uint32_t cores)
{
    job_t *j = add_job(cores, 10);
    snprintf(j->owner, sizeof j->owner, "%s", user);
    CHECK(job_set_state(j, JOB_RUNNING, 0) == 0);
    return j;
}

static void test_cluster_cores_skip_dead_workers(void)
{
    worker_t *a = add_worker(4, 512);
    add_worker(8, 512);
    CHECK(quota_cluster_cores(&s) == 12);

    worker_set_state(a, WORKER_SUSPECTED, 0); /* SUSPECTED still counts... */
    CHECK(quota_cluster_cores(&s) == 12);
    worker_set_state(a, WORKER_DEAD, 0); /* ...DEAD does not */
    CHECK(quota_cluster_cores(&s) == 8);
    puts("ok  quota: cluster cores count every worker that is not DEAD");
}

static void test_user_cores_count_running_jobs_only(void)
{
    add_worker(16, 512);
    running_job("mdot", 3);
    running_job("mdot", 2);
    running_job("kaush", 4);
    job_t *queued = add_job(8, 10); /* queued jobs hold nothing */
    snprintf(queued->owner, sizeof queued->owner, "mdot");
    job_t *done = running_job("mdot", 6);
    CHECK(job_set_state(done, JOB_COMPLETED, 0) == 0); /* neither do finished ones */

    CHECK(quota_user_cores(&s, "mdot") == 5);
    CHECK(quota_user_cores(&s, "kaush") == 4);
    CHECK(quota_user_cores(&s, "nobody") == 0);
    puts("ok  quota: a user's cores are those of their RUNNING jobs");
}

static void test_fifty_percent_is_not_over(void)
{
    add_worker(4, 512);
    running_job("mdot", 2);
    CHECK(!quota_user_over(&s, "mdot")); /* exactly 50% */
    running_job("mdot", 1);
    CHECK(quota_user_over(&s, "mdot"));  /* 75% */
    CHECK(!quota_user_over(&s, "kaush"));
    puts("ok  quota: exactly 50% is fine, more than that is over");
}

static void test_no_cores_no_quota(void)
{
    running_job("mdot", 1); /* no workers at all */
    CHECK(!quota_user_over(&s, "mdot"));
    puts("ok  quota: an empty cluster has nobody over quota");
}

/* ---- the pass ---- */

/* A QUEUED job of `user`. */
static job_t *queued_job(const char *user, uint32_t cores, uint8_t prio)
{
    job_t *j = add_job(cores, 10);
    snprintf(j->owner, sizeof j->owner, "%s", user);
    j->prio = prio;
    return j;
}

static void test_the_spec_example(void)
{
    /* One 4-core worker. mdot runs a 3-core job and has a 2-core job queued. kaush submits a
       1-core job: it runs, and mdot's queued job is skipped. Under plain FIFO kaush would wait. */
    add_worker(4, 1024);
    job_t *running = queued_job("mdot", 3, 2);
    sched_pass(&s, 1);
    CHECK(running->state == JOB_RUNNING);

    job_t *mdot_next = queued_job("mdot", 2, 2);
    job_t *kaush = queued_job("kaush", 1, 2);

    capture_start();
    sched_pass(&s, 2);
    int logged = capture_count("Skipping Job 2 (user mdot, quota exceeded) in favor of Job 3 (user kaush)");

    CHECK(kaush->state == JOB_RUNNING);
    CHECK(mdot_next->state == JOB_QUEUED);
    CHECK(logged == 1);
    puts("ok  quota: the spec's example: kaush's job runs, mdot's is skipped and the skip is logged");
}

static void test_priority_does_not_override(void)
{
    s.algo = ALGO_PRIORITY;
    add_worker(4, 1024);
    job_t *running = queued_job("mdot", 3, 2);
    sched_pass(&s, 1);
    CHECK(running->state == JOB_RUNNING);

    job_t *urgent = queued_job("mdot", 1, 1);  /* priority 1 */
    job_t *lowly = queued_job("kaush", 1, 3);  /* priority 3, but a different user */
    sched_pass(&s, 2);
    CHECK(lowly->state == JOB_RUNNING && urgent->state == JOB_QUEUED);
    puts("ok  quota: even a priority 1 job gives way to another user's waiting job");
}

static void test_nothing_changes_when_nobody_else_waits(void)
{
    add_worker(8, 1024);
    job_t *big = queued_job("mdot", 5, 2); /* 62% of the cluster */
    sched_pass(&s, 1);
    CHECK(quota_user_over(&s, "mdot"));

    job_t *more = queued_job("mdot", 1, 2), *and_more = queued_job("mdot", 1, 2);
    sched_pass(&s, 2);
    CHECK(big->state == JOB_RUNNING && more->state == JOB_RUNNING && and_more->state == JOB_RUNNING);
    puts("ok  quota: with nobody else queued, an over-quota user keeps getting jobs");
}

static void test_exactly_half_is_not_skipped(void)
{
    add_worker(4, 1024);
    job_t *half = queued_job("mdot", 2, 2);
    sched_pass(&s, 1);
    job_t *mdot_next = queued_job("mdot", 1, 2);
    job_t *kaush = queued_job("kaush", 1, 2);
    sched_pass(&s, 2);
    CHECK(half->state == JOB_RUNNING && mdot_next->state == JOB_RUNNING && kaush->state == JOB_RUNNING);
    puts("ok  quota: exactly 50% is not over quota, nobody is skipped");
}

static void test_skip_is_logged_once_per_episode(void)
{
    worker_t *w = add_worker(4, 1024);
    job_t *running = queued_job("mdot", 3, 2);
    sched_pass(&s, 1);
    job_t *mdot_next = queued_job("mdot", 1, 2);   /* would fit... */
    job_t *kaush = queued_job("kaush", 2, 2);      /* ...but kaush's job (2 cores) has to be tried first */

    capture_start();
    sched_pass(&s, 2);
    sched_pass(&s, 3);
    sched_pass(&s, 4);
    int during = capture_count("Skipping Job 2 (user mdot, quota exceeded) in favor of Job 3 (user kaush)");
    CHECK(during == 1); /* three passes, one line */
    CHECK(mdot_next->state == JOB_QUEUED && kaush->state == JOB_QUEUED);

    CHECK(job_set_state(running, JOB_COMPLETED, 5) == 0); /* mdot's big job ends: room for everyone */
    sched_release_resources(w, running);
    capture_start();
    sched_pass(&s, 5);
    int after = capture_count("Skipping Job");
    CHECK(after == 0 && kaush->state == JOB_RUNNING && mdot_next->state == JOB_RUNNING);
    puts("ok  quota: a continuing skip is logged once, not on every pass");
}

static void test_fifo_moves_past_a_skipped_job(void)
{
    s.algo = ALGO_FIFO;
    add_worker(4, 1024);
    job_t *running = queued_job("mdot", 3, 2);
    sched_pass(&s, 1);
    CHECK(running->state == JOB_RUNNING);

    job_t *first = queued_job("mdot", 1, 2); /* oldest in line, but skipped */
    job_t *second = queued_job("kaush", 1, 2);
    sched_pass(&s, 2);
    CHECK(first->state == JOB_QUEUED && second->state == JOB_RUNNING); /* FIFO did not stop at the skip */
    puts("ok  quota: even strict FIFO moves on past a skipped job");
}

int main(void)
{
    void (*tests[])(void) = {test_cluster_cores_skip_dead_workers, test_user_cores_count_running_jobs_only,
                             test_fifty_percent_is_not_over, test_no_cores_no_quota,
                             test_the_spec_example, test_priority_does_not_override,
                             test_nothing_changes_when_nobody_else_waits, test_exactly_half_is_not_skipped,
                             test_skip_is_logged_once_per_episode, test_fifo_moves_past_a_skipped_job};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
