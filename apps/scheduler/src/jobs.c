#include "jobs.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "checkpoints.h"
#include "migrate.h"
#include "cron.h"
#include "deps.h"
#include "log.h"
#include "logs.h"
#include "sha1.h"

/* ---------- job table ---------- */

job_t *sched_find_job(sched_t *s, uint32_t id)
{
    for (size_t i = 0; i < s->njobs; i++)
        if (s->jobs[i]->id == id)
            return s->jobs[i];
    return NULL;
}

/* Jobs that still wait for a worker count against QUEUE_CAPACITY. */
size_t sched_queue_depth(const sched_t *s)
{
    size_t n = 0;
    for (size_t i = 0; i < s->njobs; i++)
        if (s->jobs[i]->state == JOB_QUEUED || s->jobs[i]->state == JOB_WAITING)
            n++;
    return n;
}

static job_t *add_job(sched_t *s, time_t now, job_state_t initial)
{
    if (s->njobs == s->cjobs)
    {
        size_t ncap = s->cjobs ? s->cjobs * 2 : 32;
        job_t **nj = realloc(s->jobs, ncap * sizeof *nj);
        if (!nj)
            return NULL;
        s->jobs = nj;
        s->cjobs = ncap;
    }
    job_t *j = malloc(sizeof *j);
    if (!j)
        return NULL;
    job_init(j, s->next_job_id++, initial, now);
    s->jobs[s->njobs++] = j;
    return j;
}

/* If the command is a path to a file the scheduler can read, remember what is in it (its
 * SHA-1), so the program can be sent to a worker once and recognised afterwards. A bare
 * command name such as `ls` is found in PATH on the worker: nothing to send. A path that
 * cannot be read here also just runs by path. */
static void attach_program(job_t *j)
{
    j->has_file = false;
    if (!strchr(j->command, '/'))
        return;

    if (sha1_file(j->command, j->hash, &j->file_size) < 0)
    {
        log_line(SCHED_LOG_TAG, "Job %u: cannot read '%s' here, it will run by path on the worker",
                 j->id, j->command);
        return;
    }
    j->has_file = true;
    log_line(SCHED_LOG_TAG, "Job %u: '%s' is %llu bytes, sha1 %.8s...", j->id, j->command,
             (unsigned long long)j->file_size, j->hash);
}

job_t *jobs_create(sched_t *s, const job_spec_t *spec, job_state_t initial, time_t now)
{
    job_t *j = add_job(s, now, initial);
    if (!j)
        return NULL;
    memcpy(j->owner, spec->owner, sizeof j->owner);
    memcpy(j->command, spec->command, sizeof j->command);
    j->cores = spec->cores;
    j->ram_mb = spec->ram_mb;
    j->time_sec = spec->time_sec;
    j->gpu = spec->gpu;
    j->prio = spec->prio;
    j->preemptible = spec->preemptible;
    j->group_id = spec->group_id;
    attach_program(j);
    return j;
}

/* ---------- SUBMIT ---------- */

static void reply_submit(const sched_t *s, conn_t *c, uint32_t req_id, err_code_t err,
                         const job_t *j, const char *text)
{
    submit_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = err;
    if (j)
    {
        r.id = htonl(j->id);
        r.state = j->state;
        if (j->state == JOB_WAITING)
        {
            uint32_t pending[MAX_DEPS];
            size_t total = deps_pending(s, j, pending, MAX_DEPS);
            r.waiting_total = htonl((uint32_t)total);
            r.n_waiting_on = (uint8_t)(total < MAX_DEPS ? total : MAX_DEPS);
            for (unsigned i = 0; i < r.n_waiting_on; i++)
                r.waiting_on[i] = htonl(pending[i]);
        }
    }
    snprintf(r.message, sizeof r.message, "%s", text);
    conn_send(c, MSG_SUBMIT_RESP, req_id, &r, sizeof r);
}

/* `submit ... -every N`: register a template and answer with its id (not a job id). The
 * first copy is queued at once: the template is due the moment it exists. */
static int register_cron(sched_t *s, conn_t *c, uint32_t req_id, const job_spec_t *spec,
                         uint32_t every, time_t now)
{
    uint32_t id = cron_register(s, spec, every, now);
    if (!id)
    {
        reply_submit(s, c, req_id, ERR_INTERNAL, NULL, "Out of memory");
        return 0;
    }

    submit_resp_t r;
    memset(&r, 0, sizeof r);
    r.err = ERR_OK;
    r.id = htonl(id);
    r.is_cron = 1;
    snprintf(r.message, sizeof r.message, "Recurring job registered");
    int rc = conn_send(c, MSG_SUBMIT_RESP, req_id, &r, sizeof r);

    cron_tick(s, now); /* the first run, right away */
    sched_pass(s, now);
    return rc;
}

