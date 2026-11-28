// Fair-share quotas: how many cores a user holds, and when that is "over quota".

#include "fixture.h"
#include "quota.h"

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

int main(void)
{
    void (*tests[])(void) = {test_cluster_cores_skip_dead_workers, test_user_cores_count_running_jobs_only,
                             test_fifty_percent_is_not_over, test_no_cores_no_quota};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
