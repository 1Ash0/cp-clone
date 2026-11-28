#ifndef WORKER_H
#define WORKER_H

#include <stdbool.h>
#include <stdint.h>

#define REGISTER_REQ_ID        1u
#define REGISTER_TIMEOUT_SEC   5

typedef struct {
    const char *ip;            /* fallback, valid iff have_fallback */
    uint16_t    port;
    bool        have_fallback;
    uint32_t    cores, ram_mb, gpus;
    bool        have_cores, have_ram;
    uint16_t    discovery_port; /* parsed, unused until discovery lands */
} worker_cfg_t;

typedef struct { uint32_t cores, ram_mb, gpus; } worker_caps_t;

/* args.c */
int  parse_args(int argc, char **argv, worker_cfg_t *cfg);   /* 0 ok, -1 usage error (already logged) */
void clamp_caps(worker_cfg_t *cfg);

/* register.c: the ONLY place that does htonl/ntohl for the register handshake.
   0 ok, -1 I/O error or EOF, -2 scheduler rejected / malformed reply */
int worker_register(int fd, const worker_caps_t *caps, uint32_t *worker_id);

#endif