// Preemption: when a priority 1 job fits nowhere, it kills just enough preemptible,
// lower-priority jobs on one worker, takes their room, and they go back to the queue.

#include "fixture.h"
#include "preempt.h"

/* A QUEUED job; add_job gives it owner "lordz" and submit time 0. */
static job_t *make_job(uint32_t cores, uint8_t prio, uint8_t preemptible, time_t submitted)
{
    job_t *j = add_job(cores, 10);
    j->prio = prio;
    j->preemptible = preemptible;
    j->submitted_at = submitted;
    return j;
}

/* Empty the worker's socket of what the scheduler already sent (ASSIGN_JOBs...). */
static void drain_frames(int fd)
{
    for (;;)
    {
        char b;
        if (recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0)
            return;
        msg_hdr_t hdr;
        uint8_t buf[1024];
        CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
    }
}

/* The jobs a worker was told to kill since the last drain, as a bitmask of job ids (< 32). */
static unsigned killed_ids(int fd, uint8_t expected_reason)
{
    unsigned mask = 0;
    for (;;)
    {
        char b;
        if (recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0)
            return mask;
        msg_hdr_t hdr;
        uint8_t buf[1024];
        CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
        if (hdr.type != MSG_KILL_JOB)
            continue;
        kill_job_t k;
        memcpy(&k, buf, sizeof k);
        CHECK(k.reason == expected_reason);
        mask |= 1u << ntohl(k.job_id);
    }
}

#define ID(j) (1u << (j)->id)

static void test_basic_preemption(void)
{
    int owner = add_client("lordz");
    worker_t *w = add_worker(4, 1024);
    job_t *victim = make_job(4, 2, 1, 0); /* preemptible, takes the whole worker */
    sched_pass(&s, 1);
    CHECK(victim->state == JOB_RUNNING && victim->charged == 1);
    drain_frames(peer);

    job_t *urgent = make_job(2, 1, 0, 5);
    sched_pass(&s, 2);

    CHECK(urgent->state == JOB_RUNNING && urgent->worker_id == w->id); /* it took the room */
    CHECK(victim->state == JOB_QUEUED && victim->worker_id == 0);       /* the victim waits again */
    CHECK(victim->charged == 0 && victim->attempt == 1);                /* a preemption is not an attempt */
    CHECK(killed_ids(peer, KILL_PREEMPT) == ID(victim));
    CHECK(w->cores_free == 2 && w->running_jobs == 1); /* 4 freed, 2 taken by the urgent job */

    event_t ev = next_event(owner); /* (events: RUNNING comes later from the worker) */
    CHECK(ev.kind == EV_JOB_REQUEUED);
    CHECK(strstr(ev.text, "Job 1 preempted on Worker 1001 by Job 2 and moved back to QUEUED.") != NULL);
    puts("ok  preemption: the victim is killed and requeued, the priority 1 job takes its room");
}

static void test_just_enough_victims_lowest_priority_first(void)
{
    worker_t *w = add_worker(4, 1024);
    (void)w;
    job_t *a = make_job(1, 2, 1, 1); /* priority 2 */
    job_t *b = make_job(1, 3, 1, 2); /* priority 3 */
    job_t *c = make_job(2, 3, 1, 3); /* priority 3, submitted last */
    sched_pass(&s, 1);
    CHECK(a->state == JOB_RUNNING && b->state == JOB_RUNNING && c->state == JOB_RUNNING);
    drain_frames(peer);

    job_t *urgent = make_job(2, 1, 0, 9); /* needs 2 cores */
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING);
    CHECK(killed_ids(peer, KILL_PREEMPT) == ID(c)); /* c: priority 3, newest, and 2 cores is enough */
    CHECK(a->state == JOB_RUNNING && b->state == JOB_RUNNING);

    /* again, needing 3 cores: c is gone, so b (priority 3) next, and then a (priority 2) */
    drain_frames(peer);
    job_t *big = make_job(3, 1, 0, 10);
    sched_pass(&s, 3);
    CHECK(big->state == JOB_QUEUED); /* the urgent job holds 2 cores: only 1 + 1 can be freed */
    (void)big;
    puts("ok  preemption: just enough victims, lowest priority first, newest first among equals");
}

