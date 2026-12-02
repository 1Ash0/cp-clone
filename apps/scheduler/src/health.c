#include "health.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "jobs.h"
#include "log.h"
#include "logs.h"

/* Is this job running on that worker right now? */
static bool runs_on(const job_t *j, const worker_t *w)
{
    return j->state == JOB_RUNNING && j->worker_id == w->id;
}

/* Tell the owner of every job running on `w` about it, once per user. The
 * event goes out under the first such job of each owner. */
static void warn_owners(sched_t *s, const worker_t *w, event_kind_t kind, const char *text)
{
    for (size_t i = 0; i < s->njobs; i++)
    {
        const job_t *j = s->jobs[i];
        if (!runs_on(j, w))
            continue;
        bool already = false;
        for (size_t k = 0; k < i && !already; k++)
            already = runs_on(s->jobs[k], w) && strcmp(s->jobs[k]->owner, j->owner) == 0;
        if (!already)
            sched_event(s, j, kind, "%s", text);
    }
}

/* What the worker's running jobs use right now. A figure for a job that is not
 * running on this worker (finished a moment ago, or never ours) is ignored. */
static void record_telemetry(sched_t *s, const worker_t *w, const uint8_t *entries, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        job_telemetry_t t;
        memcpy(&t, entries + i * sizeof t, sizeof t); /* the array is packed and unaligned */
        job_t *j = sched_find_job(s, ntohl(t.job_id));
        if (!j || !runs_on(j, w))
            continue;
        j->ram_used_mb = ntohl(t.ram_mb);
        if (j->ram_used_mb > j->peak_ram_mb)
            j->peak_ram_mb = j->ram_used_mb;
        j->page_faults = unpack64(t.page_faults);
        j->cpu_time_ms = unpack64(t.cpu_time_ms);
    }
}

int handle_heartbeat(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now)
{
    heartbeat_t hb;
    if (c->role != ROLE_WORKER || hdr->length < sizeof hb)
    {
        log_line(SCHED_LOG_TAG, "%s: bad HEARTBEAT, closing", c->peer_str);
        return -1;
    }
    memcpy(&hb, payload, sizeof hb);
    if (hdr->length != sizeof hb + (size_t)ntohs(hb.n_jobs) * sizeof(job_telemetry_t))
    {
        log_line(SCHED_LOG_TAG, "%s: HEARTBEAT with a bad length, closing", c->peer_str);
        return -1;
    }

    worker_t *w = sched_find_worker(s, c->worker_id);
    if (!w || w->state == WORKER_DEAD)
        return -1; /* declared dead already: closing makes it register as a new worker */

    w->last_heartbeat = now;
    w->last_heartbeat_ms = sched_clock_ms(s, now);
    w->missed_heartbeats = 0;
    w->cpu_load_pct = hb.cpu_load_pct;
    record_telemetry(s, w, payload + sizeof hb, ntohs(hb.n_jobs));

    if (w->state == WORKER_SUSPECTED && worker_set_state(w, WORKER_ALIVE, now) == 0)
    {
        char text[MAX_TEXT];
        snprintf(text, sizeof text, "[Event] Worker %u is ALIVE again.", w->id);
        warn_owners(s, w, EV_WORKER_ALIVE, text);
    }

    int rc = conn_send(c, MSG_HEARTBEAT_ACK, hdr->req_id, NULL, 0);
    sched_pass(s, now); /* a heartbeat is one of the reasons to schedule */
    return rc;
}

int handle_drain_notify(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now)
{
    (void)payload;
    if (c->role != ROLE_WORKER || hdr->length != 0)
    {
        log_line(SCHED_LOG_TAG, "%s: bad DRAIN_NOTIFY, closing", c->peer_str);
        return -1;
    }
    worker_t *w = sched_find_worker(s, c->worker_id);
    if (!w || w->state == WORKER_DEAD)
        return -1;

    /* The state machine only lets ALIVE start draining. A SUSPECTED worker that
     * speaks up is plainly alive. */
    if (w->state == WORKER_SUSPECTED)
        worker_set_state(w, WORKER_ALIVE, now);
    if (w->state == WORKER_ALIVE && worker_set_state(w, WORKER_DRAINING, now) == 0)
        log_line(SCHED_LOG_TAG, "Worker %u is draining: no new jobs, it finishes the ones it has", w->id);

    return conn_send(c, MSG_DRAIN_ACK, hdr->req_id, NULL, 0); /* also if it was draining already */
}

