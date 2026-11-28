#include "quota.h"

#include <string.h>

#include "log.h"

uint32_t quota_cluster_cores(const sched_t *s)
{
    uint32_t total = 0;
    for (size_t i = 0; i < s->nworkers; i++)
        if (s->workers[i]->state != WORKER_DEAD)
            total += s->workers[i]->cores_total;
    return total;
}

uint32_t quota_user_cores(const sched_t *s, const char *user)
{
    uint32_t held = 0;
    for (size_t i = 0; i < s->njobs; i++)
        if (s->jobs[i]->state == JOB_RUNNING && strcmp(s->jobs[i]->owner, user) == 0)
            held += s->jobs[i]->cores;
    return held;
}

bool quota_user_over(const sched_t *s, const char *user)
{
    uint64_t total = quota_cluster_cores(s);
    if (total == 0)
        return false;
    /* held / total > 50%  <=>  held * 100 > 50 * total (exactly 50% is not over) */
    return (uint64_t)quota_user_cores(s, user) * 100 > (uint64_t)QUOTA_PERCENT * total;
}

bool quota_skips(const sched_t *s, const job_t *j, job_t *const *order, size_t n,
                 const job_t **favored)
{
    if (!quota_user_over(s, j->owner))
        return false;
    for (size_t k = 0; k < n; k++)
    {
        const job_t *other = order[k];
        if (other->state == JOB_QUEUED && strcmp(other->owner, j->owner) != 0 &&
            !quota_user_over(s, other->owner))
        {
            *favored = other;
            return true;
        }
    }
    return false; /* nobody else is waiting: nothing changes */
}

void quota_pass_begin(sched_t *s)
{
    memcpy(s->skips_before, s->skips_now, s->nskips_now * sizeof s->skips_now[0]);
    s->nskips_before = s->nskips_now;
    s->nskips_now = 0;
}

void quota_note_skip(sched_t *s, const job_t *skipped, const job_t *favored)
{
    if (s->nskips_now < MAX_SKIP_PAIRS)
        s->skips_now[s->nskips_now++] = (skip_pair_t){skipped->id, favored->id};

    for (size_t i = 0; i < s->nskips_before; i++)
        if (s->skips_before[i].skipped == skipped->id && s->skips_before[i].favored == favored->id)
            return; /* the last pass skipped this very pair already: it has been said */

    log_line(SCHED_LOG_TAG, "Skipping Job %u (user %s, quota exceeded) in favor of Job %u (user %s)",
             skipped->id, skipped->owner, favored->id, favored->owner);
}
