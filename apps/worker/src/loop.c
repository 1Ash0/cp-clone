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
    } else {
        log_line(w->tag, "ignoring %s (%u bytes)", msg_type_str(hdr.type), hdr.length);
    }
    return 0;
}

/* The poll timeout doubles as the job tick: time limits, fresh output and
   finished children are looked at at least every OUTPUT_POLL_MS, whether
   or not the scheduler said anything. */
void worker_loop(worker_ctx_t *w)
{
    struct pollfd pf = { .fd = w->fd, .events = POLLIN };

    for (;;) {
        int n = poll(&pf, 1, OUTPUT_POLL_MS);
        if (n > 0 && on_message(w) < 0)
            break;
        jobs_tick(w);
        jobs_reap(w);
    }
    log_line(w->tag, "Scheduler connection closed. Exiting.");
}
