#ifndef CLIENT_H
#define CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "protocol_defs.h"

#define CLIENT_LOG_TAG "Client"
#define LOGIN_REQ_ID 1u
#define LOGIN_TIMEOUT_SEC 5

typedef struct {
    const char *ip;             /* fallback, valid iff have_fallback */
    uint16_t    port;
    bool        have_fallback;
    const char *user;           /* from -user, or NULL: ask at the prompt */
    uint16_t    discovery_port; /* parsed, unused until discovery lands */
} client_cfg_t;

/* args.c: ./client [<scheduler_ip> <scheduler_port>] -user <name> [-discovery-port <p>]
   0 ok, -1 usage error (already logged) */
int client_parse_args(int argc, char **argv, client_cfg_t *cfg);

/* login.c: send LOGIN and wait for the reply. `msg` gets the scheduler's
   text (welcome or reason). 0 ok, -1 I/O error or EOF, -2 rejected / malformed reply */
int client_login(int fd, const char *user, char *msg, size_t msg_cap);

/* login.c: ask "Username:" on stdin until the input is a valid name.
   0 ok, -1 on end of input (the user gave up). */
int client_ask_username(char *out, size_t cap);

/* login.c: the whole login. A preset name (from -user) is used as it is; with
   none, the user is asked until the scheduler accepts a name. The accepted
   name is left in `user`. 0 ok, -1 failed (already reported). */
int client_log_in(int fd, const char *preset, char *user, size_t cap);

/* submit.c: turn  submit <binary> -cores N -ram MB -time SEC [-prio 1-3] [-gpu N]
   (argv[0] is "submit") into a wire struct. 0 ok, -1 with a message in `err` */
int parse_submit(int argc, char **argv, submit_t *out, char *err, size_t cap);

/* prompt.c: the "client>" loop over stdin and the socket. Returns why it ended:
   the user quit (or stdin closed), or the connection to the scheduler broke. */
typedef enum { CLIENT_QUIT, CLIENT_DISCONNECTED } client_exit_t;
client_exit_t client_run(int fd);

#endif