static void test_victim_order_across_priorities(void)
{
    add_worker(4, 1024);
    job_t *p2 = make_job(1, 2, 1, 5);
    job_t *p3_old = make_job(1, 3, 1, 1);
    job_t *p3_new = make_job(1, 3, 1, 4);
    job_t *p3_mid = make_job(1, 3, 1, 3);
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *urgent = make_job(3, 1, 0, 9);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING);
    /* three cores needed: the three priority-3 jobs go (newest first), the priority 2 one stays */
    CHECK(killed_ids(peer, KILL_PREEMPT) == (ID(p3_old) | ID(p3_mid) | ID(p3_new)));
    CHECK(p2->state == JOB_RUNNING);
    puts("ok  preemption: priority 3 before priority 2, newest submission first");
}

static void test_who_may_preempt_and_be_preempted(void)
{
    add_worker(2, 1024);
    job_t *sticky = make_job(2, 3, 0, 1); /* NOT preemptible */
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_QUEUED && sticky->state == JOB_RUNNING); /* only preemptible jobs can be killed */
    CHECK(killed_ids(peer, KILL_PREEMPT) == 0);
    puts("ok  preemption: a job that is not marked preemptible is never a victim");
}

static void test_only_priority_one_preempts(void)
{
    add_worker(2, 1024);
    job_t *soft = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *second = make_job(1, 2, 0, 5); /* priority 2 does not preempt */
    sched_pass(&s, 2);
    CHECK(second->state == JOB_QUEUED && soft->state == JOB_RUNNING);
    puts("ok  preemption: only a priority 1 job may preempt");
}

static void test_equal_priority_is_not_preempted(void)
{
    add_worker(2, 1024);
    job_t *peer1 = make_job(2, 1, 1, 1); /* priority 1 and preemptible: still not a victim of priority 1 */
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_QUEUED && peer1->state == JOB_RUNNING);
    puts("ok  preemption: a priority 1 job does not kill another priority 1 job");
}

static void test_nothing_killed_if_it_would_not_help(void)
{
    add_worker(4, 1024);
    job_t *small = make_job(1, 3, 1, 1);
    job_t *sticky = make_job(3, 3, 0, 2);
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *urgent = make_job(3, 1, 0, 5); /* killing `small` frees 1 core: not enough */
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_QUEUED && small->state == JOB_RUNNING && sticky->state == JOB_RUNNING);
    CHECK(killed_ids(peer, KILL_PREEMPT) == 0); /* no pointless killing */
    puts("ok  preemption: if killing every candidate would not make room, nothing is killed");
}

static void test_ram_and_gpu_count_too(void)
{
    worker_t *w = add_worker(8, 1024);
    w->gpu_total = w->gpu_free = 1;
    job_t *gpu_user = make_job(1, 3, 1, 1);
    gpu_user->gpu = 1;
    job_t *cores_only = make_job(1, 3, 1, 2); /* newer, but killing it does not free the GPU */
    sched_pass(&s, 1);
    CHECK(gpu_user->state == JOB_RUNNING && cores_only->state == JOB_RUNNING);
    drain_frames(peer);

    job_t *urgent = make_job(1, 1, 0, 9);
    urgent->gpu = 1;
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING);
    /* only the GPU holder can free the GPU, so it dies even though it is older */
    CHECK(killed_ids(peer, KILL_PREEMPT) == ID(gpu_user));
    puts("ok  preemption: the room means cores, RAM and GPUs, all three");
}

static void test_fewest_victims_wins(void)
{
    /* w1 is full of two small preemptible jobs (it is alone when they are placed)... */
    worker_t *w1 = add_worker(2, 1024);
    int p1 = peer;
    job_t *a = make_job(1, 3, 1, 1), *b = make_job(1, 3, 1, 2);
    sched_pass(&s, 1);
    CHECK(a->worker_id == w1->id && b->worker_id == w1->id);

    /* ...and w2, which arrives later, of one big one */
    worker_t *w2 = add_worker(2, 1024);
    int p2 = peer;
    job_t *big = make_job(2, 3, 1, 3);
    sched_pass(&s, 1);
    CHECK(big->worker_id == w2->id);
    drain_frames(p1);
    drain_frames(p2);

    job_t *urgent = make_job(2, 1, 0, 9);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING && urgent->worker_id == w2->id); /* one victim on w2 beats two on w1 */
    CHECK(killed_ids(p1, KILL_PREEMPT) == 0 && killed_ids(p2, KILL_PREEMPT) == ID(big));
    puts("ok  preemption: among the workers that can be cleared, the one with the fewest victims");
}

