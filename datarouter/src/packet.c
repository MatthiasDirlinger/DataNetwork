/*
 * packet.c - wire format for datarouter packets
 *
 * All multi-byte fields are big endian.
 *
 * offset  size  field
 *  0       4    magic "DRTR"
 *  4       1    version (2)
 *  5       1    data type (0-255, 0-3 reserved, 4 routing information)
 *  6       1    flags (bit0 = forwarded)
 *  7       1    hop counter
 *  8       1    max hops
 *  9       3    reserved
 * 12       8    packet id (unique per originating packet)
 * 20       8    origin timestamp, milliseconds since epoch
 * 28       4    origin router id
 * 32       8    endpoint source id (protocol specific, 0 = unknown)
 * 40       8    endpoint destination id (0 = unspecified/broadcast)
 * 48       4    payload length
 * 52       4    crc32 over bytes 0..51
 * 56       n    payload
 */
#include "datarouter.h"

static uint32_t crc32_calc(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

size_t packet_encode(const struct dr_packet *pkt, uint8_t *out, size_t cap)
{
    size_t total = DR_HEADER_LEN + pkt->payload_len;
    if (total > cap || pkt->payload_len > DR_MAX_PAYLOAD)
        return 0;

    memset(out, 0, DR_HEADER_LEN);
    dr_put32(out + 0, DR_MAGIC);
    out[4] = DR_VERSION;
    out[5] = pkt->type;
    out[6] = pkt->flags;
    out[7] = pkt->hops;
    out[8] = pkt->max_hops ? pkt->max_hops : 32;
    dr_put64(out + 12, pkt->id);
    dr_put64(out + 20, pkt->timestamp);
    dr_put32(out + 28, pkt->origin);
    dr_put64(out + 32, pkt->src_id);
    dr_put64(out + 40, pkt->dst_id);
    dr_put32(out + 48, pkt->payload_len);
    dr_put32(out + 52, crc32_calc(out, 52));

    if (pkt->payload_len && pkt->payload)
        memcpy(out + DR_HEADER_LEN, pkt->payload, pkt->payload_len);

    return total;
}

int packet_decode(const uint8_t *in, size_t len, struct dr_packet *pkt)
{
    if (len < DR_HEADER_LEN)
        return 0;
    if (dr_get32(in) != DR_MAGIC)
        return 0;
    if (in[4] != DR_VERSION)
        return 0;

    uint32_t plen = dr_get32(in + 48);
    if (plen > DR_MAX_PAYLOAD || DR_HEADER_LEN + (size_t)plen != len)
        return 0;
    if (dr_get32(in + 52) != crc32_calc(in, 52))
        return 0;

    memset(pkt, 0, sizeof(*pkt));
    pkt->type        = in[5];
    pkt->flags       = in[6];
    pkt->hops        = in[7];
    pkt->max_hops    = in[8];
    pkt->id          = dr_get64(in + 12);
    pkt->timestamp   = dr_get64(in + 20);
    pkt->origin      = dr_get32(in + 28);
    pkt->src_id      = dr_get64(in + 32);
    pkt->dst_id      = dr_get64(in + 40);
    pkt->payload_len = plen;
    pkt->payload     = in + DR_HEADER_LEN;
    return 1;
}
