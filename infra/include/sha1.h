#pragma once
/*
 * SHA-1, to tell programs apart by what is in them rather than by their name. (It is
 * not used for security here: two different programs must not be confused by accident.)
 * Written out in full so nothing beyond libc is needed on Linux or macOS.
 */

#include <stddef.h>
#include <stdint.h>

#include "protocol_defs.h"

typedef struct
{
    uint32_t h[5];
    uint64_t length; /* bytes fed in so far */
    uint8_t block[64];
    size_t used; /* bytes waiting in block */
} sha1_t;

void sha1_init(sha1_t *c);
void sha1_update(sha1_t *c, const void *data, size_t n);

/* Finish and write the 40 hex digits plus a NUL into hex (HASH_HEX_LEN bytes). */
void sha1_final_hex(sha1_t *c, char hex[HASH_HEX_LEN]);

/* The hash of a whole file, streamed. Returns the size in *size. 0 ok, -1 if it cannot be read. */
int sha1_file(const char *path, char hex[HASH_HEX_LEN], uint64_t *size);
