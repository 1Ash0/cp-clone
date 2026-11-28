#include "cron.h"

#include <stdlib.h>
#include <string.h>

#include "jobs.h"
#include "log.h"

uint32_t cron_register(sched_t *s, const job_spec_t *spec, uint32_t every_sec, time_t now)
{
    if (s->ncrons == s->ccrons)
    {
        size_t ncap = s->ccrons ? s->ccrons * 2 : 8;
        cron_t *nc = realloc(s->crons, ncap * sizeof *nc);
        if (!nc)
            return 0;
        s->crons = nc;
        s->ccrons = ncap;
    }
    cron_t *t = &s->crons[s->ncrons++];
    memset(t, 0, sizeof *t);
    t->id = s->next_cron_id++;
    t->every_sec = every_sec;
    t->next_run = now; /* the first copy goes in immediately */
    t->spec = *spec;

    log_line(SCHED_LOG_TAG, "Cron %u registered by %s: every %us '%s'", t->id, spec->owner, every_sec,
             spec->command);
    return t->id;
}

/* One copy of the template into the normal queue. */
static void inject(sched_t *s, cron_t *t, time_t now)
{
    if (sched_queue_depth(s) >= QUEUE_CAPACITY)
    {
        /* A copy that cannot be queued is skipped, not forced in: the next one is a period away. */
        log_line(SCHED_LOG_TAG, "Cron %u: the queue is full, skipping this run", t->id);
        return;
    }
    job_t *j = jobs_create(s, &t->spec, JOB_QUEUED, now);
    if (!j)
        return;
    t->runs++;
    log_line(SCHED_LOG_TAG, "Cron %u injected Job %u (run #%u)", t->id, j->id, t->runs);
    sched_event(s, j, EV_CRON_INJECTED, "[Event] Cron %u injected Job %u (run #%u).", t->id, j->id, t->runs);
}

void cron_tick(sched_t *s, time_t now)
{
    for (size_t i = 0; i < s->ncrons; i++)
    {
        cron_t *t = &s->crons[i];
        if (t->cancelled || now < t->next_run)
            continue;

        inject(s, t, now);

        /* Keep to the rhythm. If the scheduler was stalled for several periods, do not
         * make up for them in a burst: one copy now, the next a full period from now. */
        t->next_run += t->every_sec;
        if (t->next_run <= now)
            t->next_run = now + t->every_sec;
    }
}
