#pragma once
/*
 * Migration: move a RUNNING job to another worker without losing its progress.
 *   1. the owner types `migrate <id>`; the job's worker is told to stop it politely
 *      (SIGTERM, so the job can save a last checkpoint; SIGKILL if it is slow)
 *   2. the worker reports the job stopped (END_MIGRATED); its last checkpoint has
 *      already arrived. The job goes back to QUEUED without costing an attempt, and
 *      the worker it left is passed over (unless no other worker qualifies)
 *   3. the next scheduling pass starts it elsewhere, and the new worker is sent the
 *      checkpoint first, so the job resumes where it left off
 */

#include "server.h"

/* client -> scheduler: migrate <job_id>. The reply is a GENERIC_RESP whose `value` is the
 * number of the checkpoint the job will resume from (0 if it has none). */
int handle_migrate(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                   const uint8_t *payload, time_t now);

/* A worker says the job it was told to move has stopped: put the job back in the queue.
 * The caller has already returned the job's resources to the worker. */
void migrate_stopped(sched_t *s, job_t *j, worker_t *w, time_t now);
