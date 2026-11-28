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
