#include "jobs.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"

/* Can this worker take the job right now? */
static bool fits(const worker_t *w, const job_t *j)
{
    return w->state == WORKER_ALIVE && w->conn != NULL &&
           w->id != j->excluded_worker &&
           w->cores_free >= j->cores &&
           w->ram_free_mb >= j->ram_mb &&
           w->gpu_free >= j->gpu;
}

/* First worker that fits; *qualified is how many did, so the log can say why
 * this one. The load-aware tie-break comes in step 9. */
static worker_t *pick_worker(sched_t *s, const job_t *j, size_t *qualified)
{
    worker_t *first = NULL;
    *qualified = 0;
    for (size_t i = 0; i < s->nworkers; i++)
    {
        if (!fits(s->workers[i], j))
            continue;
        if (!first)
            first = s->workers[i];
        (*qualified)++;
    }
    return first;
}

/* Reserve the worker's resources, mark the job RUNNING, tell the worker. */
static void assign(job_t *j, worker_t *w, size_t qualified, time_t now)
{
    if (job_set_state(j, JOB_RUNNING, now) < 0)
        return;
    j->attempt++;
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
    a.binary_mode = BIN_PATH_COMMAND; /* file transfer comes with caching */

    if (qualified == 1)
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (the only worker with enough free cores, RAM and GPU)",
                 j->id, w->id);
    else
        log_line(SCHED_LOG_TAG, "Job %u -> Worker %u (first of %zu qualifying workers)",
                 j->id, w->id, qualified);
    conn_send(w->conn, MSG_ASSIGN_JOB, 0, &a, sizeof a);
}

/* PRIORITY only: every AGING_INTERVAL_SEC spent QUEUED improves the
 * priority by one level (a lower number is better), but never past 1. */
static uint8_t effective_prio(const job_t *j, time_t now)
{
    long steps = (long)((now - j->state_since) / AGING_INTERVAL_SEC);
    long eff = (long)j->prio - steps;
    return eff < 1 ? 1 : (uint8_t)eff;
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
static entry_t *order_queue(const sched_t *s, time_t now, size_t *count)
{
    entry_t *list = malloc((s->njobs ? s->njobs : 1) * sizeof *list);
    if (!list)
        return NULL;

    size_t n = 0;
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *j = s->jobs[i];
        if (j->state == JOB_QUEUED)
            list[n++] = (entry_t){j, s->algo == ALGO_PRIORITY ? effective_prio(j, now) : 0};
    }
    qsort(list, n, sizeof *list, by_order);
    *count = n;
    return list;
}

/* The whole scheduling pass, in one place: order the queue, then for each
 * job match a worker and start it. Later features add their checks to this
 * function at the point the spec names. */
void sched_pass(sched_t *s, time_t now)
{
    size_t n = 0;
    entry_t *queue = order_queue(s, now, &n);
    if (!queue)
    {
        log_line(SCHED_LOG_TAG, "Out of memory in the scheduling pass");
        return;
    }

    for (size_t i = 0; i < n; i++)
    {
        job_t *j = queue[i].job;

        /* (the preempted-job hold and the user quota checks go here) */

        size_t qualified;
        worker_t *w = pick_worker(s, j, &qualified);
        if (w)
        {
            assign(j, w, qualified, now);
            continue;
        }

        /* No worker qualifies. (Preemption for priority 1 jobs goes here.)
         * FIFO: the oldest job blocks everything behind it, so stop.
         * PRIORITY: move on to the next job. */
        if (s->algo == ALGO_FIFO)
            break;
    }
    free(queue);
}
