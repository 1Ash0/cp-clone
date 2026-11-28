#ifndef WORKER_H
#define WORKER_H

#include <stdbool.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include "procstat.h"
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

/* Exit code of a forked child that could not finish setting up the job
   (directory, privilege drop, limits). The reason is in the job's output. */
#define SETUP_FAILED_EXIT 126

/* Who jobs run as. drop == false means "not root": no user switch possible. */
typedef struct {
    bool  drop;
    uid_t uid;
    gid_t gid;
} job_user_t;

/* One job the worker has forked and not yet reaped. */
typedef struct {
    uint32_t job_id;
    uint8_t  attempt;
    pid_t    pid;
    time_t   deadline;   /* wall-clock moment we kill it */
    uint32_t time_sec;   /* the limit itself, for messages */
    bool     timed_out;  /* we already sent the SIGKILL */
    uint8_t  kill_reason;/* kill_reason_t if the scheduler told us to kill it, 0 if not */
    uint32_t ram_mb;     /* the job's -ram limit */
    bool     over_memory;/* macOS only: killed for using more resident memory than ram_mb */
    proc_sample_t sample;        /* the latest look inside the process */
    bool     have_sample;        /* false until the first look worked */
    uint64_t ram_peak_bytes;     /* the most memory any look has seen */
    off_t    sent;       /* bytes of output.log already forwarded */
} running_job_t;

/* Everything the worker's main loop needs, passed around instead of globals. */
typedef struct {
    int            fd;       /* connection to the scheduler */
    char           tag[32];  /* "WORKER 1001", for log lines */
    job_user_t     user;
    bool           draining; /* told the scheduler to stop sending jobs; leaves when idle */
    char           admin_line[64]; /* what the admin has typed on stdin so far */
    size_t         admin_len;
    running_job_t *jobs;
    size_t         njobs, cjobs;
} worker_ctx_t;

/* args.c */
int  parse_args(int argc, char **argv, worker_cfg_t *cfg);   /* 0 ok, -1 usage error (already logged) */
void clamp_caps(worker_cfg_t *cfg);

/* register.c: the ONLY place that does htonl/ntohl for the register handshake.
   0 ok, -1 I/O error or EOF, -2 scheduler rejected / malformed reply */
int worker_register(int fd, const worker_caps_t *caps, uint32_t *worker_id);

/* isolate.c: keeping a job away from the rest of the machine. */
int  isolation_init(job_user_t *u);   /* warns if not root, looks up "nobody"; -1 on error */
/* Runs in the forked child, before exec: job dir, output.log, drop to nobody,
   rlimits. On failure it writes the reason to output.log and exits with
   SETUP_FAILED_EXIT. */
void isolate_child(const job_user_t *u, uint32_t job_id, uint32_t time_sec, uint32_t ram_mb);

/* output.c: what the job wrote, and its leftovers. */
void job_output_flush(worker_ctx_t *w, running_job_t *j, int max_chunks); /* new output.log bytes -> JOB_OUTPUT */
void job_dir_remove(uint32_t job_id);                                      /* rm -rf the job's directory */

/* run.c: starting jobs and reporting how they ended. */
void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id, const job_user_t *user);
void ctx_free(worker_ctx_t *w);
void job_start(worker_ctx_t *w, const assign_job_t *a);  /* fork + exec, sends JOB_STARTED */
size_t jobs_telemetry(const worker_ctx_t *w, job_telemetry_t *out, size_t max); /* latest figures, for the heartbeat */
void job_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason); /* the scheduler said so: SIGKILL the job */
void jobs_tick(worker_ctx_t *w);                         /* kill overdue jobs, forward new output */
void jobs_reap(worker_ctx_t *w);                         /* finished children -> JOB_RESULT */

int  jobs_kill_all(worker_ctx_t *w);                     /* SIGKILL, reap and clean up every job; returns how many */

/* drain.c: Ctrl+C means "drain": stop taking jobs, finish the ones we have, leave. */
extern volatile sig_atomic_t drain_signalled;
void drain_install_sigint(void);

/* loop.c: poll the scheduler socket (and stdin, for the `drain` command), run the
   heartbeat and reap children, until the connection ends or a drain is complete. */
typedef enum {
    LOOP_CONNECTION_ENDED,   /* the scheduler went away */
    LOOP_DRAINED             /* drained: every job finished, the scheduler was told goodbye */
} loop_result_t;
loop_result_t worker_loop(worker_ctx_t *w);

/* session.c: one life of the worker as seen by one scheduler connection. */
typedef enum {
    SESSION_DRAINED,     /* drained and said goodbye: the worker is done */
    SESSION_LOST,        /* registered, served jobs, then the connection ended */
    SESSION_FAILED,      /* found the scheduler but could not connect or register */
    SESSION_NO_ADDRESS   /* discovery failed and there is no fallback address */
} session_result_t;

/* Find the scheduler, connect, register, serve until the connection drops. On the
   way out every job still running is killed (the scheduler will treat them as lost). */
session_result_t worker_session(const worker_cfg_t *cfg, const job_user_t *user);

#endif