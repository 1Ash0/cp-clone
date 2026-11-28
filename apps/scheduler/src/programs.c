#include "programs.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "jobs.h"
#include "log.h"
#include "transfer.h"

int handle_cache_report(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now)
{
    (void)now;
    cache_report_t rep;
    if (c->role != ROLE_WORKER || hdr->length < sizeof rep)
    {
        log_line(SCHED_LOG_TAG, "%s: bad CACHE_REPORT, closing", c->peer_str);
        return -1;
    }
    memcpy(&rep, payload, sizeof rep);
    size_t n = ntohs(rep.n_hashes);
    if (hdr->length != sizeof rep + n * sizeof(sha1_hex_t))
    {
        log_line(SCHED_LOG_TAG, "%s: CACHE_REPORT with a bad length, closing", c->peer_str);
        return -1;
    }

    worker_t *w = sched_find_worker(s, c->worker_id);
    if (!w)
        return -1;
    if (worker_set_hashes(w, (const sha1_hex_t *)(payload + sizeof rep), n) < 0)
        log_line(SCHED_LOG_TAG, "Out of memory noting Worker %u's cache", w->id);
    log_line(SCHED_LOG_TAG, "Worker %u reports %zu program(s) in its cache", w->id, n);
    return 0;
}

int handle_need_binary(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now)
{
    (void)now;
    need_binary_t need;
    if (c->role != ROLE_WORKER || hdr->length != sizeof need)
    {
        log_line(SCHED_LOG_TAG, "%s: bad NEED_BINARY, closing", c->peer_str);
        return -1;
    }
    memcpy(&need, payload, sizeof need);
    need.hash[HASH_HEX_LEN - 1] = '\0';

    worker_t *w = sched_find_worker(s, c->worker_id);
    job_t *j = sched_find_job(s, ntohl(need.job_id));
    if (!w)
        return -1;
    worker_drop_hash(w, need.hash); /* whatever we believed, it does not have it */

    /* Only for a job that is running here and really wants that program. */
    if (!j || j->state != JOB_RUNNING || j->worker_id != w->id || !j->has_file || strcmp(j->hash, need.hash) != 0)
    {
        log_line(SCHED_LOG_TAG, "Worker %u asked for a program for a job that does not want it: ignored", w->id);
        return 0;
    }

    int fd = transfer_open(j);
    if (fd < 0)
    {
        /* We cannot read it any more either. The worker is waiting for a file that will not
         * come, so stop that job here and now rather than leave it hanging. */
        log_line(SCHED_LOG_TAG, "Job %u: cannot read '%s' to send it again", j->id, j->command);
        kill_job_t kill = {.job_id = htonl(j->id), .reason = KILL_CANCEL};
        conn_send(c, MSG_KILL_JOB, 0, &kill, sizeof kill);
        sched_release_resources(w, j);
        snprintf(j->reason, sizeof j->reason, "The program could not be read to send it to the worker");
        job_set_state(j, JOB_FAILED, now);
        sched_event(s, j, EV_JOB_FAILED, "[Event] Job %u FAILED. Reason: %s.", j->id, j->reason);
        sched_job_finished(s, j, now);
        sched_pass(s, now);
        return 0;
    }

    log_line(SCHED_LOG_TAG, "Job %u: Worker %u does not have %.8s... after all, sending it", j->id, w->id, need.hash);
    transfer_begin(s, w, j, fd); /* the chunks answer the original ASSIGN_JOB */
    return 0;
}
