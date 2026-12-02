// Sending a program to a worker: ASSIGN_JOB announces it, BINARY_CHUNKs carry it (in order,
// 64 KB at most, the last one marked), a slow worker slows only its own transfer, and a
// cancelled job's transfer stops.

#include "program_fixture.h"
#include "cancel.h"

static void test_a_program_is_sent_in_chunks(void)
{
    worker_t *w = add_worker(2, 512);
    char path[64];
    job_t *j = program_job(path, 300 * 1000); /* about 300 KB: five chunks */

    sched_pass(&s, 1);
    /* The program is queued as the job is assigned (5 chunks fit in the first visit), so the
     * scheduler already knows this worker has it. */
    CHECK(j->state == JOB_RUNNING && s.ntransfers == 0 && worker_has_hash(w, j->hash));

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

static void test_a_second_job_right_behind_sends_only_the_hash(void)
{
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *first = program_job(path, 50 * 1000);
    job_t *second = add_job(1, 100); /* the same program, submitted at once */
    snprintf(second->command, sizeof second->command, "%s", path);
    memcpy(second->hash, first->hash, sizeof second->hash);
    second->file_size = first->file_size;
    second->has_file = true;

    sched_pass(&s, 1); /* both are placed in this one pass */
    CHECK(first->state == JOB_RUNNING && second->state == JOB_RUNNING && s.ntransfers == 0);

    received_t r;
    memset(&r, 0, sizeof r);
    conn_flush(w->conn);
    take(peer, &r);
    CHECK(r.assigns == 2 && r.chunks == 1 && r.lasts == 1);   /* the file once ... */
    CHECK(r.assign.binary_mode == BIN_CACHED);                /* ... and only its hash for the second job */
    unlink(path);
    puts("ok  transfer: a second job for the same program, right behind the first, sends only the hash");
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
    void (*tests[])(void) = {test_a_program_is_sent_in_chunks, test_a_second_job_right_behind_sends_only_the_hash,
                             test_a_file_that_is_an_exact_multiple_of_a_chunk,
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
