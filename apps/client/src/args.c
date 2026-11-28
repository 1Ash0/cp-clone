#include "client.h"
#include "log.h"
#include "protocol_defs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static void usage(void)
{
    log_line(CLIENT_LOG_TAG, "Usage: ./client [<scheduler_ip> <scheduler_port>] "
                             "-user <name> [-discovery-port <p>]");
}

static int bad(const char *what, const char *val)
{
    log_line(CLIENT_LOG_TAG, "ERROR: invalid %s '%s'", what, val ? val : "(missing)");
    usage();
    return -1;
}

static int parse_port(const char *s, uint16_t *out)
{
    if (!s || !*s) return -1;
    char *end; errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v < 1 || v > 65535) return -1;
    *out = (uint16_t)v;
    return 0;
}

int client_parse_args(int argc, char **argv, client_cfg_t *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->discovery_port = DEFAULT_DISCOVERY_PORT;
    int i = 1;

    /* optional positional fallback: <ip> <port> */
    if (argc > 1 && argv[1][0] != '-') {
        if (argc < 3 || parse_port(argv[2], &cfg->port))
            return bad("scheduler port", argc > 2 ? argv[2] : NULL);
        cfg->ip = argv[1];
        cfg->have_fallback = true;
        i = 3;
    }

    for (; i < argc; i++) {
        const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (!strcmp(argv[i], "-user")) {
            if (!val || !username_valid(val)) return bad("-user", val);
            cfg->user = val; i++;
        } else if (!strcmp(argv[i], "-discovery-port")) {
            if (parse_port(val, &cfg->discovery_port)) return bad("-discovery-port", val);
            i++;
        } else {
            return bad("argument", argv[i]);
        }
    }

    if (!cfg->user) {
        log_line(CLIENT_LOG_TAG, "ERROR: -user is required");
        usage();
        return -1;
    }
    return 0;
}