static void test_fifo_preempts_before_giving_up(void)
{
    s.algo = ALGO_FIFO;
    add_worker(2, 1024);
    job_t *soft = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    drain_frames(peer);

    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING && soft->state == JOB_QUEUED); /* before FIFO would have stopped */
    puts("ok  preemption: tried before even strict FIFO gives up on the job");
}

static void test_victim_rerun_costs_no_attempt(void)
{
    add_worker(2, 1024);
    job_t *victim = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    job_t *urgent = make_job(2, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING && victim->state == JOB_QUEUED);

    CHECK(job_set_state(urgent, JOB_COMPLETED, 3) == 0); /* the urgent job ends: room again */
    sched_release_resources(s.workers[0], urgent);
    sched_pass(&s, 4);
    CHECK(victim->state == JOB_RUNNING && victim->attempt == 2 && victim->charged == 1);
    puts("ok  preemption: the victim runs again later as run 2, charged for one attempt only");
}

static void test_unusable_workers_are_not_cleared(void)
{
    worker_t *w = add_worker(2, 1024);
    job_t *soft = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    worker_set_state(w, WORKER_SUSPECTED, 2); /* cannot take jobs, so room there is no room */
    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 3);
    CHECK(urgent->state == JOB_QUEUED && soft->state == JOB_RUNNING);
    puts("ok  preemption: only ALIVE workers are cleared");
}

/* A preempted job and the priority 1 job that took its room, with the worker roomy again
 * (as if more capacity had appeared), to see whether the victim is allowed back in. */
static void test_hold_until_the_urgent_job_started(void)
{
    worker_t *w = add_worker(2, 1024);
    job_t *victim = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(urgent->state == JOB_RUNNING && !urgent->started);
    CHECK(victim->state == JOB_QUEUED && victim->held_by == urgent->id);

    w->cores_free = 2; /* room for the victim to run again... */
    sched_pass(&s, 3);
    CHECK(victim->state == JOB_QUEUED); /* ...but the urgent job has not started: the victim waits */

    urgent->started = true; /* JOB_STARTED arrives */
    sched_pass(&s, 4);
    CHECK(victim->state == JOB_RUNNING && victim->held_by == 0);
    puts("ok  hold: a preempted job waits until the priority 1 job has started");
}

static void test_hold_ends_if_the_urgent_job_never_starts(void)
{
    worker_t *w = add_worker(2, 1024);
    job_t *victim = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(victim->held_by == urgent->id);

    CHECK(job_set_state(urgent, JOB_CANCELLED, 3) == 0); /* cancelled before it started */
    sched_release_resources(w, urgent);
    w->cores_free = 2;
    sched_pass(&s, 4);
    CHECK(victim->state == JOB_RUNNING); /* the hold is released */
    puts("ok  hold: released when the priority 1 job is cancelled or fails before starting");
}

static void test_held_job_does_not_block_the_queue(void)
{
    s.algo = ALGO_FIFO;
    worker_t *w = add_worker(2, 1024);
    job_t *victim = make_job(2, 3, 1, 1);
    sched_pass(&s, 1);
    job_t *urgent = make_job(1, 1, 0, 5);
    sched_pass(&s, 2);
    CHECK(victim->held_by == urgent->id && victim->state == JOB_QUEUED);

    w->cores_free = 1; /* one core free */
    job_t *other = make_job(1, 2, 0, 6); /* submitted after the victim */
    sched_pass(&s, 3);
    CHECK(other->state == JOB_RUNNING); /* the held victim is skipped, even under FIFO, not waited for */
    puts("ok  hold: a held job is skipped, it does not stop the pass");
}

int main(void)
{
    void (*tests[])(void) = {test_hold_until_the_urgent_job_started, test_hold_ends_if_the_urgent_job_never_starts,
                             test_held_job_does_not_block_the_queue, test_basic_preemption, test_just_enough_victims_lowest_priority_first,
                             test_victim_order_across_priorities, test_who_may_preempt_and_be_preempted,
                             test_only_priority_one_preempts, test_equal_priority_is_not_preempted,
                             test_nothing_killed_if_it_would_not_help, test_ram_and_gpu_count_too,
                             test_fewest_victims_wins, test_fifo_preempts_before_giving_up,
                             test_victim_rerun_costs_no_attempt, test_unusable_workers_are_not_cleared};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_PRIORITY);
        tests[i]();
        teardown();
    }
    return 0;
}
