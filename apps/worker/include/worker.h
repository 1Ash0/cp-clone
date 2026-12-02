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
#define MAX_REPORTED_HASHES    4000   /* programs named in REGISTER / CACHE_REPORT: fits a frame with room to spare */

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

/* How a checkpoint file looked: if any of this changes, the job saved a new one. A rename()
   gives the file a new inode, so even two saves in the same instant are told apart. */
typedef struct {
    ino_t  ino;
    time_t sec;
    long   nsec;
    off_t  size;
} ckpt_stamp_t;

/* A checkpoint a job starts from (saved by an earlier run, sent by the scheduler). */
typedef struct {
    const uint8_t *data;
    uint32_t       size;
    uint32_t       number;
} ckpt_in_t;

/* The saved file is put in place with this modification time, so the poller can tell it from
   one the job saves itself (that has a real, current time) and does not send it back. */
#define CKPT_PLACED_MTIME 1

/* One job the worker has forked and not yet reaped. */
typedef struct {
    uint32_t job_id;
    uint8_t  attempt;
    pid_t    pid;
    long long deadline_ms; /* wall-clock moment we kill it (CLOCK_MONOTONIC, milliseconds) */
    uint32_t time_sec;   /* the limit itself, for messages */
    bool     timed_out;  /* we already sent the SIGKILL */
    uint8_t  kill_reason;/* kill_reason_t if the scheduler told us to kill it, 0 if not */
    time_t   term_sec;   /* migration: when we sent SIGTERM (a job gets MIGRATE_KILL_DELAY_SEC to save and exit) */
    long     term_nsec;
    bool     killed_hard;/* migration: the grace period is over and we sent SIGKILL */
    uint32_t ram_mb;     /* the job's -ram limit */
    bool     over_memory;/* we killed it for using up its -ram (see jobs_tick) */
    proc_sample_t sample;        /* the latest look inside the process */
    bool     have_sample;        /* false until the first look worked */
    uint64_t ram_peak_bytes;     /* the most memory any look has seen */
    char     cached_hash[HASH_HEX_LEN]; /* the cached program it runs from, "" for a PATH command */
    uint32_t ckpt_number;        /* the last checkpoint sent (or pushed to it) for this job */
    ckpt_stamp_t ckpt_seen;      /* what the checkpoint file looked like when we last read it */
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
    struct pending_job *pending; /* jobs still waiting for their program (fetch.c) */
    size_t         npending, cpending;
} worker_ctx_t;

/* args.c */
int  parse_args(int argc, char **argv, worker_cfg_t *cfg);   /* 0 ok, -1 usage error (already logged) */
void clamp_caps(worker_cfg_t *cfg);

/* register.c: the ONLY place that does htonl/ntohl for the register handshake.
   0 ok, -1 I/O error or EOF, -2 scheduler rejected / malformed reply */
int worker_register(int fd, const worker_caps_t *caps, uint32_t *worker_id);

/* isolate.c: keeping a job away from the rest of the machine. */
int  isolation_init(job_user_t *u);   /* warns if not root, looks up "nobody"; -1 on error */
/* Runs in the forked child, before exec: job dir, output.log, a copy of the cached
   program (if program_src is not NULL: it goes into the job dir as ./<program_name>
   and its path is written to exec_path), drop to nobody, rlimits. On failure it
   writes the reason to output.log and exits with SETUP_FAILED_EXIT. */
void isolate_child(const job_user_t *u, uint32_t job_id, uint32_t time_sec, uint32_t ram_mb,
                   const char *program_src, const char *program_name, char *exec_path, size_t exec_cap,
                   const ckpt_in_t *resume);

/* output.c: what the job wrote, and its leftovers. */
void job_output_flush(worker_ctx_t *w, running_job_t *j, int max_chunks); /* new output.log bytes -> JOB_OUTPUT */
int  job_open_file(uint32_t job_id, const char *subdir, const char *name); /* read-only, never through a symlink; -1 if missing */
void job_dir_remove(uint32_t job_id);                                      /* rm -rf the job's directory */

/* cache.c: the folder of programs received from the scheduler, named <program>.<sha1>.
   One cache per worker process, kept across reconnects. */
