#pragma once
/*
 * What the scheduler knows about the programs in the workers' caches. A worker tells it
 * what it holds when it registers (a restart scan) and again whenever it evicts something
 * (CACHE_REPORT). A worker that is asked to run a program it no longer has says so
 * (NEED_BINARY): the scheduler forgets that hash for it and sends the file.
 */

#include "server.h"

/* worker -> scheduler: "this is everything I have cached now". */
int handle_cache_report(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now);

/* worker -> scheduler: "you said I had it, but I do not". The file is sent right away.
 * This costs the job no attempt: it had not started. */
int handle_need_binary(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now);
