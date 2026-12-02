#include "jobs.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "preempt.h"
#include "quota.h"
#include "transfer.h"

/* Can this worker take the job right now? */
static bool fits(const worker_t *w, const job_t *j)
{
    return w->state == WORKER_ALIVE && w->conn != NULL &&
           w->id != j->excluded_worker &&
           w->cores_free >= j->cores &&
           w->ram_free_mb >= j->ram_mb &&
           w->gpu_free >= j->gpu;
}

/* Is `j` held back because it was preempted and the job that took its room is still
 * starting? The hold ends as soon as that job has started, and also if it never will:
 * cancelled, failed, lost, back in the queue. */
static bool held_back(sched_t *s, job_t *j)
{
    if (!j->held_by)
        return false;
    const job_t *holder = sched_find_job(s, j->held_by);
    if (holder && holder->state == JOB_RUNNING && !holder->started)
        return true;
    j->held_by = 0;
    return false;
}

/* What settled a comparison between two qualifying workers. */
typedef enum
{
    WHY_IDLE,
    WHY_CACHED,
    WHY_CPU,
    WHY_JOBS,
    WHY_TIE
} why_t;

/* Which of two qualifying workers is the better choice: negative if a, positive
 * if b, 0 if they are equal. The tiebreakers, in this order:
 *   1. idle (no running jobs) over busy
 *   2. a worker that already has the job's program cached over one that does not (compared
 *      within the idle group and within the busy group: an idle worker without the program
 *      still beats a busy one with it)
 *   3. lower CPU load
 *   4. fewer running jobs */
static int compare_workers(const job_t *j, const worker_t *a, const worker_t *b, why_t *why)
{
    bool a_idle = a->running_jobs == 0, b_idle = b->running_jobs == 0;
    if (a_idle != b_idle)
    {
        *why = WHY_IDLE;
        return a_idle ? -1 : 1;
    }
    bool a_cached = j->has_file && worker_has_hash(a, j->hash);
    bool b_cached = j->has_file && worker_has_hash(b, j->hash);
    if (a_cached != b_cached)
    {
        *why = WHY_CACHED;
        return a_cached ? -1 : 1;
    }
    if (a->cpu_load_pct != b->cpu_load_pct)
    {
        *why = WHY_CPU;
        return a->cpu_load_pct < b->cpu_load_pct ? -1 : 1;
    }
    if (a->running_jobs != b->running_jobs)
    {
        *why = WHY_JOBS;
        return a->running_jobs < b->running_jobs ? -1 : 1;
    }
    *why = WHY_TIE;
    return 0;
}

/* The outcome of step 3 of the pass, with what the log needs to explain it. */
typedef struct
{
    size_t qualified;            /* how many workers could take the job */
    const worker_t *runner_up;   /* the best of the others, NULL if there was only one */
    bool made_room;              /* nobody qualified; room was made by preempting */
} choice_t;

/* Choose the best qualifying worker. Equal workers keep table order, so the
 * lowest ID wins a tie. NULL if nobody qualifies. */
static worker_t *pick_worker(sched_t *s, const job_t *j, choice_t *choice)
{
    worker_t *best = NULL;
    choice->qualified = 0;
    choice->runner_up = NULL;
    choice->made_room = false; /* only preempt_for's caller sets this; the caller's struct is not initialised */

    for (size_t i = 0; i < s->nworkers; i++)
    {
        worker_t *w = s->workers[i];
        if (!fits(w, j))
            continue;
        choice->qualified++;

        why_t why;
        if (!best)
            best = w;
        else if (compare_workers(j, w, best, &why) < 0)
        {
            choice->runner_up = best;
            best = w;
        }
        else if (!choice->runner_up || compare_workers(j, w, choice->runner_up, &why) < 0)
            choice->runner_up = w;
    }
    return best;
}

/* "[SCHEDULER] Job 5 -> Worker 1002 (chosen over 1001: CPU 8% vs 61%)" */
static void log_choice(const job_t *j, const worker_t *w, const choice_t *choice)
{
    const worker_t *o = choice->runner_up;
    if (choice->made_room)
    {
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (room made by preemption)", j->id, w->id);
        return;
    }
    if (!o)
    {
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (the only worker with enough free cores, RAM and GPU)",
                 j->id, w->id);
        return;
    }

    why_t why;
    compare_workers(j, w, o, &why);
    switch (why)
    {
    case WHY_IDLE:
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (chosen over %u: idle vs busy)", j->id, w->id, o->id);
        break;
    case WHY_CACHED:
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (chosen over %u: binary cached vs not cached, both %s)",
                 j->id, w->id, o->id, w->running_jobs == 0 ? "idle" : "busy");
        break;
    case WHY_CPU:
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (chosen over %u: CPU %u%% vs %u%%)",
                 j->id, w->id, o->id, w->cpu_load_pct, o->cpu_load_pct);
        break;
    case WHY_JOBS:
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (chosen over %u: %u vs %u running jobs)",
                 j->id, w->id, o->id, w->running_jobs, o->running_jobs);
        break;
    case WHY_TIE:
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (chosen over %u: no difference, lowest ID first)",
                 j->id, w->id, o->id);
        break;
    }
}

