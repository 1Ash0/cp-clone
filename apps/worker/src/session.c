#include "worker.h"
#include "discover.h"
#include "log.h"
#include "net.h"
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static void set_rcv_timeout(int fd, int sec)
{
    struct timeval tv = { .tv_sec = sec, .tv_usec = 0 };   /* 0 = block forever */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

session_result_t worker_session(const worker_cfg_t *cfg, const job_user_t *user)
{
    /* Discovery first; the command-line address only if every retry failed. */
    char ip[64];
    uint16_t port;
    if (locate_scheduler("WORKER", ROLE_WORKER, cfg->discovery_port,
                         cfg->have_fallback ? cfg->ip : NULL, cfg->port, ip, sizeof ip, &port) < 0)
        return SESSION_NO_ADDRESS;

    log_line("WORKER", "Connecting to scheduler at %s:%u...", ip, port);
    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        log_line("WORKER", "ERROR: cannot connect to scheduler at %s:%u", ip, port);
        return SESSION_FAILED;
    }

    worker_caps_t caps = { cfg->cores, cfg->ram_mb, cfg->gpus };
    uint32_t wid = 0;

    set_rcv_timeout(fd, REGISTER_TIMEOUT_SEC);           /* never hang on a silent scheduler */
    int rc = worker_register(fd, &caps, &wid);
    set_rcv_timeout(fd, 0);

    if (rc != 0) {
        log_line("WORKER", rc == -1 ? "ERROR: connection lost or timed out during registration"
                                    : "ERROR: scheduler rejected registration");
        close(fd);
        return SESSION_FAILED;
    }

    worker_ctx_t ctx;
    ctx_init(&ctx, fd, wid, user);
    log_line(ctx.tag, "Registered successfully. ID: %u. Capacity: %u Cores, %uMB RAM, %u GPU.",
             wid, caps.cores, caps.ram_mb, caps.gpus);
    log_line(ctx.tag, "Heartbeat active. Waiting for jobs...");

    worker_loop(&ctx);                                   /* returns when the connection ends */

    int killed = jobs_kill_all(&ctx);
    log_line(ctx.tag, "Lost the scheduler. Killed %d running job(s).", killed);
    ctx_free(&ctx);
    close(fd);
    return SESSION_LOST;
}
