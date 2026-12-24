#ifndef SHA1_H
#define SHA1_H

#include <stddef.h>
#include <stdint.h>

struct sha1_ctx {
    uint32_t h[5];
    uint64_t len;
    size_t fill;
    uint8_t buf[64];
};
typedef struct sha1_ctx sha1_ctx;

void sha1_init(sha1_ctx *c);
void sha1_update(sha1_ctx *c, const void *data, size_t len);
void sha1_final(sha1_ctx *c, uint8_t out[20]);
void hmac_sha1(const void *key, size_t key_len, const void *data, size_t data_len,
               uint8_t out[20]);

#endif
