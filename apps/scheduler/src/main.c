#include "log.h"
#include "server.h"

int main(int argc, char **argv)
{
    sched_t s;
    if (sched_parse_args(&s, argc, argv) < 0)
        return 2;
    sched_install_signals(&s);
    if (sched_init(&s) < 0)
        return 1;

    log_line(SCHED_LOG_TAG, "Started on port %u. Algorithm: %s",
             s.port, s.algo == ALGO_FIFO ? "FIFO" : "PRIORITY");
    if (s.discovery_fd >= 0)
        log_line(SCHED_LOG_TAG, "Discovery responder listening on UDP port %u.", s.discovery_port);
    log_line(SCHED_LOG_TAG, "Listening for incoming connections...");

    sched_run(&s);
    sched_shutdown(&s);
    return 0;
}
