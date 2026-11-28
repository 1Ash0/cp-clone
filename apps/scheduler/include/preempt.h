#pragma once
/*
 * Preemption. A priority 1 job that fits on no worker may make room: on some worker,
 * kill just enough RUNNING jobs that are marked -preemptible (and of lower priority)
 * that the priority 1 job then fits. Victims are chosen from the lowest priority
 * (highest number) up; among equals the most recently submitted goes first. Every
 * victim goes back into the queue. A preemption is not a fault: it costs no attempt.
 */

#include "server.h"

/* Try to make room for `j` (only a priority 1 job may). On success the victims have
 * been told to die, their resources returned, and the worker where `j` now fits is
 * returned; the caller starts `j` there. NULL if `j` may not preempt or no worker can
 * be cleared enough. */
worker_t *preempt_for(sched_t *s, const job_t *j, time_t now);
