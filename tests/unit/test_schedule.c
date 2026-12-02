// Scheduling pass: a job that fits is assigned and its resources reserved;
// one that does not fit waits, and holds back the jobs behind it (FIFO).
// Each worker sits on one end of a socketpair so the test can read the
// ASSIGN_JOB that the pass sends.

#include "fixture.h"

/* 1 if a frame is waiting on the worker's socket, 0 if not. */
static int frame_waiting(void)
{
    char b;
    return recv(peer, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 1;
}

static void test_fit_and_block(void)
{
    add_worker(2, 512);
    job_t *a = add_job(1, 100);
    job_t *big = add_job(4, 100); /* needs more cores than the worker has */
    job_t *small = add_job(1, 100);

    sched_pass(&s, 0);

    CHECK(a->state == JOB_RUNNING && a->attempt == 1 && a->worker_id == s.workers[0]->id);
    CHECK(s.workers[0]->cores_free == 1 && s.workers[0]->ram_free_mb == 412);
    CHECK(s.workers[0]->running_jobs == 1);

    msg_hdr_t hdr;
    assign_job_t msg;
    CHECK(recv_msg(peer, &hdr, &msg, sizeof msg) == 0);
    CHECK(hdr.type == MSG_ASSIGN_JOB && hdr.length == sizeof msg);
    CHECK(ntohl(msg.job_id) == a->id && strcmp(msg.command, "ls") == 0);
    CHECK(msg.binary_mode == BIN_PATH_COMMAND);
    puts("ok  job that fits is assigned, resources reserved");

    CHECK(big->state == JOB_QUEUED);
    CHECK(small->state == JOB_QUEUED); /* would fit, but FIFO keeps it behind `big` */
    CHECK(!frame_waiting());
    puts("ok  job that does not fit waits and blocks the queue");
}

static void test_worker_rules(void)
{
    worker_t *w = s.workers[0];
    /* One core is still free after the first job. */
    job_t *big = s.jobs[1], *small = s.jobs[2];
    big->cores = 1; /* shrink it so it fits */

    worker_set_state(w, WORKER_SUSPECTED, 0);
    sched_pass(&s, 0);
    CHECK(big->state == JOB_QUEUED); /* only ALIVE workers get jobs */

    worker_set_state(w, WORKER_ALIVE, 0);
    big->excluded_worker = w->id;
    sched_pass(&s, 0);
    CHECK(big->state == JOB_RUNNING); /* excluded, but no other worker qualifies: it may go back */
    puts("ok  suspected workers are skipped; an excluded one is used only when nobody else qualifies");
    job_set_state(big, JOB_QUEUED, 0);   /* put it back for the checks below */
    w->cores_free += big->cores;
    w->ram_free_mb += big->ram_mb;
    w->running_jobs--;

    big->excluded_worker = 0;
    sched_pass(&s, 0);
    CHECK(big->state == JOB_RUNNING && small->state == JOB_QUEUED); /* no cores left for small */
    puts("ok  queue order is kept when capacity runs out");
}

/* A job that has been QUEUED since `queued_at` with the given priority. */
static job_t *add_prio_job(uint8_t prio, uint32_t cores, time_t queued_at)
{
    job_t *j = add_job(cores, 100);
    j->prio = prio;
    j->submitted_at = j->state_since = queued_at;
    return j;
}

static void test_priority_order(void)
{
    add_worker(1, 512); /* room for exactly one job at a time */
    job_t *low = add_prio_job(3, 1, 0);
    job_t *top = add_prio_job(1, 1, 0);
    job_t *mid = add_prio_job(2, 1, 0);

    sched_pass(&s, 0);
    CHECK(top->state == JOB_RUNNING);
    CHECK(low->state == JOB_QUEUED && mid->state == JOB_QUEUED);
    puts("ok  PRIORITY: priority 1 goes first");
}

static void test_same_priority_older_first(void)
{
    add_worker(1, 512);
    job_t *newer = add_prio_job(2, 1, 5);
    job_t *older = add_prio_job(2, 1, 1);

    sched_pass(&s, 6);
    CHECK(older->state == JOB_RUNNING && newer->state == JOB_QUEUED);
    puts("ok  PRIORITY: same priority, older submission first");
}

static void test_aging(void)
{
    add_worker(1, 512);
    job_t *old_low = add_prio_job(3, 1, 0);   /* waited 20 s: 3 -> 1 */
    job_t *fresh_mid = add_prio_job(2, 1, 15); /* waited 5 s: still 2 */

    sched_pass(&s, 20);
    CHECK(old_low->state == JOB_RUNNING && fresh_mid->state == JOB_QUEUED);
    puts("ok  PRIORITY: aging lifts a long-waiting job");
}

static void test_aging_is_announced_once_per_step(void)
{
    job_t *j = add_prio_job(3, 1, 0); /* no worker: it just waits */
    sched_pass(&s, 5);
    CHECK(j->aged_prio == 3);  /* nothing to announce yet */
    sched_pass(&s, 10);
    CHECK(j->aged_prio == 2);  /* "Job 1 aged: priority 3 -> 2 after 10s in the queue" */
    sched_pass(&s, 14);
    CHECK(j->aged_prio == 2);  /* the same step is not announced twice */
    sched_pass(&s, 20);
    CHECK(j->aged_prio == 1);
    sched_pass(&s, 500);
    CHECK(j->aged_prio == 1 && j->prio == 3); /* the floor; the stored priority never changes */
    puts("ok  PRIORITY: each aging step is announced once and the stored priority is kept");
}

static void test_aging_floor(void)
{
    add_worker(1, 512);
    job_t *fresh_top = add_prio_job(1, 1, 999);
    job_t *ancient = add_prio_job(2, 1, 0); /* waited 1000 s: bottoms out at 1, not below */

    sched_pass(&s, 1000);
    CHECK(ancient->state == JOB_RUNNING && fresh_top->state == JOB_QUEUED); /* tie at 1: older wins */
    puts("ok  PRIORITY: aging stops at priority 1");
}

static void test_priority_moves_on(void)
{
    add_worker(2, 512);
    job_t *big = add_prio_job(1, 4, 0); /* first in order, fits nowhere */
    job_t *small = add_prio_job(3, 1, 0);

    sched_pass(&s, 0);
    CHECK(big->state == JOB_QUEUED);
    CHECK(small->state == JOB_RUNNING); /* PRIORITY skips ahead; FIFO would not */
    puts("ok  PRIORITY: a job that does not fit does not block the rest");
}

static void test_fifo_ignores_priority(void)
{
    add_worker(1, 512);
    job_t *first = add_prio_job(3, 1, 0); /* submitted first, lowest priority */
    job_t *second = add_prio_job(1, 1, 1);

    sched_pass(&s, 50); /* long enough that aging would have mattered */
    CHECK(first->state == JOB_RUNNING && second->state == JOB_QUEUED);
    puts("ok  FIFO: submission order, priority and aging ignored");
}

/* Which worker did the job land on? */
static uint32_t placed_on(const job_t *j)
{
    return j->state == JOB_RUNNING ? j->worker_id : 0;
}

static void test_idle_beats_busy(void)
{
    worker_t *busy = add_worker(4, 512);
    worker_t *idle = add_worker(4, 512);
    busy->running_jobs = 1;
    busy->cpu_load_pct = 0; /* even a quieter CPU does not make up for already running a job */
    idle->cpu_load_pct = 90;

    job_t *j = add_job(1, 100);
    sched_pass(&s, 0);
    CHECK(placed_on(j) == idle->id);
    puts("ok  load-aware: an idle worker beats a busy one");
}

static void test_lower_cpu_wins(void)
{
    worker_t *a = add_worker(4, 512), *b = add_worker(4, 512), *c = add_worker(4, 512);
    a->cpu_load_pct = 61;
    b->cpu_load_pct = 8;
    c->cpu_load_pct = 30;

    job_t *j = add_job(1, 100);
    sched_pass(&s, 0);
    CHECK(placed_on(j) == b->id);
    puts("ok  load-aware: among idle workers the lower CPU load wins");
}

static void test_fewer_jobs_then_lowest_id(void)
{
    worker_t *a = add_worker(8, 512), *b = add_worker(8, 512);
    a->running_jobs = b->running_jobs = 1; /* both busy, same load... */
    a->cpu_load_pct = b->cpu_load_pct = 40;
    a->running_jobs = 3;                   /* ...but a runs more */

    job_t *first = add_job(1, 100);
    sched_pass(&s, 0);
    CHECK(placed_on(first) == b->id); /* fewer running jobs */

    a->running_jobs = b->running_jobs = 2; /* now identical in every way */
    job_t *second = add_job(1, 100);
    sched_pass(&s, 0);
    CHECK(placed_on(second) == a->id); /* a tie goes to the lowest ID */
    puts("ok  load-aware: fewer running jobs, then the lowest ID");
}

static void test_load_cannot_override_fit(void)
{
    worker_t *quiet_small = add_worker(1, 512);
    worker_t *loaded_big = add_worker(8, 512);
    quiet_small->cpu_load_pct = 0;
    loaded_big->cpu_load_pct = 99;

    job_t *j = add_job(4, 100); /* only the big worker has the cores */
    sched_pass(&s, 0);
    CHECK(placed_on(j) == loaded_big->id);
    puts("ok  load-aware: only workers that qualify are compared");
}

/* ---- the program already being cached ---- */

#define PROGRAM_HASH "abababababababababababababababababababab"

/* A job that runs a file with this hash. */
static job_t *program_job_with_hash(void)
{
    job_t *j = add_job(1, 100);
    j->has_file = true;
    snprintf(j->hash, sizeof j->hash, "%s", PROGRAM_HASH);
    j->file_size = 1000;
    snprintf(j->command, sizeof j->command, "/nonexistent/prog"); /* never opened: the cached copy is used */
    return j;
}

static void test_cached_worker_wins_among_idle(void)
{
    worker_t *plain = add_worker(4, 512), *has_it = add_worker(4, 512);
    plain->cpu_load_pct = 5;   /* quieter... */
    has_it->cpu_load_pct = 90; /* ...but only the other one needs no transfer */
    worker_add_hash(has_it, PROGRAM_HASH);

    job_t *j = program_job_with_hash();
    sched_pass(&s, 0);
    CHECK(placed_on(j) == has_it->id);
    puts("ok  cached: between two idle workers, the one with the program wins, whatever the CPU says");
}

static void test_idle_without_the_program_beats_busy_with_it(void)
{
    worker_t *idle = add_worker(4, 512), *busy = add_worker(4, 512);
    busy->running_jobs = 1;
    worker_add_hash(busy, PROGRAM_HASH);

    job_t *j = program_job_with_hash();
    sched_pass(&s, 0);
    CHECK(placed_on(j) == idle->id);
    puts("ok  cached: an idle worker without the program still beats a busy one that has it");
}

static void test_cached_worker_wins_among_busy(void)
{
    worker_t *a = add_worker(4, 512), *b = add_worker(4, 512);
    a->running_jobs = b->running_jobs = 1;
    a->cpu_load_pct = 10;
    b->cpu_load_pct = 80;
    worker_add_hash(b, PROGRAM_HASH);

    job_t *j = program_job_with_hash();
    sched_pass(&s, 0);
    CHECK(placed_on(j) == b->id);
    puts("ok  cached: between two busy workers, the one with the program wins");
}

static void test_without_a_cached_copy_the_cpu_decides(void)
{
    worker_t *a = add_worker(4, 512), *b = add_worker(4, 512);
    a->cpu_load_pct = 60;
    b->cpu_load_pct = 20;
    job_t *j = program_job_with_hash(); /* nobody has it */
    sched_pass(&s, 0);
    CHECK(placed_on(j) == b->id);

    job_t *plain = add_job(1, 100); /* a PATH command has nothing to cache */
    worker_add_hash(a, PROGRAM_HASH);
    a->running_jobs = b->running_jobs = 0;
    a->cpu_load_pct = 10;
    b->cpu_load_pct = 70;
    sched_pass(&s, 1);
    CHECK(placed_on(plain) == a->id); /* lowest CPU: the hash on `a` means nothing for it */
    puts("ok  cached: with no cached copy, or for a bare command, the CPU rule decides as before");
}

int main(void)
{
    setup(ALGO_FIFO);
    test_fit_and_block();
    test_worker_rules();
    teardown();

    setup(ALGO_FIFO);
    test_fifo_ignores_priority();
    teardown();

    void (*priority_tests[])(void) = {test_priority_order, test_same_priority_older_first,
                                      test_aging, test_aging_is_announced_once_per_step, test_aging_floor,
                                      test_priority_moves_on};
    for (size_t i = 0; i < sizeof priority_tests / sizeof priority_tests[0]; i++)
    {
        setup(ALGO_PRIORITY); /* each test starts from an empty cluster */
        priority_tests[i]();
        teardown();
    }

    void (*choice_tests[])(void) = {test_idle_beats_busy, test_lower_cpu_wins,
                                    test_fewer_jobs_then_lowest_id, test_load_cannot_override_fit,
                                    test_cached_worker_wins_among_idle,
                                    test_idle_without_the_program_beats_busy_with_it,
                                    test_cached_worker_wins_among_busy,
                                    test_without_a_cached_copy_the_cpu_decides};
    for (size_t i = 0; i < sizeof choice_tests / sizeof choice_tests[0]; i++)
    {
        setup(ALGO_FIFO);
        choice_tests[i]();
        teardown();
    }
    return 0;
}