int handle_submit(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now)
{
    if (c->role != ROLE_CLIENT || hdr->length != sizeof(submit_t))
    {
        log_line(SCHED_LOG_TAG, "%s: bad SUBMIT, closing", c->peer_str);
        return -1;
    }
    submit_t rq;
    memcpy(&rq, payload, sizeof rq);
    rq.binary[sizeof rq.binary - 1] = '\0';

    uint32_t cores = ntohl(rq.cores), ram = ntohl(rq.ram_mb);
    uint32_t secs = ntohl(rq.time_sec), gpu = ntohl(rq.gpu);

    if (!rq.binary[0] || !cores || !ram || !secs || rq.prio < 1 || rq.prio > 3 ||
        rq.n_deps > MAX_DEPS || rq.n_dep_groups > MAX_DEPS)
    {
        reply_submit(s, c, hdr->req_id, ERR_BAD_ARGS, NULL, "Invalid job parameters");
        return 0;
    }
    if (rq.every_sec && (rq.n_deps || rq.n_dep_groups))
    {
        reply_submit(s, c, hdr->req_id, ERR_CRON_WITH_DEPS, NULL,
                     "A recurring job cannot have dependencies (-every with -depends-on).");
        return 0;
    }

    /* What was asked for, whether it becomes a job now or a template that makes jobs. */
    job_spec_t spec;
    memset(&spec, 0, sizeof spec);
    snprintf(spec.owner, sizeof spec.owner, "%s", c->username);
    snprintf(spec.command, sizeof spec.command, "%s", rq.binary);
    spec.cores = cores;
    spec.ram_mb = ram;
    spec.time_sec = secs;
    spec.gpu = gpu;
    spec.prio = rq.prio;
    spec.preemptible = rq.preemptible;
    spec.group_id = ntohl(rq.group_id);

    if (rq.every_sec)
        return register_cron(s, c, hdr->req_id, &spec, ntohl(rq.every_sec), now);

    if (sched_queue_depth(s) >= QUEUE_CAPACITY)
    {
        reply_submit(s, c, hdr->req_id, ERR_QUEUE_FULL, NULL, "Job queue is full");
        return 0;
    }

    /* What the job waits for: must exist at this moment. */
    uint32_t *deps = NULL, n_deps = 0, bad = 0;
    err_code_t dep_err = deps_expand(s, &rq, &deps, &n_deps, &bad);
    if (dep_err != ERR_OK)
    {
        char why[MAX_TEXT];
        snprintf(why, sizeof why, dep_err == ERR_NO_SUCH_JOB ? "Job %u does not exist." :
                 dep_err == ERR_NO_SUCH_GROUP ? "Group %u does not exist." : "Could not resolve the dependencies (%u).", bad);
        reply_submit(s, c, hdr->req_id, dep_err, NULL, why);
        return 0;
    }

    job_t *j = jobs_create(s, &spec, n_deps ? JOB_WAITING : JOB_QUEUED, now);
    if (!j)
    {
        free(deps);
        reply_submit(s, c, hdr->req_id, ERR_INTERNAL, NULL, "Out of memory");
        return 0;
    }
    j->deps = deps;
    j->n_deps = n_deps;

    log_line(SCHED_LOG_TAG, "Job %u SUBMITTED by %s: '%s' (cores %u, RAM %uMB, %us, prio %u)",
             j->id, j->owner, j->command, cores, ram, secs, j->prio);
    if (j->n_deps)
        log_line(SCHED_LOG_TAG, "Job %u depends on %u job(s)", j->id, j->n_deps);
    deps_settle(s, j, now); /* the dependencies may already be done (or have already failed) */
    reply_submit(s, c, hdr->req_id, ERR_OK, j, "Submitted");
    sched_pass(s, now); /* a new job is a reason to schedule: don't wait for the tick */
    return 0;
}

/* ---------- STATUS ---------- */

