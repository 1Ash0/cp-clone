#include "worker.h"
#include <signal.h>
#include <string.h>

/* Set by the SIGINT handler, read by the main loop: a signal handler may do little,
   so it only raises a flag and the loop starts the drain. */
volatile sig_atomic_t drain_signalled;

static void on_sigint(int sig)
{
    (void)sig;
    drain_signalled = 1;
}

/* SIGTERM (a plain `kill`) and SIGHUP (the terminal closed): the worker is being told to go
   away now. Unlike a drain it does not wait for its jobs: it kills them, so none is left running
   with nobody to report to, and exits. */
volatile sig_atomic_t stop_signalled;

static void on_sigterm(int sig)
{
    (void)sig;
    stop_signalled = 1;
}

void drain_install_sigint(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;      /* no SA_RESTART: a sleeping or polling worker wakes up */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    sa.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}
