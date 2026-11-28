// A job whose command is a readable file gets the file's SHA-1; anything else runs by path.

#include "fixture.h"

static job_t *job_for(const char *command)
{
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    snprintf(sp.owner, sizeof sp.owner, "lordz");
    snprintf(sp.command, sizeof sp.command, "%s", command);
    sp.cores = 1;
    sp.ram_mb = 10;
    sp.time_sec = 5;
    sp.prio = 2;
    job_t *j = jobs_create(&s, &sp, JOB_QUEUED, 0);
    CHECK(j != NULL);
    return j;
}

int main(void)
{
    setup(ALGO_FIFO);

    char path[] = "/tmp/programtest_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && write(fd, "abc", 3) == 3);
    close(fd);

    job_t *file = job_for(path);
    CHECK(file->has_file && file->file_size == 3);
    CHECK(strcmp(file->hash, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);
    puts("ok  a command that is a readable file: its size and SHA-1 are recorded");

    CHECK(!job_for("ls")->has_file); /* a bare command is found in PATH on the worker */
    CHECK(!job_for("/no/such/program")->has_file); /* a path we cannot read: runs by path */
    CHECK(!job_for("/tmp")->has_file); /* a directory is not a program */
    puts("ok  a bare command, an unreadable path and a directory run by path, nothing to send");

    unlink(path);
    teardown();
    return 0;
}
