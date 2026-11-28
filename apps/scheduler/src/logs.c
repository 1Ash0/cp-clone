#include "logs.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#include "jobs.h"
#include "log.h"

/* One LOG_DATA frame: the job id, then raw text. */
static int send_text(conn_t *c, uint32_t req_id, uint32_t job_id, const void *text, size_t n)
{
    log_data_hdr_t head = {.job_id = htonl(job_id)};
    return conn_send2(c, MSG_LOG_DATA, req_id, &head, sizeof head, text, (uint32_t)n);
}

static int send_end(conn_t *c, uint32_t req_id, uint32_t job_id, err_code_t err)
{
    log_end_t end = {.job_id = htonl(job_id), .err = (uint8_t)err};
    return conn_send(c, MSG_LOG_END, req_id, &end, sizeof end);
}

/* Everything the job has written that we still have, in frames of at most
 * OUTPUT_CHUNK_SIZE. If older output was pushed out, say so first. */
static void send_kept_output(conn_t *c, uint32_t req_id, const job_t *j)
{
    if (j->log.dropped > 0)
    {
        static const char note[] = "[... earlier output is no longer kept ...]\n";
        send_text(c, req_id, j->id, note, sizeof note - 1);
    }

    size_t n = j->log.len;
    if (n == 0)
        return;
    uint8_t *copy = malloc(n);
    if (!copy)
        return;
    n = ring_read(&j->log, copy, n);
    for (size_t off = 0; off < n; off += OUTPUT_CHUNK_SIZE)
    {
        size_t piece = n - off < OUTPUT_CHUNK_SIZE ? n - off : OUTPUT_CHUNK_SIZE;
        send_text(c, req_id, j->id, copy + off, piece);
    }
    free(copy);
}

int handle_logs_req(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                    const uint8_t *payload, time_t now)
{
    (void)now;
    logs_req_t rq;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof rq)
    {
        log_line(SCHED_LOG_TAG, "%s: bad LOGS_REQ, closing", c->peer_str);
        return -1;
    }
    memcpy(&rq, payload, sizeof rq);
    uint32_t id = ntohl(rq.job_id);

    const job_t *j = sched_find_job(s, id);
    if (!j)
        return send_end(c, hdr->req_id, id, ERR_NO_SUCH_JOB);

    send_kept_output(c, hdr->req_id, j);
    return send_end(c, hdr->req_id, id, ERR_OK);
}