/* Anyone may look at any job. */
int handle_status(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                  const uint8_t *payload, time_t now)
{
    (void)now;
    status_req_t rq;
    if (c->role != ROLE_CLIENT || hdr->length != sizeof rq)
    {
        log_line(SCHED_LOG_TAG, "%s: bad STATUS_REQ, closing", c->peer_str);
        return -1;
    }
    memcpy(&rq, payload, sizeof rq);

    status_resp_t r;
    memset(&r, 0, sizeof r);
    r.job_id = rq.job_id; /* still in network order */

    const job_t *j = sched_find_job(s, ntohl(rq.job_id));
    if (!j)
        r.err = ERR_NO_SUCH_JOB;
    else
    {
        r.state = j->state;
        snprintf(r.user, sizeof r.user, "%s", j->owner);
        r.worker_id = htonl(j->worker_id);
        r.attempt = j->attempt;
        r.ram_limit_mb = htonl(j->ram_mb);
        r.ram_used_mb = htonl(j->ram_used_mb); /* live while running, the peak once finished */
        r.page_faults = pack64(j->page_faults);
        r.cpu_time_ms = pack64(j->cpu_time_ms);
        r.finished = job_state_is_final(j->state);
        if (j->ckpt)
        {
            r.ckpt_number = htonl(j->ckpt_number);
            r.ckpt_size = htonl(j->ckpt_size);
            r.ckpt_age_sec = htonl(checkpoint_age(j, time(NULL)));
        }
        snprintf(r.reason, sizeof r.reason, "%s", j->reason);
        if (j->state == JOB_WAITING)
        {
            uint32_t pending[MAX_DEPS];
            size_t total = deps_pending(s, j, pending, MAX_DEPS);
            r.waiting_total = htonl((uint32_t)total);
            r.n_waiting_on = (uint8_t)(total < MAX_DEPS ? total : MAX_DEPS);
            for (unsigned i = 0; i < r.n_waiting_on; i++)
                r.waiting_on[i] = htonl(pending[i]);
        }
    }
    return conn_send(c, MSG_STATUS_RESP, hdr->req_id, &r, sizeof r);
}

/* ---------- a job ends ---------- */

void sched_job_finished(sched_t *s, const job_t *j, time_t now)
{
    logs_job_finished(s, j);
    deps_job_ended(s, j, now);
}

/* ---------- events ---------- */

void sched_event(sched_t *s, const job_t *j, event_kind_t kind,
                 const char *fmt, ...)
{
    event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind;
    ev.job_id = htonl(j->id);
    ev.worker_id = htonl(j->worker_id);
    ev.attempt = j->attempt;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.text, sizeof ev.text, fmt, ap);
    va_end(ap);

    for (size_t i = 0; i < s->nconns; i++)
    {
        conn_t *c = s->conns[i];
        if (c->role == ROLE_CLIENT && strcmp(c->username, j->owner) == 0)
            conn_send(c, MSG_EVENT, 0, &ev, sizeof ev);
    }
}

/* ---------- worker reports ---------- */

/* A report only counts if the job is running, on this worker, in this attempt.
 * Anything else is a late message from an old run: ignore it. */
static job_t *running_job_of(sched_t *s, conn_t *c, uint32_t id, uint8_t attempt)
{
    job_t *j = sched_find_job(s, id);
    if (!j || j->state != JOB_RUNNING || j->worker_id != c->worker_id || j->attempt != attempt)
        return NULL;
    return j;
}

void sched_release_resources(worker_t *w, const job_t *j)
{
    w->cores_free += j->cores;
    w->ram_free_mb += j->ram_mb;
    w->gpu_free += j->gpu;
    if (w->running_jobs)
        w->running_jobs--;
}

int handle_job_started(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                       const uint8_t *payload, time_t now)
{
    (void)now;
    job_started_t m;
    if (c->role != ROLE_WORKER || hdr->length != sizeof m)
    {
        log_line(SCHED_LOG_TAG, "%s: bad JOB_STARTED, closing", c->peer_str);
        return -1;
    }
    memcpy(&m, payload, sizeof m);

    job_t *j = running_job_of(s, c, ntohl(m.job_id), m.attempt);
    if (!j)
    {
        log_line(SCHED_LOG_TAG, "Worker %u: stale JOB_STARTED ignored", c->worker_id);
        return 0;
    }
    j->started = true;
    log_line(SCHED_LOG_TAG, "Job %u running on worker %u (pid %u)",
             j->id, j->worker_id, ntohl(m.pid));
    if (j->charged > 1) /* a retry says so (the attempts used, not the runs: a preemption or a migration is no attempt) */
        sched_event(s, j, EV_JOB_RUNNING, "[Event] Job %u (attempt %u) RUNNING on Worker %u.",
                    j->id, j->charged, j->worker_id);
    else
        sched_event(s, j, EV_JOB_RUNNING, "[Event] Job %u RUNNING on Worker %u.",
                    j->id, j->worker_id);
    return 0;
}