/* Reserve the worker's resources, mark the job RUNNING, tell the worker. */
static void assign(sched_t *s, job_t *j, worker_t *w, const choice_t *choice, time_t now)
{
    log_choice(j, w, choice); /* before the counters change: the comparison must see what the scheduler saw */
    if (job_set_state(j, JOB_RUNNING, now) < 0)
        return;
    j->attempt++;
    j->started = false; /* until the worker says so */
    j->held_by = 0;     /* running again: whatever held it back is over */
    j->excluded_worker = 0; /* a migration only keeps a job off its old worker for one placement */
    j->migrating = false;
    j->charged++; /* a run costs an attempt, unless it is later given back (preempted, migrated) */
    ring_clear(&j->log); /* every attempt starts its own log */
    j->worker_id = w->id;
    w->cores_free -= j->cores;
    w->ram_free_mb -= j->ram_mb;
    w->gpu_free -= j->gpu;
    w->running_jobs++;

    assign_job_t a;
    memset(&a, 0, sizeof a);
    a.job_id = htonl(j->id);
    a.attempt = j->attempt;
    snprintf(a.command, sizeof a.command, "%s", j->command);
    a.cores = htonl(j->cores);
    a.ram_mb = htonl(j->ram_mb);
    a.time_sec = htonl(j->time_sec);
    a.gpu = htonl(j->gpu);
    snprintf(a.owner, sizeof a.owner, "%s", j->owner);
    /* A program the scheduler could read goes to the worker as a file; anything else (a bare
     * command, a path we cannot read now) is run by name. */
    int program_fd = -1;
    if (j->has_file && worker_has_hash(w, j->hash))
    {
        /* Already in that worker's cache: only the hash needs to travel. */
        a.binary_mode = BIN_CACHED;
        a.file_size = pack64(j->file_size);
        memcpy(a.hash, j->hash, sizeof a.hash);
        log_line(SCHED_LOG_TAG, "Job %u: %s already cached (sha1 %.4s...) on Worker %u, not sending",
                 j->id, j->command, j->hash, w->id);
    }
    else if (j->has_file && (program_fd = transfer_open(j)) >= 0)
    {
        a.binary_mode = BIN_FILE_FOLLOWS;
        a.file_size = pack64(j->file_size);
        memcpy(a.hash, j->hash, sizeof a.hash);
    }
    else
        a.binary_mode = BIN_PATH_COMMAND;

    /* A job that saved a checkpoint in an earlier run resumes from it: the checkpoint goes to
     * the worker right behind ASSIGN_JOB, before any program bytes. */
    a.has_checkpoint = j->ckpt != NULL;
    conn_send(w->conn, MSG_ASSIGN_JOB, 0, &a, sizeof a);
    if (j->ckpt)
    {
        checkpoint_hdr_t ch = {.job_id = htonl(j->id), .number = htonl(j->ckpt_number)};
        conn_send2(w->conn, MSG_CHECKPOINT_PUSH, 0, &ch, sizeof ch, j->ckpt, j->ckpt_size);
        log_line(SCHED_LOG_TAG, "Job %u: sending checkpoint #%u (%u bytes) to Worker %u",
                 j->id, j->ckpt_number, j->ckpt_size, w->id);
    }
    if (program_fd >= 0)
    {
        transfer_begin(s, w, j, program_fd); /* the chunks follow, as the connection allows */
        /* Start sending right away. A program of up to 1 MiB is then completely queued (and the
         * worker's cache remembered) before the next job of this pass is placed, so a second job
         * for the same program, submitted right behind the first, sends only the hash. */
        transfers_pump(s);
    }
}

/* PRIORITY only: every AGING_INTERVAL_SEC spent QUEUED improves the
 * priority by one level (a lower number is better), but never past 1. */
static uint8_t effective_prio(const job_t *j, time_t now)
{
    long steps = (long)((now - j->state_since) / AGING_INTERVAL_SEC);
    long eff = (long)j->prio - steps;
    return eff < 1 ? 1 : (uint8_t)eff;
}

/* Say so in the log when waiting has improved a job's priority ("Job 7 aged: priority 3 -> 2 ...").
 * Each step is announced once; a job that goes back to the queue starts a new wait. */
