#include "protocol_defs.h"
#include "frame_internal.h"
#include "net.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>

/* ---------- blocking byte helpers ---------- */

int send_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n > 0)
    {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                struct pollfd pf = {fd, POLLOUT, 0};
                poll(&pf, 1, -1);
                continue;
            }
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int recv_all(int fd, void *buf, size_t n)
{
    char *p = buf;
    while (n > 0)
    {
        ssize_t r = recv(fd, p, n, 0);
        if (r == 0)
            return -1; /* peer closed */
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                struct pollfd pf = {fd, POLLIN, 0};
                poll(&pf, 1, -1);
                continue;
            }
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* ---------- framed send ---------- */

int send_msg2(int fd, uint16_t type, uint32_t req_id,
              const void *fixed, uint32_t fixed_len,
              const void *data, uint32_t data_len)
{
    uint64_t total = (uint64_t)fixed_len + data_len;
    if (total > MAX_PAYLOAD)
        return -1;

    size_t frame_len = sizeof(msg_hdr_t) + (size_t)total;
    uint8_t stack_buf[2048];
    uint8_t *buf = frame_len <= sizeof stack_buf ? stack_buf : malloc(frame_len);
    if (!buf)
        return -1;

    frame_build(buf, type, req_id, fixed, fixed_len, data, data_len);
    int rc = send_all(fd, buf, frame_len);
    if (buf != stack_buf)
        free(buf);
    return rc;
}

int send_msg(int fd, uint16_t type, uint32_t req_id,
             const void *payload, uint32_t len)
{
    return send_msg2(fd, type, req_id, payload, len, NULL, 0);
}

/* ---------- framed receive ---------- */

int recv_msg(int fd, msg_hdr_t *hdr, void *buf, size_t cap)
{
    msg_hdr_t h;
    if (recv_all(fd, &h, sizeof h) < 0)
        return -1;

    uint32_t plen = ntohl(h.length);
    hdr->type = ntohs(h.type);
    hdr->req_id = ntohl(h.req_id);
    hdr->length = plen;

    if (plen > MAX_PAYLOAD || plen > cap)
        return -2; /* stream desynced: close it */
    if (plen && recv_all(fd, buf, plen) < 0)
        return -1;
    return 0;
}

int frame_extract(const uint8_t *buf, size_t len, msg_hdr_t *hdr,
                  const uint8_t **payload, size_t *consumed)
{
    if (len < sizeof(msg_hdr_t))
        return 0;

    msg_hdr_t h;
    memcpy(&h, buf, sizeof h);
    uint32_t plen = ntohl(h.length);
    if (plen > MAX_PAYLOAD)
        return -1;
    if (len < sizeof h + plen)
        return 0;

    hdr->type = ntohs(h.type);
    hdr->req_id = ntohl(h.req_id);
    hdr->length = plen;
    *payload = buf + sizeof h;
    *consumed = sizeof h + plen;
    return 1;
}

/* ---------- names for logging ---------- */

const char *job_state_str(job_state_t s)
{
    switch (s)
    {
    case JOB_QUEUED:
        return "QUEUED";
    case JOB_RUNNING:
        return "RUNNING";
    case JOB_COMPLETED:
        return "COMPLETED";
    case JOB_FAILED:
        return "FAILED";
    case JOB_CANCELLED:
        return "CANCELLED";
    case JOB_WAITING:
        return "WAITING";
    case JOB_LOST:
        return "LOST";
    case JOB_FAILED_PERMANENT:
        return "FAILED_PERMANENT";
    }
    return "?";
}

const char *worker_state_str(worker_state_t s)
{
    switch (s)
    {
    case WORKER_ALIVE:
        return "ALIVE";
    case WORKER_SUSPECTED:
        return "SUSPECTED";
    case WORKER_DEAD:
        return "DEAD";
    case WORKER_DRAINING:
        return "DRAINING";
    }
    return "?";
}

const char *err_str(err_code_t e)
{
    switch (e)
    {
    case ERR_OK:
        return "OK";
    case ERR_QUEUE_FULL:
        return "QUEUE_FULL";
    case ERR_BAD_USERNAME:
        return "BAD_USERNAME";
    case ERR_BAD_ARGS:
        return "BAD_ARGS";
    case ERR_TOO_MANY_DEPS:
        return "TOO_MANY_DEPS";
    case ERR_NO_SUCH_JOB:
        return "NO_SUCH_JOB";
    case ERR_NO_SUCH_GROUP:
        return "NO_SUCH_GROUP";
    case ERR_NO_SUCH_CRON:
        return "NO_SUCH_CRON";
    case ERR_NOT_RUNNING:
        return "NOT_RUNNING";
    case ERR_BAD_STATE:
        return "BAD_STATE";
    case ERR_NOT_OWNER:
        return "NOT_OWNER";
    case ERR_CRON_WITH_DEPS:
        return "CRON_WITH_DEPS";
    case ERR_ALREADY_CANCELLED:
        return "ALREADY_CANCELLED";
    case ERR_INTERNAL:
        return "INTERNAL";
    }
    return "?";
}

#define CASE(x) \
    case x:     \
        return #x
const char *msg_type_str(uint16_t t)
{
    switch (t)
    {
        CASE(MSG_LOGIN);
        CASE(MSG_NODES_REQ);
        CASE(MSG_SUBMIT);
        CASE(MSG_STATUS_REQ);
        CASE(MSG_LOGS_REQ);
        CASE(MSG_LOGS_STOP);
        CASE(MSG_CANCEL_REQ);
        CASE(MSG_MIGRATE_REQ);
        CASE(MSG_CRONS_REQ);
        CASE(MSG_CANCEL_CRON_REQ);
        CASE(MSG_LOGIN_RESP);
        CASE(MSG_SUBMIT_RESP);
        CASE(MSG_NODES_RESP);
        CASE(MSG_STATUS_RESP);
        CASE(MSG_LOG_DATA);
        CASE(MSG_LOG_END);
        CASE(MSG_GENERIC_RESP);
        CASE(MSG_CRONS_RESP);
        CASE(MSG_EVENT);
        CASE(MSG_REGISTER);
        CASE(MSG_HEARTBEAT);
        CASE(MSG_JOB_STARTED);
        CASE(MSG_JOB_OUTPUT);
        CASE(MSG_JOB_RESULT);
        CASE(MSG_CHECKPOINT_DATA);
        CASE(MSG_CACHE_REPORT);
        CASE(MSG_NEED_BINARY);
        CASE(MSG_DRAIN_NOTIFY);
        CASE(MSG_BYE);
        CASE(MSG_REGISTER_RESP);
        CASE(MSG_ASSIGN_JOB);
        CASE(MSG_CHECKPOINT_PUSH);
        CASE(MSG_BINARY_CHUNK);
        CASE(MSG_BINARY_CACHED);
        CASE(MSG_KILL_JOB);
        CASE(MSG_DRAIN_ACK);
        CASE(MSG_HEARTBEAT_ACK);
    default:
        return "?";
    }
}
#undef CASE

int username_valid(const char *name)
{
    size_t n = strnlen(name, MAX_USERNAME);
    if (n == 0 || n >= MAX_USERNAME)
        return 0;
    for (size_t i = 0; i < n; i++)
    {
        char ch = name[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        if (!ok)
            return 0;
    }
    return 1;
}