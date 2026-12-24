/*
 * sha1.c - SHA-1 und HMAC-SHA1, wie OpenBridge es fuer die Signatur nutzt.
 * Reine Rechnung, keine externen Bibliotheken.
 */
#include "sha1.h"

#include <string.h>

#define ROL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))

static void sha1_block(sha1_ctx *c, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = c->h[0], b = c->h[1], d = c->h[2], e = c->h[3], f = c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t k, t;
        if (i < 20)      { t = (b & d) | ((~b) & e); k = 0x5a827999u; }
        else if (i < 40) { t = b ^ d ^ e;            k = 0x6ed9eba1u; }
        else if (i < 60) { t = (b & d) | (b & e) | (d & e); k = 0x8f1bbcdcu; }
        else             { t = b ^ d ^ e;            k = 0xca62c1d6u; }
        uint32_t tmp = ROL(a, 5) + t + f + k + w[i];
        f = e; e = d; d = ROL(b, 30); b = a; a = tmp;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += d; c->h[3] += e; c->h[4] += f;
}

void sha1_init(sha1_ctx *c)
{
    c->h[0] = 0x67452301u; c->h[1] = 0xefcdab89u; c->h[2] = 0x98badcfeu;
    c->h[3] = 0x10325476u; c->h[4] = 0xc3d2e1f0u;
    c->len = 0;
    c->fill = 0;
}

void sha1_update(sha1_ctx *c, const void *data, size_t len)
{
    const uint8_t *p = data;
    c->len += len;
    while (len) {
        size_t take = 64 - c->fill;
        if (take > len)
            take = len;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        len -= take;
        if (c->fill == 64) {
            sha1_block(c, c->buf);
            c->fill = 0;
        }
    }
}

void sha1_final(sha1_ctx *c, uint8_t out[20])
{
    uint64_t bits = c->len * 8u;
    uint8_t pad = 0x80;
    sha1_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->fill != 56)
        sha1_update(c, &zero, 1);
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; i++)
        lenbuf[i] = (uint8_t)(bits >> (56 - i * 8));
    sha1_update(c, lenbuf, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

void hmac_sha1(const void *key, size_t key_len, const void *data, size_t data_len,
               uint8_t out[20])
{
    uint8_t k[64], pad[64], tmp[20];
    memset(k, 0, sizeof(k));
    if (key_len > 64) {
        sha1_ctx c;
        sha1_init(&c);
        sha1_update(&c, key, key_len);
        sha1_final(&c, tmp);
        memcpy(k, tmp, 20);
    } else {
        memcpy(k, key, key_len);
    }

    sha1_ctx c;
    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    sha1_init(&c);
    sha1_update(&c, pad, 64);
    sha1_update(&c, data, data_len);
    sha1_final(&c, tmp);

    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    sha1_init(&c);
    sha1_update(&c, pad, 64);
    sha1_update(&c, tmp, 20);
    sha1_final(&c, out);
}
