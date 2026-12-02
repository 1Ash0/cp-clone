#include "worker.h"
#include "load.h"
#include "log.h"
#include <poll.h>
#include <string.h>
#include <unistd.h>

/* Read one message from the scheduler. 0 = keep going, -1 = connection gone.
   (*heard is set to `now` first, so any message counts as a sign of life.) */
static int on_message(worker_ctx_t *w, long long now_ms, long long *heard_ms)
{
    *heard_ms = now_ms;
    msg_hdr_t hdr;
    uint8_t buf[BINARY_CHUNK_SIZE + 64];                /* a program arrives in chunks of up to 64 KB */
    if (recv_msg(w->fd, &hdr, buf, sizeof buf) < 0)
        return -1;

    if (hdr.type == MSG_ASSIGN_JOB && hdr.length == sizeof(assign_job_t)) {
        assign_job_t a;
        memcpy(&a, buf, sizeof a);
        job_assigned(w, &a);                            /* starts now, or when its program has arrived */
    } else if (hdr.type == MSG_BINARY_CHUNK) {
        binary_chunk(w, buf, hdr.length);
    } else if (hdr.type == MSG_CHECKPOINT_PUSH) {
        checkpoint_pushed(w, buf, hdr.length);
    } else if (hdr.type == MSG_KILL_JOB && hdr.length == sizeof(kill_job_t)) {
        kill_job_t k;
        memcpy(&k, buf, sizeof k);
        job_kill(w, ntohl(k.job_id), k.reason);
    } else if (hdr.type == MSG_DRAIN_ACK) {
        log_line(w->tag, "The scheduler knows: no new jobs will come.");
    } else if (hdr.type != MSG_HEARTBEAT_ACK) {      /* acks arrive every 2 s: no log line */
        log_line(w->tag, "ignoring %s (%u bytes)", msg_type_str(hdr.type), hdr.length);
    }
    return 0;
}

#define MAX_TELEMETRY 256   /* jobs per heartbeat: far more than any worker has cores */

/* Tell the scheduler we are alive, how busy we are, how many jobs we run and
   what each of them is using. 0 ok, -1 connection broke. */
static int send_heartbeat(worker_ctx_t *w)
{
    job_telemetry_t jobs[MAX_TELEMETRY];
    size_t n = jobs_telemetry(w, jobs, MAX_TELEMETRY);

    heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load_pct = cpu_load_now();       /* lets the scheduler prefer the less busy worker */
    hb.running_jobs = htons((uint16_t)w->njobs);
    hb.n_jobs = htons((uint16_t)n);
    return send_msg2(w->fd, MSG_HEARTBEAT, 0, &hb, sizeof hb, jobs, (uint32_t)(n * sizeof jobs[0]));
}

/* Start draining: tell the scheduler to stop sending jobs. The worker keeps running
   (heartbeats, output, results) until its last job is done. */
static void start_drain(worker_ctx_t *w)
{
    if (w->draining) {
        log_line(w->tag, "Already draining.");
        return;
    }
    w->draining = true;
    log_line(w->tag, "Draining initiated locally.");
    if (w->njobs > 0)
        log_line(w->tag, "Waiting for %zu running job(s) to finish...", w->njobs);
    send_msg(w->fd, MSG_DRAIN_NOTIFY, 0, NULL, 0);   /* if it fails, the loop notices the dead socket */
}

/* One byte typed on stdin; at the end of a line, run it. Returns -1 at end of input. */
static int on_stdin(worker_ctx_t *w)
{
    char ch;
    if (read(STDIN_FILENO, &ch, 1) <= 0)
        return -1;
    if (ch != '\n') {
        if (w->admin_len < sizeof w->admin_line - 1)
            w->admin_line[w->admin_len++] = ch;
        return 0;
    }

    w->admin_line[w->admin_len] = '\0';
    w->admin_len = 0;
    char *cmd = w->admin_line;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    for (char *e = cmd + strlen(cmd); e > cmd && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'); ) *--e = '\0';

    if (strcmp(cmd, "drain") == 0)
        start_drain(w);
    else if (*cmd)
        log_line(w->tag, "Unknown command '%s'. The only one is: drain", cmd);
    return 0;
}

/* The poll timeout doubles as the tick: heartbeats, time limits, fresh output
   and finished children are looked at at least every OUTPUT_POLL_MS, whether
   or not the scheduler said anything. */
loop_result_t worker_loop(worker_ctx_t *w)
{
    /* [0] the scheduler, [1] the admin's keyboard. Once stdin ends (a pipe closed, or
       /dev/null) it is dropped from the set: end of input is not a request to drain. */
    struct pollfd pf[2] = { { .fd = w->fd, .events = POLLIN },
                            { .fd = STDIN_FILENO, .events = POLLIN } };
    /* Heartbeats follow an absolute schedule on the monotonic clock (one every 2 s, the first at
       once), not "2 whole seconds after the last one": that would stretch the gap to 2.5 s now
       and then and make the scheduler suspect a perfectly healthy worker. */
    long long next_beat = monotonic_ms();
    long long last_heard = monotonic_ms();  /* last time the scheduler said anything */

    for (;;) {
        long long wait = next_beat - monotonic_ms();    /* wake up in time for the next heartbeat */
        if (wait > OUTPUT_POLL_MS) wait = OUTPUT_POLL_MS;
        if (wait < 0) wait = 0;
        int n = poll(pf, 2, (int)wait);
        long long now = monotonic_ms();
        if (n > 0 && (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) && on_message(w, now, &last_heard) < 0)
            return LOOP_CONNECTION_ENDED;
        if (n > 0 && pf[1].fd >= 0 && (pf[1].revents & (POLLIN | POLLHUP)) && on_stdin(w) < 0)
            pf[1].fd = -1;

        if (stop_signalled) {                   /* SIGTERM / SIGHUP: no waiting for jobs */
            log_line(w->tag, "Told to stop: killing the running jobs and leaving.");
            return LOOP_STOPPED;
        }
        if (drain_signalled && !w->draining)    /* Ctrl+C: handled exactly like `drain` */
            start_drain(w);

        /* A scheduler that stops answering (frozen, unplugged) never closes the
           socket. Every heartbeat is acknowledged, so silence for as long as the
           scheduler needs to declare us dead means the connection is useless. */
        now = monotonic_ms();
        if (now - last_heard >= SCHED_SILENCE_TIMEOUT_SEC * 1000LL) {
            log_line(w->tag, "No word from the scheduler for %d s, assuming it is gone.",
                     SCHED_SILENCE_TIMEOUT_SEC);
            return LOOP_CONNECTION_ENDED;
        }

        if (now >= next_beat) {
            if (send_heartbeat(w) < 0)
                return LOOP_CONNECTION_ENDED;
            next_beat += HEARTBEAT_INTERVAL_SEC * 1000LL;
            if (next_beat <= now)                       /* we fell far behind (a stall): start the rhythm afresh */
                next_beat = now + HEARTBEAT_INTERVAL_SEC * 1000LL;
        }

        jobs_tick(w);
        jobs_reap(w);                       /* sends each finished job's last output and result */

        if (w->draining && w->njobs == 0) { /* everything is done and reported: leave */
            log_line(w->tag, "Drain complete (0 active jobs). Exiting gracefully.");
            send_msg(w->fd, MSG_BYE, 0, NULL, 0);
            return LOOP_DRAINED;
        }
    }
}
