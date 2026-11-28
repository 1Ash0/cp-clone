#pragma once
/*
 * Helpers for the tests that send programs to a worker: make a file and a job for it, and
 * play the worker's side of the socket (read whole frames, reassemble the program, check
 * its hash). Include after nothing else: it brings fixture.h.
 */

#include "fixture.h"
#include "sha1.h"
#include "transfer.h"

/* A file of `bytes` bytes of a repeating pattern, and a job that wants to run it. */
static inline job_t *program_job(char *path_out, size_t bytes)
{
    snprintf(path_out, 64, "/tmp/transfertest_XXXXXX");
    int fd = mkstemp(path_out);
    CHECK(fd >= 0);
    char block[64 * 1024]; /* written a block at a time: a byte per system call would take minutes */
    for (size_t at = 0; at < bytes;)
    {
        size_t n = bytes - at < sizeof block ? bytes - at : sizeof block;
        for (size_t i = 0; i < n; i++)
            block[i] = (char)('a' + ((at + i) * 7 + (at + i) / 251) % 26);
        CHECK(write(fd, block, n) == (ssize_t)n);
        at += n;
    }
    close(fd);

    job_t *j = add_job(1, 100);
    snprintf(j->command, sizeof j->command, "%s", path_out);
    CHECK(sha1_file(path_out, j->hash, &j->file_size) == 0);
    j->has_file = true;
    return j;
}

/* What the worker has received so far. */
typedef struct
{
    int assigns, chunks, lasts;
    uint64_t next_offset;
    assign_job_t assign;
    sha1_t sha;
    size_t biggest;
} received_t;

/* Read what is on the worker's socket right now, and only whole frames: it never waits for
 * the rest of a half-sent frame (both ends are in this one thread). Reassembles the
 * program and checks the shape of the frames. True once the LAST chunk has been seen. */
static inline bool take(int fd, received_t *r)
{
    static uint8_t acc[3 * BINARY_CHUNK_SIZE];
    static size_t acc_len;
    if (r->assigns == 0 && r->chunks == 0)
        acc_len = 0; /* a new test */

    for (;;)
    {
        ssize_t n = recv(fd, acc + acc_len, sizeof acc - acc_len, MSG_DONTWAIT);
        if (n > 0)
            acc_len += (size_t)n;

        for (;;)
        {
            msg_hdr_t hdr;
            const uint8_t *payload;
            size_t used;
            if (frame_extract(acc, acc_len, &hdr, &payload, &used) <= 0)
                break;
            if (hdr.type == MSG_ASSIGN_JOB)
            {
                memcpy(&r->assign, payload, sizeof r->assign);
                r->assigns++;
                sha1_init(&r->sha);
            }
            else if (hdr.type == MSG_BINARY_CHUNK)
            {
                binary_chunk_hdr_t h;
                memcpy(&h, payload, sizeof h);
                size_t len = hdr.length - sizeof h;
                CHECK(unpack64(h.offset) == r->next_offset); /* in order, no gaps */
                CHECK(len <= BINARY_CHUNK_SIZE);
                sha1_update(&r->sha, payload + sizeof h, len);
                r->next_offset += len;
                r->chunks++;
                if (len > r->biggest)
                    r->biggest = len;
                if (h.last)
                    r->lasts++;
            }
            memmove(acc, acc + used, acc_len - used);
            acc_len -= used;
        }
        if (n <= 0)
            return r->lasts > 0;
    }
}

/* Run the transfer to the end, the way the event loop would: queue, flush, let the worker read. */
static inline void deliver(worker_t *w, received_t *r)
{
    for (int round = 0; round < 100000 && !r->lasts; round++)
    {
        transfers_pump(&s);
        conn_flush(w->conn);
        take(peer, r);
    }
}

