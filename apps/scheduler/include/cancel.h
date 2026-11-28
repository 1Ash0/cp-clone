#pragma once
/*
 * Cancelling a job. What happens depends on where the job is:
 *   QUEUED / WAITING  taken out of the queue, becomes CANCELLED
 *   RUNNING           its worker is told to SIGKILL it, its cores and RAM go
 *                     back to the worker's free pool, it becomes CANCELLED
 * Finished jobs cannot be cancelled. Only the owner may cancel a job.
 */

#include "server.h"

/* client -> scheduler: cancel <job_id>. The reply is a GENERIC_RESP. */
int handle_cancel(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now);

/* Cancel one job on behalf of `requested_by` (also used when a dependency fails).
 * The job must be QUEUED, WAITING or RUNNING. */
void job_cancel(sched_t *s, job_t *j, const char *requested_by, time_t now);
