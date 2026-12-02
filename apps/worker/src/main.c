#include "worker.h"
#include "protocol_defs.h"
#include "log.h"
#include <signal.h>
#include <unistd.h>

#define RETRY_DELAY_SEC 2

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);            /* a dead scheduler must give EPIPE, not kill us */

    worker_cfg_t cfg;
    if (parse_args(argc, argv, &cfg) < 0) return 2;
    clamp_caps(&cfg);

    job_user_t user;
    if (isolation_init(&user) < 0) return 1;     /* also prints the not-root warning */
    drain_install_sigint();                      /* Ctrl+C = drain, like typing `drain` */
    if (cache_init() < 0) return 1;              /* the folder of programs received so far */

    /* A worker that loses its scheduler starts over as a brand new worker:
       discovery, connect, register (new ID). Before the very first
       registration, though, a failure is a startup error: report it and quit. */
    int registered_once = 0;
    for (;;) {
        if (drain_signalled) {                   /* asked to drain while there was no scheduler */
            log_line("WORKER", "Drain requested and no jobs to finish. Exiting.");
            return 0;
        }
        if (stop_signalled)                      /* told to stop while there was no scheduler */
            return 0;
        session_result_t result = worker_session(&cfg, &user);
        if (result == SESSION_DRAINED || result == SESSION_STOPPED)
            return 0;                            /* drained and said goodbye, or told to stop: the worker is done */
        if (result == SESSION_LOST) {
            registered_once = 1;
            log_line("WORKER", "Looking for the scheduler again, to register as a new worker...");
            continue;
        }
        if (!registered_once)
            return 1;
        sleep(RETRY_DELAY_SEC);          /* it was there once: keep trying */
    }
}
