#include "client.h"
#include "protocol_defs.h"
#include <stdio.h>
#include <string.h>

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
