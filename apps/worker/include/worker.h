#ifndef WORKER_H
#define WORKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "protocol_defs.h"

#define REGISTER_REQ_ID        1u
#define REGISTER_TIMEOUT_SEC   5

typedef struct {
    const char *ip;            /* fallback, valid iff have_fallback */
    uint16_t    port;
    bool        have_fallback;
    uint32_t    cores, ram_mb, gpus;
    bool        have_cores, have_ram;
    uint16_t    discovery_port; /* parsed, unused until discovery lands */
} worker_cfg_t;

typedef struct { uint32_t cores, ram_mb, gpus; } worker_caps_t;

/* One job the worker has forked and not yet reaped. */
typedef struct {
    uint32_t job_id;
    uint8_t  attempt;
    pid_t    pid;
} running_job_t;

/* Everything the worker's main loop needs, passed around instead of globals. */
typedef struct {
    int            fd;       /* connection to the scheduler */
    char           tag[32];  /* "WORKER 1001", for log lines */
    running_job_t *jobs;
    size_t         njobs, cjobs;
} worker_ctx_t;

/* args.c */
int  parse_args(int argc, char **argv, worker_cfg_t *cfg);   /* 0 ok, -1 usage error (already logged) */
void clamp_caps(worker_cfg_t *cfg);

/* register.c: the ONLY place that does htonl/ntohl for the register handshake.
   0 ok, -1 I/O error or EOF, -2 scheduler rejected / malformed reply */
int worker_register(int fd, const worker_caps_t *caps, uint32_t *worker_id);

/* run.c: starting jobs and reporting how they ended. */
void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id);
void ctx_free(worker_ctx_t *w);
void job_start(worker_ctx_t *w, const assign_job_t *a);  /* fork + exec, sends JOB_STARTED */
void jobs_reap(worker_ctx_t *w);                         /* finished children -> JOB_RESULT */

/* loop.c: poll the scheduler socket and reap children until the scheduler goes away. */
void worker_loop(worker_ctx_t *w);

#endif