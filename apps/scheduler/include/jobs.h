#pragma once
/*
 * Jobs on the scheduler side: the job table, the messages that create and
 * finish jobs (SUBMIT, JOB_STARTED, JOB_RESULT) and the scheduling pass.
 * Handlers have the msg_handler_fn shape and are wired up in server.c.
 */

#include "server.h"

job_t *sched_find_job(sched_t *s, uint32_t id);

/* client -> scheduler */
int handle_submit(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now);

/* schedule.c: one scheduling pass over the queue (runs from the 1 s tick). */
void sched_pass(sched_t *s, time_t now);
