#include "worker.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static ckpt_stamp_t stamp_of(const struct stat *st)
{
    ckpt_stamp_t s;
    s.ino = st->st_ino;
    s.size = st->st_size;
#ifdef __APPLE__
    s.sec = st->st_mtimespec.tv_sec;
    s.nsec = st->st_mtimespec.tv_nsec;
#else
    s.sec = st->st_mtim.tv_sec;
    s.nsec = st->st_mtim.tv_nsec;
#endif
    return s;
}

static int same_stamp(const ckpt_stamp_t *a, const ckpt_stamp_t *b)
{
    return a->ino == b->ino && a->sec == b->sec && a->nsec == b->nsec && a->size == b->size;
}

void job_checkpoint_poll(worker_ctx_t *w, running_job_t *j)
{
    char path[128];
    snprintf(path, sizeof path, JOB_DIR_FMT "/" JOB_CKPT_SUBDIR "/" JOB_CKPT_FILE, j->job_id);

    /* The job controls this file, and we may be root: never follow a symlink the job put
       there (to /etc/shadow, say), and only read a regular file. */
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return;                                     /* it has not saved anything (yet) */
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return;
    }

    ckpt_stamp_t now = stamp_of(&st);
    if (same_stamp(&now, &j->ckpt_seen)) {          /* nothing new since last time */
        close(fd);
        return;
    }
    j->ckpt_seen = now;                             /* remembered even if we refuse it below: no log spam */
    if (st.st_mtime == CKPT_PLACED_MTIME) {         /* the one we put there ourselves: the scheduler has it */
        close(fd);
        return;
    }

    if (st.st_size > MAX_CHECKPOINT_BYTES) {
        log_line(w->tag, "Job %u: its checkpoint is %lld bytes, over the %d byte limit: ignored",
                 j->job_id, (long long)st.st_size, MAX_CHECKPOINT_BYTES);
        close(fd);
        return;
    }

    uint8_t data[MAX_CHECKPOINT_BYTES];
    size_t got = 0;
    ssize_t n;
    while (got < sizeof data && (n = read(fd, data + got, sizeof data - got)) > 0)
        got += (size_t)n;
    close(fd);

    checkpoint_hdr_t hdr = { .job_id = htonl(j->job_id), .number = htonl(++j->ckpt_number) };
    send_msg2(w->fd, MSG_CHECKPOINT_DATA, 0, &hdr, sizeof hdr, data, (uint32_t)got);
    if (j->ckpt_number == 1 || j->ckpt_number % 25 == 0)     /* a job may save several times a second */
        log_line(w->tag, "Job %u: checkpoint #%u (%zu bytes) sent to the scheduler", j->job_id, j->ckpt_number, got);
}
