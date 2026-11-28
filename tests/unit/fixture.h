#pragma once
/*
 * Shared by the scheduler unit tests: an in-memory scheduler whose workers and
 * clients sit on one end of a socketpair, so a test can read exactly what the
 * scheduler sent them. Include from a test .c file only (it defines the state).
 */

#include "jobs.h"
#include "net.h"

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
static int peer; /* test's end of the socket of the worker added last */

/* A connection registered with the scheduler (so sched_shutdown frees it).
 * Returns the test's end of the socket. */
static inline int open_pair(conn_t **conn_out)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(set_nonblocking(sv[0]) == 0); /* the scheduler's side must never block, like a real connection */
    conn_t *c = conn_new(sv[0], NULL, 1);
    s.conns = realloc(s.conns, (s.nconns + 1) * sizeof *s.conns);
    s.conns[s.nconns++] = c;
    s.cconns = s.nconns; /* the scheduler's own code grows these tables by capacity: keep it right */
    *conn_out = c;
    return sv[1];
}

/* A registered worker, ALIVE since time 0, with its own connection. */
static inline worker_t *add_worker(uint32_t cores, uint32_t ram)
{
    worker_t *w = malloc(sizeof *w);
    worker_init(w, s.next_worker_id++, cores, ram, 0, 0);
    peer = open_pair(&w->conn);
    w->conn->role = ROLE_WORKER;
    w->conn->worker_id = w->id;
    s.workers = realloc(s.workers, (s.nworkers + 1) * sizeof *s.workers);
    s.workers[s.nworkers++] = w;
    s.cworkers = s.nworkers;
    return w;
}

/* A logged-in client. Returns the test's end of its socket. */
static inline int add_client(const char *user)
{
    conn_t *c;
    int fd = open_pair(&c);
    c->role = ROLE_CLIENT;
    snprintf(c->username, sizeof c->username, "%s", user);
    return fd;
}

/* The next frame the scheduler sent to this client socket, which must be an event. */
static inline event_t next_event(int fd)
{
    msg_hdr_t hdr;
    event_t ev;
    CHECK(recv_msg(fd, &hdr, &ev, sizeof ev) == 0);
    CHECK(hdr.type == MSG_EVENT && hdr.length == sizeof ev);
    return ev;
}

/* The last connection added: where the scheduler thinks a client or worker lives. */
static inline conn_t *last_conn(void) { return s.conns[s.nconns - 1]; }

/* A QUEUED job owned by "lordz". */
static inline job_t *add_job(uint32_t cores, uint32_t ram)
{
    job_t *j = malloc(sizeof *j);
    job_init(j, s.next_job_id++, JOB_QUEUED, 0);
    snprintf(j->owner, sizeof j->owner, "lordz");
    snprintf(j->command, sizeof j->command, "ls");
    j->cores = cores;
    j->ram_mb = ram;
    j->time_sec = 5;
    j->prio = 2;
    s.jobs = realloc(s.jobs, (s.njobs + 1) * sizeof *s.jobs);
    s.jobs[s.njobs++] = j;
    s.cjobs = s.njobs;
    return j;
}

/* Fresh scheduler for each group of tests. */
static inline void setup(sched_algo_t algo)
{
    memset(&s, 0, sizeof s);
    s.listen_fd = -1;
    s.discovery_fd = -1; /* 0 would be stdin, and sched_shutdown closes it */
    s.algo = algo;
    s.next_worker_id = WORKER_ID_FIRST;
    s.next_job_id = JOB_ID_FIRST;
    s.next_cron_id = CRON_ID_FIRST;
}

static inline void teardown(void)
{
    close(peer);
    sched_shutdown(&s);
}
