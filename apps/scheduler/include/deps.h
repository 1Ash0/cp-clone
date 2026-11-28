#pragma once
/*
 * Job dependencies. A job submitted with -depends-on starts WAITING; the pass
 * ignores it. Once every dependency is COMPLETED it becomes QUEUED. If any
 * dependency ends FAILED, FAILED_PERMANENT or CANCELLED, the waiting job is
 * CANCELLED too, and so are the jobs waiting on it, down the chain.
 */

#include "server.h"

/* Turn the dependency flags of a SUBMIT into the ids to wait for. Job ids must exist;
 * g<id> becomes the ids that are in that group right now (jobs joining later do not
 * count). Duplicates are dropped. On success *ids is a malloc'd array (the caller hands
 * it to the job) and ERR_OK is returned. Otherwise ERR_NO_SUCH_JOB or ERR_NO_SUCH_GROUP,
 * with the offending id in *bad. */
err_code_t deps_expand(const sched_t *s, const submit_t *rq, uint32_t **ids, uint32_t *count,
                       uint32_t *bad);

/* The dependencies of `j` that are not COMPLETED yet: how many, and (up to `max` of)
 * their ids in `out`. */
size_t deps_pending(const sched_t *s, const job_t *j, uint32_t *out, size_t max);

/* A job just reached a final state (COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT):
 * wake the WAITING jobs that depended on it, or cancel them if it did not complete.
 * A job cancelled this way is final too, so what waited on it is handled in turn:
 * a failure cascades down the whole chain. */
void deps_job_ended(sched_t *s, const job_t *ended, time_t now);

/* Decide the fate of a WAITING job from the state of its dependencies: all COMPLETED
 * means QUEUED, one failed or cancelled means CANCELLED, otherwise it keeps waiting. */
void deps_settle(sched_t *s, job_t *j, time_t now);