int handle_bye(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
               const uint8_t *payload, time_t now)
{
    (void)payload;
    if (c->role != ROLE_WORKER || hdr->length != 0)
        return -1;
    worker_t *w = sched_find_worker(s, c->worker_id);
    if (!w)
        return -1;

    if (w->state == WORKER_DRAINING)
    {
        /* A drained worker leaving is not a failure: no warnings, nothing to rescue. */
        log_line(SCHED_LOG_TAG, "Worker %u finished draining and left", w->id);
        worker_set_state_why(w, WORKER_DEAD, now, "drained and left");
        w->conn = NULL;
        c->dead = true;
        return 0;
    }
    sched_worker_lost(s, w, "it said goodbye without draining", now);
    return 0;
}

void sched_check_workers(sched_t *s, time_t now)
{
    for (size_t i = 0; i < s->nworkers; i++)
    {
        worker_t *w = s->workers[i];
        if (w->state == WORKER_DEAD)
            continue;

        /* A beat is due every 2 s, and it counts as "missed" only HEARTBEAT_GRACE_MS after it was
         * due: a worker's timer, the network and our own loop all jitter by a few tens of
         * milliseconds, and without the grace a healthy worker would flap SUSPECTED and back.
         * So: 1 missed beat (SUSPECTED) after 2.5 s of silence, 3 missed (DEAD) after 6.5 s. */
        int64_t silent_ms = sched_clock_ms(s, now) - w->last_heartbeat_ms;
        int64_t interval_ms = (int64_t)HEARTBEAT_INTERVAL_SEC * 1000;
        long missed = silent_ms > HEARTBEAT_GRACE_MS ? (long)((silent_ms - HEARTBEAT_GRACE_MS) / interval_ms) : 0;
        w->missed_heartbeats = missed > 255 ? 255 : (uint8_t)missed;

        if (missed >= HEARTBEAT_MISS_DEAD)
        {
            char why[64];
            snprintf(why, sizeof why, "%d missed heartbeats", HEARTBEAT_MISS_DEAD);
            sched_worker_lost(s, w, why, now);
        }
        else if (missed >= HEARTBEAT_MISS_SUSPECT && w->state == WORKER_ALIVE)
        {
            char text[MAX_TEXT];
            snprintf(text, sizeof text, "[Event] WARNING: Worker %u SUSPECTED (missed heartbeat).", w->id);
            warn_owners(s, w, EV_WORKER_SUSPECTED, text);
            worker_set_state_why(w, WORKER_SUSPECTED, now, "missed heartbeat");
        }
    }
}

/* The jobs a dead worker was running: RUNNING -> LOST, then either another
 * attempt (back to QUEUED, however full the queue is: a rescued job is never
 * dropped) or, once MAX_ATTEMPTS are used up, FAILED_PERMANENT. */
static void rescue_jobs(sched_t *s, const worker_t *w, time_t now)
{
    for (size_t i = 0; i < s->njobs; i++)
    {
        job_t *j = s->jobs[i];
        if (!runs_on(j, w))
            continue;

        uint8_t attempt = j->charged; /* the attempt that was lost, for the message */
        job_move(j, JOB_LOST, now);

        if (j->charged < MAX_ATTEMPTS)
        {
            job_move(j, JOB_QUEUED, now);
            log_line(SCHED_LOG_TAG, "Job %u RUNNING -> LOST -> QUEUED", j->id);
            sched_event(s, j, EV_JOB_REQUEUED, "[Event] Job %u (attempt %u) moved back to QUEUED.",
                        j->id, attempt);
            j->worker_id = 0; /* not placed anywhere any more */
        }
        else
        {
            job_move(j, JOB_FAILED_PERMANENT, now);
            log_line(SCHED_LOG_TAG, "Job %u RUNNING -> LOST -> FAILED_PERMANENT", j->id);
            snprintf(j->reason, sizeof j->reason, "The worker died on each of %u attempts", j->charged);
            sched_event(s, j, EV_JOB_FAILED_PERMANENT,
                        "[Event] Job %u FAILED_PERMANENT after %u attempts. Reason: %s.",
                        j->id, j->charged, j->reason);
            sched_job_finished(s, j, now);
        }
    }
}

void sched_worker_lost(sched_t *s, worker_t *w, const char *why, time_t now)
{
    if (w->state == WORKER_DEAD)
        return;
    /* Owners hear about it while their jobs still show as running there. */
    char text[MAX_TEXT];
    snprintf(text, sizeof text, "[Event] WARNING: Worker %u DEAD.", w->id);
    warn_owners(s, w, EV_WORKER_DEAD, text);

    /* The state machine has no ALIVE -> DEAD edge: go through SUSPECTED (quietly: the one
     * line that matters is the DEAD one, with the reason). */
    if (w->state == WORKER_ALIVE)
    {
        w->state = WORKER_SUSPECTED;
        w->state_since = now;
    }
    worker_set_state_why(w, WORKER_DEAD, now, why);

    if (w->conn)
    {
        w->conn->dead = true; /* swept at the end of this loop pass */
        w->conn = NULL;
    }

    rescue_jobs(s, w, now);
}
