#pragma once
/*
 * Recurring (cron) jobs. `submit ... -every 30` registers a template instead of a job.
 * A timer (the scheduler's 1-second tick) drops a fresh copy into the normal queue
 * whenever a template is due: the first copy at once, then one every <every> seconds,
 * even if the previous copy is still running. Template ids are their own numbering.
 */

#include "server.h"

/* Register a template for `spec`, owned by spec->owner, due right now. Returns its id,
 * or 0 if out of memory. */
uint32_t cron_register(sched_t *s, const job_spec_t *spec, uint32_t every_sec, time_t now);

/* client -> scheduler: `crons`. Lists the active templates of every user. */
int handle_crons_req(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now);

/* client -> scheduler: `cancel-cron <id>`. Stops future copies only; copies already
 * queued or running are left alone. Only the owner may cancel. */
int handle_cancel_cron(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now);

/* Inject a job for every template that is due. Called once a second. */
void cron_tick(sched_t *s, time_t now);
