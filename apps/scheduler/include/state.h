#pragma once
/*
 * Scheduler state: worker_t / job_t and their validated state transitions.
 *
 * Pure logic: nothing in state.c calls time() or touches a socket. Every
 * function that needs the clock takes `now` as an argument, so the whole
 * file can be unit tested (tests/unit/test_state.c).
 *
 * Worker transitions (DEAD is terminal; a returning worker is a NEW worker):
 *   ALIVE     -> SUSPECTED, DRAINING
 *   SUSPECTED -> ALIVE, DEAD
 *   DRAINING  -> DEAD
 *
 * Job transitions:
 *   WAITING -> QUEUED, CANCELLED
 *   QUEUED  -> RUNNING, CANCELLED
 *   RUNNING -> COMPLETED, FAILED, CANCELLED,
 *              LOST (worker died), QUEUED (preempted / migrated)
 *   LOST    -> QUEUED (retry), FAILED_PERMANENT (attempt cap)
 *   COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT are terminal.
 */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "protocol_defs.h"
#include "ringbuf.h"

#define SCHED_LOG_TAG "SCHEDULER"

struct conn; /* conn.h; worker_t only keeps a pointer */

typedef struct worker
{
    uint32_t id; /* 1001, 1002, ... never reused */
    worker_state_t state;
    time_t state_since;
    time_t registered_at;

    uint32_t cores_total, cores_free;
    uint32_t ram_total_mb, ram_free_mb;
    uint32_t gpu_total, gpu_free;

    /* heartbeat bookkeeping (filled in by the fault-tolerance step) */
    time_t last_heartbeat;
    int64_t last_heartbeat_ms; /* the same moment with sub-second precision (see sched_clock_ms) */
    uint8_t missed_heartbeats;
    uint8_t cpu_load_pct;
    uint16_t running_jobs;

    /* programs this worker has in its cache (SHA-1 hex), as far as the scheduler knows */
    char (*hashes)[HASH_HEX_LEN];
    size_t nhashes, chashes;

    struct conn *conn; /* NULL once the socket is gone */
    char addr[32];     /* "ip:port" of the TCP peer, for logs */
} worker_t;

/* What a submitter asks for. A SUBMIT and a cron template both carry one. */
typedef struct
{
    char owner[MAX_USERNAME];
    char command[MAX_PATH_LEN];
    uint32_t cores, ram_mb, time_sec, gpu;
    uint8_t prio;
    uint8_t preemptible;
    uint32_t group_id; /* 0 = none */
} job_spec_t;

/* A recurring job: a copy of `spec` is queued every `every_sec` seconds. */
typedef struct
{
    uint32_t id; /* template ids are their own numbering, from 1 */
    uint32_t every_sec;
    uint32_t runs; /* copies queued so far */
    time_t next_run;
    bool cancelled;
    job_spec_t spec;
} cron_t;

typedef struct job
{
    uint32_t id;
    job_state_t state;
    time_t state_since;
    time_t submitted_at;

    char owner[MAX_USERNAME];
    char command[MAX_PATH_LEN];
    uint32_t cores, ram_mb, time_sec, gpu;
    uint8_t prio; /* 1..3 */
    uint8_t preemptible;
    uint32_t group_id; /* 0 = none */

    uint8_t aged_prio;  /* PRIORITY aging: the effective priority already announced in the log */
    time_t aged_since;  /* the state_since that aged_prio belongs to (a new wait starts afresh) */

    uint8_t attempt;         /* which run this is, 1-based: it names the run on the wire and in events */
    uint8_t charged;         /* runs that count against MAX_ATTEMPTS: preemption and migration give theirs back */
    uint32_t worker_id;      /* 0 = not placed */
    uint32_t excluded_worker; /* migration: do not pick this worker, 0 = none */
    bool migrating;           /* a migrate request is being carried out: its worker was told to stop it */

    char reason[MAX_REASON]; /* why it failed, empty otherwise (shown by status) */

    bool started;            /* the worker has confirmed this run is going (JOB_STARTED) */

    /* the program itself, when the scheduler could read it (a path, not a bare command) */
    bool has_file;
    char hash[HASH_HEX_LEN]; /* SHA-1 of its content */
    uint64_t file_size;
    uint32_t held_by;        /* preempted: wait until this priority 1 job has started, 0 = no hold */

    /* what the job uses: live from heartbeats while it runs, final once it is over */
    uint32_t ram_used_mb, peak_ram_mb;
    uint64_t page_faults, cpu_time_ms;

    ringbuf_t log; /* the newest LOG_BUFFER_BYTES of its output, for `logs` */

    /* the latest checkpoint the job saved (a few KB at most), for when it starts again */
    uint8_t *ckpt;
    uint32_t ckpt_size, ckpt_number;
    time_t ckpt_at;

    uint32_t *deps; /* expanded dependency ids (heap), NULL if none */
    uint32_t n_deps;
} job_t;

/* COMPLETED, FAILED, CANCELLED and FAILED_PERMANENT: the job will never run again. */
bool job_state_is_final(job_state_t s);

/* Pure table lookups. Same-state "transitions" are invalid. */
bool worker_transition_valid(worker_state_t from, worker_state_t to);
bool job_transition_valid(job_state_t from, job_state_t to);

/* The worker's cache, as far as the scheduler knows. */
bool worker_has_hash(const worker_t *w, const char *hash);
int  worker_add_hash(worker_t *w, const char *hash);               /* 0, or -1 if out of memory */
void worker_drop_hash(worker_t *w, const char *hash);
int  worker_set_hashes(worker_t *w, const sha1_hex_t *list, size_t n); /* replace the whole set */
void worker_free(worker_t *w);                                      /* its hash list (not the struct) */

void worker_init(worker_t *w, uint32_t id, uint32_t cores, uint32_t ram_mb,
                 uint32_t gpu, time_t now);

/* Validate, apply, log "[SCHEDULER] Worker 1001 -> SUSPECTED (missed heartbeat)".
 * Returns 0 on success. An invalid transition is logged, leaves the state
 * untouched and returns -1. The second form says why; the first uses a stock reason. */
int worker_set_state(worker_t *w, worker_state_t to, time_t now);
int worker_set_state_why(worker_t *w, worker_state_t to, time_t now, const char *why);

/* `initial` must be JOB_QUEUED or JOB_WAITING (creation is not a transition). */
void job_init(job_t *j, uint32_t id, job_state_t initial, time_t now);
void job_free(job_t *j); /* releases j->deps */
int job_set_state(job_t *j, job_state_t to, time_t now);
/* The same check and change, but silent: for the places that log one line for several steps
 * ("Job 2 RUNNING -> LOST -> QUEUED"). */
int job_move(job_t *j, job_state_t to, time_t now);
