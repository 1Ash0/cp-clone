#include "worker.h"
#include "load.h"
#include "log.h"
#include <poll.h>
#include <string.h>

/* Read one message from the scheduler. 0 = keep going, -1 = connection gone.
   (*heard is set to `now` first, so any message counts as a sign of life.) */
static int on_message(worker_ctx_t *w, time_t now, time_t *heard)
{
    *heard = now;
    msg_hdr_t hdr;
    uint8_t buf[4096];
    if (recv_msg(w->fd, &hdr, buf, sizeof buf) < 0)
        return -1;

    if (hdr.type == MSG_ASSIGN_JOB && hdr.length == sizeof(assign_job_t)) {
        assign_job_t a;
        memcpy(&a, buf, sizeof a);
        job_start(w, &a);
    } else if (hdr.type == MSG_KILL_JOB && hdr.length == sizeof(kill_job_t)) {
        kill_job_t k;
        memcpy(&k, buf, sizeof k);
        job_kill(w, ntohl(k.job_id), k.reason);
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

/* The poll timeout doubles as the tick: heartbeats, time limits, fresh output
   and finished children are looked at at least every OUTPUT_POLL_MS, whether
   or not the scheduler said anything. */
void worker_loop(worker_ctx_t *w)
{
    struct pollfd pf = { .fd = w->fd, .events = POLLIN };
    time_t last_beat = 0;                   /* 0: the first heartbeat goes out at once */
    time_t last_heard = time(NULL);         /* last time the scheduler said anything */

    for (;;) {
        int n = poll(&pf, 1, OUTPUT_POLL_MS);
        time_t now = time(NULL);
        if (n > 0 && on_message(w, now, &last_heard) < 0)
            break;

        /* A scheduler that stops answering (frozen, unplugged) never closes the
           socket. Every heartbeat is acknowledged, so silence for as long as the
           scheduler needs to declare us dead means the connection is useless. */
        if (now - last_heard >= SCHED_SILENCE_TIMEOUT_SEC) {
            log_line(w->tag, "No word from the scheduler for %d s, assuming it is gone.",
                     SCHED_SILENCE_TIMEOUT_SEC);
            break;
        }

        if (now - last_beat >= HEARTBEAT_INTERVAL_SEC) {
            if (send_heartbeat(w) < 0)
                break;
            last_beat = now;
        }

        jobs_tick(w);
        jobs_reap(w);
    }
    log_line(w->tag, "Scheduler connection ended.");
}
