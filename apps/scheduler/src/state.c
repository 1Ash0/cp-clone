#include "state.h"

#include <stdio.h>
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
    w->last_heartbeat_ms = (int64_t)now * 1000;
    w->cores_total = w->cores_free = cores;
    w->ram_total_mb = w->ram_free_mb = ram_mb;
    w->gpu_total = w->gpu_free = gpu;
}

int worker_set_state_why(worker_t *w, worker_state_t to, time_t now, const char *why)
{
    if (!worker_transition_valid(w->state, to))
    {
        log_line(SCHED_LOG_TAG, "Worker %u: invalid transition %s -> %s rejected",
                 w->id, worker_state_str(w->state), worker_state_str(to));
        return -1;
    }
    log_line(SCHED_LOG_TAG, "Worker %u -> %s (%s)", w->id, worker_state_str(to), why);
    w->state = to;
    w->state_since = now;
    return 0;
}

int worker_set_state(worker_t *w, worker_state_t to, time_t now)
{
    const char *why = to == WORKER_SUSPECTED ? "missed heartbeat"
                    : to == WORKER_ALIVE     ? "heartbeat received"
                    : to == WORKER_DRAINING  ? "draining"
                                             : "gone";
    return worker_set_state_why(w, to, now, why);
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
    free(j->ckpt);
    j->ckpt = NULL;
    j->ckpt_size = 0;
}

int job_move(job_t *j, job_state_t to, time_t now)
{
    if (!job_transition_valid(j->state, to))
    {
        log_line(SCHED_LOG_TAG, "Job %u: invalid transition %s -> %s rejected",
                 j->id, job_state_str(j->state), job_state_str(to));
        return -1;
    }
    j->state = to;
    j->state_since = now;
    return 0;
}

int job_set_state(job_t *j, job_state_t to, time_t now)
{
    job_state_t from = j->state;
    if (job_move(j, to, now) < 0)
        return -1;
    log_line(SCHED_LOG_TAG, "Job %u %s -> %s", j->id, job_state_str(from), job_state_str(to));
    return 0;
}

/* ---------- a worker's cache, as the scheduler knows it ---------- */

bool worker_has_hash(const worker_t *w, const char *hash)
{
    for (size_t i = 0; i < w->nhashes; i++)
        if (strcmp(w->hashes[i], hash) == 0)
            return true;
    return false;
}

int worker_add_hash(worker_t *w, const char *hash)
{
    if (worker_has_hash(w, hash))
        return 0;
    if (w->nhashes == w->chashes)
    {
        size_t ncap = w->chashes ? w->chashes * 2 : 8;
        char(*nh)[HASH_HEX_LEN] = realloc(w->hashes, ncap * sizeof *nh);
        if (!nh)
            return -1;
        w->hashes = nh;
        w->chashes = ncap;
    }
    snprintf(w->hashes[w->nhashes++], HASH_HEX_LEN, "%s", hash);
    return 0;
}

void worker_drop_hash(worker_t *w, const char *hash)
{
    for (size_t i = 0; i < w->nhashes; i++)
        if (strcmp(w->hashes[i], hash) == 0)
        {
            memcpy(w->hashes[i], w->hashes[--w->nhashes], HASH_HEX_LEN);
            return;
        }
}

int worker_set_hashes(worker_t *w, const sha1_hex_t *list, size_t n)
{
    w->nhashes = 0;
    for (size_t i = 0; i < n; i++)
    {
        char hash[HASH_HEX_LEN];
        memcpy(hash, list[i].hex, sizeof hash);
        hash[HASH_HEX_LEN - 1] = '\0'; /* a wire string: never trust the terminator */
        if (worker_add_hash(w, hash) < 0)
            return -1;
    }
    return 0;
}

void worker_free(worker_t *w)
{
    free(w->hashes);
    w->hashes = NULL;
    w->nhashes = w->chashes = 0;
}
