#include "jobs.h"

#include <arpa/inet.h>
#include <stdio.h>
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

/* First worker that fits. The load-aware tie-break comes in step 9. */
static worker_t *pick_worker(sched_t *s, const job_t *j)
{
    for (size_t i = 0; i < s->nworkers; i++)
        if (fits(s->workers[i], j))
            return s->workers[i];
    return NULL;
}

/* Reserve the worker's resources, mark the job RUNNING, tell the worker. */
static void assign(job_t *j, worker_t *w, time_t now)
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

    log_line(SCHED_LOG_TAG, "Job %u -> worker %u (%u cores, %uMB free after)",
             j->id, w->id, w->cores_free, w->ram_free_mb);
    conn_send(w->conn, MSG_ASSIGN_JOB, 0, &a, sizeof a);
}

/* Oldest job first. If the oldest one does not fit anywhere it holds back
 * everything behind it: strict FIFO. Step 6 refines this and adds PRIORITY. */
void sched_pass(sched_t *s, time_t now)
{
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *j = s->jobs[i];
        if (j->state != JOB_QUEUED)
            continue;
        worker_t *w = pick_worker(s, j);
        if (!w)
            break;
        assign(j, w, now);
    }
}
