#include "worker.h"
#include "protocol_defs.h"
#include <errno.h>
#include <poll.h>
#include <string.h>

/* 0 = readable, -1 = timeout or error */
static int wait_readable(int fd, int sec)
{
    struct pollfd pf = { .fd = fd, .events = POLLIN, .revents = 0 };
    for (;;) {
        int r = poll(&pf, 1, sec * 1000);
        if (r > 0)  return 0;
        if (r == 0) return -1;
        if (errno != EINTR) return -1;
    }
}

/* 0 ok, -1 I/O error / EOF / timeout, -2 rejected or malformed reply */
int worker_register(int fd, const worker_caps_t *caps, uint32_t *worker_id)
{
    register_req_t req;
    memset(&req, 0, sizeof req);
    req.cores    = htonl(caps->cores);
    req.ram_mb   = htonl(caps->ram_mb);
    req.gpu      = htonl(caps->gpus);

    /* The programs already in this worker's cache folder (a restarted worker still has them). */
    sha1_hex_t cached[MAX_REPORTED_HASHES];
    size_t n = cache_hashes(cached, MAX_REPORTED_HASHES);
    req.n_hashes = htons((uint16_t)n);       /* uint16_t: htons, not htonl */

    if (send_msg2(fd, MSG_REGISTER, REGISTER_REQ_ID, &req, sizeof req, cached, (uint32_t)(n * sizeof cached[0])) < 0)
        return -1;

    if (wait_readable(fd, REGISTER_TIMEOUT_SEC) < 0)
        return -1;

    msg_hdr_t hdr;
    register_resp_t resp;
    int rc = recv_msg(fd, &hdr, &resp, sizeof resp);
    if (rc == -1) return -1;
    if (rc < 0)   return -2;

    if (hdr.type != MSG_REGISTER_RESP || hdr.req_id != REGISTER_REQ_ID ||
        hdr.length != sizeof resp)
        return -2;

    if (resp.err != ERR_OK) return -2;       /* uint8_t: no byte swap */
    uint32_t id = ntohl(resp.worker_id);
    if (id == 0) return -2;

    *worker_id = id;
    return 0;
}