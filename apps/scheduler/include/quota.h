#pragma once
/*
 * Fair-share user quotas. A user whose RUNNING jobs hold more than QUOTA_PERCENT
 * (50%) of the cluster's cores is "over quota". While a different user, who is not
 * over quota, has a job QUEUED, the over-quota user's jobs are skipped in the pass,
 * whatever their priority. Exactly 50% is not over quota. If nobody else is
 * waiting, nothing changes.
 */

#include "server.h"

/* Total cores of every worker that is not DEAD (SUSPECTED and DRAINING ones count). */
uint32_t quota_cluster_cores(const sched_t *s);

/* Cores held by this user's RUNNING jobs. */
uint32_t quota_user_cores(const sched_t *s, const char *user);

/* Does the user hold more than 50% of the cluster's cores? */
bool quota_user_over(const sched_t *s, const char *user);

/* In the pass, before looking for a worker for `j`: must it be skipped for fairness?
 * True if its owner is over quota and a different user who is not over quota has a job
 * QUEUED in `order` (the pass's queue, `n` jobs). *favored is that other user's first
 * such job: the one looked at instead. */
bool quota_skips(const sched_t *s, const job_t *j, job_t *const *order, size_t n,
                 const job_t **favored);

/* Bracket a pass with these, and report every skip with quota_note_skip(): it logs
 *   Skipping Job 9 (user mdot, quota exceeded) in favor of Job 11 (user kaush)
 * once for as long as the same pair keeps being skipped, not on every pass. */
void quota_pass_begin(sched_t *s);
void quota_note_skip(sched_t *s, const job_t *skipped, const job_t *favored);
