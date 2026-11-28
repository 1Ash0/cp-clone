#include "worker.h"
#include "diagnose.h"
#include "log.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#define TICK_MAX_CHUNKS   16          /* output forwarded per job per tick */
#define FINAL_MAX_CHUNKS  (1 << 30)   /* once the job is over: send everything */

void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id, const job_user_t *user)
{
    memset(w, 0, sizeof *w);
    w->fd = fd;
    w->user = *user;
    snprintf(w->tag, sizeof w->tag, "WORKER %u", worker_id);
}

void ctx_free(worker_ctx_t *w)
{
    free(w->jobs);
    memset(w, 0, sizeof *w);
}

/* Make sure one more job fits in the table, so a fork never has to be undone. */
static int reserve_slot(worker_ctx_t *w)
{
    if (w->njobs < w->cjobs) return 0;
    size_t ncap = w->cjobs ? w->cjobs * 2 : 8;
    running_job_t *nj = realloc(w->jobs, ncap * sizeof *nj);
    if (!nj) return -1;
    w->jobs = nj;
    w->cjobs = ncap;
    return 0;
}

static void send_result(worker_ctx_t *w, uint32_t job_id, uint8_t attempt,
                        uint8_t outcome, uint8_t reason, int exit_code, int sig,
                        const char *diagnosis)
{
    job_result_t r;
    memset(&r, 0, sizeof r);
    r.job_id      = htonl(job_id);
    r.attempt     = attempt;
    r.outcome     = outcome;
    r.reason      = reason;
    r.exit_code   = pack_i32(exit_code);
    r.term_signal = pack_i32(sig);
    snprintf(r.diagnosis, sizeof r.diagnosis, "%s", diagnosis);
    send_msg(w->fd, MSG_JOB_RESULT, 0, &r, sizeof r);   /* a dead socket shows up in the loop */
}

/* Runs in the forked child only. Never returns. */
static void child_exec(const job_user_t *user, uint32_t job_id, const char *command,
                       uint32_t time_sec, uint32_t ram_mb)
{
    setpgid(0, 0);                                      /* own process group: one kill reaches the whole job */
    isolate_child(user, job_id, time_sec, ram_mb);

    signal(SIGPIPE, SIG_DFL);                           /* we ignore it, the job should not */
    char *argv[] = { (char *)command, NULL };
    execvp(command, argv);
    dprintf(STDERR_FILENO, "cannot run '%s': %s\n", command, strerror(errno));
    _exit(127);                                         /* same code a shell uses */
}

void job_start(worker_ctx_t *w, const assign_job_t *a)
{
    uint32_t id = ntohl(a->job_id);
    uint32_t secs = ntohl(a->time_sec), ram = ntohl(a->ram_mb);
    char command[MAX_PATH_LEN];
    memcpy(command, a->command, sizeof command);
    command[sizeof command - 1] = '\0';

    if (a->binary_mode != BIN_PATH_COMMAND) {
        log_line(w->tag, "Job %u: file transfer is not supported yet", id);
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0,
                    "Binary transfer not supported yet");
        return;
    }
    if (reserve_slot(w) < 0) {
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0, "Out of memory");
        return;
    }

    log_line(w->tag, "Job %u ASSIGNED, forking...", id);
    pid_t pid = fork();
    if (pid < 0) {
        log_line(w->tag, "Job %u: fork failed: %s", id, strerror(errno));
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0, "fork failed");
        return;
    }
    if (pid == 0)
        child_exec(&w->user, id, command, secs, ram);
    setpgid(pid, pid);                                  /* child does it too; whoever is first wins */

    w->jobs[w->njobs++] = (running_job_t){
        .job_id = id, .attempt = a->attempt, .pid = pid,
        .deadline = time(NULL) + secs, .time_sec = secs, .ram_mb = ram,
    };
    log_line(w->tag, "Job %u started: '%s' (pid %d, limit %us)", id, command, (int)pid, secs);

    job_started_t st = { .job_id = a->job_id, .attempt = a->attempt, .pid = htonl((uint32_t)pid) };
    send_msg(w->fd, MSG_JOB_STARTED, 0, &st, sizeof st);
}

#ifdef __APPLE__
/* macOS ignores RLIMIT_AS, so -ram is enforced by watching how much memory the
   job really holds. 0 if the process cannot be read (it is probably gone). */
static uint64_t resident_bytes(pid_t pid)
{
    struct proc_taskinfo ti;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti)
        return 0;
    return ti.pti_resident_size;
}
#endif

/* KILL_JOB from the scheduler (cancel, later preemption). The job is not removed
   here: it dies, jobs_reap() collects it and reports the reason we recorded. */
