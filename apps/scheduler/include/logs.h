#pragma once
/*
 * `logs <job_id>`: what a job has written so far, from the newest 64 KB the
 * scheduler keeps in memory, sent as LOG_DATA frames and closed with LOG_END.
 *
 * `logs <job_id> -f` also subscribes the client: new output is forwarded as it
 * arrives, and LOG_END is sent when the job is over.
 */

#include "server.h"

/* client -> scheduler: logs <job_id> */
int handle_logs_req(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                    const uint8_t *payload, time_t now);

/* client -> scheduler: the user pressed Ctrl+C; stop following. No reply. */
int handle_logs_stop(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now);

/* New output for job `j`: pass it on to everyone following it. */
void logs_forward(sched_t *s, const job_t *j, const uint8_t *bytes, size_t n);

/* The job is over (completed, failed, cancelled...): end every follow of it. */
void logs_job_finished(sched_t *s, const job_t *j);

/* A connection is going away: forget what it was following. */
void logs_drop_conn(sched_t *s, const conn_t *c);
