#pragma once
/*
 * One TCP connection to the scheduler (worker or client).
 * The read buffer starts small and grows on demand (never 1 MiB up front);
 * it is released again once it drains. Output goes through outq_t.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#include "protocol_defs.h"

#define ROLE_UNKNOWN 0 /* until the first message says otherwise */

#define CONN_RBUF_INIT 512
#define CONN_READ_CHUNK 4096
#define CONN_RBUF_KEEP (64 * 1024)                      /* shrink above this when empty */
#define CONN_RBUF_MAX (sizeof(msg_hdr_t) + MAX_PAYLOAD) /* one full frame */
#define CONN_OUTQ_LIMIT (16u << 20)                     /* slow reader: drop it */

typedef struct conn
{
    int fd;
    int role; /* ROLE_UNKNOWN, ROLE_WORKER or ROLE_CLIENT */
    uint64_t serial; /* for logs */

    uint8_t *rbuf;
    size_t rlen, rcap;

    outq_t outq;

    struct sockaddr_in peer;
    char peer_str[32]; /* "ip:port" */

    uint32_t worker_id;          /* valid when role == ROLE_WORKER */
    char username[MAX_USERNAME]; /* valid when role == ROLE_CLIENT */
    bool dead;          /* marked for closing at the end of the loop pass */
} conn_t;

/* Takes ownership of fd (already non-blocking). NULL on out-of-memory. */
conn_t *conn_new(int fd, const struct sockaddr_in *peer, uint64_t serial);

/* Frees buffers and closes the fd. */
void conn_free(conn_t *c);

/* One non-blocking read into the buffer (grows it if needed).
 * Returns >0 bytes read, 0 if it would block, -1 on EOF / error / overflow. */
ssize_t conn_fill(conn_t *c);

/* Drop the first n bytes (a consumed frame). */
void conn_consume(conn_t *c, size_t n);

/* Queue one framed message and try to flush right away. Marks the
 * connection dead and returns -1 on failure or when the peer is too slow. */
int conn_send(conn_t *c, uint16_t type, uint32_t req_id,
              const void *payload, uint32_t len);

/* The same for a message made of a fixed struct followed by raw bytes
 * (a log chunk: header, then the text), queued as one frame. */
int conn_send2(conn_t *c, uint16_t type, uint32_t req_id,
               const void *fixed, uint32_t fixed_len,
               const void *data, uint32_t data_len);

/* Flush what the socket accepts. Marks dead and returns -1 on error. */
int conn_flush(conn_t *c);

static inline bool conn_wants_write(const conn_t *c)
{
    return outq_pending(&c->outq) > 0;
}
