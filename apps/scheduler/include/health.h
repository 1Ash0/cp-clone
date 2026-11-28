#pragma once
/*
 * Worker health: heartbeats and the ALIVE -> SUSPECTED -> DEAD ladder.
 *
 *   missed heartbeats   state
 *   0                   ALIVE
 *   1, 2  (~2 s, ~4 s)  SUSPECTED (no new jobs)
 *   3     (~6 s)        DEAD
 *
 * (Each of those times has one second of slack added, see health.c.)
 *
 * A heartbeat from a SUSPECTED worker puts it straight back to ALIVE. A
 * dropped connection is as good as three misses. Nothing here blocks or reads
 * the clock: callers pass `now`.
 */

#include "server.h"

/* worker -> scheduler: record the heartbeat, answer with HEARTBEAT_ACK. */
int handle_heartbeat(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now);

/* worker -> scheduler: "I am draining" (the admin typed drain, or pressed Ctrl+C).
 * The worker becomes DRAINING: it gets no new jobs, finishes its own, and is answered
 * with DRAIN_ACK. */
int handle_drain_notify(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now);

/* worker -> scheduler: "goodbye". From a DRAINING worker that is the normal end of a
 * drain: it leaves, and since its jobs are finished nothing is rescued. From any
 * other worker it counts as losing it. */
int handle_bye(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
               const uint8_t *payload, time_t now);

/* Once a second: demote the workers that have gone quiet. */
void sched_check_workers(sched_t *s, time_t now);

/* Declare a worker DEAD (`why` goes to the log): warn the owners of its jobs,
 * close its connection. Safe to call twice. */
void sched_worker_lost(sched_t *s, worker_t *w, const char *why, time_t now);
