#ifndef CLIENT_H
#define CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLIENT_LOG_TAG "CLIENT"
#define LOGIN_REQ_ID 1u
#define LOGIN_TIMEOUT_SEC 5

typedef struct {
    const char *ip;             /* fallback, valid iff have_fallback */
    uint16_t    port;
    bool        have_fallback;
    const char *user;
    uint16_t    discovery_port; /* parsed, unused until discovery lands */
} client_cfg_t;

/* args.c: ./client [<scheduler_ip> <scheduler_port>] -user <name> [-discovery-port <p>]
   0 ok, -1 usage error (already logged) */
int client_parse_args(int argc, char **argv, client_cfg_t *cfg);

/* login.c: send LOGIN and wait for the reply. `msg` gets the scheduler's
   text (welcome or reason). 0 ok, -1 I/O error or EOF, -2 rejected / malformed reply */
int client_login(int fd, const char *user, char *msg, size_t msg_cap);

/* prompt.c: the "client>" loop over stdin and the socket.
   Returns when the user exits or the scheduler goes away. */
void client_run(int fd);

#endif
