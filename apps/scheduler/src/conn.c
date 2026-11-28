#include "conn.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

conn_t *conn_new(int fd, const struct sockaddr_in *peer, uint64_t serial)
{
    conn_t *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->fd = fd;
    c->role = ROLE_UNKNOWN;
    c->serial = serial;
    outq_init(&c->outq);
    if (peer)
    {
        c->peer = *peer;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &peer->sin_addr, ip, sizeof ip))
            strcpy(ip, "?");
        snprintf(c->peer_str, sizeof c->peer_str, "%s:%u", ip, ntohs(peer->sin_port));
    }
    else
        strcpy(c->peer_str, "?");
    return c;
}

void conn_free(conn_t *c)
{
    if (!c)
        return;
    free(c->rbuf);
    outq_free(&c->outq);
    if (c->fd >= 0)
        close(c->fd);
    free(c);
}

/* Make room for at least CONN_READ_CHUNK more bytes, doubling, capped at
 * one full frame. Returns 0, or -1 if the cap is hit / out of memory. */
static int rbuf_reserve(conn_t *c)
{
    if (c->rcap - c->rlen >= CONN_READ_CHUNK)
        return 0;

    size_t ncap = c->rcap ? c->rcap : CONN_RBUF_INIT;
    while (ncap - c->rlen < CONN_READ_CHUNK)
        ncap *= 2;
    if (ncap > CONN_RBUF_MAX)
        ncap = CONN_RBUF_MAX;
    if (ncap <= c->rlen)
        return -1; /* a full frame is buffered and still not extractable */
    if (ncap == c->rcap)
        return 0;

    uint8_t *nb = realloc(c->rbuf, ncap);
    if (!nb)
        return -1;
    c->rbuf = nb;
    c->rcap = ncap;
    return 0;
}

ssize_t conn_fill(conn_t *c)
{
    if (rbuf_reserve(c) < 0)
        return -1;

    ssize_t r;
    do
    {
        r = recv(c->fd, c->rbuf + c->rlen, c->rcap - c->rlen, 0);
    } while (r < 0 && errno == EINTR);

    if (r > 0)
    {
        c->rlen += (size_t)r;
        return r;
    }
    if (r == 0)
        return -1; /* peer closed */
    if (errno == EAGAIN || errno == EWOULDBLOCK)
        return 0;
    return -1;
}

void conn_consume(conn_t *c, size_t n)
{
    if (n >= c->rlen)
    {
        c->rlen = 0;
        if (c->rcap > CONN_RBUF_KEEP)
        {
            free(c->rbuf);
            c->rbuf = NULL;
            c->rcap = 0;
        }
        return;
    }
    memmove(c->rbuf, c->rbuf + n, c->rlen - n);
    c->rlen -= n;
}

int conn_flush(conn_t *c)
{
    if (outq_flush(&c->outq, c->fd) < 0)
    {
        c->dead = true;
        return -1;
    }
    return 0;
}

int conn_send(conn_t *c, uint16_t type, uint32_t req_id,
              const void *payload, uint32_t len)
{
    return conn_send2(c, type, req_id, payload, len, NULL, 0);
}

int conn_send2(conn_t *c, uint16_t type, uint32_t req_id,
               const void *fixed, uint32_t fixed_len,
               const void *data, uint32_t data_len)
{
    if (c->dead)
        return -1;
    if (outq_push_msg(&c->outq, type, req_id, fixed, fixed_len, data, data_len) < 0)
    {
        c->dead = true;
        return -1;
    }
    if (outq_pending(&c->outq) > CONN_OUTQ_LIMIT)
    {
        c->dead = true;
        return -1;
    }
    return conn_flush(c);
}
