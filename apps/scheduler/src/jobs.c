#include "jobs.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"

/* ---------- job table ---------- */

job_t *sched_find_job(sched_t *s, uint32_t id)
{
    for (size_t i = 0; i < s->njobs; i++)
        if (s->jobs[i]->id == id)
            return s->jobs[i];
    return NULL;
}

/* Jobs that still wait for a worker count against QUEUE_CAPACITY. */
static size_t count_waiting(const sched_t *s)
{
    size_t n = 0;
    for (size_t i = 0; i < s->njobs; i++)
        if (s->jobs[i]->state == JOB_QUEUED || s->jobs[i]->state == JOB_WAITING)
            n++;
    return n;
}

static job_t *add_job(sched_t *s, time_t now)
{
    if (s->njobs == s->cjobs)
    {
        size_t ncap = s->cjobs ? s->cjobs * 2 : 32;
        job_t **nj = realloc(s->jobs, ncap * sizeof *nj);
        if (!nj)
            return NULL;
        s->jobs = nj;
        s->cjobs = ncap;
    }
    job_t *j = malloc(sizeof *j);
    if (!j)
        return NULL;
    job_init(j, s->next_job_id++, JOB_QUEUED, now);
    s->jobs[s->njobs++] = j;
    return j;
}

/* ---------- SUBMIT ---------- */

static void reply_submit(conn_t *c, uint32_t req_id, err_code_t err,
                         const job_t *j, const char *text)
{
    submit_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = err;
    if (j)
    {
        r.id = htonl(j->id);
        r.state = j->state;
    }
    snprintf(r.message, sizeof r.message, "%s", text);
    conn_send(c, MSG_SUBMIT_RESP, req_id, &r, sizeof r);
}

int handle_submit(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now)
{
    if (c->role != ROLE_CLIENT || hdr->length != sizeof(submit_t))
    {
        log_line(SCHED_LOG_TAG, "%s: bad SUBMIT, closing", c->peer_str);
        return -1;
    }
    submit_t rq;
    memcpy(&rq, payload, sizeof rq);
    rq.binary[sizeof rq.binary - 1] = '\0';

    uint32_t cores = ntohl(rq.cores), ram = ntohl(rq.ram_mb);
    uint32_t secs = ntohl(rq.time_sec), gpu = ntohl(rq.gpu);

    if (!rq.binary[0] || !cores || !ram || !secs || rq.prio < 1 || rq.prio > 3)
    {
        reply_submit(c, hdr->req_id, ERR_BAD_ARGS, NULL, "Invalid job parameters");
        return 0;
    }
    if (rq.n_deps || rq.n_dep_groups || rq.every_sec)
    {
        reply_submit(c, hdr->req_id, ERR_BAD_ARGS, NULL,
                     "Dependencies and cron are not supported yet");
        return 0;
    }
    if (count_waiting(s) >= QUEUE_CAPACITY)
    {
        reply_submit(c, hdr->req_id, ERR_QUEUE_FULL, NULL, "Job queue is full");
        return 0;
    }

    job_t *j = add_job(s, now);
    if (!j)
    {
        reply_submit(c, hdr->req_id, ERR_INTERNAL, NULL, "Out of memory");
        return 0;
    }
    snprintf(j->owner, sizeof j->owner, "%s", c->username);
    snprintf(j->command, sizeof j->command, "%s", rq.binary);
    j->cores = cores;
    j->ram_mb = ram;
    j->time_sec = secs;
    j->gpu = gpu;
    j->prio = rq.prio;
    j->preemptible = rq.preemptible;
    j->group_id = ntohl(rq.group_id);

    log_line(SCHED_LOG_TAG, "Job %u queued: '%s' for %s (cores %u, RAM %uMB, %us, prio %u)",
             j->id, j->command, j->owner, cores, ram, secs, j->prio);
    reply_submit(c, hdr->req_id, ERR_OK, j, "Queued");
    return 0;
}
