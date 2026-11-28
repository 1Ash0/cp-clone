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
    bool want_binary;   /* still waiting for the program */
    bool want_ckpt;     /* still waiting for the checkpoint it resumes from */
    char program[320];  /* where the program is, once it is here ("" for a PATH command) */
    uint8_t *ckpt;      /* the checkpoint that arrived */
    uint32_t ckpt_size, ckpt_number;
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
    free(p->ckpt);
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

/* Start the job if it has everything it was waiting for (its program, its checkpoint). */
static void start_if_ready(worker_ctx_t *w, struct pending_job *p)
{
    if (p->want_binary || p->want_ckpt)
        return;
    assign_job_t a = p->a;
    char program[sizeof p->program];
    memcpy(program, p->program, sizeof program);
    ckpt_in_t resume = { .data = p->ckpt, .size = p->ckpt_size, .number = p->ckpt_number };
    job_start(w, &a, program[0] ? program : NULL, p->ckpt ? &resume : NULL);
    drop_pending(w, p);                                     /* job_start forked: the child has its own copy of the bytes */
}

void job_assigned(worker_ctx_t *w, const assign_job_t *a)
{
    uint32_t id = ntohl(a->job_id);
    bool resuming = a->has_checkpoint != 0;                 /* CHECKPOINT_PUSH is right behind this message */

    struct pending_job *p = add_pending(w, a);              /* a job waits here only if it has to */
    if (!p) {
        worker_send_result(w, id, a->attempt, END_START_FAILED, "Out of memory");
        return;
    }
    p->want_ckpt = resuming;

    if (a->binary_mode == BIN_PATH_COMMAND) {               /* ls, python3...: found in PATH */
        start_if_ready(w, p);
        return;
    }

    if (a->binary_mode == BIN_CACHED) {                     /* the scheduler thinks we have it */
        const char *cached = cache_find(a->hash);
        if (cached) {
            log_line(w->tag, "Job %u: program %.8s... is in the cache", id, a->hash);
            snprintf(p->program, sizeof p->program, "%s", cached);
            start_if_ready(w, p);
            return;
        }
        /* It is not here after all (deleted, evicted): ask for the file. This is not a failed
           attempt: the job has not started. */
        log_line(w->tag, "Job %u: program %.8s... is not in the cache, asking for it", id, a->hash);
        p->want_binary = true;
        need_binary_t need = { .job_id = a->job_id };
        memcpy(need.hash, a->hash, sizeof need.hash);
        send_msg(w->fd, MSG_NEED_BINARY, 0, &need, sizeof need);
        return;
    }

    p->want_binary = true;                                  /* BIN_FILE_FOLLOWS: the chunks come next */
}

/* CHECKPOINT_PUSH: what the job saved last time. It starts from it. */
void checkpoint_pushed(worker_ctx_t *w, const uint8_t *payload, uint32_t len)
{
    checkpoint_hdr_t h;
    if (len < sizeof h) return;
    memcpy(&h, payload, sizeof h);
    uint32_t id = ntohl(h.job_id), size = len - (uint32_t)sizeof h;
    struct pending_job *p = find_pending(w, id);
    if (!p || !p->want_ckpt || size > MAX_CHECKPOINT_BYTES) return;

    p->ckpt = malloc(size ? size : 1);                      /* an empty checkpoint is still one */
    if (!p->ckpt) {
        uint8_t attempt = p->a.attempt;
        drop_pending(w, p);
        worker_send_result(w, id, attempt, END_START_FAILED, "Out of memory");
        return;
    }
    memcpy(p->ckpt, payload + sizeof h, size);
    p->ckpt_size = size;
    p->ckpt_number = ntohl(h.number);
    p->want_ckpt = false;
    log_line(w->tag, "Job %u: received its checkpoint #%u (%u bytes)", id, p->ckpt_number, size);
    start_if_ready(w, p);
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
    if (!stored) {
        drop_pending(w, p);
        worker_send_result(w, id, a.attempt, END_START_FAILED, "Could not store the program in the cache");
        return;
    }
    snprintf(p->program, sizeof p->program, "%s", stored);
    p->want_binary = false;
    log_line(w->tag, "Job %u: received %llu bytes, stored as %s", id, (unsigned long long)got, stored);

    /* The new program may have pushed the folder over its limit: delete the least recently
       used ones (never this one), and tell the scheduler what is left so that it does not
       say "you already have it" about something that is gone. */
    if (cache_evict(a.hash) > 0)
        report_cache(w);
    start_if_ready(w, p);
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
