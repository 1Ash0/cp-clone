#include "client.h"
#include "protocol_defs.h"
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int client_login(int fd, const char *user, char *msg, size_t msg_cap)
{
    login_t req;
    memset(&req, 0, sizeof req);
    snprintf(req.username, sizeof req.username, "%s", user);

    if (send_msg(fd, MSG_LOGIN, LOGIN_REQ_ID, &req, sizeof req) < 0)
        return -1;

    msg_hdr_t hdr;
    login_resp_t resp;
    int rc = recv_msg(fd, &hdr, &resp, sizeof resp);
    if (rc == -1) return -1;
    if (rc < 0)   return -2;

    if (hdr.type != MSG_LOGIN_RESP || hdr.req_id != LOGIN_REQ_ID ||
        hdr.length != sizeof resp)
        return -2;

    resp.message[sizeof resp.message - 1] = '\0';   /* never trust a wire string */
    snprintf(msg, msg_cap, "%s", resp.message);
    return resp.err == ERR_OK ? 0 : -2;
}

int client_ask_username(char *out, size_t cap)
{
    for (;;) {
        fputs("Username: ", stdout);
        fflush(stdout);

        /* One byte at a time, straight from the fd: stdio would buffer ahead and
           swallow the lines the prompt loop is going to read next. */
        char line[128];
        size_t n = 0;
        for (;;) {
            char ch;
            if (read(STDIN_FILENO, &ch, 1) <= 0) return -1;      /* end of input */
            if (ch == '\n') break;
            if (n < sizeof line - 1) line[n++] = ch;
        }
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
        line[n] = '\0';

        if (username_valid(line)) {
            snprintf(out, cap, "%s", line);
            return 0;
        }
        printf("Invalid username. Use 1 to %d letters, digits, '_', '-' or '.'.\n", MAX_USERNAME - 1);
    }
}

static void set_rcv_timeout(int fd, int sec)
{
    struct timeval tv = { .tv_sec = sec, .tv_usec = 0 };   /* 0 = block forever */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

int client_log_in(int fd, const char *preset, char *user, size_t cap)
{
    for (;;) {
        if (preset)
            snprintf(user, cap, "%s", preset);
        else if (client_ask_username(user, cap) < 0)
            return -1;

        char msg[256];
        set_rcv_timeout(fd, LOGIN_TIMEOUT_SEC);          /* never hang on a silent scheduler */
        int rc = client_login(fd, user, msg, sizeof msg);
        set_rcv_timeout(fd, 0);

        if (rc == 0)
            return 0;
        if (rc == -1) {
            puts("[Client] Lost the connection while logging in.");
            return -1;
        }
        printf("[Client] Login refused: %s\n", msg);
        if (preset)
            return -1;                                   /* asking the same -user again changes nothing */
    }
}
