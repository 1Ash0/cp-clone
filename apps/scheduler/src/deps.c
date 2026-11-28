#include "deps.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#include "jobs.h"
#include "log.h"

static bool contains(const uint32_t *list, uint32_t n, uint32_t id)
{
    for (uint32_t i = 0; i < n; i++)
        if (list[i] == id)
            return true;
    return false;
}

/* Append an id unless it is there already. Returns false if out of memory. */
static bool add_unique(uint32_t **list, uint32_t *n, uint32_t *cap, uint32_t id)
{
    if (contains(*list, *n, id))
        return true;
    if (*n == *cap)
    {
        uint32_t ncap = *cap ? *cap * 2 : 8;
        uint32_t *nl = realloc(*list, ncap * sizeof *nl);
        if (!nl)
            return false;
        *list = nl;
        *cap = ncap;
    }
    (*list)[(*n)++] = id;
    return true;
}

err_code_t deps_expand(const sched_t *s, const submit_t *rq, uint32_t **ids, uint32_t *count,
                       uint32_t *bad)
{
    uint32_t *list = NULL, n = 0, cap = 0;
    err_code_t err = ERR_OK;

    for (unsigned i = 0; i < rq->n_deps && err == ERR_OK; i++)
    {
        uint32_t id = ntohl(rq->dep_job[i]);
        if (!sched_find_job((sched_t *)s, id))
        {
            *bad = id;
            err = ERR_NO_SUCH_JOB;
        }
        else if (!add_unique(&list, &n, &cap, id))
            err = ERR_INTERNAL;
    }

    for (unsigned i = 0; i < rq->n_dep_groups && err == ERR_OK; i++)
    {
        uint32_t group = ntohl(rq->dep_group[i]);
        bool found = false;
        for (size_t k = 0; k < s->njobs && err == ERR_OK; k++)
            if (s->jobs[k]->group_id == group)
            {
                found = true; /* the group as it is now */
                if (!add_unique(&list, &n, &cap, s->jobs[k]->id))
                    err = ERR_INTERNAL;
            }
        if (!found && err == ERR_OK)
        {
            *bad = group;
            err = ERR_NO_SUCH_GROUP;
        }
    }

    if (err != ERR_OK)
    {
        free(list);
        return err;
    }
    *ids = list;
    *count = n;
    return ERR_OK;
}

size_t deps_pending(const sched_t *s, const job_t *j, uint32_t *out, size_t max)
{
    size_t pending = 0;
    for (uint32_t i = 0; i < j->n_deps; i++)
    {
        const job_t *d = sched_find_job((sched_t *)s, j->deps[i]);
        if (d && d->state == JOB_COMPLETED)
            continue;
        if (pending < max)
            out[pending] = j->deps[i];
        pending++;
    }
    return pending;
}

void deps_settle(sched_t *s, job_t *j, time_t now)
{
    if (j->state != JOB_WAITING)
        return;

    bool all_done = true;
    for (uint32_t i = 0; i < j->n_deps; i++)
    {
        const job_t *d = sched_find_job(s, j->deps[i]);
        if (!d)
            continue; /* cannot happen: ids were checked at submit and jobs are never removed */
        if (d->state == JOB_FAILED || d->state == JOB_FAILED_PERMANENT || d->state == JOB_CANCELLED)
        {
            if (job_set_state(j, JOB_CANCELLED, now) == 0)
                sched_event(s, j, EV_JOB_CANCELLED, "[Event] Job %u WAITING -> CANCELLED (dependency Job %u %s).",
                            j->id, d->id, job_state_str(d->state));
            return;
        }
        if (d->state != JOB_COMPLETED)
            all_done = false;
    }

    if (all_done && job_set_state(j, JOB_QUEUED, now) == 0)
        sched_event(s, j, EV_JOB_WAITING_TO_QUEUED,
                    "[Event] Job %u moved from WAITING to QUEUED (dependency satisfied).", j->id);
}

void deps_job_ended(sched_t *s, const job_t *ended, time_t now)
{
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *w = s->jobs[i];
        if (w->state != JOB_WAITING || !contains(w->deps, w->n_deps, ended->id))
            continue;

        deps_settle(s, w, now);
        if (w->state == JOB_CANCELLED)
            sched_job_finished(s, w, now); /* it is final now: its own dependents next */
    }
}
