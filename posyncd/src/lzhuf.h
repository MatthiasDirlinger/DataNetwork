#ifndef LZHUF_H
#define LZHUF_H
#include <stddef.h>
#include <stdint.h>

/* Komprimiert mit LZHUF (FBB B2).  use_crc=1 setzt die CRC16 (B2-Format)
 * vor die Groesse, wie es Winlink bei komprimierten Nachrichten tut. */
int lzhuf_compress(const uint8_t *in, size_t inlen, int use_crc,
                   uint8_t **out, size_t *outlen);
int lzhuf_decompress(const uint8_t *in, size_t inlen, int use_crc,
                     uint8_t **out, size_t *outlen);
#endif
