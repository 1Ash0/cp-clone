#include "ringbuf.h"

#include <stdlib.h>
#include <string.h>

void ring_init(ringbuf_t *r, size_t cap)
{
    memset(r, 0, sizeof *r);
    r->cap = cap;
}

void ring_free(ringbuf_t *r)
{
    free(r->data);
    r->data = NULL;
    r->start = r->len = 0;
    r->dropped = 0;
}

void ring_clear(ringbuf_t *r)
{
    ring_free(r);
}

int ring_append(ringbuf_t *r, const void *bytes, size_t n)
{
    if (n == 0 || r->cap == 0)
        return 0;
    if (!r->data && !(r->data = malloc(r->cap)))
        return -1;

    const uint8_t *src = bytes;
    if (n >= r->cap)
    {
        /* More than fits: only the last cap bytes of the input survive. */
        r->dropped += r->len + (n - r->cap);
        memcpy(r->data, src + (n - r->cap), r->cap);
        r->start = 0;
        r->len = r->cap;
        return 0;
    }

    if (r->len + n > r->cap)
    {
        size_t drop = r->len + n - r->cap; /* push out the oldest bytes */
        r->start = (r->start + drop) % r->cap;
        r->len -= drop;
        r->dropped += drop;
    }

    size_t end = (r->start + r->len) % r->cap; /* where the new bytes go, maybe in two pieces */
    size_t first = r->cap - end < n ? r->cap - end : n;
    memcpy(r->data + end, src, first);
    memcpy(r->data, src + first, n - first);
    r->len += n;
    return 0;
}

size_t ring_read(const ringbuf_t *r, void *out, size_t cap)
{
    size_t n = r->len < cap ? r->len : cap;
    size_t first = r->cap - r->start < n ? r->cap - r->start : n;
    if (n == 0)
        return 0;
    memcpy(out, r->data + r->start, first);
    memcpy((uint8_t *)out + first, r->data, n - first);
    return n;
}
