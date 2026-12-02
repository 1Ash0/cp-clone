#include "server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cancel.h"
#include "migrate.h"
#include "checkpoints.h"
#include "cron.h"
#include "discover.h"
#include "health.h"
#include "jobs.h"
#include "log.h"
#include "logs.h"
#include "programs.h"
#include "transfer.h"
#include "net.h"

/* ---------- args / init ---------- */

static int parse_port(const char *str, uint16_t *out)
{
    char *end;
    errno = 0;
    long v = strtol(str, &end, 10);
    if (errno || end == str || *end || v < 1 || v > 65535)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

static void usage(void)
{
    log_line(SCHED_LOG_TAG,
             "Usage: ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <p>]");
}

int sched_parse_args(sched_t *s, int argc, char **argv)
{
    memset(s, 0, sizeof *s);
    s->listen_fd = -1;
    s->discovery_fd = -1;
    s->discovery_port = DEFAULT_DISCOVERY_PORT;
    s->next_worker_id = WORKER_ID_FIRST;
    s->next_job_id = JOB_ID_FIRST;
    s->next_cron_id = CRON_ID_FIRST;

    if (argc < 3 || parse_port(argv[1], &s->port) < 0)
    {
        usage();
        return -1;
    }
    if (strcmp(argv[2], "FIFO") == 0)
        s->algo = ALGO_FIFO;
    else if (strcmp(argv[2], "PRIORITY") == 0)
        s->algo = ALGO_PRIORITY;
    else
    {
        usage();
        return -1;
    }

    int i = 3;
    if (i < argc && strcmp(argv[i], "-discovery-port") == 0)
    {
        if (i + 1 >= argc || parse_port(argv[i + 1], &s->discovery_port) < 0)
        {
            usage();
            return -1;
        }
        i += 2;
    }
    if (i != argc)
    {
        usage();
        return -1;
    }
    return 0;
}

int sched_init(sched_t *s)
{
    s->listen_fd = tcp_listen(s->port);
    if (s->listen_fd < 0)
    {
        log_line(SCHED_LOG_TAG, "Cannot listen on port %u: %s", s->port, strerror(errno));
        return -1;
    }
    if (set_nonblocking(s->listen_fd) < 0)
    {
        log_line(SCHED_LOG_TAG, "Cannot make listen socket non-blocking: %s", strerror(errno));
        return -1;
    }

    /* Discovery is a convenience: without it workers can still use the
     * fallback address, so a failure here is reported but not fatal. */
    s->discovery_fd = discovery_listen(s->discovery_port);
    if (s->discovery_fd < 0)
        log_line(SCHED_LOG_TAG, "WARNING: cannot open discovery port %u (%s). "
                                "Workers and clients must use the fallback address.",
                 s->discovery_port, strerror(errno));
    return 0;
}

/* ---------- signals ---------- */

static sched_t *g_sched;

static void on_stop_signal(int sig)
{
    (void)sig;
    if (g_sched)
        g_sched->stop = 1;
}

void sched_install_signals(sched_t *s)
{
    g_sched = s;
    signal(SIGPIPE, SIG_IGN); /* safety net; sockets also use MSG_NOSIGNAL */

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal; /* no SA_RESTART: poll() returns EINTR */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

/* ---------- worker table ---------- */

worker_t *sched_find_worker(sched_t *s, uint32_t id)
{
    for (size_t i = 0; i < s->nworkers; i++)
        if (s->workers[i]->id == id)
            return s->workers[i];
    return NULL;
}

static worker_t *add_worker(sched_t *s, uint32_t cores, uint32_t ram_mb,
                            uint32_t gpu, time_t now)
{
    if (s->nworkers == s->cworkers)
    {
        size_t ncap = s->cworkers ? s->cworkers * 2 : 8;
        worker_t **nw = realloc(s->workers, ncap * sizeof *nw);
        if (!nw)
            return NULL;
        s->workers = nw;
        s->cworkers = ncap;
    }
    worker_t *w = malloc(sizeof *w);
    if (!w)
        return NULL;
    worker_init(w, s->next_worker_id++, cores, ram_mb, gpu, now);
    w->last_heartbeat_ms = sched_clock_ms(s, now);
    s->workers[s->nworkers++] = w;
    return w;
}

/* ---------- message handlers ---------- */

static int handle_register(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                           const uint8_t *payload, time_t now)
{
    register_resp_t resp;
    memset(&resp, 0, sizeof resp);

    if (c->role != ROLE_UNKNOWN)
    {
        log_line(SCHED_LOG_TAG, "%s: duplicate REGISTER, closing", c->peer_str);
        return -1;
    }

    register_req_t rq;
    int bad = hdr->length < sizeof rq;
    if (!bad)
    {
        memcpy(&rq, payload, sizeof rq);
        size_t want = sizeof rq + (size_t)ntohs(rq.n_hashes) * sizeof(sha1_hex_t);
        bad = hdr->length != want || ntohl(rq.cores) == 0 || ntohl(rq.ram_mb) == 0;
    }
    if (bad)
    {
        log_line(SCHED_LOG_TAG, "%s: malformed REGISTER, closing", c->peer_str);
        resp.err = ERR_BAD_ARGS;
        conn_send(c, MSG_REGISTER_RESP, hdr->req_id, &resp, sizeof resp);
        return -1;
    }

    worker_t *w = add_worker(s, ntohl(rq.cores), ntohl(rq.ram_mb), ntohl(rq.gpu), now);
    if (!w)
    {
        resp.err = ERR_INTERNAL;
        conn_send(c, MSG_REGISTER_RESP, hdr->req_id, &resp, sizeof resp);
        return -1;
    }
    snprintf(w->addr, sizeof w->addr, "%s", c->peer_str);
    w->conn = c;
    size_t n_hashes = ntohs(rq.n_hashes); /* the programs it found in its cache folder */
    if (n_hashes)
        worker_set_hashes(w, (const sha1_hex_t *)(payload + sizeof rq), n_hashes);
    c->role = ROLE_WORKER;
    c->worker_id = w->id;

    log_line(SCHED_LOG_TAG, "Worker %u connected. Cores: %u, RAM: %uMB, GPU: %u",
             w->id, w->cores_total, w->ram_total_mb, w->gpu_total);
    if (w->nhashes)
        log_line(SCHED_LOG_TAG, "Worker %u already has %zu program(s) in its cache", w->id, w->nhashes);

    resp.err = ERR_OK;
    resp.worker_id = htonl(w->id);
    int rc = conn_send(c, MSG_REGISTER_RESP, hdr->req_id, &resp, sizeof resp);
    sched_pass(s, now); /* a new worker may be able to take queued jobs */
    return rc;
}

static int handle_login(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now)
{
    (void)s;
    (void)now;
    login_resp_t resp;
    memset(&resp, 0, sizeof resp);

    if (c->role != ROLE_UNKNOWN || hdr->length != sizeof(login_t))
    {
        log_line(SCHED_LOG_TAG, "%s: bad or duplicate LOGIN, closing", c->peer_str);
        return -1;
    }

    /* The name arrives as a fixed 32-byte field. A name with no terminator inside it is 32
     * characters or more: too long, not "31 characters and then cut off". */
    char name[MAX_USERNAME];
    memcpy(name, payload, sizeof name);
    bool terminated = memchr(name, '\0', sizeof name) != NULL;
    name[MAX_USERNAME - 1] = '\0';

    if (!terminated || !username_valid(name))
    {
        log_line(SCHED_LOG_TAG, "%s: rejected username", c->peer_str);
        resp.err = ERR_BAD_USERNAME;
        snprintf(resp.message, sizeof resp.message,
                 "Username must be 1-%d letters, digits, '_', '-' or '.'", MAX_USERNAME - 1);
        /* Keep the connection: the client asks the user again and retries. */
        return conn_send(c, MSG_LOGIN_RESP, hdr->req_id, &resp, sizeof resp);
    }

    c->role = ROLE_CLIENT;
    snprintf(c->username, sizeof c->username, "%s", name);
    log_line(SCHED_LOG_TAG, "Client '%s' connected from %s", c->username, c->peer_str);

    resp.err = ERR_OK;
    snprintf(resp.message, sizeof resp.message, "Welcome, %s", c->username);
    return conn_send(c, MSG_LOGIN_RESP, hdr->req_id, &resp, sizeof resp);
}

/* Reply is nodes_resp_t followed by one node_info_t per worker. DEAD
 * workers are history, so they are left out. */
static int handle_nodes(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                        const uint8_t *payload, time_t now)
{
    (void)payload;
    (void)now;
    if (c->role != ROLE_CLIENT)
    {
        log_line(SCHED_LOG_TAG, "%s: NODES_REQ before LOGIN, closing", c->peer_str);
        return -1;
    }

    size_t count = 0;
    for (size_t i = 0; i < s->nworkers; i++)
        if (s->workers[i]->state != WORKER_DEAD)
            count++;

    size_t len = sizeof(nodes_resp_t) + count * sizeof(node_info_t);
    uint8_t *buf = calloc(1, len);
    if (!buf)
        return -1;

    nodes_resp_t head = {.count = htonl((uint32_t)count)};
    memcpy(buf, &head, sizeof head);

    size_t at = sizeof head;
    for (size_t i = 0; i < s->nworkers; i++)
    {
        const worker_t *w = s->workers[i];
        if (w->state == WORKER_DEAD)
            continue;
        node_info_t n = {
            .id = htonl(w->id),
            .state = (uint8_t)w->state,
            .cores_free = htonl(w->cores_free),
            .cores_total = htonl(w->cores_total),
            .ram_free_mb = htonl(w->ram_free_mb),
            .ram_total_mb = htonl(w->ram_total_mb),
            .gpu_free = htonl(w->gpu_free),
            .gpu_total = htonl(w->gpu_total),
            .running_jobs = htonl(w->running_jobs),
        };
        memcpy(buf + at, &n, sizeof n);
        at += sizeof n;
    }

    int rc = conn_send(c, MSG_NODES_RESP, hdr->req_id, buf, (uint32_t)len);
    free(buf);
    return rc;
}

/* Indexed by msg_type_t. NULL = known type, not implemented yet. */
static const msg_handler_fn handlers[MSG_HEARTBEAT_ACK + 1] = {
    [MSG_REGISTER] = handle_register,
    [MSG_HEARTBEAT] = handle_heartbeat,
    [MSG_DRAIN_NOTIFY] = handle_drain_notify,
    [MSG_BYE] = handle_bye,
    [MSG_LOGIN] = handle_login,
    [MSG_NODES_REQ] = handle_nodes,
    [MSG_SUBMIT] = handle_submit,
    [MSG_STATUS_REQ] = handle_status,
    [MSG_CANCEL_REQ] = handle_cancel,
    [MSG_MIGRATE_REQ] = handle_migrate,
    [MSG_CRONS_REQ] = handle_crons_req,
    [MSG_CANCEL_CRON_REQ] = handle_cancel_cron,
    [MSG_LOGS_REQ] = handle_logs_req,
    [MSG_LOGS_STOP] = handle_logs_stop,
    [MSG_JOB_STARTED] = handle_job_started,
    [MSG_CACHE_REPORT] = handle_cache_report,
    [MSG_CHECKPOINT_DATA] = handle_checkpoint_data,
    [MSG_NEED_BINARY] = handle_need_binary,
    [MSG_JOB_OUTPUT] = handle_job_output,
    [MSG_JOB_RESULT] = handle_job_result,
};

static int dispatch(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                    const uint8_t *payload, time_t now)
{
    if (hdr->type >= sizeof handlers / sizeof handlers[0] ||
        strcmp(msg_type_str(hdr->type), "?") == 0)
    {
        log_line(SCHED_LOG_TAG, "%s: unknown message type %u, closing",
                 c->peer_str, hdr->type);
        return -1;
    }
    msg_handler_fn h = handlers[hdr->type];
    if (!h)
    {
        log_line(SCHED_LOG_TAG, "%s: %s not implemented yet, ignored",
                 c->peer_str, msg_type_str(hdr->type));
        return 0;
    }
    return h(s, c, hdr, payload, now);
}

/* ---------- connection lifecycle ---------- */

/* Hook run once when a connection is closed. Stub for now: the
 * fault-tolerance step will move the worker's jobs from here. */
static void on_disconnect(sched_t *s, conn_t *c, time_t now)
{
    (void)now;
    logs_drop_conn(s, c); /* it can no longer follow anything */
    transfers_drop_conn(s, c); /* and nothing more is sent to it */
    if (c->role == ROLE_WORKER)
    {
        /* A dropped socket means the worker stopped talking, exactly like missed heartbeats, so
         * it goes down the same ladder (SUSPECTED after one missed beat, DEAD after three) and
         * its owners see the same warnings. Meanwhile it has no connection, so no job is sent to
         * it. (A returning worker registers as a new one.) */
        worker_t *w = sched_find_worker(s, c->worker_id);
        if (w && w->state != WORKER_DEAD && w->conn == c)
        {
            w->conn = NULL;
            log_line(SCHED_LOG_TAG, "Worker %u: connection lost, waiting for the missed-heartbeat timeout", w->id);
        }
    }
}

static int add_conn(sched_t *s, conn_t *c)
{
    if (s->nconns == s->cconns)
    {
        size_t ncap = s->cconns ? s->cconns * 2 : 16;
        conn_t **nc = realloc(s->conns, ncap * sizeof *nc);
        if (!nc)
            return -1;
        s->conns = nc;
        s->cconns = ncap;
    }
    s->conns[s->nconns++] = c;
    return 0;
}

static void accept_all(sched_t *s)
{
    for (;;)
    {
        struct sockaddr_in peer;
        int fd = tcp_accept(s->listen_fd, &peer);
        if (fd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM)
                log_line(SCHED_LOG_TAG, "accept: %s", strerror(errno));
            return; /* retry on the next poll() pass */
        }
        if (s->nconns >= SCHED_MAX_CONNS)
        {
            log_line(SCHED_LOG_TAG, "Too many connections, refusing a new one");
            close(fd);
            continue;
        }
        conn_t *c = NULL;
        if (set_nonblocking(fd) < 0 ||
            (c = conn_new(fd, &peer, ++s->next_conn_serial)) == NULL)
        {
            close(fd);
            continue;
        }
        if (add_conn(s, c) < 0)
            conn_free(c); /* also closes fd */
    }
}

static void on_readable(sched_t *s, conn_t *c, time_t now)
{
    if (conn_fill(c) < 0)
    {
        c->dead = true;
        return;
    }
    while (!c->dead)
    {
        msg_hdr_t hdr;
        const uint8_t *payload;
        size_t used;
        int rc = frame_extract(c->rbuf, c->rlen, &hdr, &payload, &used);
        if (rc == 0)
            break;
        if (rc < 0)
        {
            log_line(SCHED_LOG_TAG, "%s: oversized or corrupt frame, closing",
                     c->peer_str);
            c->dead = true;
            break;
        }
        if (dispatch(s, c, &hdr, payload, now) < 0)
            c->dead = true;
        conn_consume(c, used); /* payload dangles after this */
    }
}

static void sweep_dead(sched_t *s, time_t now)
{
    size_t i = 0;
    while (i < s->nconns)
    {
        conn_t *c = s->conns[i];
        if (!c->dead)
        {
            i++;
            continue;
        }
        on_disconnect(s, c, now);
        conn_free(c);
        s->conns[i] = s->conns[--s->nconns];
    }
}

/* ---------- main loop ---------- */

/* Once a second: everything time-driven runs from here. */
static void sched_tick(sched_t *s, time_t now)
{
    cron_tick(s, now);           /* recurring jobs that are due join the queue */
    sched_check_workers(s, now); /* first: jobs of a dead worker are rescued... */
    sched_pass(s, now);          /* ...and can be placed in this very tick */
}

static int64_t monotonic_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* poll() slots before the connections: 0 = TCP listen socket, 1 = UDP discovery. */
#define FIXED_SLOTS 2

void sched_run(sched_t *s)
{
    struct pollfd *pfds = NULL;
    size_t pcap = 0;

    s->last_tick = time(NULL);

    while (!s->stop)
    {
        size_t need = s->nconns + FIXED_SLOTS;
        if (need > pcap)
        {
            size_t ncap = pcap ? pcap * 2 : 32;
            while (ncap < need)
                ncap *= 2;
            struct pollfd *np = realloc(pfds, ncap * sizeof *np);
            if (!np)
            {
                log_line(SCHED_LOG_TAG, "Out of memory in event loop");
                break;
            }
            pfds = np;
            pcap = ncap;
        }

        pfds[0].fd = s->listen_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = s->discovery_fd; /* -1 (no discovery) is ignored by poll() */
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        for (size_t i = 0; i < s->nconns; i++)
        {
            pfds[i + FIXED_SLOTS].fd = s->conns[i]->fd;
            pfds[i + FIXED_SLOTS].events = POLLIN | (conn_wants_write(s->conns[i]) ? POLLOUT : 0);
            pfds[i + FIXED_SLOTS].revents = 0;
        }

        int n = poll(pfds, (nfds_t)need, SCHED_POLL_MS);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            log_line(SCHED_LOG_TAG, "poll: %s", strerror(errno));
            break;
        }
        time_t now = time(NULL);
        s->now_ms = monotonic_ms();

        if (n > 0)
        {
            /* Existing connections first: handlers only mark conns dead,
             * so indices stay valid until sweep_dead(). */
            for (size_t i = 0; i < s->nconns; i++)
            {
                conn_t *c = s->conns[i];
                short re = pfds[i + FIXED_SLOTS].revents;
                if (c->dead || !re)
                    continue;
                if (re & (POLLERR | POLLNVAL))
                {
                    c->dead = true;
                    continue;
                }
                if (re & (POLLIN | POLLHUP))
                    on_readable(s, c, now);
                if (!c->dead && (re & POLLOUT))
                    conn_flush(c);
            }
            if (pfds[0].revents & POLLIN)
                accept_all(s);
            if (pfds[1].revents & POLLIN)
                discovery_serve(s->discovery_fd, s->port, SCHED_LOG_TAG);
        }

        transfers_pump(s); /* programs on their way: as much as the connections will take now */

        sweep_dead(s, now);

        /* Worker health is looked at on every wake-up (4 times a second when idle), so a silent
         * worker is noticed within a fraction of a second of its deadline; the rest of the
         * tick (cron, a scheduling pass) runs once a second. */
        sched_check_workers(s, now);
        if (now - s->last_tick >= SCHED_TICK_SEC)
        {
            s->last_tick = now;
            sched_tick(s, now);
        }
    }
    free(pfds);
}

