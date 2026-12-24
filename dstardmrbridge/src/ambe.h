#ifndef AMBE_H
#define AMBE_H

#include <stdint.h>

void ambe_init(void);
void ambe_encode_49to72(const uint8_t *net49, uint8_t *out72);
void ambe_encode_fmt(const uint8_t *net49, uint8_t *out72, int mototr);
void ambe_decode_fmt(const uint8_t *in72, uint8_t *net49, int mototr,
                     int *err_a, int *err_b);
void ambe_decode_72to49(const uint8_t *in72, uint8_t *net49, int *err_a, int *err_b);

#endif
