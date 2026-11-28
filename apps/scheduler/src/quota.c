#include "quota.h"

#include <string.h>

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