void sched_shutdown(sched_t *s)
{
    for (size_t i = 0; i < s->nconns; i++)
        conn_free(s->conns[i]);
    free(s->conns);
    s->conns = NULL;
    s->nconns = s->cconns = 0;

    for (size_t i = 0; i < s->nworkers; i++)
    {
        worker_free(s->workers[i]);
        free(s->workers[i]);
    }
    free(s->workers);
    s->workers = NULL;
    s->nworkers = s->cworkers = 0;

    for (size_t i = 0; i < s->njobs; i++)
    {
        job_free(s->jobs[i]);
        free(s->jobs[i]);
    }
    free(s->jobs);
    s->jobs = NULL;
    s->njobs = s->cjobs = 0;

    free(s->follows);
    s->follows = NULL;
    s->nfollows = s->cfollows = 0;

    free(s->crons);
    s->crons = NULL;
    s->ncrons = s->ccrons = 0;

    for (size_t i = 0; i < s->ntransfers; i++)
        close(s->transfers[i].fd);
    free(s->transfers);
    s->transfers = NULL;
    s->ntransfers = s->ctransfers = 0;

    if (s->listen_fd >= 0)
        close(s->listen_fd);
    s->listen_fd = -1;
    if (s->discovery_fd >= 0)
        close(s->discovery_fd);
    s->discovery_fd = -1;
}