/* A piece of a job's output from its worker. It goes into the job's ring buffer, so
 * `logs` can show it later. Output of an older attempt, or from a worker that does
 * not have the job, is ignored. */
int handle_job_output(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                      const uint8_t *payload, time_t now)
{
    (void)now;
    output_hdr_t oh;
    if (c->role != ROLE_WORKER || hdr->length < sizeof oh)
        return -1;
    memcpy(&oh, payload, sizeof oh);

    job_t *j = sched_find_job(s, ntohl(oh.job_id));
    if (!j || j->worker_id != c->worker_id || j->attempt != oh.attempt)
        return 0;

    const uint8_t *bytes = payload + sizeof oh;
    size_t n = hdr->length - sizeof oh;
    if (ring_append(&j->log, bytes, n) < 0)
        log_line(SCHED_LOG_TAG, "Out of memory keeping Job %u's output", j->id);
    logs_forward(s, j, bytes, n);
    return 0;
}

/* The worker's final totals for a job that is over: exact, so they replace the live ones. */
static void record_final_figures(job_t *j, const job_result_t *m)
{
    j->peak_ram_mb = ntohl(m->peak_ram_mb);
    j->ram_used_mb = j->peak_ram_mb;
    j->page_faults = unpack64(m->page_faults);
    j->cpu_time_ms = unpack64(m->cpu_time_ms);
}

int handle_job_result(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                      const uint8_t *payload, time_t now)
{
    job_result_t m;
    if (c->role != ROLE_WORKER || hdr->length != sizeof m)
    {
        log_line(SCHED_LOG_TAG, "%s: bad JOB_RESULT, closing", c->peer_str);
        return -1;
    }
    memcpy(&m, payload, sizeof m);
    m.diagnosis[sizeof m.diagnosis - 1] = '\0';

    if (m.outcome != JOB_COMPLETED && m.outcome != JOB_FAILED)
    {
        log_line(SCHED_LOG_TAG, "%s: JOB_RESULT with a bad outcome, closing", c->peer_str);
        return -1;
    }
    /* The last word of a job we cancelled: its resources were returned when the
     * cancel was sent, so there is nothing left to do. */
    job_t *gone = sched_find_job(s, ntohl(m.job_id));
    if (gone && gone->state == JOB_CANCELLED && gone->worker_id == c->worker_id)
    {
        log_line(SCHED_LOG_TAG, "Worker %u confirmed Job %u is stopped", c->worker_id, gone->id);
        record_final_figures(gone, &m); /* what it used before it was stopped */
        return 0;
    }
    job_t *j = running_job_of(s, c, ntohl(m.job_id), m.attempt);
    if (!j && m.reason == END_PREEMPTED)
    {
        /* The run we preempted reports that it is dead. The job is already back in the
         * queue (or running again): nothing to change. */
        log_line(SCHED_LOG_TAG, "Worker %u confirmed Job %u was preempted", c->worker_id, ntohl(m.job_id));
        return 0;
    }
    if (!j)
    {
        log_line(SCHED_LOG_TAG, "Worker %u: stale JOB_RESULT ignored", c->worker_id);
        return 0;
    }

    worker_t *w = sched_find_worker(s, c->worker_id);
    if (w)
        sched_release_resources(w, j);

    if (m.reason == END_MIGRATED && j->migrating)
    {
        /* The job we asked to move has stopped (its last checkpoint came just before this). */
        migrate_stopped(s, j, w, now);
        sched_pass(s, now); /* it can start on another worker now */
        return 0;
    }

    bool ok = m.outcome == JOB_COMPLETED;
    record_final_figures(j, &m);
    job_set_state(j, ok ? JOB_COMPLETED : JOB_FAILED, now);
    if (!ok)
    {
        snprintf(j->reason, sizeof j->reason, "%s", m.diagnosis);
        log_line("ERROR", "Job %u Failed. Diagnosis: %s.", j->id, j->reason);
    }
    if (ok)
        sched_event(s, j, EV_JOB_COMPLETED, "[Event] Job %u COMPLETED successfully.", j->id);
    else
        sched_event(s, j, EV_JOB_FAILED, "[Event] Job %u FAILED. Reason: %s.", j->id, j->reason);
    sched_job_finished(s, j, now); /* after the event; the worker sent all the output before its report */
    sched_pass(s, now); /* the job's resources are free again */
    return 0;
}
