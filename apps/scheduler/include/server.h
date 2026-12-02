#pragma once
/*
 * Single-threaded poll() event loop. The 1-second scheduling tick is the
 * poll() timeout (SCHED_TICK_SEC). Handlers never block and never call
 * time(): the loop reads the clock once per pass and passes `now` down.
 */

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "conn.h"
#include "protocol_defs.h"
#include "state.h"

#define SCHED_MAX_CONNS 1000 /* stay under a default 1024-fd ulimit */
#define WORKER_ID_FIRST 1001
#define JOB_ID_FIRST 1
#define CRON_ID_FIRST 1

/* A client following a job's output live (`logs <id> -f`). */
typedef struct
{
    conn_t *conn;
    uint32_t job_id;
    uint32_t req_id; /* the request it answers: every frame carries it */
} follow_t;

/* A skipped job and the job looked at instead, remembered so a skip is logged once. */
typedef struct
{
    uint32_t skipped, favored;
} skip_pair_t;
#define MAX_SKIP_PAIRS 128

/* A program being streamed to a worker (transfer.c). */
typedef struct
{
    uint32_t job_id;
    uint32_t worker_id;
    conn_t *conn;
    int fd;
    uint64_t offset, size;
    char hash[HASH_HEX_LEN];
    char program[MAX_PATH_LEN]; /* for the log */
} transfer_t;

typedef struct sched
{
    sched_algo_t algo;
    uint16_t port;
    uint16_t discovery_port; /* stored, unused for now */

    int listen_fd;
    int discovery_fd; /* UDP responder, -1 if it could not be opened */

    conn_t **conns;
    size_t nconns, cconns;

    worker_t **workers; /* individually allocated: pointers stay valid */
    size_t nworkers, cworkers;
    uint32_t next_worker_id; /* starts at WORKER_ID_FIRST, never reused */

    job_t **jobs; /* individually allocated, in submit order, never removed */
    size_t njobs, cjobs;
    uint32_t next_job_id; /* starts at JOB_ID_FIRST */

    follow_t *follows;
    size_t nfollows, cfollows;

    transfer_t *transfers; /* programs on their way to workers */
    size_t ntransfers, ctransfers;

    cron_t *crons; /* templates, cancelled ones included (ids are never reused) */
    size_t ncrons, ccrons;
    uint32_t next_cron_id; /* starts at CRON_ID_FIRST */

    /* quota skips of the previous and the current pass (see quota.c) */
    skip_pair_t skips_before[MAX_SKIP_PAIRS], skips_now[MAX_SKIP_PAIRS];
    size_t nskips_before, nskips_now;

    uint64_t next_conn_serial;
    time_t last_tick;
    int64_t now_ms; /* the loop's clock in milliseconds (monotonic); 0 in unit tests, which pass whole seconds */
    volatile sig_atomic_t stop;
} sched_t;

/* Handler for one decoded frame. `payload` points into the connection's
 * read buffer (valid only during the call, hdr->length bytes, possibly
 * unaligned: memcpy out of it). Return 0 to keep the connection, -1 to
 * close it. */
typedef int (*msg_handler_fn)(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                              const uint8_t *payload, time_t now);

/* ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <p>]
 * Returns 0, or -1 after logging a usage message. */
int sched_parse_args(sched_t *s, int argc, char **argv);

/* Zero the struct, then listen. Returns 0 or -1. */
int sched_init(sched_t *s);

/* Run until s->stop is set (SIGINT/SIGTERM) or poll() fails fatally. */
void sched_run(sched_t *s);

/* Close every connection and the listen socket, free all tables. */
void sched_shutdown(sched_t *s);

/* SIGINT/SIGTERM set s->stop; SIGPIPE is ignored. */
void sched_install_signals(sched_t *s);

worker_t *sched_find_worker(sched_t *s, uint32_t id);

/* "Now" in milliseconds for heartbeat bookkeeping: the loop's monotonic clock, or (in tests,
 * which drive time by hand) the whole-second `now` they pass. */
static inline int64_t sched_clock_ms(const sched_t *s, time_t now)
{
    return s->now_ms ? s->now_ms : (int64_t)now * 1000;
}
