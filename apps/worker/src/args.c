#include "worker.h"
#include "protocol_defs.h"
#include "log.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void)
{
    log_line("WORKER", "Usage: ./worker [<scheduler_ip> <scheduler_port>] -cores <n> -ram <MB> "
                       "[-gpu <n>] [-discovery-port <p>]");
}

static int parse_u32(const char *s, uint32_t max, uint32_t *out)
{
    if (!s || !*s || *s == '-' || *s == '+') return -1;
    char *end; errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v > max) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int bad(const char *what, const char *val)
{
    log_line("WORKER", "ERROR: invalid %s '%s'", what, val ? val : "(missing)");
    usage();
    return -1;
}

int parse_args(int argc, char **argv, worker_cfg_t *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->discovery_port = DEFAULT_DISCOVERY_PORT;
    int i = 1;

    /* optional positional fallback: <ip> <port> */
    if (argc > 1 && argv[1][0] != '-') {
        uint32_t port;
        if (argc < 3 || argv[2][0] == '-') return bad("scheduler port", argc > 2 ? argv[2] : NULL);
        if (parse_u32(argv[2], 65535, &port) || port == 0) return bad("scheduler port", argv[2]);
        cfg->ip = argv[1];
        cfg->port = (uint16_t)port;
        cfg->have_fallback = true;
        i = 3;
    }

    for (; i < argc; i++) {
        const char *flag = argv[i];
        const char *val  = (i + 1 < argc) ? argv[i + 1] : NULL;
        uint32_t v;

        if (!strcmp(flag, "-cores")) {
            if (parse_u32(val, UINT32_MAX, &v) || v == 0) return bad("-cores", val);
            cfg->cores = v; cfg->have_cores = true; i++;
        } else if (!strcmp(flag, "-ram")) {
            if (parse_u32(val, UINT32_MAX, &v) || v == 0) return bad("-ram", val);
            cfg->ram_mb = v; cfg->have_ram = true; i++;
        } else if (!strcmp(flag, "-gpu")) {
            if (parse_u32(val, UINT32_MAX, &v)) return bad("-gpu", val);
            cfg->gpus = v; i++;
        } else if (!strcmp(flag, "-discovery-port")) {
            if (parse_u32(val, 65535, &v) || v == 0) return bad("-discovery-port", val);
            cfg->discovery_port = (uint16_t)v; i++;
        } else {
            return bad("argument", flag);
        }
    }

    if (!cfg->have_cores || !cfg->have_ram) {
        log_line("WORKER", "ERROR: -cores and -ram are required");
        usage();
        return -1;
    }
    return 0;
}

void clamp_caps(worker_cfg_t *cfg)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu > 0 && cfg->cores > (uint32_t)ncpu) {
        log_line("WORKER", "WARNING: requested %u cores, machine has %ld. Clamping to %ld.",
                 cfg->cores, ncpu, ncpu);
        cfg->cores = (uint32_t)ncpu;
    }

    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) {
        uint64_t real_mb = ((uint64_t)pages * (uint64_t)psz) / (1024ull * 1024ull);
        if ((uint64_t)cfg->ram_mb > real_mb) {
            log_line("WORKER", "WARNING: requested %uMB RAM, machine has %lluMB. Clamping to %lluMB.",
                     cfg->ram_mb, (unsigned long long)real_mb, (unsigned long long)real_mb);
            cfg->ram_mb = (uint32_t)real_mb;
        }
    }
    /* gpu is a pure counter: never clamped */
}