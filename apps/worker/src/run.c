#include "worker.h"
#include "diagnose.h"
#include "log.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define TICK_MAX_CHUNKS   16          /* output forwarded per job per tick */
#define FINAL_MAX_CHUNKS  (1 << 30)   /* once the job is over: send everything */

long long monotonic_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id, const job_user_t *user)
{
    memset(w, 0, sizeof *w);
    w->fd = fd;
    w->user = *user;
    snprintf(w->tag, sizeof w->tag, "WORKER %u", worker_id);
}

void ctx_free(worker_ctx_t *w)
{
    pending_clear(w);
    free(w->pending);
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

/* Megabytes, rounded up: a job that holds 300 KB is "1MB", not "0MB". */
static uint32_t ram_mb_of(uint64_t bytes)
{
    return (uint32_t)((bytes + (1u << 20) - 1) >> 20);
}

/* What a job used, for the final report. */
typedef struct
{
    uint64_t peak_ram_bytes, page_faults, cpu_ms;
} job_stats_t;

static void send_result(worker_ctx_t *w, uint32_t job_id, uint8_t attempt,
                        uint8_t outcome, uint8_t reason, int exit_code, int sig,
                        const char *diagnosis, const job_stats_t *stats)
{
    job_result_t r;
    memset(&r, 0, sizeof r);
    if (stats) {
        r.peak_ram_mb  = htonl(ram_mb_of(stats->peak_ram_bytes));
        r.page_faults  = pack64(stats->page_faults);
        r.cpu_time_ms  = pack64(stats->cpu_ms);
    }
    r.job_id      = htonl(job_id);
    r.attempt     = attempt;
    r.outcome     = outcome;
    r.reason      = reason;
    r.exit_code   = pack_i32(exit_code);
    r.term_signal = pack_i32(sig);
    snprintf(r.diagnosis, sizeof r.diagnosis, "%s", diagnosis);
    send_msg(w->fd, MSG_JOB_RESULT, 0, &r, sizeof r);   /* a dead socket shows up in the loop */
}

/* The name a program is given in the job directory: the last part of its path. */
static const char *base_name(const char *command)
{
    const char *slash = strrchr(command, '/');
    return slash && slash[1] ? slash + 1 : command;
}

/* Runs in the forked child only. Never returns. */
static void child_exec(const job_user_t *user, uint32_t job_id, const char *command,
                       uint32_t time_sec, uint32_t ram_mb, const char *program_path, const ckpt_in_t *resume)
{
    setpgid(0, 0);                                      /* own process group: one kill reaches the whole job */
    char exec_path[160] = "";
    isolate_child(user, job_id, time_sec, ram_mb, program_path, base_name(command), exec_path, sizeof exec_path, resume);

    signal(SIGPIPE, SIG_DFL);                           /* we ignore it, the job should not */
    if (program_path) {
        char *argv[] = { exec_path, NULL };
        execv(exec_path, argv);                         /* our own copy of the cached program */
        dprintf(STDERR_FILENO, "cannot run '%s': %s\n", command, strerror(errno));
        _exit(127);
    }
    char *argv[] = { (char *)command, NULL };
    execvp(command, argv);
    dprintf(STDERR_FILENO, "cannot run '%s': %s\n", command, strerror(errno));
    _exit(127);                                         /* same code a shell uses */
}

/* A job that could not even be started (its program never arrived, say). */
void worker_send_result(worker_ctx_t *w, uint32_t job_id, uint8_t attempt, uint8_t reason, const char *diagnosis)
{
    send_result(w, job_id, attempt, JOB_FAILED, reason, 0, 0, diagnosis, NULL);
}

void job_start(worker_ctx_t *w, const assign_job_t *a, const char *program_path, const ckpt_in_t *resume)
{
    uint32_t id = ntohl(a->job_id);
    uint32_t secs = ntohl(a->time_sec), ram = ntohl(a->ram_mb);
    char command[MAX_PATH_LEN];
    memcpy(command, a->command, sizeof command);
    command[sizeof command - 1] = '\0';

    if (reserve_slot(w) < 0) {
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0, "Out of memory", NULL);
        return;
    }

    job_dir_remove(id);                                 /* a run that died with its worker may have left this behind */
    log_line(w->tag, "Job %u ASSIGNED, forking...", id);
    pid_t pid = fork();
    if (pid < 0) {
        log_line(w->tag, "Job %u: fork failed: %s", id, strerror(errno));
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0, "fork failed", NULL);
        return;
    }
    if (pid == 0)
        child_exec(&w->user, id, command, secs, ram, program_path, resume);
    setpgid(pid, pid);                                  /* child does it too; whoever is first wins */

    w->jobs[w->njobs++] = (running_job_t){
        .job_id = id, .attempt = a->attempt, .pid = pid,
        .deadline_ms = monotonic_ms() + (long long)secs * 1000, .time_sec = secs, .ram_mb = ram,
        .ckpt_number = resume ? resume->number : 0,     /* new checkpoints carry on from its number */
    };
    if (program_path) {                                 /* it runs from a cached program: keep that program safe */
        snprintf(w->jobs[w->njobs - 1].cached_hash, HASH_HEX_LEN, "%s", a->hash);
        cache_touch(a->hash);
        cache_pin(a->hash);
    }
    log_line(w->tag, "Job %u started: '%s' (pid %d, limit %us)", id, command, (int)pid, secs);

    job_started_t st = { .job_id = a->job_id, .attempt = a->attempt, .pid = htonl((uint32_t)pid) };
    send_msg(w->fd, MSG_JOB_STARTED, 0, &st, sizeof st);
}

