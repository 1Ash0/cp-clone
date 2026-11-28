// The output ring buffer: keeps the newest bytes, in order, across wrap-around.

#include "ringbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                \
    do                                          \
    {                                           \
        if (!(c))                               \
        {                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", \
                    __FILE__, __LINE__, #c);    \
            exit(1);                            \
        }                                       \
    } while (0)

/* The whole content as a string. */
static const char *content(const ringbuf_t *r)
{
    static char buf[256];
    size_t n = ring_read(r, buf, sizeof buf - 1);
    buf[n] = '\0';
    return buf;
}

int main(void)
{
    ringbuf_t r;

    ring_init(&r, 10);
    CHECK(r.data == NULL && ring_read(&r, NULL, 0) == 0); /* nothing allocated, nothing to read */
    CHECK(ring_append(&r, "hello", 5) == 0);
    CHECK(strcmp(content(&r), "hello") == 0 && r.dropped == 0);
    puts("ok  small appends are kept in order");

    CHECK(ring_append(&r, " world", 6) == 0); /* 11 bytes into 10: the oldest one goes */
    CHECK(strcmp(content(&r), "ello world") == 0 && r.dropped == 1);
    CHECK(ring_append(&r, "!!!", 3) == 0);    /* wraps around the end of the buffer */
    CHECK(strcmp(content(&r), "o world!!!") == 0 && r.dropped == 4);
    puts("ok  the oldest bytes make room, across wrap-around");

    CHECK(ring_append(&r, "0123456789ABCDEF", 16) == 0); /* bigger than the whole buffer */
    CHECK(strcmp(content(&r), "6789ABCDEF") == 0);
    CHECK(r.dropped == 4 + 10 + 6);                       /* the old content and the input's head */
    puts("ok  an input bigger than the buffer keeps only its tail");

    char small[4];
    CHECK(ring_read(&r, small, sizeof small) == 4 && memcmp(small, "6789", 4) == 0);
    puts("ok  a short read gets the oldest bytes");

    ring_clear(&r);
    CHECK(r.len == 0 && r.data == NULL && r.dropped == 0 && r.cap == 10);
    CHECK(ring_append(&r, "again", 5) == 0 && strcmp(content(&r), "again") == 0);
    puts("ok  clear starts over");

    /* a long stream in odd-sized pieces: the buffer always holds exactly the last cap bytes */
    ring_free(&r);
    ring_init(&r, 64);
    char all[2000];
    size_t total = 0;
    for (size_t piece = 1; total + piece < sizeof all; piece = piece % 37 + 5)
    {
        for (size_t i = 0; i < piece; i++)
            all[total + i] = (char)('a' + (total + i) % 26);
        CHECK(ring_append(&r, all + total, piece) == 0);
        total += piece;
        char got[64];
        size_t want = total < 64 ? total : 64;
        CHECK(ring_read(&r, got, sizeof got) == want);
        CHECK(memcmp(got, all + total - want, want) == 0);
    }
    puts("ok  a long stream in odd pieces always leaves exactly the newest bytes");
    ring_free(&r);
    return 0;
}
