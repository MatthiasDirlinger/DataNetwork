/*
 * ipscvoice.c - Nutzdaten zwischen IPSC (Motorola) und DMR umsetzen.
 *
 * IPSC traegt in einem Sprachburst 20 Byte: drei AMBE+2-Rahmen zu je
 * 49 Bit (Bit 0..148, die letzten drei Bit bleiben leer).
 *
 * DMR traegt in einem Burst 33 Byte = 264 Bit: drei mit Golay
 * geschuetzte Codewoerter zu je 72 Bit, dazwischen 48 Bit eingebettete
 * Signalisierung (EMB).
 *
 *     DMR-Bit   0.. 71   Codewort 1
 *     DMR-Bit  72..107   Codewort 2, erste Haelfte
 *     DMR-Bit 108..155   EMB (hier unbenutzt)
 *     DMR-Bit 156..191   Codewort 2, zweite Haelfte
 *     DMR-Bit 192..263   Codewort 3
 *
 * Die Aufteilung entspricht der Referenz im IPSC2-Server.
 */
#include "ipscvoice.h"
#include "ambe.h"

#include <string.h>

static int bit_get(const uint8_t *buf, int bit)
{
    return (buf[bit >> 3] >> (7 - (bit & 7))) & 1;
}

static void bit_set(uint8_t *buf, int bit, int value)
{
    if (value)
        buf[bit >> 3] |= (uint8_t)(1u << (7 - (bit & 7)));
    else
        buf[bit >> 3] &= (uint8_t)~(1u << (7 - (bit & 7)));
}

static void bits_to_bytes(const uint8_t *bits, int count, uint8_t *out)
{
    memset(out, 0, (size_t)((count + 7) / 8));
    for (int i = 0; i < count; i++)
        bit_set(out, i, bits[i]);
}

void ipsc_payload_to_dmr(const uint8_t *ipsc20, uint8_t *dmr33)
{
    uint8_t net[152], frame[49], cw[72];

    for (int i = 0; i < 152; i++)
        net[i] = (uint8_t)bit_get(ipsc20, i);

    memset(dmr33, 0, 33);

    /* Codewort 1 an Bit 0 */
    memcpy(frame, net, 49);
    ambe_encode_49to72(frame, cw);
    for (int i = 0; i < 72; i++)
        bit_set(dmr33, i, cw[i]);

    /* Codewort 2 an Bit 72 und 156 */
    memcpy(frame, net + 50, 49);
    ambe_encode_49to72(frame, cw);
    for (int i = 0; i < 36; i++)
        bit_set(dmr33, 72 + i, cw[i]);
    for (int i = 0; i < 36; i++)
        bit_set(dmr33, 156 + i, cw[36 + i]);

    /* Codewort 3 an Bit 192 */
    memcpy(frame, net + 100, 49);
    ambe_encode_49to72(frame, cw);
    for (int i = 0; i < 72; i++)
        bit_set(dmr33, 192 + i, cw[i]);
}

void dmr_payload_to_ipsc(const uint8_t *dmr33, uint8_t *ipsc20)
{
    uint8_t cw[72], net[152];

    memset(net, 0, sizeof(net));

    for (int i = 0; i < 72; i++)
        cw[i] = (uint8_t)bit_get(dmr33, i);
    ambe_decode_72to49(cw, net, NULL, NULL);

    for (int i = 0; i < 36; i++)
        cw[i] = (uint8_t)bit_get(dmr33, 72 + i);
    for (int i = 0; i < 36; i++)
        cw[36 + i] = (uint8_t)bit_get(dmr33, 156 + i);
    ambe_decode_72to49(cw, net + 50, NULL, NULL);

    for (int i = 0; i < 72; i++)
        cw[i] = (uint8_t)bit_get(dmr33, 192 + i);
    ambe_decode_72to49(cw, net + 100, NULL, NULL);

    bits_to_bytes(net, 152, ipsc20);
}
