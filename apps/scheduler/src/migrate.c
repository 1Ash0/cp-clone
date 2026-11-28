#include "migrate.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "jobs.h"
#include "log.h"
#include "transfer.h"

/* The reply to a migrate request: a status, the checkpoint number and a sentence. */
static int reply(conn_t *c, uint32_t req_id, err_code_t err, uint32_t ckpt, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

static int reply(conn_t *c, uint32_t req_id, err_code_t err, uint32_t ckpt, const char *fmt, ...)
{
    generic_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = err;
    r.value = htonl(ckpt);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r.message, sizeof r.message, fmt, ap);
    va_end(ap);
    return conn_send(c, MSG_GENERIC_RESP, req_id, &r, sizeof r);
}

int handle_migrate(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                   const uint8_t *payload, time_t now)
{
    (void)now;
    migrate_req_t rq;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof rq)
    {
        log_line(SCHED_LOG_TAG, "%s: bad MIGRATE_REQ, closing", c->peer_str);
        return -1;
    }
    memcpy(&rq, payload, sizeof rq);
    uint32_t id = ntohl(rq.job_id);

    job_t *j = sched_find_job(s, id);
    if (!j)
        return reply(c, hdr->req_id, ERR_NO_SUCH_JOB, 0, "No such job.");
    if (strcmp(j->owner, c->username) != 0)
        return reply(c, hdr->req_id, ERR_NOT_OWNER, 0, "That job belongs to someone else.");
    if (j->state != JOB_RUNNING)
        return reply(c, hdr->req_id, ERR_NOT_RUNNING, 0, "Only a RUNNING job can be migrated (it is %s).",
                     job_state_str(j->state));
    worker_t *w = sched_find_worker(s, j->worker_id);
    if (j->migrating)
        return reply(c, hdr->req_id, ERR_BAD_STATE, 0, "The job is already being migrated.");
    if (!w || !w->conn)
        return reply(c, hdr->req_id, ERR_BAD_STATE, 0, "The job's worker cannot be reached.");

    /* The worker stops it politely; the job stays RUNNING (and keeps its cores) until the
     * worker confirms, because its last checkpoint is still on its way. */
    kill_job_t k = {.job_id = htonl(j->id), .reason = KILL_MIGRATE};
    conn_send(w->conn, MSG_KILL_JOB, 0, &k, sizeof k);
    j->migrating = true;
    log_line(SCHED_LOG_TAG, "Job %u: migration requested by %s, Worker %u told to stop it",
             j->id, c->username, w->id);

    if (j->ckpt)
        return reply(c, hdr->req_id, ERR_OK, j->ckpt_number,
                     "Migrating Job %u off Worker %u. It will resume from checkpoint #%u.", j->id, w->id, j->ckpt_number);
    return reply(c, hdr->req_id, ERR_OK, 0,
                 "Migrating Job %u off Worker %u. It has no checkpoint yet, so it will start over.", j->id, w->id);
}

void migrate_stopped(sched_t *s, job_t *j, worker_t *w, time_t now)
{
    transfers_drop_job(s, j->id); /* (the worker's cores and RAM were already given back by the caller) */

    if (j->ckpt)
        sched_event(s, j, EV_JOB_REQUEUED,
                    "[Event] Job %u stopped on Worker %u and moved back to QUEUED; it resumes from checkpoint #%u.",
                    j->id, w->id, j->ckpt_number);
    else
        sched_event(s, j, EV_JOB_REQUEUED,
                    "[Event] Job %u stopped on Worker %u and moved back to QUEUED; it has no checkpoint and starts over.",
                    j->id, w->id);
    log_line(SCHED_LOG_TAG, "Job %u stopped on Worker %u for migration", j->id, w->id);

    job_set_state(j, JOB_QUEUED, now);
    j->charged--; /* moved on request: this run is not a fault, it does not cost an attempt */
    j->excluded_worker = w->id;
    j->worker_id = 0;
    j->migrating = false;
}