/* Fill `out` with the latest figures of the running jobs (at most `max`), in wire
   order. Returns how many. Jobs we have not managed to look at yet are left out. */
size_t jobs_telemetry(const worker_ctx_t *w, job_telemetry_t *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < w->njobs && n < max; i++) {
        const running_job_t *j = &w->jobs[i];
        if (!j->have_sample)
            continue;
        out[n].job_id      = htonl(j->job_id);
        out[n].page_faults = pack64(j->sample.page_faults);
        out[n].cpu_time_ms = pack64(j->sample.cpu_ms);
        out[n].ram_mb      = htonl(ram_mb_of(j->sample.ram_bytes));
        n++;
    }
    return n;
}

/* KILL_JOB from the scheduler (cancel, later preemption). The job is not removed
   here: it dies, jobs_reap() collects it and reports the reason we recorded. */
void job_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason)
{
    if (pending_kill(w, job_id, reason))                /* it was still waiting for its program */
        return;
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        if (j->job_id != job_id)
            continue;
        j->kill_reason = reason;
        if (reason == KILL_MIGRATE) {
            /* Migration is polite: SIGTERM lets the job save a last checkpoint and exit. If it is
               still there after MIGRATE_KILL_DELAY_SEC, jobs_tick sends SIGKILL. */
            log_line(w->tag, "Job %u: moving to another worker: SIGTERM now, SIGKILL in %d s if it is still running",
                     job_id, MIGRATE_KILL_DELAY_SEC);
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            j->term_sec = t.tv_sec;
            j->term_nsec = t.tv_nsec;
            kill(-j->pid, SIGTERM);
            return;
        }
        log_line(w->tag, "Job %u: killing it, as the scheduler asked", job_id);
        kill(-j->pid, SIGKILL);                         /* the whole group, like every other kill */
        return;
    }
    log_line(w->tag, "Job %u: asked to kill it, but it is not running here (finished already?)", job_id);
}

/* Has the job used up its -ram? (see jobs_tick) Not judged in its first second: until it has
 * exec'd, the child is still a copy of the worker, whose memory is not the job's. */
static bool memory_exhausted(const running_job_t *j, long long now_ms)
{
    long long started_ms = j->deadline_ms - (long long)j->time_sec * 1000;
    if (now_ms - started_ms < 1000)
        return false;
    uint64_t limit = (uint64_t)j->ram_mb << 20;
    if (j->sample.ram_bytes > limit)
        return true;
#ifdef __linux__
    /* The address space is capped at exactly `limit`, so a job that is 85% of the way there is
     * about to have every allocation refused. (vsize is 0 if it could not be read.) */
    if (j->sample.vsize_bytes && j->sample.vsize_bytes >= limit / 100 * 85)
        return true;
#endif
    return false;
}

/* Called every tick: look inside each job (its figures go out with the next
   heartbeat), enforce the wall-clock limit and the memory limit,
   forward fresh output. */
