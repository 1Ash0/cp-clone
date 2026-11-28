// What the scheduler knows about the workers' caches: a finished transfer teaches it, the
// next job for the same program sends only the hash, NEED_BINARY and CACHE_REPORT correct it.

#include "program_fixture.h"
#include "programs.h"

/* Run job j (already created) on w and move its program across: afterwards w has the hash. */
static void run_and_deliver(worker_t *w, received_t *r)
{
    sched_pass(&s, 1);
    memset(r, 0, sizeof *r);
    deliver(w, r);
}

static void test_cache_hit_sends_only_the_hash(void)
{
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *first = program_job(path, 100 * 1000);
    received_t r;
    run_and_deliver(w, &r);
    CHECK(r.assign.binary_mode == BIN_FILE_FOLLOWS && r.lasts == 1);
    CHECK(worker_has_hash(w, first->hash)); /* the transfer taught the scheduler */

    /* the same program again (a second job with the same file) */
    job_t *second = add_job(1, 100);
    snprintf(second->command, sizeof second->command, "%s", path);
    memcpy(second->hash, first->hash, sizeof second->hash);
    second->file_size = first->file_size;
    second->has_file = true;
    sched_pass(&s, 2);
    CHECK(second->state == JOB_RUNNING && s.ntransfers == 0); /* nothing to send */

    received_t again;
    memset(&again, 0, sizeof again);
    conn_flush(w->conn);
    take(peer, &again);
    CHECK(again.assigns == 1 && again.assign.binary_mode == BIN_CACHED);
    CHECK(strcmp(again.assign.hash, first->hash) == 0 && again.chunks == 0);
    unlink(path);
    puts("ok  programs: the second job for the same program is sent as just its hash");
}

static void test_different_content_is_sent_in_full(void)
{
    worker_t *w = add_worker(4, 512);
    char a_path[64], b_path[64];
    program_job(a_path, 50 * 1000);
    received_t r;
    run_and_deliver(w, &r);

    job_t *other = program_job(b_path, 50 * 1000 + 1); /* one byte longer: another program, whatever its name */
    CHECK(strcmp(other->hash, s.jobs[0]->hash) != 0);
    sched_pass(&s, 2);
    received_t r2;
    memset(&r2, 0, sizeof r2);
    deliver(w, &r2);
    CHECK(r2.assign.binary_mode == BIN_FILE_FOLLOWS && r2.lasts == 1);
    unlink(a_path);
    unlink(b_path);
    puts("ok  programs: a program with other content is a new transfer");
}

static void test_need_binary_resends(void)
{
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *first = program_job(path, 100 * 1000);
    received_t r;
    run_and_deliver(w, &r);

    job_t *second = add_job(1, 100);
    snprintf(second->command, sizeof second->command, "%s", path);
    memcpy(second->hash, first->hash, sizeof second->hash);
    second->file_size = first->file_size;
    second->has_file = true;
    sched_pass(&s, 2);
    CHECK(second->state == JOB_RUNNING && second->attempt == 1);

    /* The worker finds the file gone from its cache folder. */
    need_binary_t need = {.job_id = htonl(second->id)};
    memcpy(need.hash, first->hash, sizeof need.hash);
    msg_hdr_t hdr = {.type = MSG_NEED_BINARY, .length = sizeof need};
    CHECK(handle_need_binary(&s, w->conn, &hdr, (const uint8_t *)&need, 3) == 0);
    CHECK(!worker_has_hash(w, first->hash)); /* forgotten */
    CHECK(s.ntransfers == 1);                /* and the file is on its way again */

    received_t again;
    memset(&again, 0, sizeof again);
    take(peer, &again); /* drain the earlier frames; then the chunks */
    memset(&again, 0, sizeof again);
    deliver(w, &again);
    CHECK(again.lasts == 1 && again.next_offset == first->file_size);
    CHECK(worker_has_hash(w, first->hash) && second->attempt == 1 && second->charged == 1);
    CHECK(second->state == JOB_RUNNING); /* no failed attempt, no restart of the job on the scheduler */
    unlink(path);
    puts("ok  programs: NEED_BINARY drops the hash, resends the file, and costs no attempt");
}

static void test_need_binary_for_a_job_that_does_not_want_it(void)
{
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *j = program_job(path, 1000);
    received_t r;
    run_and_deliver(w, &r);

    need_binary_t need = {.job_id = htonl(999)}; /* no such job */
    memcpy(need.hash, j->hash, sizeof need.hash);
    msg_hdr_t hdr = {.type = MSG_NEED_BINARY, .length = sizeof need};
    CHECK(handle_need_binary(&s, w->conn, &hdr, (const uint8_t *)&need, 3) == 0);
    CHECK(s.ntransfers == 0);
    CHECK(!worker_has_hash(w, j->hash)); /* it said it lacks it: believed */
    unlink(path);
    puts("ok  programs: a request for a job that is not there sends nothing (but the hash is forgotten)");
}

