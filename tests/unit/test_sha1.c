// SHA-1 against the published test vectors, and against pieces fed in odd sizes.

#include "sha1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static void hash_of(const char *text, char hex[HASH_HEX_LEN])
{
    sha1_t c;
    sha1_init(&c);
    sha1_update(&c, text, strlen(text));
    sha1_final_hex(&c, hex);
}

int main(void)
{
    char hex[HASH_HEX_LEN];

    hash_of("", hex);
    CHECK(strcmp(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709") == 0);
    hash_of("abc", hex);
    CHECK(strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);
    hash_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", hex); /* 56 bytes: padding spills into a 2nd block */
    CHECK(strcmp(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1") == 0);
    hash_of("The quick brown fox jumps over the lazy dog", hex);
    CHECK(strcmp(hex, "2fd4e1c67a2d28fced849ee1bb76e7391b93eb12") == 0);
    puts("ok  sha1: the published test vectors");

    /* a million 'a', in awkward pieces: must equal the known digest */
    sha1_t c;
    sha1_init(&c);
    char chunk[1000];
    memset(chunk, 'a', sizeof chunk);
    size_t sent = 0, sizes[] = {1, 63, 64, 65, 1000, 7};
    for (size_t i = 0; sent < 1000000; i++)
    {
        size_t n = sizes[i % 6];
        if (n > sizeof chunk) n = sizeof chunk;
        if (sent + n > 1000000) n = 1000000 - sent;
        sha1_update(&c, chunk, n);
        sent += n;
    }
    sha1_final_hex(&c, hex);
    CHECK(strcmp(hex, "34aa973cd4c4daa4f61eeb2bdbad27316534016f") == 0);
    puts("ok  sha1: a million bytes fed in odd pieces");

    /* a file: same answer as the in-memory one, size reported, missing file refused */
    char path[] = "/tmp/sha1test_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && write(fd, "abc", 3) == 3);
    close(fd);
    uint64_t size = 0;
    CHECK(sha1_file(path, hex, &size) == 0 && size == 3);
    CHECK(strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);
    unlink(path);
    CHECK(sha1_file("/nonexistent/file", hex, &size) == -1);
    puts("ok  sha1_file: streams a file, reports its size, refuses a missing one");
    return 0;
}
