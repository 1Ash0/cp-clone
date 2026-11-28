#include "preempt.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jobs.h"
#include "log.h"
#include "transfer.h"

/* Would `j` fit in these free resources? */
static bool room_for(uint32_t cores, uint32_t ram, uint32_t gpu, const job_t *j)
{
    return cores >= j->cores && ram >= j->ram_mb && gpu >= j->gpu;
}

/* Victims first: lowest priority (highest number), then the most recently submitted. */
static int victim_order(const void *pa, const void *pb)
{
    const job_t *a = *(job_t *const *)pa, *b = *(job_t *const *)pb;
    if (a->prio != b->prio)
        return a->prio > b->prio ? -1 : 1;
    if (a->submitted_at != b->submitted_at)
        return a->submitted_at > b->submitted_at ? -1 : 1;
    return (a->id < b->id) - (a->id > b->id);
}

/* The jobs to kill on worker `w` so that `j` fits, in the order of killing: just enough
 * of them. Fills `out` (room for s->njobs entries) and returns how many, or -1 if even
 * killing every candidate would not make room. */
static int pick_victims(const sched_t *s, const worker_t *w, const job_t *j, job_t **out)
{
    size_t n = 0;
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *v = s->jobs[i];
        /* A candidate runs here, is marked preemptible, and is strictly less important. */
        if (v->state == JOB_RUNNING && v->worker_id == w->id && v->preemptible && v->prio > j->prio)
            out[n++] = v;
    }
    qsort(out, n, sizeof *out, victim_order);

    /* Walk the candidates in that order, but only take one that frees something still
     * missing: killing a job that holds no GPU does not help a job that waits for a GPU. */
    uint32_t cores = w->cores_free, ram = w->ram_free_mb, gpu = w->gpu_free;
    size_t taken = 0;
    for (size_t k = 0; k < n; k++)
    {
        const job_t *v = out[k];
        bool helps = (cores < j->cores && v->cores > 0) || (ram < j->ram_mb && v->ram_mb > 0) ||
                     (gpu < j->gpu && v->gpu > 0);
        if (!helps)
            continue;
        out[taken++] = out[k]; /* keeps the order; taken <= k, so nothing unread is overwritten */
        cores += v->cores;
        ram += v->ram_mb;
        gpu += v->gpu;
        if (room_for(cores, ram, gpu, j))
            return (int)taken; /* no more than this */
    }
    return -1;
}

worker_t *preempt_for(sched_t *s, const job_t *j, time_t now)
{
    if (j->prio != 1 || s->njobs == 0)
        return NULL;

    job_t **victims = malloc(s->njobs * sizeof *victims);
    if (!victims)
        return NULL;

    /* The worker that needs the fewest victims; on a tie the lowest ID (table order). */
    worker_t *best = NULL;
    int best_count = 0;
    for (size_t i = 0; i < s->nworkers; i++)
    {
        worker_t *w = s->workers[i];
        if (w->state != WORKER_ALIVE || !w->conn || w->id == j->excluded_worker)
            continue;
        int count = pick_victims(s, w, j, victims);
        if (count > 0 && (!best || count < best_count))
        {
            best = w;
            best_count = count;
        }
    }
    if (!best)
    {
        free(victims);
        return NULL;
    }

    int count = pick_victims(s, best, j, victims);
    for (int k = 0; k < count; k++)
    {
        job_t *v = victims[k];

        kill_job_t kill = {.job_id = htonl(v->id), .reason = KILL_PREEMPT};
        conn_send(best->conn, MSG_KILL_JOB, 0, &kill, sizeof kill);
        sched_release_resources(best, v);
        transfers_drop_job(s, v->id); /* its program may still be on its way: stop sending it */

        log_line(SCHED_LOG_TAG, "Job %u preempted on Worker %u to make room for Job %u", v->id, best->id, j->id);
        sched_event(s, v, EV_JOB_REQUEUED, "[Event] Job %u preempted on Worker %u by Job %u and moved back to QUEUED.",
                    v->id, best->id, j->id);

        job_set_state(v, JOB_QUEUED, now);
        v->charged--; /* a preemption is not a fault: this run does not cost an attempt */
        v->worker_id = 0;
        v->held_by = j->id; /* it must not take the room straight back: see the hold in the pass */
    }
    free(victims);
    return best;
}
