// Sending a program to a worker: ASSIGN_JOB announces it, BINARY_CHUNKs carry it (in order,
// 64 KB at most, the last one marked), a slow worker slows only its own transfer, and a
// cancelled job's transfer stops.

#include "fixture.h"
#include "cancel.h"
#include "sha1.h"
#include "transfer.h"

/* A file of `bytes` bytes of a repeating pattern, and a job that wants to run it. */
static job_t *program_job(char *path_out, size_t bytes)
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
static bool take(int fd, received_t *r)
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
static void deliver(worker_t *w, received_t *r)
{
    for (int round = 0; round < 100000 && !r->lasts; round++)
    {
        transfers_pump(&s);
        conn_flush(w->conn);
        take(peer, r);
    }
}

static void test_a_program_is_sent_in_chunks(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    job_t *j = program_job(path, 300 * 1000); /* about 300 KB: five chunks */

    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && s.ntransfers == 1);

    received_t r;
    memset(&r, 0, sizeof r);
    deliver(w, &r);
    CHECK(s.ntransfers == 0 && r.lasts == 1);
    CHECK(r.assigns == 1 && r.assign.binary_mode == BIN_FILE_FOLLOWS);
    CHECK(unpack64(r.assign.file_size) == 300 * 1000 && strcmp(r.assign.hash, j->hash) == 0);
    CHECK(r.chunks == 5 && r.lasts == 1 && r.biggest == BINARY_CHUNK_SIZE);
    CHECK(r.next_offset == 300 * 1000);

    char hex[HASH_HEX_LEN];
    sha1_final_hex(&r.sha, hex);
    CHECK(strcmp(hex, j->hash) == 0); /* what arrived is what was announced */
    unlink(path);
    puts("ok  transfer: ASSIGN_JOB announces the file, chunks carry it, the last one is marked");
}

static void test_a_file_that_is_an_exact_multiple_of_a_chunk(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    job_t *j = program_job(path, 2 * BINARY_CHUNK_SIZE);
    sched_pass(&s, 1);

    received_t r;
    memset(&r, 0, sizeof r);
    deliver(w, &r);
    CHECK(r.chunks == 2 && r.lasts == 1); /* no empty extra chunk */
    char hex[HASH_HEX_LEN];
    sha1_final_hex(&r.sha, hex);
    CHECK(strcmp(hex, j->hash) == 0);
    unlink(path);
    puts("ok  transfer: a file of exactly N chunks ends on the Nth, not on an empty one");
}

static void test_backpressure(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    size_t big = 12u << 20; /* 12 MB: more than the 4 MB the queue may hold */
    job_t *j = program_job(path, big);

    sched_pass(&s, 1);
    for (int i = 0; i < 40; i++)
        transfers_pump(&s); /* the worker reads nothing */
    CHECK(s.ntransfers == 1); /* still going: it has not been allowed to finish */
    CHECK(outq_pending(&w->conn->outq) < OUTQ_HIGH_WATER_BYTES + 2 * BINARY_CHUNK_SIZE); /* the queue stayed bounded */
    CHECK(outq_pending(&w->conn->outq) > 0);

    received_t r;
    memset(&r, 0, sizeof r);
    deliver(w, &r);
    CHECK(r.lasts == 1 && r.next_offset == big && s.ntransfers == 0);
    char hex[HASH_HEX_LEN];
    sha1_final_hex(&r.sha, hex);
    CHECK(strcmp(hex, j->hash) == 0);
    unlink(path);
    puts("ok  transfer: a slow worker keeps its transfer waiting, the queue stays bounded, nothing is lost");
}

static void test_cancelling_stops_the_transfer(void)
{
    add_client("lordz");
    conn_t *client = last_conn();
    worker_t *w = add_worker(2, 512);
    (void)w;
    char path[64];
    job_t *j = program_job(path, 12u << 20);
    sched_pass(&s, 1);
    transfers_pump(&s);
    CHECK(s.ntransfers == 1);

    job_cancel(&s, j, client->username, 2);
    CHECK(s.ntransfers == 0);
    unlink(path);
    puts("ok  transfer: cancelling the job stops sending its program");
}

static void test_a_vanished_file_runs_by_path(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    job_t *j = program_job(path, 1000);
    unlink(path); /* gone between the submit and the assignment */

    sched_pass(&s, 1);
    CHECK(j->state == JOB_RUNNING && s.ntransfers == 0);
    received_t r;
    memset(&r, 0, sizeof r);
    conn_flush(w->conn);
    take(peer, &r);
    CHECK(r.assigns == 1 && r.assign.binary_mode == BIN_PATH_COMMAND && r.chunks == 0);
    puts("ok  transfer: a program that can no longer be read runs by path instead");
}

static void test_a_dead_connection_ends_its_transfers(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    program_job(path, 12u << 20);
    sched_pass(&s, 1);
    transfers_pump(&s);
    CHECK(s.ntransfers == 1);

    transfers_drop_conn(&s, w->conn);
    CHECK(s.ntransfers == 0);
    unlink(path);
    puts("ok  transfer: when the worker's connection goes, its transfers go with it");
}

int main(void)
{
    void (*tests[])(void) = {test_a_program_is_sent_in_chunks, test_a_file_that_is_an_exact_multiple_of_a_chunk,
                             test_backpressure, test_cancelling_stops_the_transfer,
                             test_a_vanished_file_runs_by_path, test_a_dead_connection_ends_its_transfers};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
