#include "cron.h"

#include <arpa/inet.h>
#include <stdio.h>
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

/* ---------- crons, cancel-cron ---------- */

int handle_crons_req(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now)
{
    (void)payload;
    (void)now;
    if (c->role != ROLE_CLIENT || hdr->length != 0)
    {
        log_line(SCHED_LOG_TAG, "%s: bad CRONS_REQ, closing", c->peer_str);
        return -1;
    }

    size_t active = 0;
    for (size_t i = 0; i < s->ncrons; i++)
        if (!s->crons[i].cancelled)
            active++;

    size_t len = sizeof(crons_resp_t) + active * sizeof(cron_info_t);
    uint8_t *buf = calloc(1, len);
    if (!buf)
        return -1;
    crons_resp_t head = {.count = htonl((uint32_t)active)};
    memcpy(buf, &head, sizeof head);

    size_t at = sizeof head;
    for (size_t i = 0; i < s->ncrons; i++)
    {
        const cron_t *t = &s->crons[i];
        if (t->cancelled)
            continue;
        cron_info_t info;
        memset(&info, 0, sizeof info);
        info.id = htonl(t->id);
        info.every_sec = htonl(t->every_sec);
        info.runs = htonl(t->runs);
        memcpy(info.user, t->spec.owner, sizeof info.user);
        memcpy(info.command, t->spec.command, sizeof info.command);
        memcpy(buf + at, &info, sizeof info);
        at += sizeof info;
    }

    int rc = conn_send(c, MSG_CRONS_RESP, hdr->req_id, buf, (uint32_t)len);
    free(buf);
    return rc;
}

static int reply_generic(conn_t *c, uint32_t req_id, err_code_t err, const char *text)
{
    generic_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = err;
    snprintf(r.message, sizeof r.message, "%s", text);
    return conn_send(c, MSG_GENERIC_RESP, req_id, &r, sizeof r);
}

int handle_cancel_cron(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now)
{
    (void)now;
    cancel_cron_req_t rq;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof rq)
    {
        log_line(SCHED_LOG_TAG, "%s: bad CANCEL_CRON_REQ, closing", c->peer_str);
        return -1;
    }
    memcpy(&rq, payload, sizeof rq);
    uint32_t id = ntohl(rq.template_id);

    cron_t *t = NULL;
    for (size_t i = 0; i < s->ncrons && !t; i++)
        if (s->crons[i].id == id)
            t = &s->crons[i];

    if (!t)
        return reply_generic(c, hdr->req_id, ERR_NO_SUCH_CRON, "No such recurring job.");
    if (strcmp(t->spec.owner, c->username) != 0)
        return reply_generic(c, hdr->req_id, ERR_NOT_OWNER, "That recurring job belongs to someone else.");
    if (t->cancelled)
        return reply_generic(c, hdr->req_id, ERR_ALREADY_CANCELLED, "That recurring job was already cancelled.");

    t->cancelled = true;
    log_line(SCHED_LOG_TAG, "Cron %u cancelled (requested by %s)", id, c->username);
    return reply_generic(c, hdr->req_id, ERR_OK,
                         "Recurring job cancelled. Copies already queued or running are left alone.");
}
