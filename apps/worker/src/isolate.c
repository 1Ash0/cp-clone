#include "worker.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

int isolation_init(job_user_t *u)
{
    memset(u, 0, sizeof *u);
    if (geteuid() != 0) {
        log_line("WORKER", "WARNING: not running as root. Jobs run as the current user, "
                           "without a user switch or a process limit. Use sudo for full isolation.");
        return 0;
    }
    struct passwd *pw = getpwnam(JOB_USER);
    if (!pw) {
        log_line("WORKER", "ERROR: user '%s' not found, cannot isolate jobs", JOB_USER);
        return -1;
    }
    u->drop = true;
    u->uid  = pw->pw_uid;
    u->gid  = pw->pw_gid;
    return 0;
}

/* The job must not inherit the worker's own plumbing: its socket to the scheduler (a job
   could write forged frames into it), its cache or any other descriptor, and its stdin (the
   admin types `drain` there, and a job that reads would steal the keystrokes). stdin
   becomes /dev/null; everything above stderr is closed. Runs first, so every file the child
   opens afterwards is its own. */
static void detach_from_worker(void)
{
    int null = open("/dev/null", O_RDONLY);
    if (null < 0 || dup2(null, STDIN_FILENO) < 0)
        _exit(SETUP_FAILED_EXIT);
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 4096)
        max = 4096;
    for (int fd = STDERR_FILENO + 1; fd < max; fd++)    /* includes `null` if it got a high number */
        close(fd);
}

/* Setup failed after output.log became stderr: say why, then leave. */
static void die(const char *what)
{
    dprintf(STDERR_FILENO, "job setup failed: %s: %s\n", what, strerror(errno));
    _exit(SETUP_FAILED_EXIT);
}

static void limit(int resource, rlim_t soft, rlim_t hard, const char *name)
{
    struct rlimit rl = { .rlim_cur = soft, .rlim_max = hard };
    if (setrlimit(resource, &rl) < 0)
        die(name);
}

void isolate_child(const job_user_t *u, uint32_t job_id, uint32_t time_sec, uint32_t ram_mb,
                   const char *program_src, const char *program_name, char *exec_path, size_t exec_cap,
                   const ckpt_in_t *resume)
{
    detach_from_worker();

    char dir[64];
    snprintf(dir, sizeof dir, JOB_DIR_FMT, job_id);

    /* 1. The job's own directory. We go through a directory fd, not the path:
          O_NOFOLLOW stops a symlink planted at /tmp/osn_job_N from sending
          our chown somewhere else. Nothing can be reported yet (stderr is
          not redirected), so these failures just exit. */
    mkdir(dir, 0755);                                   /* already there is fine */
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dfd < 0) _exit(SETUP_FAILED_EXIT);
    if (u->drop && fchown(dfd, u->uid, u->gid) < 0) _exit(SETUP_FAILED_EXIT);
    if (fchdir(dfd) < 0) _exit(SETUP_FAILED_EXIT);
    close(dfd);

    /* 2. stdout and stderr go to output.log. Done while we are still allowed
          to write anywhere, so every later failure can land in the log. */
    int out = open(JOB_LOG_NAME, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (out < 0) _exit(SETUP_FAILED_EXIT);
    if (u->drop && fchown(out, u->uid, u->gid) < 0) _exit(SETUP_FAILED_EXIT);
    if (dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0) _exit(SETUP_FAILED_EXIT);
    close(out);

    /* 2b. A program that arrived as a file runs from its own copy in the job directory, so
          the job can never touch the cached original. Copied while we may still read the cache. */
    if (program_src) {
        snprintf(exec_path, exec_cap, "./%s", program_name);
        int in = open(program_src, O_RDONLY);
        int outf = in < 0 ? -1 : open(exec_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0755);
        if (in < 0 || outf < 0) die("copy the program");
        char buf[64 * 1024];
        ssize_t n;
        while ((n = read(in, buf, sizeof buf)) > 0)
            for (ssize_t done = 0; done < n; ) {
                ssize_t w = write(outf, buf + done, (size_t)(n - done));
                if (w < 0) die("copy the program");
                done += w;
            }
        if (n < 0) die("copy the program");
        if (u->drop && fchown(outf, u->uid, u->gid) < 0) die("chown the program");
        fchmod(outf, 0755);
        close(in);
        close(outf);
    }

    /* 2c. The checkpoint directory: a place where the job can save its progress. It lives
          inside the job directory (so it is cleaned up with it) and belongs to the job's
          user. If a saved checkpoint was put there for us (a job that starts again), that
          file is handed over too. The job learns the path from OSN_CHECKPOINT_DIR. */
    if (mkdir(JOB_CKPT_SUBDIR, 0755) < 0 && errno != EEXIST) die("create the checkpoint directory");
    if (resume) {
        int cfd = open(JOB_CKPT_SUBDIR "/" JOB_CKPT_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
        if (cfd < 0 || (resume->size && write(cfd, resume->data, resume->size) != (ssize_t)resume->size))
            die("write the saved checkpoint");
        close(cfd);
        struct timespec marked[2] = { { CKPT_PLACED_MTIME, 0 }, { CKPT_PLACED_MTIME, 0 } };
        utimensat(AT_FDCWD, JOB_CKPT_SUBDIR "/" JOB_CKPT_FILE, marked, AT_SYMLINK_NOFOLLOW);
    }
    if (u->drop) {
        if (lchown(JOB_CKPT_SUBDIR, u->uid, u->gid) < 0) die("chown the checkpoint directory");
        if (lchown(JOB_CKPT_SUBDIR "/" JOB_CKPT_FILE, u->uid, u->gid) < 0 && errno != ENOENT)
            die("chown the saved checkpoint");
    }
    char ckpt_dir[96];
    snprintf(ckpt_dir, sizeof ckpt_dir, JOB_DIR_FMT "/" JOB_CKPT_SUBDIR, job_id);
    setenv(ENV_CHECKPOINT_DIR, ckpt_dir, 1);

    /* 3. Drop root: groups first, then gid, then uid (after setuid we can no
          longer change the other two). Every call is checked, and we make
          sure root cannot be taken back. */
    if (u->drop) {
        if (setgroups(0, NULL) < 0) die("setgroups");
        if (setgid(u->gid) < 0)     die("setgid");
        if (setuid(u->uid) < 0)     die("setuid");
        if (setuid(0) == 0) {
            dprintf(STDERR_FILENO, "job setup failed: could become root again\n");
            _exit(SETUP_FAILED_EXIT);
        }
    }

    /* 4. Resource limits. CPU is the job's own -time: the soft limit sends
          SIGXCPU, the hard one (a second later) SIGKILL. */
    limit(RLIMIT_CPU, time_sec, (rlim_t)time_sec + 1, "RLIMIT_CPU");
#ifndef __APPLE__   /* macOS does not enforce RLIMIT_AS; its memory watchdog comes later */
    limit(RLIMIT_AS, (rlim_t)ram_mb << 20, (rlim_t)ram_mb << 20, "RLIMIT_AS");
#else
    (void)ram_mb;
#endif
    /* Fork-bomb guard. RLIMIT_NPROC counts processes per user, not per job, so all
       jobs (all "nobody") share this budget. Set after setuid on purpose: a limit
       that is already exceeded makes a later setuid or exec fail. Without root the
       jobs run as you, so the limit counts all your processes: a job can then fail
       to fork at once, which is the "single-process programs" caveat of the spec. */
    limit(RLIMIT_NPROC, NPROC_LIMIT, NPROC_LIMIT, "RLIMIT_NPROC");
}
