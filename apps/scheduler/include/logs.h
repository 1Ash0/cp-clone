#pragma once
/*
 * `logs <job_id>`: what a job has written so far, from the newest 64 KB the
 * scheduler keeps in memory, sent as LOG_DATA frames and closed with LOG_END.
 */

#include "server.h"

/* client -> scheduler: logs <job_id> */
int handle_logs_req(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                    const uint8_t *payload, time_t now);