void job_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason)
{
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        if (j->job_id != job_id)
            continue;
        log_line(w->tag, "Job %u: killing it, as the scheduler asked", job_id);
        j->kill_reason = reason;
        kill(-j->pid, SIGKILL);                         /* the whole group, like every other kill */
        return;
    }
    log_line(w->tag, "Job %u: asked to kill it, but it is not running here (finished already?)", job_id);
}

/* Called every tick: enforce the wall-clock limit (and, on macOS, the memory
   limit), forward fresh output. */
void jobs_tick(worker_ctx_t *w)
{
    time_t now = time(NULL);
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        if (!j->timed_out && now >= j->deadline) {
            log_line(w->tag, "Job %u reached its %us time limit, killing it", j->job_id, j->time_sec);
            j->timed_out = true;
            kill(-j->pid, SIGKILL);                     /* the whole group, not just the first process */
        }
#ifdef __APPLE__
        if (!j->timed_out && !j->over_memory && resident_bytes(j->pid) > ((uint64_t)j->ram_mb << 20)) {
            log_line(w->tag, "Job %u is using more than its %uMB, killing it", j->job_id, j->ram_mb);
            j->over_memory = true;
            kill(-j->pid, SIGKILL);
        }
#endif
        job_output_flush(w, j, TICK_MAX_CHUNKS);
    }
}

/* The scheduler is gone, so nobody is waiting for these jobs any more (it will
   treat them as lost and run them elsewhere). Stop every one, so no work is
   done twice, and clear out their directories. */
int jobs_kill_all(worker_ctx_t *w)
{
    int killed = (int)w->njobs;
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        kill(-j->pid, SIGKILL);
        waitpid(j->pid, NULL, 0);                       /* reap: no zombies */
        job_dir_remove(j->job_id);
        log_line(w->tag, "Job %u killed (connection to the scheduler lost)", j->job_id);
    }
    w->njobs = 0;
    return killed;
}

void jobs_reap(worker_ctx_t *w)
{
    for (size_t i = 0; i < w->njobs; ) {
        int status;
        pid_t r = waitpid(w->jobs[i].pid, &status, WNOHANG);
        if (r == 0) { i++; continue; }                  /* still running */

        running_job_t rj = w->jobs[i];
        w->jobs[i] = w->jobs[--w->njobs];               /* swap-remove; re-check slot i */

        char diag[MAX_REASON];
        int code = 0, sig = 0;
        uint8_t outcome = JOB_FAILED, reason = END_NORMAL;

        if (r < 0) {
            snprintf(diag, sizeof diag, "Lost track of the process: %s", strerror(errno));
        } else if (rj.timed_out) {
            reason = END_TIMEOUT;
            snprintf(diag, sizeof diag, "Wall-clock timeout exceeded (%us limit)", rj.time_sec);
        } else if (rj.kill_reason == KILL_CANCEL) {
            reason = END_CANCELLED;
            snprintf(diag, sizeof diag, "Cancelled by request");
        } else if (rj.over_memory) {
            reason = END_MEMORY;
            snprintf(diag, sizeof diag, "Memory limit exceeded (%uMB limit)", rj.ram_mb);
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == SETUP_FAILED_EXIT) {
            code = SETUP_FAILED_EXIT;
            reason = END_START_FAILED;
            snprintf(diag, sizeof diag, "Job setup failed (see output)");
        } else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU) {
            /* RLIMIT_CPU fired, and it equals -time, so this is the same timeout
               as the wall-clock one, just noticed by the kernel first. */
            sig = SIGXCPU;
            reason = END_TIMEOUT;
            snprintf(diag, sizeof diag, "Wall-clock timeout exceeded (%us limit)", rj.time_sec);
        } else {
            /* The job ended by itself: say how (exit code or signal). */
            if (WIFEXITED(status)) {
                code = WEXITSTATUS(status);
                outcome = code == 0 ? JOB_COMPLETED : JOB_FAILED;
            } else if (WIFSIGNALED(status)) {
                sig = WTERMSIG(status);
            }
            diagnose_status(status, diag, sizeof diag);
        }
        log_line(w->tag, "Job %u finished: %s", rj.job_id, diag);

        kill(-rj.pid, SIGKILL);                         /* nothing the job started may outlive it */
        job_output_flush(w, &rj, FINAL_MAX_CHUNKS);     /* output first, then the verdict */
        send_result(w, rj.job_id, rj.attempt, outcome, reason, code, sig, diag);
        job_dir_remove(rj.job_id);
    }
}