static void note_aging(job_t *j, uint8_t effective, time_t now)
{
    if (j->aged_prio == 0 || j->aged_since != j->state_since)
    {
        j->aged_since = j->state_since;
        j->aged_prio = j->prio;
    }
    if (effective < j->aged_prio)
    {
        log_line(SCHED_LOG_TAG, "Job %u aged: priority %u -> %u after %lds in the queue", j->id, j->aged_prio,
                 effective, (long)(now - j->state_since));
        j->aged_prio = effective;
    }
}

/* A queued job together with the rank it is sorted by. */
typedef struct
{
    job_t *job;
    uint8_t rank;
} entry_t;

/* Lower rank first; the same rank goes to the older submission. Under FIFO
 * every rank is 0, so this is plain submission order. */
static int by_order(const void *pa, const void *pb)
{
    const entry_t *a = pa, *b = pb;
    if (a->rank != b->rank)
        return a->rank < b->rank ? -1 : 1;
    if (a->job->submitted_at != b->job->submitted_at)
        return a->job->submitted_at < b->job->submitted_at ? -1 : 1;
    return (a->job->id > b->job->id) - (a->job->id < b->job->id);
}

/* Step 1 of the pass: the QUEUED jobs (WAITING ones are ignored), in the
 * order they will be tried. Returns NULL if out of memory; free() it. */
static job_t **order_queue(const sched_t *s, time_t now, size_t *count)
{
    entry_t *list = malloc((s->njobs ? s->njobs : 1) * sizeof *list);
    job_t **jobs = malloc((s->njobs ? s->njobs : 1) * sizeof *jobs);
    if (!list || !jobs)
    {
        free(list);
        free(jobs);
        return NULL;
    }

    size_t n = 0;
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *j = s->jobs[i];
        if (j->state != JOB_QUEUED)
            continue;
        uint8_t rank = 0;
        if (s->algo == ALGO_PRIORITY)
        {
            rank = effective_prio(j, now);
            note_aging(j, rank, now);
        }
        list[n++] = (entry_t){j, rank};
    }
    qsort(list, n, sizeof *list, by_order);

    for (size_t i = 0; i < n; i++) /* the ranks did their job: keep just the order */
        jobs[i] = list[i].job;
    free(list);
    *count = n;
    return jobs;
}

/* The whole scheduling pass, in one place: order the queue, then for each
 * job match a worker and start it. Later features add their checks to this
 * function at the point the spec names. */
void sched_pass(sched_t *s, time_t now)
{
    size_t n = 0;
    quota_pass_begin(s);
    job_t **queue = order_queue(s, now, &n);
    if (!queue)
    {
        log_line(SCHED_LOG_TAG, "Out of memory in the scheduling pass");
        return;
    }

    for (size_t i = 0; i < n; i++)
    {
        job_t *j = queue[i];
        if (j->state != JOB_QUEUED)
            continue; /* started earlier in this very pass */

        /* Preempted-job hold: a job that was just preempted waits until the priority 1 job
         * that took its room has started. Otherwise it could grab the room straight back. */
        if (held_back(s, j))
            continue;

        /* User quota: a user holding more than half the cluster's cores gives way to
         * another user's waiting job, even a lower-priority one. Skipping is not
         * failing to find a worker, so even FIFO moves on to the next job. */
        const job_t *favored;
        if (quota_skips(s, j, queue, n, &favored))
        {
            quota_note_skip(s, j, favored);
            continue;
        }

        choice_t choice;
        worker_t *w = pick_worker(s, j, &choice);
        if (!w && j->excluded_worker)
        {
            /* A migrated job avoids the worker it left, but only if another one qualifies:
             * with nowhere else to go it may return to the old worker. */
            uint32_t avoided = j->excluded_worker;
            j->excluded_worker = 0;
            w = pick_worker(s, j, &choice);
            if (!w)
                j->excluded_worker = avoided;
        }
        if (w)
        {
            assign(s, j, w, &choice, now);
            continue;
        }

        /* No worker qualifies. A priority 1 job may make room by preempting preemptible
         * jobs of lower priority, and then takes the room it made. */
        worker_t *cleared = preempt_for(s, j, now);
        if (cleared)
        {
            choice_t made = {.qualified = 1, .runner_up = NULL, .made_room = true};
            assign(s, j, cleared, &made, now);
            continue;
        }

        /* Still no worker.
         * FIFO: the oldest job blocks everything behind it, so stop.
         * PRIORITY: move on to the next job. */
        if (s->algo == ALGO_FIFO)
            break;
    }
    free(queue);
}
