#include "sha1.h"

#include <stdio.h>
#include <string.h>

static uint32_t rol(uint32_t v, int bits)
{
    return (v << bits) | (v >> (32 - bits));
}

/* Mix one 64-byte block into the state (the SHA-1 compression function). */
static void process_block(sha1_t *c, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; i++)
    {
        uint32_t f, k;
        if (i < 20)      { f = (b & cc) | (~b & d);          k = 0x5A827999; }
        else if (i < 40) { f = b ^ cc ^ d;                   k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
        else             { f = b ^ cc ^ d;                   k = 0xCA62C1D6; }
        uint32_t tmp = rol(a, 5) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = rol(b, 30);
        b = a;
        a = tmp;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

void sha1_init(sha1_t *c)
{
    c->h[0] = 0x67452301;
    c->h[1] = 0xEFCDAB89;
    c->h[2] = 0x98BADCFE;
    c->h[3] = 0x10325476;
    c->h[4] = 0xC3D2E1F0;
    c->length = 0;
    c->used = 0;
}

void sha1_update(sha1_t *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    c->length += n;
    while (n > 0)
    {
        size_t take = 64 - c->used < n ? 64 - c->used : n;
        memcpy(c->block + c->used, p, take);
        c->used += take;
        p += take;
        n -= take;
        if (c->used == 64)
        {
            process_block(c, c->block);
            c->used = 0;
        }
    }
}

void sha1_final_hex(sha1_t *c, char hex[HASH_HEX_LEN])
{
    uint64_t bits = c->length * 8;

    /* Padding: a 1 bit, zeros up to 8 bytes short of a block end, then the length in bits. */
    uint8_t pad = 0x80;
    sha1_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->used != 56)
        sha1_update(c, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++)
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_update(c, len, 8);

    for (int i = 0; i < 5; i++)
        snprintf(hex + 8 * i, 9, "%08x", c->h[i]);
}

int sha1_file(const char *path, char hex[HASH_HEX_LEN], uint64_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    sha1_t c;
    sha1_init(&c);
    uint8_t buf[64 * 1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        sha1_update(&c, buf, n);
    int failed = ferror(f);
    fclose(f);
    if (failed)
        return -1;
    *size = c.length;
    sha1_final_hex(&c, hex);
    return 0;
}
