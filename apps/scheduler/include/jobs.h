#pragma once
/*
 * Jobs on the scheduler side: the job table, the messages that create and
 * finish jobs (SUBMIT, JOB_STARTED, JOB_RESULT) and the scheduling pass.
 * Handlers have the msg_handler_fn shape and are wired up in server.c.
 */

#include "server.h"

job_t *sched_find_job(sched_t *s, uint32_t id);

/* How many jobs wait for a worker (QUEUED or WAITING): what QUEUE_CAPACITY limits. */
size_t sched_queue_depth(const sched_t *s);

/* Create a job from a spec, in state `initial` (QUEUED or WAITING). The caller sets its
 * dependencies. NULL if out of memory. */
job_t *jobs_create(sched_t *s, const job_spec_t *spec, job_state_t initial, time_t now);

/* client -> scheduler */
int handle_submit(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now);

int handle_status(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now);

/* worker -> scheduler */
int handle_job_started(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now);
int handle_job_output(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                      const uint8_t *payload, time_t now);
int handle_job_result(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                      const uint8_t *payload, time_t now);

/* Give a job's cores, RAM and GPUs back to the worker it was running on. */
void sched_release_resources(worker_t *w, const job_t *j);

/* A job has reached a final state: end the log follows on it, and wake or cancel the
 * jobs that were waiting for it. Call it after the job's own event has been sent. */
void sched_job_finished(sched_t *s, const job_t *j, time_t now);

/* Push an [Event] line to every session logged in as the job's owner. */
void sched_event(sched_t *s, const job_t *j, event_kind_t kind,
                 const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* schedule.c: one scheduling pass over the queue (runs from the 1 s tick). */
void sched_pass(sched_t *s, time_t now);
