#include "transfer.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "jobs.h"
#include "log.h"

#define CHUNKS_PER_VISIT 16 /* per transfer and per pass of the event loop: others get a turn */

int transfer_open(const job_t *j)
{
    return open(j->command, O_RDONLY);
}

static void forget(sched_t *s, size_t i)
{
    close(s->transfers[i].fd);
    s->transfers[i] = s->transfers[--s->ntransfers];
}

void transfer_begin(sched_t *s, const worker_t *w, const job_t *j, int fd)
{
    if (s->ntransfers == s->ctransfers)
    {
        size_t ncap = s->ctransfers ? s->ctransfers * 2 : 4;
        transfer_t *nt = realloc(s->transfers, ncap * sizeof *nt);
        if (!nt)
        {
            log_line(SCHED_LOG_TAG, "Out of memory: cannot send Job %u's program", j->id);
            close(fd);
            return;
        }
        s->transfers = nt;
        s->ctransfers = ncap;
    }
    transfer_t *t = &s->transfers[s->ntransfers++];
    memset(t, 0, sizeof *t);
    t->job_id = j->id;
    t->worker_id = w->id;
    t->conn = w->conn;
    t->fd = fd;
    t->size = j->file_size;
    snprintf(t->hash, sizeof t->hash, "%s", j->hash);
    snprintf(t->program, sizeof t->program, "%s", j->command);
}

void transfers_pump(sched_t *s)
{
    for (size_t i = 0; i < s->ntransfers;)
    {
        transfer_t *t = &s->transfers[i];
        if (!t->conn || t->conn->dead)
        {
            forget(s, i);
            continue;
        }

        bool finished = false;
        for (int c = 0; c < CHUNKS_PER_VISIT && !finished && outq_pending(&t->conn->outq) < OUTQ_HIGH_WATER_BYTES; c++)
        {
            uint8_t buf[BINARY_CHUNK_SIZE];
            uint64_t left = t->size - t->offset;
            size_t want = left < sizeof buf ? (size_t)left : sizeof buf;
            ssize_t n = want ? read(t->fd, buf, want) : 0;
            if (n < 0)
                n = 0;
            /* The last chunk is the one that reaches the size we announced. If the file ended
             * early (it was truncated while we sent it) it is the last too: the worker will
             * see that the SHA-1 does not match and refuse the program. */
            finished = (uint64_t)n == left || n == 0;

            binary_chunk_hdr_t h = {.job_id = htonl(t->job_id), .offset = pack64(t->offset), .last = finished};
            conn_send2(t->conn, MSG_BINARY_CHUNK, 0, &h, sizeof h, buf, (uint32_t)n);
            t->offset += (uint64_t)n;
        }

        if (!finished)
        {
            i++;
            continue;
        }
        log_line(SCHED_LOG_TAG, "Job %u: sent %s (%llu bytes, sha1 %.4s...) -> Worker %u", t->job_id, t->program,
                 (unsigned long long)t->offset, t->hash, t->worker_id);
        /* Everything is queued ahead of whatever is sent next on this connection, so from now
         * on the worker can be told "you already have it". */
        worker_t *w = sched_find_worker(s, t->worker_id);
        if (w)
            worker_add_hash(w, t->hash);
        forget(s, i); /* the entry moved into slot i: look at it next */
    }
}

void transfers_drop_job(sched_t *s, uint32_t job_id)
{
    for (size_t i = 0; i < s->ntransfers;)
    {
        if (s->transfers[i].job_id == job_id)
            forget(s, i);
        else
            i++;
    }
}

void transfers_drop_conn(sched_t *s, const conn_t *c)
{
    for (size_t i = 0; i < s->ntransfers;)
    {
        if (s->transfers[i].conn == c)
            forget(s, i);
        else
            i++;
    }
}
