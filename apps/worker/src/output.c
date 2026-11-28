#define _XOPEN_SOURCE 700   /* nftw */
#include "worker.h"
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <unistd.h>

/* Open a file inside a job's directory (optionally one folder deeper) for reading. The job owns
   that directory and we may be root, so every step refuses a symlink: O_NOFOLLOW on the last
   name alone would still let the job swap /tmp/osn_job_N or its checkpoint folder for a link
   that leads somewhere else. Returns -1 if anything is missing or is a link. */
int job_open_file(uint32_t job_id, const char *subdir, const char *name)
{
    char dir[64];
    snprintf(dir, sizeof dir, JOB_DIR_FMT, job_id);
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dfd < 0) return -1;
    if (subdir) {
        int sub = openat(dfd, subdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        close(dfd);
        if (sub < 0) return -1;
        dfd = sub;
    }
    int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW);
    close(dfd);
    return fd;
}

/* Forward what the job has written to output.log since last time, in
   OUTPUT_CHUNK_SIZE pieces. At most max_chunks per call, so one noisy job
   cannot hold the loop; the rest goes out on the next tick. */
void job_output_flush(worker_ctx_t *w, running_job_t *j, int max_chunks)
{
    int fd = job_open_file(j->job_id, NULL, JOB_LOG_NAME);   /* not created yet: nothing to send */
    if (fd < 0) return;

    uint8_t buf[OUTPUT_CHUNK_SIZE];
    output_hdr_t hdr = { .job_id = htonl(j->job_id), .attempt = j->attempt };

    for (int i = 0; i < max_chunks; i++) {
        ssize_t n = pread(fd, buf, sizeof buf, j->sent);
        if (n <= 0) break;                               /* caught up (or read error) */
        if (send_msg2(w->fd, MSG_JOB_OUTPUT, 0, &hdr, sizeof hdr, buf, (uint32_t)n) < 0)
            break;
        j->sent += n;
    }
    close(fd);
}

static int remove_entry(const char *path, const struct stat *sb, int type, struct FTW *ftw)
{
    (void)sb; (void)type; (void)ftw;
    return remove(path);                                 /* files and (already emptied) dirs */
}

/* Children first (FTW_DEPTH), and never follow symlinks out of the directory (FTW_PHYS). */
void job_dir_remove(uint32_t job_id)
{
    char dir[64];
    snprintf(dir, sizeof dir, JOB_DIR_FMT, job_id);
    nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}
