#include "protocol_defs.h"
#include "frame_internal.h"
#include "net.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>

void outq_init(outq_t *q) { memset(q, 0, sizeof *q); }

void outq_free(outq_t *q)
{
    free(q->buf);
    memset(q, 0, sizeof *q);
}

size_t outq_pending(const outq_t *q) { return q->len - q->off; }

/* Make room for `extra` more bytes, compacting sent bytes away first. */
static int reserve(outq_t *q, size_t extra)
{
    if (q->off == q->len)
    {
        q->off = q->len = 0;
    }
    else if (q->off > 0 && q->off >= q->cap / 2)
    {
        memmove(q->buf, q->buf + q->off, q->len - q->off);
        q->len -= q->off;
        q->off = 0;
    }
    if (q->len + extra <= q->cap)
        return 0;

    size_t ncap = q->cap ? q->cap : 4096;
    while (ncap < q->len + extra)
        ncap *= 2;
    uint8_t *nb = realloc(q->buf, ncap);
    if (!nb)
        return -1;
    q->buf = nb;
    q->cap = ncap;
    return 0;
}

int outq_push_msg(outq_t *q, uint16_t type, uint32_t req_id,
                  const void *fixed, uint32_t fixed_len,
                  const void *data, uint32_t data_len)
{
    uint64_t total = (uint64_t)fixed_len + data_len;
    if (total > MAX_PAYLOAD)
        return -1;
    if (reserve(q, sizeof(msg_hdr_t) + (size_t)total) < 0)
        return -1;
    q->len += frame_build(q->buf + q->len, type, req_id,
                          fixed, fixed_len, data, data_len);
    return 0;
}

int outq_flush(outq_t *q, int fd)
{
    while (q->off < q->len)
    {
        ssize_t w = send(fd, q->buf + q->off, q->len - q->off, MSG_NOSIGNAL);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }
        q->off += (size_t)w;
    }
    q->off = q->len = 0;
    return 0;
}