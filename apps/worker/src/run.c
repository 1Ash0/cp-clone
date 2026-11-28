#include "worker.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

void ctx_init(worker_ctx_t *w, int fd, uint32_t worker_id)
{
    memset(w, 0, sizeof *w);
    w->fd = fd;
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

/* Runs in the forked child only: job directory, output file, exec. Never returns.
   (Isolation: chdir, setuid, rlimits: comes in the next step.) */
static void child_exec(uint32_t job_id, const char *command)
{
    char dir[64], path[96];
    snprintf(dir, sizeof dir, JOB_DIR_FMT, job_id);
    mkdir(dir, 0755);                                   /* already there is fine */
    snprintf(path, sizeof path, "%s/%s", dir, JOB_LOG_NAME);

    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0 || dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0)
        _exit(126);
    close(out);

    signal(SIGPIPE, SIG_DFL);                           /* we ignore it, the job should not */
    char *argv[] = { (char *)command, NULL };
    execvp(command, argv);
    dprintf(STDERR_FILENO, "cannot run '%s': %s\n", command, strerror(errno));
    _exit(127);                                         /* same code a shell uses */
}

void job_start(worker_ctx_t *w, const assign_job_t *a)
{
    uint32_t id = ntohl(a->job_id);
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

    pid_t pid = fork();
    if (pid < 0) {
        log_line(w->tag, "Job %u: fork failed: %s", id, strerror(errno));
        send_result(w, id, a->attempt, JOB_FAILED, END_START_FAILED, 0, 0, "fork failed");
        return;
    }
    if (pid == 0)
        child_exec(id, command);

    w->jobs[w->njobs++] = (running_job_t){ .job_id = id, .attempt = a->attempt, .pid = pid };
    log_line(w->tag, "Job %u started: '%s' (pid %d)", id, command, (int)pid);

    job_started_t st = { .job_id = a->job_id, .attempt = a->attempt, .pid = htonl((uint32_t)pid) };
    send_msg(w->fd, MSG_JOB_STARTED, 0, &st, sizeof st);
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
        uint8_t outcome = JOB_FAILED;

        if (r < 0) {
            snprintf(diag, sizeof diag, "Lost track of the process: %s", strerror(errno));
        } else if (WIFEXITED(status)) {
            code = WEXITSTATUS(status);
            outcome = code == 0 ? JOB_COMPLETED : JOB_FAILED;
            snprintf(diag, sizeof diag, "Exited with code %d", code);
        } else {
            sig = WTERMSIG(status);
            snprintf(diag, sizeof diag, "Killed by signal %d (%s)", sig, strsignal(sig));
        }
        log_line(w->tag, "Job %u finished: %s", rj.job_id, diag);
        send_result(w, rj.job_id, rj.attempt, outcome, END_NORMAL, code, sig, diag);
    }
}
