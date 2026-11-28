#include "worker.h"
#include "protocol_defs.h"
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

    /* TODO(discovery): try UDP first; fallback is the only path for now */
    if (!cfg.have_fallback) {
        log_line("WORKER", "ERROR: no scheduler address given and discovery is not implemented yet");
        return 1;
    }

    log_line("WORKER", "Connecting to scheduler at %s:%u...", cfg.ip, cfg.port);
    int fd = tcp_connect(cfg.ip, cfg.port);
    if (fd < 0) {
        log_line("WORKER", "ERROR: cannot connect to scheduler at %s:%u", cfg.ip, cfg.port);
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

    /* Keep the connection open; ignore anything the scheduler sends. Exit when it closes. */
    msg_hdr_t hdr;
    char buf[4096];
    while (recv_msg(fd, &hdr, buf, sizeof buf) >= 0)
        ;
    log_line(tag, "Scheduler connection closed. Exiting.");
    close(fd);
    return 0;
}