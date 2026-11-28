#include "checkpoints.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#include "jobs.h"
#include "log.h"

int handle_checkpoint_data(sched_t *s, conn_t *c, const msg_hdr_t *hdr,
                           const uint8_t *payload, time_t now)
{
    checkpoint_hdr_t ch;
    if (c->role != ROLE_WORKER || hdr->length < sizeof ch)
    {
        log_line(SCHED_LOG_TAG, "%s: bad CHECKPOINT_DATA, closing", c->peer_str);
        return -1;
    }
    memcpy(&ch, payload, sizeof ch);
    size_t size = hdr->length - sizeof ch;
    if (size > MAX_CHECKPOINT_BYTES)
    {
        log_line(SCHED_LOG_TAG, "%s: oversized checkpoint, closing", c->peer_str);
        return -1;
    }

    /* From the worker that runs the job, while it runs it (a checkpoint saved just before the
     * process ended arrives before the job's result, so it still counts). */
    job_t *j = sched_find_job(s, ntohl(ch.job_id));
    if (!j || j->state != JOB_RUNNING || j->worker_id != c->worker_id)
        return 0;

    uint32_t number = ntohl(ch.number);
    if (j->ckpt && number <= j->ckpt_number)
        return 0; /* not newer than what we have */

    uint8_t *copy = size ? malloc(size) : NULL;
    if (size && !copy)
    {
        log_line(SCHED_LOG_TAG, "Out of memory keeping Job %u's checkpoint", j->id);
        return 0;
    }
    if (size)
        memcpy(copy, payload + sizeof ch, size);
    free(j->ckpt);
    j->ckpt = copy ? copy : (uint8_t *)malloc(1); /* an empty checkpoint is still a checkpoint */
    j->ckpt_size = (uint32_t)size;
    j->ckpt_number = number;
    j->ckpt_at = now;
    return 0;
}

uint32_t checkpoint_age(const job_t *j, time_t now)
{
    return j->ckpt && now > j->ckpt_at ? (uint32_t)(now - j->ckpt_at) : 0;
}