void jobs_tick(worker_ctx_t *w)
{
    long long now_ms = monotonic_ms();
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        proc_sample_t sm;
        if (proc_sample(j->pid, &sm) == 0) {            /* fails once it is gone: keep the last look */
            j->sample = sm;
            j->have_sample = true;
            if (sm.ram_bytes > j->ram_peak_bytes)
                j->ram_peak_bytes = sm.ram_bytes;
        }

        if (j->kill_reason == KILL_MIGRATE && !j->killed_hard) {   /* the grace period for saving */
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            double waited = (double)(t.tv_sec - j->term_sec) + (double)(t.tv_nsec - j->term_nsec) / 1e9;
            if (waited >= MIGRATE_KILL_DELAY_SEC) {
                log_line(w->tag, "Job %u: still running %d s after SIGTERM, killing it", j->job_id, MIGRATE_KILL_DELAY_SEC);
                j->killed_hard = true;
                kill(-j->pid, SIGKILL);
            }
        }

        if (!j->timed_out && now_ms >= j->deadline_ms) {
            log_line(w->tag, "Job %u reached its %us time limit, killing it", j->job_id, j->time_sec);
            j->timed_out = true;
            kill(-j->pid, SIGKILL);                     /* the whole group, not just the first process */
        }
        /* The -ram limit. RLIMIT_AS (set in isolate_child) stops a job from ever holding more than
         * its limit, but all that does to a leaking program is make malloc() fail: a job that
         * ignores the failure would just sit there until its time ran out, and macOS ignores
         * RLIMIT_AS altogether. So the worker also watches: a job whose resident memory exceeds
         * -ram, or (Linux) whose address space has grown to the brink of the limit and can no
         * longer allocate, is killed and reported as "Memory limit exceeded". */
        if (!j->timed_out && !j->over_memory && j->have_sample && memory_exhausted(j, now_ms)) {
            log_line(w->tag, "Job %u is using up its %uMB, killing it", j->job_id, j->ram_mb);
            j->over_memory = true;
            kill(-j->pid, SIGKILL);
        }
        job_output_flush(w, j, TICK_MAX_CHUNKS);
        job_checkpoint_poll(w, j);                      /* did it save its progress? */
    }
}

/* The scheduler is gone, so nobody is waiting for these jobs any more (it will
   treat them as lost and run them elsewhere). Stop every one, so no work is
   done twice, and clear out their directories. */
int jobs_kill_all(worker_ctx_t *w)
{
    pending_clear(w);                                   /* jobs still waiting for their program */
    int killed = (int)w->njobs;
    for (size_t i = 0; i < w->njobs; i++) {
        running_job_t *j = &w->jobs[i];
        kill(-j->pid, SIGKILL);
        waitpid(j->pid, NULL, 0);                       /* reap: no zombies */
        job_dir_remove(j->job_id);
        if (j->cached_hash[0])
            cache_unpin(j->cached_hash);
        log_line(w->tag, "Job %u killed (connection to the scheduler lost)", j->job_id);
    }
    w->njobs = 0;
    return killed;
}

void jobs_reap(worker_ctx_t *w)
{
    for (size_t i = 0; i < w->njobs; ) {
        int status;
        struct rusage ru;
        pid_t r = wait4(w->jobs[i].pid, &status, WNOHANG, &ru);   /* ru: what it used, now it is over */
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
        } else if (rj.kill_reason == KILL_PREEMPT) {
            reason = END_PREEMPTED;
            snprintf(diag, sizeof diag, "Preempted by a priority 1 job");
        } else if (rj.kill_reason == KILL_MIGRATE) {
            reason = END_MIGRATED;                      /* however it ended (exit 0 after SIGTERM, or SIGKILL) */
            snprintf(diag, sizeof diag, "Moved to another worker");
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
        job_checkpoint_poll(w, &rj);                    /* a checkpoint written just before it ended */

        /* The kernel's own totals are exact, unlike our looks every half second.
           (ru_maxrss is in kilobytes on Linux, bytes on macOS.) If waiting failed there is
           no rusage, and the last look will have to do. */
        if (rj.cached_hash[0])
            cache_unpin(rj.cached_hash);                /* the program may be evicted again */
        job_stats_t stats = { rj.ram_peak_bytes, rj.sample.page_faults, rj.sample.cpu_ms };
        if (r > 0) {
#ifdef __APPLE__
            uint64_t maxrss = (uint64_t)ru.ru_maxrss;
#else
            uint64_t maxrss = (uint64_t)ru.ru_maxrss * 1024;
#endif
            if (maxrss > stats.peak_ram_bytes)
                stats.peak_ram_bytes = maxrss;
            stats.page_faults = (uint64_t)ru.ru_minflt + (uint64_t)ru.ru_majflt;
            stats.cpu_ms = (uint64_t)ru.ru_utime.tv_sec * 1000 + (uint64_t)ru.ru_utime.tv_usec / 1000 +
                           (uint64_t)ru.ru_stime.tv_sec * 1000 + (uint64_t)ru.ru_stime.tv_usec / 1000;
        }
        send_result(w, rj.job_id, rj.attempt, outcome, reason, code, sig, diag, &stats);
        job_dir_remove(rj.job_id);
    }
}
