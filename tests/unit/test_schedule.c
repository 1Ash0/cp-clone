// Scheduling pass: a job that fits is assigned and its resources reserved;
// one that does not fit waits, and holds back the jobs behind it (FIFO).
// Each worker sits on one end of a socketpair so the test can read the
// ASSIGN_JOB that the pass sends.

#include "jobs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c)                                \
    do                                          \
    {                                           \
        if (!(c))                               \
        {                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", \
                    __FILE__, __LINE__, #c);    \
            exit(1);                            \
        }                                       \
    } while (0)

static sched_t s;
static int peer; /* test's end of the worker's socket */

static void add_worker(uint32_t cores, uint32_t ram)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    peer = sv[1];

    worker_t *w = malloc(sizeof *w);
    worker_init(w, s.next_worker_id++, cores, ram, 0, 0);
    w->conn = conn_new(sv[0], NULL, 1);
    s.conns = realloc(s.conns, (s.nconns + 1) * sizeof *s.conns);
    s.conns[s.nconns++] = w->conn; /* so sched_shutdown frees it */
    s.workers = realloc(s.workers, (s.nworkers + 1) * sizeof *s.workers);
    s.workers[s.nworkers++] = w;
}

static job_t *add_job(uint32_t cores, uint32_t ram)
{
    job_t *j = malloc(sizeof *j);
    job_init(j, s.next_job_id++, JOB_QUEUED, 0);
    snprintf(j->command, sizeof j->command, "ls");
    j->cores = cores;
    j->ram_mb = ram;
    j->time_sec = 5;
    s.jobs = realloc(s.jobs, (s.njobs + 1) * sizeof *s.jobs);
    s.jobs[s.njobs++] = j;
    return j;
}

/* 1 if a frame is waiting on the worker's socket, 0 if not. */
static int frame_waiting(void)
{
    char b;
    return recv(peer, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 1;
}

static void test_fit_and_block(void)
{
    add_worker(2, 512);
    job_t *a = add_job(1, 100);
    job_t *big = add_job(4, 100); /* needs more cores than the worker has */
    job_t *small = add_job(1, 100);

    sched_pass(&s, 0);

    CHECK(a->state == JOB_RUNNING && a->attempt == 1 && a->worker_id == s.workers[0]->id);
    CHECK(s.workers[0]->cores_free == 1 && s.workers[0]->ram_free_mb == 412);
    CHECK(s.workers[0]->running_jobs == 1);

    msg_hdr_t hdr;
    assign_job_t msg;
    CHECK(recv_msg(peer, &hdr, &msg, sizeof msg) == 0);
    CHECK(hdr.type == MSG_ASSIGN_JOB && hdr.length == sizeof msg);
    CHECK(ntohl(msg.job_id) == a->id && strcmp(msg.command, "ls") == 0);
    CHECK(msg.binary_mode == BIN_PATH_COMMAND);
    puts("ok  job that fits is assigned, resources reserved");

    CHECK(big->state == JOB_QUEUED);
    CHECK(small->state == JOB_QUEUED); /* would fit, but FIFO keeps it behind `big` */
    CHECK(!frame_waiting());
    puts("ok  job that does not fit waits and blocks the queue");
}

static void test_worker_rules(void)
{
    worker_t *w = s.workers[0];
    /* One core is still free after the first job. */
    job_t *big = s.jobs[1], *small = s.jobs[2];
    big->cores = 1; /* shrink it so it fits */

    worker_set_state(w, WORKER_SUSPECTED, 0);
    sched_pass(&s, 0);
    CHECK(big->state == JOB_QUEUED); /* only ALIVE workers get jobs */

    worker_set_state(w, WORKER_ALIVE, 0);
    big->excluded_worker = w->id;
    sched_pass(&s, 0);
    CHECK(big->state == JOB_QUEUED); /* excluded worker is skipped */
    puts("ok  suspected and excluded workers are skipped");

    big->excluded_worker = 0;
    sched_pass(&s, 0);
    CHECK(big->state == JOB_RUNNING && small->state == JOB_QUEUED); /* no cores left for small */
    puts("ok  queue order is kept when capacity runs out");
}

int main(void)
{
    memset(&s, 0, sizeof s);
    s.listen_fd = -1;
    s.next_worker_id = WORKER_ID_FIRST;
    s.next_job_id = JOB_ID_FIRST;

    test_fit_and_block();
    test_worker_rules();

    close(peer);
    sched_shutdown(&s);
    return 0;
}
