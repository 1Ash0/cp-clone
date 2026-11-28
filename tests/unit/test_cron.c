// Recurring jobs: registration, the timer's rhythm, what a copy looks like, and
// how templates behave when the queue is full.

#include "fixture.h"
#include "cron.h"

/* A job spec as a SUBMIT would produce it. */
static job_spec_t spec_for(const char *owner)
{
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    snprintf(sp.owner, sizeof sp.owner, "%s", owner);
    snprintf(sp.command, sizeof sp.command, "./healthcheck.sh");
    sp.cores = 2;
    sp.ram_mb = 50;
    sp.time_sec = 10;
    sp.gpu = 1;
    sp.prio = 3;
    sp.preemptible = 1;
    sp.group_id = 8;
    return sp;
}

static void test_first_copy_at_once_then_every_period(void)
{
    job_spec_t sp = spec_for("lordz");
    CHECK(cron_register(&s, &sp, 30, 100) == 1);
    CHECK(s.njobs == 0); /* registering creates no job by itself */

    cron_tick(&s, 100);
    CHECK(s.njobs == 1 && s.crons[0].runs == 1); /* the first copy: immediately */

    cron_tick(&s, 101);
    cron_tick(&s, 129);
    CHECK(s.njobs == 1); /* not due yet */

    cron_tick(&s, 130);
    CHECK(s.njobs == 2 && s.crons[0].runs == 2);
    cron_tick(&s, 160);
    cron_tick(&s, 161);
    CHECK(s.njobs == 3 && s.crons[0].runs == 3);
    puts("ok  cron: the first copy at once, then one every period");
}

static void test_copies_look_like_the_template(void)
{
    job_spec_t sp = spec_for("lordz");
    cron_register(&s, &sp, 10, 0);
    cron_tick(&s, 0);
    cron_tick(&s, 10);

    CHECK(s.njobs == 2);
    for (size_t i = 0; i < 2; i++)
    {
        const job_t *j = s.jobs[i];
        CHECK(j->state == JOB_QUEUED && strcmp(j->owner, "lordz") == 0);
        CHECK(strcmp(j->command, "./healthcheck.sh") == 0);
        CHECK(j->cores == 2 && j->ram_mb == 50 && j->time_sec == 10 && j->gpu == 1);
        CHECK(j->prio == 3 && j->preemptible == 1 && j->group_id == 8 && j->n_deps == 0);
    }
    CHECK(s.jobs[0]->id != s.jobs[1]->id); /* each copy is a new job */
    puts("ok  every copy has the template's command, resources, owner, priority and group");
}

static void test_runs_overlap_and_catch_up_is_not_a_burst(void)
{
    job_spec_t sp = spec_for("lordz");
    cron_register(&s, &sp, 5, 0);
    cron_tick(&s, 0);
    s.jobs[0]->state = JOB_RUNNING; /* the first copy is still running when the next is due */
    cron_tick(&s, 5);
    CHECK(s.njobs == 2); /* a new copy anyway */

    cron_tick(&s, 500); /* the scheduler was stalled for a long time */
    CHECK(s.njobs == 3); /* one copy, not ninety-nine */
    cron_tick(&s, 504);
    CHECK(s.njobs == 3);
    cron_tick(&s, 505);
    CHECK(s.njobs == 4); /* and the rhythm resumes from there */
    puts("ok  copies overlap if they must, and a stall does not cause a burst");
}

static void test_event_to_the_owner(void)
{
    int lordz = add_client("lordz");
    int mdot = add_client("mdot");
    job_spec_t sp = spec_for("lordz");
    cron_register(&s, &sp, 10, 0);
    cron_tick(&s, 0);
    cron_tick(&s, 10);
    cron_tick(&s, 20);

    CHECK(strstr(next_event(lordz).text, "Cron 1 injected Job 1 (run #1).") != NULL);
    CHECK(strstr(next_event(lordz).text, "Cron 1 injected Job 2 (run #2).") != NULL);
    event_t ev = next_event(lordz);
    CHECK(ev.kind == EV_CRON_INJECTED && strstr(ev.text, "Cron 1 injected Job 3 (run #3).") != NULL);

    char b;
    CHECK(recv(mdot, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0); /* only the owner hears of it */
    puts("ok  the owner gets \"Cron 1 injected Job N (run #K).\", nobody else does");
}

static void test_templates_are_numbered_separately(void)
{
    add_job(1, 100);
    add_job(1, 100);
    add_job(1, 100); /* three jobs exist: job ids are at 4 */

    job_spec_t sp = spec_for("lordz");
    CHECK(cron_register(&s, &sp, 10, 0) == 1); /* template ids start at 1 regardless */
    CHECK(cron_register(&s, &sp, 20, 0) == 2);
    cron_tick(&s, 0);
    CHECK(s.jobs[3]->id == 4 && s.jobs[4]->id == 5);
    puts("ok  template ids and job ids are separate numberings");
}

static void test_full_queue_skips_a_run(void)
{
    for (int i = 0; i < QUEUE_CAPACITY; i++)
        add_job(1, 100); /* the queue is full */

    job_spec_t sp = spec_for("lordz");
    cron_register(&s, &sp, 10, 0);
    cron_tick(&s, 0);
    CHECK(s.njobs == QUEUE_CAPACITY && s.crons[0].runs == 0); /* skipped, and not counted as a run */

    s.jobs[0]->state = JOB_COMPLETED; /* room again */
    cron_tick(&s, 5);
    CHECK(s.njobs == QUEUE_CAPACITY); /* not due yet: the skipped run is not made up */
    cron_tick(&s, 10);
    CHECK(s.njobs == QUEUE_CAPACITY + 1 && s.crons[0].runs == 1);
    puts("ok  a full queue skips that run, the schedule goes on");
}

int main(void)
{
    void (*tests[])(void) = {test_first_copy_at_once_then_every_period, test_copies_look_like_the_template,
                             test_runs_overlap_and_catch_up_is_not_a_burst, test_event_to_the_owner,
                             test_templates_are_numbered_separately, test_full_queue_skips_a_run};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
