#include "worker.h"
#include "protocol_defs.h"
#include "discover.h"
#include "net.h"
#include "log.h"
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static void set_rcv_timeout(int fd, int sec)
{
    struct timeval tv = { .tv_sec = sec, .tv_usec = 0 };   /* 0 = block forever */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);            /* a dead scheduler must give EPIPE, not kill us */

    worker_cfg_t cfg;
    if (parse_args(argc, argv, &cfg) < 0) return 2;
    clamp_caps(&cfg);

    job_user_t user;
    if (isolation_init(&user) < 0) return 1;     /* also prints the not-root warning */

    /* Discovery first; the command-line address only if every retry failed. */
    char ip[64];
    uint16_t port;
    if (locate_scheduler("WORKER", ROLE_WORKER, cfg.discovery_port,
                         cfg.have_fallback ? cfg.ip : NULL, cfg.port, ip, sizeof ip, &port) < 0)
        return 1;

    log_line("WORKER", "Connecting to scheduler at %s:%u...", ip, port);
    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        log_line("WORKER", "ERROR: cannot connect to scheduler at %s:%u", ip, port);
        return 1;
    }

    worker_caps_t caps = { cfg.cores, cfg.ram_mb, cfg.gpus };
    uint32_t wid = 0;

    set_rcv_timeout(fd, REGISTER_TIMEOUT_SEC);           /* never hang on a silent scheduler */
    int rc = worker_register(fd, &caps, &wid);
    set_rcv_timeout(fd, 0);

    if (rc != 0) {
        log_line("WORKER", rc == -1 ? "ERROR: connection lost or timed out during registration"
                                    : "ERROR: scheduler rejected registration");
        close(fd);
        return 1;
    }

    char tag[32];
    snprintf(tag, sizeof tag, "WORKER %u", wid);
    log_line(tag, "Registered successfully. ID: %u. Capacity: %u Cores, %uMB RAM, %u GPU.",
             wid, caps.cores, caps.ram_mb, caps.gpus);

    worker_ctx_t ctx;
    ctx_init(&ctx, fd, wid, &user);
    worker_loop(&ctx);                   /* returns when the scheduler goes away */
    ctx_free(&ctx);
    close(fd);
    return 0;
}