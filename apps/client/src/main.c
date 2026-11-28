#include "client.h"
#include "protocol_defs.h"
#include "discover.h"
#include "net.h"
#include "log.h"
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#define RECONNECT_DELAY_SEC 2

/* Find the scheduler (discovery first, then the fallback address), connect and
   log in. Returns the socket, or -1 if any step failed (already reported). */
static int open_session(const client_cfg_t *cfg, const char *preset, char *user, size_t cap)
{
    char ip[64];
    uint16_t port;
    if (locate_scheduler(CLIENT_LOG_TAG, ROLE_CLIENT, cfg->discovery_port,
                         cfg->have_fallback ? cfg->ip : NULL, cfg->port, ip, sizeof ip, &port) < 0)
        return -1;

    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        log_line(CLIENT_LOG_TAG, "ERROR: cannot connect to scheduler at %s:%u", ip, port);
        return -1;
    }
    puts("[Client] Connected to Scheduler.");

    if (client_log_in(fd, preset, user, cap) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* True once stdin is a pipe or file whose writer has closed it and nothing is
   left to read. While we retry we are not reading stdin, so check it here. */
static int input_is_gone(void)
{
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    return poll(&p, 1, 0) > 0 && (p.revents & POLLHUP) && !(p.revents & POLLIN);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    client_cfg_t cfg;
    if (client_parse_args(argc, argv, &cfg) < 0) return 2;

    /* First connection: the user may still have to be asked for a name. */
    char user[MAX_USERNAME];
    int fd = open_session(&cfg, cfg.user, user, sizeof user);
    if (fd < 0) return 1;
    printf("Logged in as %s.\n", user);

    for (;;) {
        if (client_run(fd) == CLIENT_QUIT) {
            close(fd);
            return 0;
        }
        close(fd);

        /* The scheduler went away. Look for it again, as at startup, and log
           in with the same name without asking. */
        puts("\n[Client] Lost the connection to the scheduler. Looking for it again...");
        char again[MAX_USERNAME];
        for (fd = -1; fd < 0; ) {
            if (input_is_gone())
                return 0;               /* nobody is left to reconnect for */
            fd = open_session(&cfg, user, again, sizeof again);
            if (fd < 0)
                sleep(RECONNECT_DELAY_SEC);
        }
        printf("[Client] Reconnected as %s.\n", again);
    }
}
