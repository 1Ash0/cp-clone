#include "worker.h"
#include "log.h"
#include "sha1.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A job the scheduler has assigned but whose program is not here yet: it starts when the
   program has arrived (and checked out against its SHA-1). */
struct pending_job
{
    assign_job_t a;
    bool receiving;     /* the first chunk has arrived: the file below is open */
    int fd;
    char part[320];     /* the half-received file, inside the cache folder */
    sha1_t sha;
    uint64_t received;
};

static struct pending_job *find_pending(worker_ctx_t *w, uint32_t job_id)
{
    for (size_t i = 0; i < w->npending; i++)
        if (ntohl(w->pending[i].a.job_id) == job_id)
            return &w->pending[i];
    return NULL;
}

/* Forget a waiting job: close and delete what it had received. */
static void drop_pending(worker_ctx_t *w, struct pending_job *p)
{
    if (p->receiving) {
        close(p->fd);
        unlink(p->part);
    }
    *p = w->pending[--w->npending];
}

static struct pending_job *add_pending(worker_ctx_t *w, const assign_job_t *a)
{
    if (w->npending == w->cpending) {
        size_t ncap = w->cpending ? w->cpending * 2 : 4;
        struct pending_job *np = realloc(w->pending, ncap * sizeof *np);
        if (!np) return NULL;
        w->pending = np;
        w->cpending = ncap;
    }
    struct pending_job *p = &w->pending[w->npending++];
    memset(p, 0, sizeof *p);
    p->a = *a;
    p->fd = -1;
    return p;
}

void job_assigned(worker_ctx_t *w, const assign_job_t *a)
{
    uint32_t id = ntohl(a->job_id);

    if (a->binary_mode == BIN_PATH_COMMAND) {               /* ls, python3...: found in PATH */
        job_start(w, a, NULL);
        return;
    }

    if (a->binary_mode == BIN_CACHED) {                     /* the scheduler thinks we have it */
        const char *cached = cache_find(a->hash);
        if (cached) {
            log_line(w->tag, "Job %u: program %.8s... is in the cache", id, a->hash);
            job_start(w, a, cached);
            return;
        }
        /* It is not here after all (deleted, evicted): ask for the file. This is not a failed
           attempt: the job has not started. */
        log_line(w->tag, "Job %u: program %.8s... is not in the cache, asking for it", id, a->hash);
        if (!add_pending(w, a)) {
            worker_send_result(w, id, a->attempt, END_START_FAILED, "Out of memory");
            return;
        }
        need_binary_t need = { .job_id = a->job_id };
        memcpy(need.hash, a->hash, sizeof need.hash);
        send_msg(w->fd, MSG_NEED_BINARY, 0, &need, sizeof need);
        return;
    }

    /* BIN_FILE_FOLLOWS: the chunks come next. */
    if (!add_pending(w, a))
        worker_send_result(w, id, a->attempt, END_START_FAILED, "Out of memory");
}

/* Tell the scheduler everything that is in the cache now. */
static void report_cache(worker_ctx_t *w)
{
    sha1_hex_t hashes[MAX_REPORTED_HASHES];
    size_t n = cache_hashes(hashes, MAX_REPORTED_HASHES);
    cache_report_t head = { .n_hashes = htons((uint16_t)n) };
    send_msg2(w->fd, MSG_CACHE_REPORT, 0, &head, sizeof head, hashes, (uint32_t)(n * sizeof hashes[0]));
}

/* The last chunk is in: is it the program we were promised? */
static void finish(worker_ctx_t *w, struct pending_job *p)
{
    uint32_t id = ntohl(p->a.job_id);
    assign_job_t a = p->a;
    char hex[HASH_HEX_LEN];
    sha1_final_hex(&p->sha, hex);
    uint64_t got = p->received;
    char part[320];
    snprintf(part, sizeof part, "%s", p->part);
    close(p->fd);
    p->receiving = false;               /* closed: drop_pending must not close it again */

    if (strcmp(hex, a.hash) != 0) {
        log_line(w->tag, "Job %u: the program that arrived does not match its SHA-1 (%.8s... instead of %.8s...)",
                 id, hex, a.hash);
        unlink(part);
        drop_pending(w, p);
        worker_send_result(w, id, a.attempt, END_START_FAILED, "The program changed while it was being sent");
        return;
    }

    char program[MAX_PATH_LEN];
    memcpy(program, a.command, sizeof program);
    program[sizeof program - 1] = '\0';
    const char *stored = cache_store(part, program, a.hash, got);
    drop_pending(w, p);
    if (!stored) {
        worker_send_result(w, id, a.attempt, END_START_FAILED, "Could not store the program in the cache");
        return;
    }
    log_line(w->tag, "Job %u: received %llu bytes, stored as %s", id, (unsigned long long)got, stored);

    /* The new program may have pushed the folder over its limit: delete the least recently
       used ones (never this one), and tell the scheduler what is left so that it does not
       say "you already have it" about something that is gone. */
    if (cache_evict(a.hash) > 0)
        report_cache(w);
    job_start(w, &a, stored);
}

void binary_chunk(worker_ctx_t *w, const uint8_t *payload, uint32_t len)
{
    binary_chunk_hdr_t h;
    if (len < sizeof h) return;
    memcpy(&h, payload, sizeof h);
    uint32_t id = ntohl(h.job_id);
    struct pending_job *p = find_pending(w, id);
    if (!p) return;                                         /* the job was cancelled meanwhile: ignore the rest */

    const uint8_t *data = payload + sizeof h;
    size_t n = len - sizeof h;

    if (!p->receiving) {                                    /* first chunk: open the half-received file */
        if (unpack64(h.offset) != 0 || cache_part_path(p->a.hash, id, p->part, sizeof p->part) < 0 ||
            (p->fd = open(p->part, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0) {
            log_line(w->tag, "Job %u: cannot receive its program: %s", id, strerror(errno));
            drop_pending(w, p);
            worker_send_result(w, id, p->a.attempt, END_START_FAILED, "Could not receive the program");
            return;
        }
        p->receiving = true;
        sha1_init(&p->sha);
    }
    if (unpack64(h.offset) != p->received) {                /* a gap or a repeat: the stream is not what we expect */
        log_line(w->tag, "Job %u: program chunk out of order", id);
        uint8_t attempt = p->a.attempt;
        drop_pending(w, p);
        worker_send_result(w, id, attempt, END_START_FAILED, "The program arrived out of order");
        return;
    }
    if (n > 0 && write(p->fd, data, n) != (ssize_t)n) {
        log_line(w->tag, "Job %u: cannot write its program: %s", id, strerror(errno));
        uint8_t attempt = p->a.attempt;
        drop_pending(w, p);
        worker_send_result(w, id, attempt, END_START_FAILED, "Could not store the program");
        return;
    }
    sha1_update(&p->sha, data, n);
    p->received += n;

    if (h.last)
        finish(w, p);
}

bool pending_kill(worker_ctx_t *w, uint32_t job_id, uint8_t reason)
{
    struct pending_job *p = find_pending(w, job_id);
    if (!p) return false;
    uint8_t attempt = p->a.attempt;
    log_line(w->tag, "Job %u: stopped before it started (its program had not arrived)", job_id);
    drop_pending(w, p);
    uint8_t why = reason == KILL_PREEMPT ? END_PREEMPTED : reason == KILL_MIGRATE ? END_MIGRATED : END_CANCELLED;
    worker_send_result(w, job_id, attempt, why, "Stopped before it started");
    return true;
}

void pending_clear(worker_ctx_t *w)
{
    while (w->npending > 0)
        drop_pending(w, &w->pending[w->npending - 1]);
}
