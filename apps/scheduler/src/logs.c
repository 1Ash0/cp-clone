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

/* ---------- who is following what ---------- */

static void remove_follow(sched_t *s, size_t i)
{
    s->follows[i] = s->follows[--s->nfollows]; /* order does not matter */
}

/* Follow again with the same connection and job: just answer the newest request. */
static int add_follow(sched_t *s, conn_t *c, uint32_t job_id, uint32_t req_id)
{
    for (size_t i = 0; i < s->nfollows; i++)
        if (s->follows[i].conn == c && s->follows[i].job_id == job_id)
        {
            s->follows[i].req_id = req_id;
            return 0;
        }

    if (s->nfollows == s->cfollows)
    {
        size_t ncap = s->cfollows ? s->cfollows * 2 : 8;
        follow_t *nf = realloc(s->follows, ncap * sizeof *nf);
        if (!nf)
            return -1;
        s->follows = nf;
        s->cfollows = ncap;
    }
    s->follows[s->nfollows++] = (follow_t){.conn = c, .job_id = job_id, .req_id = req_id};
    return 0;
}

void logs_forward(sched_t *s, const job_t *j, const uint8_t *bytes, size_t n)
{
    for (size_t i = 0; i < s->nfollows; i++)
    {
        const follow_t *f = &s->follows[i];
        if (f->job_id != j->id)
            continue;
        for (size_t off = 0; off < n; off += OUTPUT_CHUNK_SIZE)
        {
            size_t piece = n - off < OUTPUT_CHUNK_SIZE ? n - off : OUTPUT_CHUNK_SIZE;
            send_text(f->conn, f->req_id, j->id, bytes + off, piece);
        }
    }
}

void logs_job_finished(sched_t *s, const job_t *j)
{
    for (size_t i = 0; i < s->nfollows;)
    {
        if (s->follows[i].job_id != j->id)
        {
            i++;
            continue;
        }
        send_end(s->follows[i].conn, s->follows[i].req_id, j->id, ERR_OK);
        remove_follow(s, i); /* the entry moved into slot i: look at it next */
    }
}

void logs_drop_conn(sched_t *s, const conn_t *c)
{
    for (size_t i = 0; i < s->nfollows;)
    {
        if (s->follows[i].conn == c)
            remove_follow(s, i);
        else
            i++;
    }
}

int handle_logs_stop(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                     const uint8_t *payload, time_t now)
{
    (void)now;
    logs_stop_t st;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof st)
    {
        log_line(SCHED_LOG_TAG, "%s: bad LOGS_STOP, closing", c->peer_str);
        return -1;
    }
    memcpy(&st, payload, sizeof st);
    uint32_t id = ntohl(st.job_id);

    for (size_t i = 0; i < s->nfollows; i++)
        if (s->follows[i].conn == c && s->follows[i].job_id == id)
        {
            log_line(SCHED_LOG_TAG, "Client '%s' stopped following Job %u logs", c->username, id);
            remove_follow(s, i);
            break;
        }
    return 0; /* the client already went back to its prompt: nothing to answer */
}

/* ---------- logs <job_id> [-f] ---------- */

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

    /* A job that is already over has nothing more to follow: end it now. */
    if (!rq.follow || job_state_is_final(j->state))
        return send_end(c, hdr->req_id, id, ERR_OK);

    if (add_follow(s, c, id, hdr->req_id) < 0)
        return send_end(c, hdr->req_id, id, ERR_INTERNAL);
    log_line(SCHED_LOG_TAG, "Client '%s' following Job %u logs", c->username, id);
    return 0; /* LOG_END comes when the job finishes */
}