static void test_unreadable_on_resend_fails_the_job(void)
{
    int owner = add_client("lordz");
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *first = program_job(path, 1000);
    received_t r;
    run_and_deliver(w, &r);

    job_t *second = add_job(1, 100);
    snprintf(second->command, sizeof second->command, "%s", path);
    memcpy(second->hash, first->hash, sizeof second->hash);
    second->file_size = first->file_size;
    second->has_file = true;
    sched_pass(&s, 2);
    unlink(path); /* the scheduler's copy is gone too */

    need_binary_t need = {.job_id = htonl(second->id)};
    memcpy(need.hash, first->hash, sizeof need.hash);
    msg_hdr_t hdr = {.type = MSG_NEED_BINARY, .length = sizeof need};
    CHECK(handle_need_binary(&s, w->conn, &hdr, (const uint8_t *)&need, 3) == 0);
    CHECK(second->state == JOB_FAILED && second->reason[0] != '\0');
    CHECK(w->running_jobs == 1 && w->cores_free == w->cores_total - 1); /* the failed job's cores came back */

    event_t ev;
    do
        ev = next_event(owner);
    while (ev.kind != EV_JOB_FAILED);
    CHECK(strstr(ev.text, "could not be read") != NULL);
    puts("ok  programs: if the file cannot be read for the resend, the job fails instead of hanging");
}

static void test_cache_report_replaces_the_set(void)
{
    worker_t *w = add_worker(4, 512);
    char path[64];
    job_t *j = program_job(path, 1000);
    received_t r;
    run_and_deliver(w, &r);
    CHECK(worker_has_hash(w, j->hash));

    /* the worker evicted it and reports what it still has: something else entirely */
    uint8_t buf[sizeof(cache_report_t) + sizeof(sha1_hex_t)];
    cache_report_t rep = {.n_hashes = htons(1)};
    sha1_hex_t other;
    memset(&other, 0, sizeof other);
    memset(other.hex, 'e', 40);
    memcpy(buf, &rep, sizeof rep);
    memcpy(buf + sizeof rep, &other, sizeof other);
    msg_hdr_t hdr = {.type = MSG_CACHE_REPORT, .length = sizeof buf};
    CHECK(handle_cache_report(&s, w->conn, &hdr, buf, 3) == 0);

    CHECK(!worker_has_hash(w, j->hash));
    CHECK(worker_has_hash(w, "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"));
    CHECK(w->nhashes == 1);

    msg_hdr_t bad = {.type = MSG_CACHE_REPORT, .length = sizeof rep}; /* claims one hash, has none */
    CHECK(handle_cache_report(&s, w->conn, &bad, (const uint8_t *)&rep, 3) == -1);
    unlink(path);
    puts("ok  programs: CACHE_REPORT replaces what the scheduler believes the worker has");
}

static void test_the_hash_list_helpers(void)
{
    worker_t *w = add_worker(1, 1);
    CHECK(!worker_has_hash(w, "aaaa"));
    CHECK(worker_add_hash(w, "aaaa") == 0 && worker_add_hash(w, "aaaa") == 0 && w->nhashes == 1); /* no duplicates */
    for (int i = 0; i < 40; i++) /* growth */
    {
        char h[16];
        snprintf(h, sizeof h, "h%d", i);
        CHECK(worker_add_hash(w, h) == 0);
    }
    CHECK(w->nhashes == 41 && worker_has_hash(w, "h39") && worker_has_hash(w, "aaaa"));
    worker_drop_hash(w, "aaaa");
    CHECK(!worker_has_hash(w, "aaaa") && w->nhashes == 40 && worker_has_hash(w, "h0") && worker_has_hash(w, "h39"));
    puts("ok  programs: the per-worker hash list adds, deduplicates, grows and drops");
}

int main(void)
{
    void (*tests[])(void) = {test_cache_hit_sends_only_the_hash, test_different_content_is_sent_in_full,
                             test_need_binary_resends, test_need_binary_for_a_job_that_does_not_want_it,
                             test_unreadable_on_resend_fails_the_job, test_cache_report_replaces_the_set,
                             test_the_hash_list_helpers};
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
    {
        setup(ALGO_FIFO);
        tests[i]();
        teardown();
    }
    return 0;
}
