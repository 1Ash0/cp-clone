#include "cancel.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "jobs.h"
#include "log.h"
#include "logs.h"
#include "transfer.h"

void job_cancel(sched_t *s, job_t *j, const char *requested_by, time_t now)
{
    const char *was = job_state_str(j->state);

    /* A running job is killed on its worker first. The resources go back to the
     * pool now, not when the worker confirms: the spec asks for it at once, and
     * a SIGKILL takes effect in moments. */
    if (j->state == JOB_RUNNING)
    {
        worker_t *w = sched_find_worker(s, j->worker_id);
        if (w)
        {
            kill_job_t k = {.job_id = htonl(j->id), .reason = KILL_CANCEL};
            if (w->conn)
                conn_send(w->conn, MSG_KILL_JOB, 0, &k, sizeof k);
            sched_release_resources(w, j);
        }
        log_line(SCHED_LOG_TAG, "Job %u RUNNING -> CANCELLED (kill sent to Worker %u, requested by %s)",
                 j->id, j->worker_id, requested_by);
    }

    transfers_drop_job(s, j->id); /* no point finishing sending a program for a cancelled job */
    if (job_set_state(j, JOB_CANCELLED, now) < 0)
        return;
    if (strcmp(was, "RUNNING") != 0)
        log_line(SCHED_LOG_TAG, "Job %u cancelled (requested by %s)", j->id, requested_by);
    sched_event(s, j, EV_JOB_CANCELLED, "[Event] Job %u %s -> CANCELLED (requested by %s).",
                j->id, was, requested_by);
    sched_job_finished(s, j, now);
}

/* The reply to a cancel request: a status and a sentence. */
static int reply(conn_t *c, uint32_t req_id, err_code_t err, const char *text)
{
    generic_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = err;
    snprintf(r.message, sizeof r.message, "%s", text);
    return conn_send(c, MSG_GENERIC_RESP, req_id, &r, sizeof r);
}

int handle_cancel(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now)
{
    cancel_req_t rq;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof rq)
    {
        log_line(SCHED_LOG_TAG, "%s: bad CANCEL_REQ, closing", c->peer_str);
        return -1;
    }
    memcpy(&rq, payload, sizeof rq);
    uint32_t id = ntohl(rq.job_id);

    job_t *j = sched_find_job(s, id);
    if (!j)
        return reply(c, hdr->req_id, ERR_NO_SUCH_JOB, "No such job.");
    if (strcmp(j->owner, c->username) != 0)
        return reply(c, hdr->req_id, ERR_NOT_OWNER, "That job belongs to someone else.");

    switch (j->state)
    {
    case JOB_CANCELLED:
        return reply(c, hdr->req_id, ERR_ALREADY_CANCELLED, "The job was already cancelled.");
    case JOB_COMPLETED:
    case JOB_FAILED:
    case JOB_FAILED_PERMANENT:
        return reply(c, hdr->req_id, ERR_BAD_STATE, "The job has already finished.");
    default:
        break; /* QUEUED, WAITING, RUNNING (LOST never outlives a single scheduler step) */
    }

    job_cancel(s, j, c->username, now);
    int rc = reply(c, hdr->req_id, ERR_OK, "Job cancelled.");
    sched_pass(s, now); /* whatever it was holding is free for the next job */
    return rc;
}
