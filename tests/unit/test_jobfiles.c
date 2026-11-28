// job_open_file: the worker reads files the job controls (output.log, the checkpoint)
// and may be root, so a symlink anywhere on the path must be refused.

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "worker.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

#define ID 4000000007u /* a job number nothing else uses */

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    CHECK(f);
    fputs(text, f);
    fclose(f);
}

static int reads_as(int fd, const char *want)
{
    char buf[32] = "";
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    return n > 0 && strcmp(buf, want) == 0;
}

int main(void)
{
    char dir[64], sub[96], file[128];
    snprintf(dir, sizeof dir, JOB_DIR_FMT, ID);
    snprintf(sub, sizeof sub, "%s/" JOB_CKPT_SUBDIR, dir);
    snprintf(file, sizeof file, "%s/" JOB_CKPT_FILE, sub);
    job_dir_remove(ID);

    /* a normal job directory */
    CHECK(mkdir(dir, 0755) == 0 && mkdir(sub, 0755) == 0);
    put(file, "42");
    put("/tmp/osn_jobfiles_secret", "secret");
    CHECK(reads_as(job_open_file(ID, JOB_CKPT_SUBDIR, JOB_CKPT_FILE), "42"));
    CHECK(job_open_file(ID, JOB_CKPT_SUBDIR, "missing") < 0);
    puts("ok  a normal file is opened, a missing one is not");

    /* the file itself is a link */
    CHECK(unlink(file) == 0 && symlink("/tmp/osn_jobfiles_secret", file) == 0);
    CHECK(job_open_file(ID, JOB_CKPT_SUBDIR, JOB_CKPT_FILE) < 0);
    puts("ok  a symlink as the file is refused");

    /* the checkpoint folder is a link to a folder holding a file of that name */
    CHECK(unlink(file) == 0 && rmdir(sub) == 0);
    CHECK(mkdir("/tmp/osn_jobfiles_dir", 0755) == 0);
    put("/tmp/osn_jobfiles_dir/" JOB_CKPT_FILE, "elsewhere");
    CHECK(symlink("/tmp/osn_jobfiles_dir", sub) == 0);
    CHECK(job_open_file(ID, JOB_CKPT_SUBDIR, JOB_CKPT_FILE) < 0);
    puts("ok  a symlink as the checkpoint folder is refused");

    /* the job directory itself is a link */
    CHECK(unlink(sub) == 0 && rmdir(dir) == 0);
    CHECK(symlink("/tmp/osn_jobfiles_dir", dir) == 0);
    CHECK(job_open_file(ID, NULL, JOB_CKPT_FILE) < 0);
    puts("ok  a symlink as the job directory is refused");

    unlink(dir);
    unlink("/tmp/osn_jobfiles_dir/" JOB_CKPT_FILE);
    rmdir("/tmp/osn_jobfiles_dir");
    unlink("/tmp/osn_jobfiles_secret");
    return 0;
}
