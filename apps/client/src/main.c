#include "client.h"
#include "protocol_defs.h"
#include "net.h"
#include "log.h"
#include <signal.h>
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
    signal(SIGPIPE, SIG_IGN);

    client_cfg_t cfg;
    if (client_parse_args(argc, argv, &cfg) < 0) return 2;

    /* TODO(discovery): try UDP first; fallback is the only path for now */
    if (!cfg.have_fallback) {
        log_line(CLIENT_LOG_TAG, "ERROR: no scheduler address given and discovery is not implemented yet");
        return 1;
    }

    int fd = tcp_connect(cfg.ip, cfg.port);
    if (fd < 0) {
        log_line(CLIENT_LOG_TAG, "ERROR: cannot connect to scheduler at %s:%u", cfg.ip, cfg.port);
        return 1;
    }

    char msg[256];
    set_rcv_timeout(fd, LOGIN_TIMEOUT_SEC);          /* never hang on a silent scheduler */
    int rc = client_login(fd, cfg.user, msg, sizeof msg);
    set_rcv_timeout(fd, 0);

    if (rc != 0) {
        log_line(CLIENT_LOG_TAG, "ERROR: login failed: %s",
                 rc == -1 ? "connection lost or timed out" : msg);
        close(fd);
        return 1;
    }
    log_line(CLIENT_LOG_TAG, "%s", msg);

    client_run(fd);
    close(fd);
    return 0;
}
