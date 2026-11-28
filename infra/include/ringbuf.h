#pragma once
/*
 * A byte buffer that keeps only the newest `cap` bytes. The scheduler keeps the
 * tail of every job's output in one of these, so `logs` still has something to
 * show after the job has printed. Memory is only taken when the first byte arrives.
 */

#include <stddef.h>
#include <stdint.h>

typedef struct
{
    uint8_t *data; /* NULL until something is appended */
    size_t cap;    /* how many bytes it may hold */
    size_t start;  /* index of the oldest byte */
    size_t len;    /* bytes held, at most cap */
    uint64_t dropped; /* bytes pushed out because the buffer was full */
} ringbuf_t;

void ring_init(ringbuf_t *r, size_t cap);
void ring_free(ringbuf_t *r);

/* Forget everything and release the memory (a new attempt starts a new log). */
void ring_clear(ringbuf_t *r);

/* Add bytes at the end; the oldest bytes make room if needed. 0, or -1 if out of memory. */
int ring_append(ringbuf_t *r, const void *bytes, size_t n);

/* Copy up to `cap` of the oldest-first content into `out`. Returns the bytes copied. */
size_t ring_read(const ringbuf_t *r, void *out, size_t cap);
