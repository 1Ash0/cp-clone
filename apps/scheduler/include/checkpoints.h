#pragma once
/*
 * Checkpoints. A job may save its progress in a small file; the worker sends each new one
 * to the scheduler, which keeps the latest of every job in memory. When the job starts
 * again somewhere (after a migration, a preemption, a dead worker) the saved checkpoint is
 * sent to the new worker first, so the job can carry on instead of starting over.
 */

#include "server.h"

/* worker -> scheduler: a job saved a new checkpoint. Only the latest is kept. */
int handle_checkpoint_data(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                           const uint8_t *payload, time_t now);

/* Seconds since the job's latest checkpoint arrived. */
uint32_t checkpoint_age(const job_t *j, time_t now);
