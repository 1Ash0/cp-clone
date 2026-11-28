#pragma once
/*
 * Sending a program to a worker without ever blocking the event loop. The file goes out
 * as BINARY_CHUNK frames of up to BINARY_CHUNK_SIZE bytes, queued on the worker's
 * connection only while that connection's output queue is below OUTQ_HIGH_WATER_BYTES:
 * a slow worker (or a 30 MB file on slow wifi) makes the transfer wait, not the scheduler.
 */

#include "server.h"

/* Open the job's program for sending. Returns a file descriptor, or -1 if it cannot be
 * read any more (then the job runs by path). Call before sending ASSIGN_JOB, so the
 * assignment can say honestly whether a file follows. */
int transfer_open(const job_t *j);

/* The ASSIGN_JOB went out announcing a file: start streaming `fd` (from transfer_open)
 * to worker w. The transfer owns fd from now on. */
void transfer_begin(sched_t *s, const worker_t *w, const job_t *j, int fd);

/* Queue as many chunks as the connections will take. Called from the event loop, after
 * the sockets have been flushed. */
void transfers_pump(sched_t *s);

/* Stop sending for a job (cancelled, preempted) or to a connection (gone). */
void transfers_drop_job(sched_t *s, uint32_t job_id);
void transfers_drop_conn(sched_t *s, const conn_t *c);
