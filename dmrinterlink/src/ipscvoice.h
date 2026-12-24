#ifndef IPSCVOICE_H
#define IPSCVOICE_H

#include <stdint.h>

/* 20 Byte IPSC-Nutzteil -> 33 Byte DMR-Nutzlast */
void ipsc_payload_to_dmr(const uint8_t *ipsc20, uint8_t *dmr33);
/* 33 Byte DMR-Nutzlast -> 20 Byte IPSC-Nutzteil */
void dmr_payload_to_ipsc(const uint8_t *dmr33, uint8_t *ipsc20);

#endif
