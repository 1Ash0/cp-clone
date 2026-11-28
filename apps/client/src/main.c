#include "client.h"
#include "protocol_defs.h"
#include "discover.h"
#include "net.h"
#include "log.h"
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    client_cfg_t cfg;
    if (client_parse_args(argc, argv, &cfg) < 0) return 2;

    /* Discovery first; the command-line address only if every retry failed. */
    char ip[64];
    uint16_t port;
    if (locate_scheduler(CLIENT_LOG_TAG, ROLE_CLIENT, cfg.discovery_port,
                         cfg.have_fallback ? cfg.ip : NULL, cfg.port, ip, sizeof ip, &port) < 0)
        return 1;

    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        log_line(CLIENT_LOG_TAG, "ERROR: cannot connect to scheduler at %s:%u", ip, port);
        return 1;
    }
    puts("[Client] Connected to Scheduler.");

    char user[MAX_USERNAME];
    if (client_log_in(fd, cfg.user, user, sizeof user) < 0) {
        close(fd);
        return 1;
    }
    printf("Logged in as %s.\n", user);

    client_run(fd);
    close(fd);
    return 0;
}