int  cache_init(void);                                   /* folder and size limit from the environment, scans it */
int  cache_init_at(const char *dir, uint64_t limit_bytes); /* the same with explicit values (tests) */
void cache_shutdown(void);
const char *cache_find(const char *hash);                /* path of the cached copy, NULL if not there (or gone) */
void cache_touch(const char *hash);                      /* a job starts from it: most recently used now */
void cache_pin(const char *hash);                        /* a running job uses it: never evict */
void cache_unpin(const char *hash);
int  cache_part_path(const char *hash, uint32_t job_id, char *out, size_t cap);  /* where a download lands */
const char *cache_store(const char *part_path, const char *program, const char *hash, uint64_t size);
size_t cache_hashes(sha1_hex_t *out, size_t max);        /* what is cached, for the scheduler */
uint64_t cache_bytes(void);
size_t cache_evict(const char *keep_hash);              /* over the limit: delete least recently used programs (never keep_hash, never a pinned one); how many went */
size_t cache_count(void);

/* fetch.c: jobs whose program has to arrive before they can start. */
void job_assigned(worker_ctx_t *w, const assign_job_t *a);        /* ASSIGN_JOB, whatever the binary mode */
void binary_chunk(worker_ctx_t *w, const uint8_t *payload, uint32_t len);  /* BINARY_CHUNK */
void checkpoint_pushed(worker_ctx_t *w, const uint8_t *payload, uint32_t len); /* CHECKPOINT_PUSH: the job starts from it */
bool pending_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason);       /* true if it was still waiting for its program */
void pending_clear(worker_ctx_t *w);                              /* drop every waiting job and its half download */

/* checkpoint.c: a job saves its progress in $OSN_CHECKPOINT_DIR/state; we pass it on. */
void job_checkpoint_poll(worker_ctx_t *w, running_job_t *j);   /* new checkpoint? read it, send CHECKPOINT_DATA */

/* The monotonic clock in milliseconds: deadlines and timers do not jump when the wall clock is set. */
long long monotonic_ms(void);

/* run.c: starting jobs and reporting how they ended. */
void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id, const job_user_t *user);
void ctx_free(worker_ctx_t *w);
void job_start(worker_ctx_t *w, const assign_job_t *a, const char *program_path, const ckpt_in_t *resume);
                                                         /* fork + exec, sends JOB_STARTED; program_path: the cached copy
                                                            to run, or NULL for a PATH command; resume: a checkpoint to
                                                            start from, or NULL */
void worker_send_result(worker_ctx_t *w, uint32_t job_id, uint8_t attempt, uint8_t reason, const char *diagnosis); /* a job that never started */
size_t jobs_telemetry(const worker_ctx_t *w, job_telemetry_t *out, size_t max); /* latest figures, for the heartbeat */
void job_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason); /* the scheduler said so: SIGKILL the job */
void jobs_tick(worker_ctx_t *w);                         /* kill overdue jobs, forward new output */
void jobs_reap(worker_ctx_t *w);                         /* finished children -> JOB_RESULT */

int  jobs_kill_all(worker_ctx_t *w);                     /* SIGKILL, reap and clean up every job; returns how many */

/* drain.c: Ctrl+C means "drain": stop taking jobs, finish the ones we have, leave. */
extern volatile sig_atomic_t drain_signalled;
extern volatile sig_atomic_t stop_signalled;   /* SIGTERM / SIGHUP: kill the jobs and exit */
void drain_install_sigint(void);               /* installs all three handlers */

/* loop.c: poll the scheduler socket (and stdin, for the `drain` command), run the
   heartbeat and reap children, until the connection ends or a drain is complete. */
typedef enum {
    LOOP_CONNECTION_ENDED,   /* the scheduler went away */
    LOOP_DRAINED,            /* drained: every job finished, the scheduler was told goodbye */
    LOOP_STOPPED             /* SIGTERM or SIGHUP: the worker has to go, now */
} loop_result_t;
loop_result_t worker_loop(worker_ctx_t *w);

/* session.c: one life of the worker as seen by one scheduler connection. */
typedef enum {
    SESSION_DRAINED,     /* drained and said goodbye: the worker is done */
    SESSION_STOPPED,     /* told to stop (SIGTERM): its jobs are killed, the worker is done */
    SESSION_LOST,        /* registered, served jobs, then the connection ended */
    SESSION_FAILED,      /* found the scheduler but could not connect or register */
    SESSION_NO_ADDRESS   /* discovery failed and there is no fallback address */
} session_result_t;

/* Find the scheduler, connect, register, serve until the connection drops. On the
   way out every job still running is killed (the scheduler will treat them as lost). */
session_result_t worker_session(const worker_cfg_t *cfg, const job_user_t *user);

#endif