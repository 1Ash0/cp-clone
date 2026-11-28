#include "worker.h"
#include "log.h"
#include <poll.h>
#include <string.h>

/* Read one message from the scheduler. 0 = keep going, -1 = connection gone. */
static int on_message(worker_ctx_t *w)
{
    msg_hdr_t hdr;
    uint8_t buf[4096];
    if (recv_msg(w->fd, &hdr, buf, sizeof buf) < 0)
        return -1;

    if (hdr.type == MSG_ASSIGN_JOB && hdr.length == sizeof(assign_job_t)) {
        assign_job_t a;
        memcpy(&a, buf, sizeof a);
        job_start(w, &a);
    } else if (hdr.type != MSG_HEARTBEAT_ACK) {      /* acks arrive every 2 s: no log line */
        log_line(w->tag, "ignoring %s (%u bytes)", msg_type_str(hdr.type), hdr.length);
    }
    return 0;
}

/* Tell the scheduler we are alive and how many jobs we run. 0 ok, -1 connection broke. */
static int send_heartbeat(worker_ctx_t *w)
{
    heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load_pct = 0;                    /* real load comes with load-aware scheduling */
    hb.running_jobs = htons((uint16_t)w->njobs);
    hb.n_jobs = htons(0);                   /* per-job telemetry comes with live telemetry */
    return send_msg(w->fd, MSG_HEARTBEAT, 0, &hb, sizeof hb);
}

/* The poll timeout doubles as the tick: heartbeats, time limits, fresh output
   and finished children are looked at at least every OUTPUT_POLL_MS, whether
   or not the scheduler said anything. */
void worker_loop(worker_ctx_t *w)
{
    struct pollfd pf = { .fd = w->fd, .events = POLLIN };
    time_t last_beat = 0;                   /* 0: the first heartbeat goes out at once */

    for (;;) {
        int n = poll(&pf, 1, OUTPUT_POLL_MS);
        if (n > 0 && on_message(w) < 0)
            break;

        time_t now = time(NULL);
        if (now - last_beat >= HEARTBEAT_INTERVAL_SEC) {
            if (send_heartbeat(w) < 0)
                break;
            last_beat = now;
        }

        jobs_tick(w);
        jobs_reap(w);
    }
    log_line(w->tag, "Scheduler connection closed.");
}
