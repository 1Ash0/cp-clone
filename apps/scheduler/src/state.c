#include "state.h"

#include <stdlib.h>
#include <string.h>

#include "log.h"

#define NW ((int)WORKER_DRAINING + 1)
#define NJ ((int)JOB_FAILED_PERMANENT + 1)

/* [from][to] */
static const bool worker_ok[NW][NW] = {
    [WORKER_ALIVE] = {[WORKER_SUSPECTED] = true, [WORKER_DRAINING] = true},
    [WORKER_SUSPECTED] = {[WORKER_ALIVE] = true, [WORKER_DEAD] = true},
    [WORKER_DRAINING] = {[WORKER_DEAD] = true},
    /* WORKER_DEAD: terminal */
};

static const bool job_ok[NJ][NJ] = {
    [JOB_WAITING] = {[JOB_QUEUED] = true, [JOB_CANCELLED] = true},
    [JOB_QUEUED] = {[JOB_RUNNING] = true, [JOB_CANCELLED] = true},
    [JOB_RUNNING] = {[JOB_COMPLETED] = true,
                     [JOB_FAILED] = true,
                     [JOB_CANCELLED] = true,
                     [JOB_LOST] = true,
                     [JOB_QUEUED] = true},
    [JOB_LOST] = {[JOB_QUEUED] = true, [JOB_FAILED_PERMANENT] = true},
    /* COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT: terminal */
};

bool job_state_is_final(job_state_t s)
{
    return s == JOB_COMPLETED || s == JOB_FAILED || s == JOB_CANCELLED || s == JOB_FAILED_PERMANENT;
}

bool worker_transition_valid(worker_state_t from, worker_state_t to)
{
    if ((int)from < 0 || (int)from >= NW || (int)to < 0 || (int)to >= NW)
        return false;
    return worker_ok[from][to];
}

bool job_transition_valid(job_state_t from, job_state_t to)
{
    if ((int)from < 0 || (int)from >= NJ || (int)to < 0 || (int)to >= NJ)
        return false;
    return job_ok[from][to];
}

void worker_init(worker_t *w, uint32_t id, uint32_t cores, uint32_t ram_mb,
                 uint32_t gpu, time_t now)
{
    memset(w, 0, sizeof *w);
    w->id = id;
    w->state = WORKER_ALIVE;
    w->state_since = now;
    w->registered_at = now;
    w->last_heartbeat = now;
    w->cores_total = w->cores_free = cores;
    w->ram_total_mb = w->ram_free_mb = ram_mb;
    w->gpu_total = w->gpu_free = gpu;
}

int worker_set_state(worker_t *w, worker_state_t to, time_t now)
{
    if (!worker_transition_valid(w->state, to))
    {
        log_line(SCHED_LOG_TAG, "Worker %u: invalid transition %s -> %s rejected",
                 w->id, worker_state_str(w->state), worker_state_str(to));
        return -1;
    }
    log_line(SCHED_LOG_TAG, "Worker %u %s -> %s",
             w->id, worker_state_str(w->state), worker_state_str(to));
    w->state = to;
    w->state_since = now;
    return 0;
}

void job_init(job_t *j, uint32_t id, job_state_t initial, time_t now)
{
    memset(j, 0, sizeof *j);
    j->id = id;
    j->state = initial == JOB_WAITING ? JOB_WAITING : JOB_QUEUED;
    j->state_since = now;
    j->submitted_at = now;
    ring_init(&j->log, LOG_BUFFER_BYTES);
}

void job_free(job_t *j)
{
    free(j->deps);
    j->deps = NULL;
    j->n_deps = 0;
    ring_free(&j->log);
}

int job_set_state(job_t *j, job_state_t to, time_t now)
{
    if (!job_transition_valid(j->state, to))
    {
        log_line(SCHED_LOG_TAG, "Job %u: invalid transition %s -> %s rejected",
                 j->id, job_state_str(j->state), job_state_str(to));
        return -1;
    }
    log_line(SCHED_LOG_TAG, "Job %u %s -> %s",
             j->id, job_state_str(j->state), job_state_str(to));
    j->state = to;
    j->state_since = now;
    return 0;
}
