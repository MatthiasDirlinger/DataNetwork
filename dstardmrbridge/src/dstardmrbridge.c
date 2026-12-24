/*
 * dstardmrbridge - Bruecke zwischen D-Star (DRTR Typ 33) und DMR (Typ 32)
 *
 * D-Star-Rahmen tragen 9 Byte AMBE (72 Bit) in DVSI34-Ordnung, DMR traegt
 * drei solcher Codewoerter zu 72 Bit in MOTOTR-Ordnung in 33 Byte.  Der
 * Nutzinhalt ist derselbe: 49 Bit je 20-ms-Rahmen.  Die Bruecke sortiert
 * um (Golay bleibt Golay), sie dekodiert nicht nach PCM.
 *
 *   D-Star -> DMR : 3 Rahmen sammeln, je 72 -> 49 -> 72 Bit, in die
 *                   33-Byte-Nutzlast legen, als DMRD in den Router
 *   DMR -> D-Star : 33 Byte in 3 Codewoerter teilen, je 72 -> 49 -> 72 Bit,
 *                   als 12-Byte-Rahmen (9 AMBE + 3 Slowdata) senden
 *
 * Module werden auf Talkgroups abgebildet: A = Basis, B = Basis+1 ...
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "ambe.h"
#include "dstar.h"
#include "webapi.h"

#ifdef HAVE_MBEVOCODER
#include "mbevocoder/mbevocoder.h"
/* Ein Transcoder je Richtung: AMBE 2400 (D-Star) <-> AMBE+2 2450 (DMR).
 * Arbeitet im Parameterbereich (ambe_d[49]), also ohne Audio-Zwischenschritt. */
static mbe_transcoder *tc_ds2dmr;
static mbe_transcoder *tc_dmr2ds;
#endif

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_DMR          32
#define DR_ORIGIN            0x44533244u      /* "DS2D" */

#define DMRD_LENGTH          55
#define MAX_MODULES          26
#define ID_MAP               300000

static int router_socket = -1;
static struct sockaddr_in router_addr;
static int router_use_tcp = 1;
static uint16_t api_port = 8233;      /* Bruecken: 8200 + Protokolltyp (33) */
static int verbose;
static uint32_t tg_base = 0;          /* 0 = keine Pauschaltabelle, nur --map */
#define MAX_MAP 26
struct mod_map { char module; uint32_t tg; };
static struct mod_map mod_map[MAX_MAP];
static int mod_map_count;
static uint32_t own_id;               /* DMR-Kennung der Bruecke */
static char own_call[9] = "XLX030";
static char router_text[64];
static time_t started_at;
static uint64_t packet_id = 1;
static uint32_t announce_seq;
static uint8_t dmr_seq;

static struct {
    uint64_t ds_to_dmr, dmr_to_ds, ds_header, dmr_header, bad;
    uint64_t router_hb;
} stats;

struct callsign_id {
    char call[9];
    uint32_t id;
};
static struct callsign_id id_map[ID_MAP];
static int id_count;

struct module_state {
    int used;
    char module;
    uint32_t tg;
    char my_call[9];        /* Sprecher aus dem D-Star-Kopf */
    uint32_t src_id;        /* daraus abgeleitete DMR-Kennung */
    char ur_call[9];
    uint8_t cw[3][72];      /* gesammelte Codewoerter D-Star -> DMR */
    int have;
    uint32_t stream;
    uint8_t dmr_n;
    uint8_t ds_counter;
    uint64_t last_ms;
    uint8_t ds_header[DSTAR_HEADER_LEN];   /* letzter D-Star-Kopf fuer DMR -> D-Star */
    int have_header;
};
static struct module_state modules[MAX_MODULES];

static uint64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void write_be64(uint8_t *p, uint64_t v)
{
    write_be32(p, (uint32_t)(v >> 32));
    write_be32(p + 4, (uint32_t)v);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t crc32_calc(const uint8_t *data, size_t length)
{
    static uint32_t table[256];
    static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < length; i++)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

static void encode_header(uint8_t *pkt, uint8_t type, uint8_t flags,
                          uint64_t src_id, uint64_t dst_id, uint32_t len)
{
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0] = 'D'; pkt[1] = 'R'; pkt[2] = 'T'; pkt[3] = 'R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = type;
    pkt[6] = flags;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, DR_ORIGIN);
    write_be64(pkt + 32, src_id);
/* Ziel ist die DMR-TG bzw. Teilnehmer-ID; der Router stellt nur an
     * Standorte zu, die dieses Ziel angekuendigt haben. */
    write_be64(pkt + 40, dst_id);
    write_be32(pkt + 48, len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
}

static int parse_addr(const char *text, struct sockaddr_in *out, int default_port)
{
    char host[128];
    const char *colon = strrchr(text, ':');
    size_t len;
    int port = default_port;
    if (!colon)
        return -1;
    len = (size_t)(colon - text);
    if (!len || len >= sizeof(host))
        return -1;
    memcpy(host, text, len);
    host[len] = 0;
    port = atoi(colon + 1);
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &out->sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);
        if (!he)
            return -1;
        memcpy(&out->sin_addr, he->h_addr, 4);
    }
    return 0;
}

/* ---------- Bithelfer ---------- */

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

/* Die 12 Byte Sprachdaten eines D-Star-Rahmens tragen ihre 72 Bit
 * LSB-first. Gegen echte Geraeterahmen gemessen: MSB-first ergibt
 * 233 Fehlerkorrekturen auf 26 Rahmen (Rauschen), LSB-first 34
 * (normale Funkfehler). Die DMR-Codewoerter bleiben MSB-first. */
static int ds_bit_get(const uint8_t *buf, int bit)
{
    return (buf[bit >> 3] >> (bit & 7)) & 1;
}

static void ds_bit_set(uint8_t *buf, int bit, int value)
{
    if (value)
        buf[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    else
        buf[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
}

/* drei Codewoerter zu 72 Bit in die 33 Byte DMR-Nutzlast legen */
static void codewords_to_dmr(const uint8_t cw[3][72], uint8_t *dmr33)
{
    memset(dmr33, 0, 33);
    for (int i = 0; i < 72; i++)
        bit_set(dmr33, i, cw[0][i]);
    for (int i = 0; i < 36; i++)
        bit_set(dmr33, 72 + i, cw[1][i]);
    for (int i = 0; i < 36; i++)
        bit_set(dmr33, 156 + i, cw[1][36 + i]);
    for (int i = 0; i < 72; i++)
        bit_set(dmr33, 192 + i, cw[2][i]);
}

/* 33 Byte DMR-Nutzlast in drei Codewoerter zerlegen */
static void dmr_to_codewords(const uint8_t *dmr33, uint8_t cw[3][72])
{
    for (int i = 0; i < 72; i++)
        cw[0][i] = (uint8_t)bit_get(dmr33, i);
    for (int i = 0; i < 36; i++)
        cw[1][i] = (uint8_t)bit_get(dmr33, 72 + i);
    for (int i = 0; i < 36; i++)
        cw[1][36 + i] = (uint8_t)bit_get(dmr33, 156 + i);
    for (int i = 0; i < 72; i++)
        cw[2][i] = (uint8_t)bit_get(dmr33, 192 + i);
}

/* ---------- Kennungen ---------- */

static uint32_t call_to_id(const char *call)
{
    char norm[9];
    snprintf(norm, sizeof(norm), "%.8s", call ? call : "");
    for (int i = 7; i >= 0 && norm[i] == ' '; i--)
        norm[i] = 0;
    if (!norm[0])
        return 0;
    for (int i = 0; i < id_count; i++)
        if (!strcasecmp(id_map[i].call, norm))
            return id_map[i].id;

    /* D-Star-Kennungen tragen oft den Modulbuchstaben: "OE3CDW B".
     * Ohne diesen zweiten Versuch bleibt die DMR-Quelle 0, und MMDVM
     * verwirft den kompletten Ruf. Nur abschneiden, wenn wirklich ein
     * Modulbuchstabe getrennt steht (Leerzeichen davor oder 8. Stelle). */
    {
        int len = (int)strlen(norm);
        if (len >= 2 && norm[len - 1] >= 'A' && norm[len - 1] <= 'Z' &&
            (norm[len - 2] == ' ' || len == 8)) {
            char alt[9];
            memcpy(alt, norm, (size_t)(len - 1));
            alt[len - 1] = 0;
            int alen = (int)strlen(alt);
            while (alen > 0 && alt[alen - 1] == ' ')
                alt[--alen] = 0;
            if (alen > 0)
                for (int i = 0; i < id_count; i++)
                    if (!strcasecmp(id_map[i].call, alt))
                        return id_map[i].id;
        }
    }
    return 0;
}

static const char *id_to_call(uint32_t id, char *buf, size_t cap)
{
    for (int i = 0; i < id_count; i++)
        if (id_map[i].id == id) {
            snprintf(buf, cap, "%s", id_map[i].call);
            return buf;
        }
    snprintf(buf, cap, "%u", id);
    return buf;
}

static void load_ids(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "dstardmrbridge: Kennungsliste %s nicht lesbar\n", path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f) && id_count < ID_MAP) {
        char call[32] = "", field[64] = "";
        unsigned long id = 0;
        /* Zwei Formate: "RUFZEICHEN KENNUNG" und "KENNUNG;RUFZEICHEN;" */
        if (sscanf(line, "%31s %lu", call, &id) != 2) {
            char *semi = strchr(line, ';');
            if (!semi)
                continue;
            int len = (int)(semi - line);
            if (len <= 0 || len >= (int)sizeof(field))
                continue;
            memcpy(field, line, (size_t)len);
            field[len] = 0;
            id = strtoul(field, NULL, 10);
            if (sscanf(semi + 1, "%31[^;]", call) != 1)
                continue;
        }
        if (!id || !call[0])
            continue;
        snprintf(id_map[id_count].call, sizeof(id_map[id_count].call), "%.8s", call);
        id_map[id_count].id = (uint32_t)id;
        id_count++;
    }
    fclose(f);
    fprintf(stderr, "dstardmrbridge: %d Kennungen geladen\n", id_count);
}

/* ---------- Modulzustand ---------- */

/* Talkgroup zu einem Modul: entweder aus --map oder, falls tg_base
 * gesetzt ist, fortlaufend ab Basis.  0 = Modul wird nicht bedient. */
static uint32_t module_tg(char m)
{
    for (int i = 0; i < mod_map_count; i++)
        if (mod_map[i].module == m)
            return mod_map[i].tg;
    if (tg_base && m >= 'A' && m <= 'Z')
        return tg_base + (uint32_t)(m - 'A');
    return 0;
}

static char tg_to_module(uint32_t tg)
{
    for (int i = 0; i < mod_map_count; i++)
        if (mod_map[i].tg == tg)
            return mod_map[i].module;
    if (tg_base && tg >= tg_base && tg < tg_base + 26)
        return (char)('A' + (tg - tg_base));
    return 0;
}

static struct module_state *module_get(char m, int create)
{
    uint32_t tg = module_tg(m);
    if (!tg)
        return NULL;
    for (int i = 0; i < MAX_MODULES; i++)
        if (modules[i].used && modules[i].module == m)
            return &modules[i];
    if (!create)
        return NULL;
    for (int i = 0; i < MAX_MODULES; i++) {
        if (modules[i].used)
            continue;
        memset(&modules[i], 0, sizeof(modules[i]));
        modules[i].used = 1;
        modules[i].module = m;
        modules[i].tg = tg;
        return &modules[i];
    }
    return NULL;
}

/* ---------- Router ---------- */


static void ds_voice_to_dmr(struct module_state *m, const uint8_t *frame12);
static void dmr_to_ds(const uint8_t *frame);

/* Ein einzelnes DRTR-Paket verarbeiten. */
static void handle_packet(const uint8_t *pkt, size_t len)
{
    if (len < DR_HEADER_LEN || memcmp(pkt, "DRTR", 4) != 0)
        return;
    uint8_t type = pkt[5];
    uint32_t plen = read_be32(pkt + 48);
    if (verbose)
        fprintf(stderr, "dstardmrbridge: DRTR Typ %u plen %u\n", type, plen);
    if (DR_HEADER_LEN + plen > len)
        return;

    if (type == DR_TYPE_DSTAR && plen >= DS_PAYLOAD_BASE) {
        const uint8_t *p = pkt + DR_HEADER_LEN;
        char module = (char)p[1];
        struct module_state *m = module_get(module, 1);
        if (!m)
            return;
        if (p[0] == DS_KIND_HEADER && plen >= DS_PAYLOAD_BASE + DSTAR_HEADER_LEN) {
            const uint8_t *h = p + DS_PAYLOAD_BASE;
            memcpy(m->my_call, h + 27, 8);
            m->my_call[8] = 0;
            m->stream = ((uint32_t)p[2] << 8) | p[3];
            m->src_id = call_to_id(m->my_call);
            if (!m->src_id)
                m->src_id = own_id;
            m->have = 0;
            m->dmr_n = 0;
            stats.ds_header++;
            {
                static uint32_t last_logged;
                if (m->stream != last_logged) {
                    last_logged = m->stream;
                    fprintf(stderr, "bridge: Ruf von '%.8s' -> DMR-Kennung %u, TG %u\n",
                            m->my_call, m->src_id, m->tg);
                }
            }
            if (verbose)
                fprintf(stderr, "dstardmrbridge: DS Kopf Modul %c von %s\n",
                        module, m->my_call);
        } else if (p[0] == DS_KIND_VOICE || p[0] == DS_KIND_LAST) {
            ds_voice_to_dmr(m, p + 4);
        }
    } else if (type == DR_TYPE_DMR && plen >= DMRD_LENGTH) {
        stats.dmr_header++;
        {
            static int dump_left = 100;
            const uint8_t *f = pkt + DR_HEADER_LEN;
            if (dump_left > 0) {
                dump_left--;
                fprintf(stderr, "bridge: DMRD slot=%02x typ=%02x nutz=", f[15], f[19]);
                for (int i = 20; i < 53; i++)
                    fprintf(stderr, "%02x", f[i]);
                fprintf(stderr, "\n");
            }
        }
        dmr_to_ds(pkt + DR_HEADER_LEN);
    }
}

static int router_connect(void)
{
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    router_socket = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (router_socket < 0)
        return -1;
    if (router_use_tcp &&
        connect(router_socket, (struct sockaddr *)&router_addr, sizeof(router_addr)) < 0) {
        close(router_socket);
        router_socket = -1;
        return -1;
    }
    return 0;
}

static int month_from_date(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    for (int i = 0; i < 12; i++)
        if (!strncmp(__DATE__, months + i * 3, 3))
            return i + 1;
    return 1;
}

/* Heartbeat mit Software und Version - der Router zeigt sie am Endpunkt. */
static void send_router_heartbeat(void)
{
    char info[64];
    snprintf(info, sizeof(info), "dstardmrbridge 1.0 %04d-%02d-%02d %s",
             atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
    /* Typen fuer den Router: nur diese bekommt das Programm */
    size_t len = strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|32,33"); }
    len = strlen(info);
    uint8_t packet[DR_HEADER_LEN + 64];
    encode_header(packet, DR_TYPE_HEARTBEAT, 0, 0, 0, (uint32_t)len);
    write_be32(packet + 28, 0x44533244u);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, info, len);
    if (sendto(router_socket, packet, DR_HEADER_LEN + len, 0,
               (struct sockaddr *)&router_addr, sizeof(router_addr)) > 0)
        stats.router_hb++;
}

static int router_send(uint8_t type, uint64_t src, uint64_t dst,
                       const uint8_t *payload, size_t len)
{
    uint8_t packet[DR_HEADER_LEN + 128];
    if (len > sizeof(packet) - DR_HEADER_LEN)
        return -1;
    encode_header(packet, type, 0, src, dst, (uint32_t)len);
    if (len)
        memcpy(packet + DR_HEADER_LEN, payload, len);
    return sendto(router_socket, packet, DR_HEADER_LEN + len, 0,
                  (struct sockaddr *)&router_addr, sizeof(router_addr)) < 0 ? -1 : 0;
}

static void announce(void)
{
    if (router_socket < 0)
        return;
    int n = 0;
    uint8_t payload[9 + 1 + 10 * (MAX_MODULES * 2)];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;
    size_t offset = 9;
    size_t count_pos = offset++;
    for (int i = 0; i < MAX_MODULES; i++) {
        if (!modules[i].used)
            continue;
        /* Module als D-Star-Ziel (Buchstabe) und als DMR-Talkgroup */
        write_be64(payload + offset, (uint64_t)(unsigned char)modules[i].module);
        payload[offset + 8] = DR_TYPE_DSTAR;
        payload[offset + 9] = 0;
        offset += 10;
        write_be64(payload + offset, modules[i].tg);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;
        offset += 10;
        n += 2;
    }
    if (!n)
        return;
    payload[count_pos] = (uint8_t)n;
    write_be32(payload, 0x44533244u);      /* "DS2D" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    encode_header(packet, DR_TYPE_ROUTING, 0, 0, 0, (uint32_t)offset);
    write_be32(packet + 28, 0x44533244u);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    sendto(router_socket, packet, DR_HEADER_LEN + offset, 0,
           (struct sockaddr *)&router_addr, sizeof(router_addr));
}

/* ---------- D-Star -> DMR ---------- */

static void ds_voice_to_dmr(struct module_state *m, const uint8_t *frame12)
{
    uint8_t bits72[72], cw72[72];
#ifndef HAVE_MBEVOCODER
    uint8_t net49[49];
#endif
    for (int i = 0; i < 72; i++)
        bits72[i] = (uint8_t)ds_bit_get(frame12, i);

#ifdef HAVE_MBEVOCODER
    if (m->last_ms == 0 || now_ms() - m->last_ms > 1000)
        mbe_transcoderReset(tc_ds2dmr);                 /* neuer Ruf */
    {
        /* D-Star-Rahmen mit der Bibliothek zerlegen: unser DVSI34-Umbau
         * liefert 22..25 falsche von 49 Bit, MBE_LAYOUT_DSTAR ist korrekt. */
        char bits[72], fr[4][24], d[49], d2[49];
        mbe_process_result res;
        memset(&res, 0, sizeof res);
        for (int i = 0; i < 72; i++)
            bits[i] = (char)(bits72[i] & 1);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR, bits, fr);
        mbe_decodeAmbe3600x2400Frame((const char (*)[24])fr, d, &res);
        mbe_transcoderProcess(tc_ds2dmr, d, d2);
        ambe_encode_fmt((const uint8_t *)d2, cw72, 1);  /* -> DMR MOTOTR */
    }
#else
    ambe_decode_fmt(bits72, net49, 0, NULL, NULL);      /* DVSI34 -> 49 Bit */
    ambe_encode_fmt(net49, cw72, 1);                    /* -> DMR MOTOTR */
#endif

    memcpy(m->cw[m->have], cw72, 72);
    m->have++;
    m->last_ms = now_ms();
    if (m->have < 3)
        return;
    m->have = 0;

    uint8_t dmrd[DMRD_LENGTH];
    memset(dmrd, 0, sizeof(dmrd));
    memcpy(dmrd, "DMRD", 4);
    dmrd[4] = dmr_seq++;
    uint32_t src = m->src_id ? m->src_id : own_id;
    uint32_t dst = m->tg;
    dmrd[5] = (uint8_t)(src >> 16); dmrd[6] = (uint8_t)(src >> 8); dmrd[7] = (uint8_t)src;
    dmrd[8] = (uint8_t)(dst >> 16); dmrd[9] = (uint8_t)(dst >> 8); dmrd[10] = (uint8_t)dst;
    dmrd[11] = 0; dmrd[12] = 0; dmrd[13] = 0; dmrd[14] = 1;
    dmrd[15] = (uint8_t)(0x80 | (m->dmr_n == 0 ? 0x10 : 0x00) | (m->dmr_n & 0x0F));
    dmrd[16] = (uint8_t)(m->stream >> 24); dmrd[17] = (uint8_t)(m->stream >> 16);
    dmrd[18] = (uint8_t)(m->stream >> 8);  dmrd[19] = (uint8_t)m->stream;
    m->dmr_n = (uint8_t)((m->dmr_n + 1) % 6);

    codewords_to_dmr((const uint8_t (*)[72])m->cw, dmrd + 20);

    if (router_socket >= 0)
        router_send(DR_TYPE_DMR, src, dst, dmrd, sizeof(dmrd));
    stats.ds_to_dmr++;
}

/* ---------- DMR -> D-Star ---------- */

/* D-Star-Kopf: 3 Flags, RPT2, RPT1, UR, MY (je 8), Suffix (4), CRC (2) */
static void build_ds_header(char module, const char *call, uint8_t *out)
{
    memset(out, 0, DSTAR_HEADER_LEN);
    char rpt2[9], rpt1[9];
    /* RPT2 ist der Reflektor, RPT1 die Gegenstelle.  Vorher stand in beiden
     * dasselbe - echte Koepfe tragen in RPT1 den Absender ("OE3CDW B"). */
    snprintf(rpt2, sizeof(rpt2), "%-7.7s%c", own_call, module);
    snprintf(rpt1, sizeof(rpt1), "%-7.7s%c", call, module);
    memcpy(out + 3, rpt2, 8);         /* RPT2 */
    memcpy(out + 11, rpt1, 8);        /* RPT1 */
    memcpy(out + 19, "CQCQCQ  ", 8);  /* UR */
    memcpy(out + 27, "        ", 8);  /* MY, wird gleich gesetzt */
    snprintf((char *)out + 27, 9, "%-8.8s", call);
    memset(out + 35, ' ', 4);         /* Suffix */
}

static void dmr_to_ds(const uint8_t *frame)
{
    uint32_t dst = ((uint32_t)frame[8] << 16) | ((uint32_t)frame[9] << 8) | frame[10];
    uint32_t src = ((uint32_t)frame[5] << 16) | ((uint32_t)frame[6] << 8) | frame[7];
    char module = tg_to_module(dst);
    if (!module)
        return;
    struct module_state *m = module_get(module, 1);
    if (!m)
        return;

    uint32_t stream = ((uint32_t)frame[16] << 24) | ((uint32_t)frame[17] << 16) |
                      ((uint32_t)frame[18] << 8) | frame[19];
    if (stream != m->stream || !m->have_header) {
        char call[16];
        id_to_call(src, call, sizeof(call));
        build_ds_header(module, call, m->ds_header);
        m->have_header = 1;
        m->stream = stream;
        if (router_socket >= 0) {
            uint8_t payload[DS_PAYLOAD_BASE + DSTAR_HEADER_LEN];
            memset(payload, 0, sizeof(payload));
            payload[0] = DS_KIND_HEADER;
            payload[1] = (uint8_t)module;
            payload[2] = (uint8_t)(stream >> 8);
            payload[3] = (uint8_t)stream;
            memcpy(payload + DS_PAYLOAD_BASE, m->ds_header, DSTAR_HEADER_LEN);
            router_send(DR_TYPE_DSTAR, (uint64_t)(unsigned char)module,
                        (uint64_t)(unsigned char)module, payload, sizeof(payload));
            stats.dmr_to_ds++;
        }
    }

    uint8_t cw[3][72];
    dmr_to_codewords(frame + 20, cw);

    for (int k = 0; k < 3; k++) {
        uint8_t net49[49], out72[72], frame12[12];
#ifdef HAVE_MBEVOCODER
        ambe_decode_fmt(cw[k], net49, 1, NULL, NULL);      /* DMR -> 49 Bit */
        {
            char d2[49], fr[4][24], bits[72];
            mbe_transcoderProcess(tc_dmr2ds, (char *)net49, d2);
            mbe_encodeAmbe3600x2400Frame(d2, fr);
            mbe_ambeFrameToBits(MBE_LAYOUT_DSTAR, fr, bits);
            for (int i = 0; i < 72; i++)
                out72[i] = (uint8_t)(bits[i] & 1);
        }
#else
        ambe_decode_fmt(cw[k], net49, 1, NULL, NULL);      /* DMR -> 49 Bit */
        ambe_encode_fmt(net49, out72, 0);                  /* -> D-Star DVSI34 */
#endif
        memset(frame12, 0, sizeof(frame12));
        for (int i = 0; i < 72; i++)
            ds_bit_set(frame12, i, out72[i]);

        uint8_t payload[DS_PAYLOAD_BASE] ;
        memset(payload, 0, sizeof(payload));
        payload[0] = DS_KIND_VOICE;
        payload[1] = (uint8_t)module;
        /* Genau derselbe Stream wie im Kopf dieses Rufs.  Nicht m->stream:
         * das wird von der Gegenrichtung (D-Star -> DMR) ueberschrieben,
         * sobald parallel D-Star-Verkehr laeuft - dann tragen die
         * Sprachrahmen einen fremden Stream und der Client bleibt stumm. */
        payload[2] = (uint8_t)(stream >> 8);
        payload[3] = (uint8_t)stream;
        memcpy(payload + 4, frame12, DSTAR_FRAME_LEN);
        if (router_socket >= 0)
            router_send(DR_TYPE_DSTAR, (uint64_t)(unsigned char)module,
                        (uint64_t)(unsigned char)module, payload, sizeof(payload));
        stats.dmr_to_ds++;
        /* D-Star laeuft mit einem Rahmen alle 20 ms. Ein DMR-Burst bringt
         * drei Rahmen; ohne Taktung kommen sie als Dreierpaket und der
         * Client verwirft sie. */
        if (k < 2)
            usleep(20000);
    }
    m->last_ms = now_ms();
}

/* ---------- Web-API ---------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"dstardmrbridge\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"router\":\"%s\",", router_text);
        webapi_addf(b, "\"tg_base\":%u,\"own_id\":%u,", tg_base, own_id);
        webapi_addf(b, "\"callsigns\":%d,", id_count);
        webapi_addf(b, "\"ds_to_dmr\":%llu,\"dmr_to_ds\":%llu,",
                    (unsigned long long)stats.ds_to_dmr,
                    (unsigned long long)stats.dmr_to_ds);
        webapi_addf(b, "\"ds_header\":%llu,\"dmr_header\":%llu,\"bad\":%llu}",
                    (unsigned long long)stats.ds_header,
                    (unsigned long long)stats.dmr_header,
                    (unsigned long long)stats.bad);
        return 0;
    }
    if (!strcmp(path, "/api/modules")) {
        webapi_add(b, "{\"modules\":[");
        int written = 0;
        for (int i = 0; i < MAX_MODULES; i++) {
            if (!modules[i].used)
                continue;
            webapi_addf(b, "%s{\"module\":\"%c\",\"tg\":%u,\"caller\":",
                        written ? "," : "", modules[i].module, modules[i].tg);
            webapi_str(b, modules[i].my_call);
            webapi_addf(b, ",\"seen\":%lld}",
                        modules[i].last_ms ? (long long)((now_ms() - modules[i].last_ms) / 1000) : -1);
            written++;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------- Start ---------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --router <host:port> [options]\n"
        "  --router    Router-Endpunkt (TCP Default, --udp erzwingt UDP)\n"
        "  --map <M>=<TG>  Modul auf Talkgroup legen, mehrfach moeglich\n"
        "  --tg-base   stattdessen fortlaufend A..Z ab dieser Talkgroup\n"
        "  --dmrid     Liste 'Rufzeichen Kennung' je Zeile\n"
        "  --id        eigene DMR-Kennung, wenn kein Rufzeichen zugeordnet ist\n"
        "  --call      eigenes Rufzeichen fuer D-Star-Koepfe (Default %s)\n"
        "  --api       Webstatistik (Default %u, 0 = aus)\n"
        "  --verbose   Umsetzung loggen\n", prog, own_call, api_port);
}

int main(int argc, char **argv)
{

#ifdef HAVE_MBEVOCODER
    tc_ds2dmr = mbe_transcoderCreate(MBE_RATE_AMBE3600x2400, MBE_RATE_AMBE3600x2450);
    tc_dmr2ds = mbe_transcoderCreate(MBE_RATE_AMBE3600x2450, MBE_RATE_AMBE3600x2400);
    if (!tc_ds2dmr || !tc_dmr2ds) {
        fprintf(stderr, "dstardmrbridge: Transcoder nicht verfuegbar\n");
        return 1;
    }
    fprintf(stderr, "dstardmrbridge: Transcoding AMBE 2400 <-> AMBE+2 2450 aktiv\n");
#endif
    const char *router_arg = NULL;
    const char *dmrid_file = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc)
            router_arg = argv[++i];
        else if (!strcmp(argv[i], "--udp"))
            router_use_tcp = 0;
        else if (!strcmp(argv[i], "--map") && i + 1 < argc) {
            char *spec = argv[++i];
            char *eq = strchr(spec, '=');
            if (eq && mod_map_count < MAX_MAP) {
                *eq = 0;
                mod_map[mod_map_count].module = (char)toupper((unsigned char)spec[0]);
                mod_map[mod_map_count].tg = (uint32_t)strtoul(eq + 1, NULL, 10);
                mod_map_count++;
            }
        }
        else if (!strcmp(argv[i], "--tg-base") && i + 1 < argc)
            tg_base = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--dmrid") && i + 1 < argc)
            dmrid_file = argv[++i];
        else if (!strcmp(argv[i], "--id") && i + 1 < argc)
            own_id = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--call") && i + 1 < argc)
            snprintf(own_call, sizeof(own_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--api") && i + 1 < argc)
            api_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verbose"))
            verbose = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (!router_arg) {
        usage(argv[0]);
        return 1;
    }
    if (parse_addr(router_arg, &router_addr, 4500) < 0) {
        fprintf(stderr, "dstardmrbridge: bad router address\n");
        return 1;
    }
    snprintf(router_text, sizeof(router_text), "%s", router_arg);
    started_at = time(NULL);
    signal(SIGPIPE, SIG_IGN);
    ambe_init();
    if (dmrid_file)
        load_ids(dmrid_file);

    /* Nur zugeordnete Module vorbereiten */
    for (int i = 0; i < mod_map_count; i++)
        module_get(mod_map[i].module, 1);
    if (tg_base)
        for (char c = 'A'; c <= 'Z'; c++)
            module_get(c, 1);
    if (!mod_map_count && !tg_base) {
        fprintf(stderr, "dstardmrbridge: keine Zuordnung (--map Z=23299 oder --tg-base)\n");
        return 1;
    }

    router_connect();
    fprintf(stderr, "dstardmrbridge: %d Zuordnungen, Router %s\n",
            mod_map_count, router_arg);
    for (int i = 0; i < mod_map_count; i++)
        fprintf(stderr, "dstardmrbridge:   Modul %c <-> TG %u\n",
                mod_map[i].module, mod_map[i].tg);

    if (api_port) {
        webapi_set_endpoints("\"/api/status\",\"/api/modules\"");
        webapi_start("dstardmrbridge", api_port, api_handler);
    }

    uint64_t next_announce = 0;
    uint64_t next_hb = 0;
    uint64_t next_retry = 0;

    for (;;) {
        struct pollfd pfd[1];
        int nfd = 0;
        if (router_socket >= 0) {
            pfd[0].fd = router_socket;
            pfd[0].events = POLLIN;
            nfd = 1;
        }
        int rc = poll(pfd, (nfds_t)nfd, 200);
        uint64_t now = now_ms();
        if (verbose && rc > 0)
            fprintf(stderr, "dstardmrbridge: poll rc=%d revents=%x\n", rc,
                    nfd ? pfd[0].revents : 0);

        if (rc > 0 && (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t pkt[4096];
            ssize_t rn = recv(router_socket, pkt, sizeof(pkt), 0);
            if (rn <= 0) {
                if (verbose)
                    fprintf(stderr, "dstardmrbridge: recv %zd, Verbindung zu\n", rn);
                close(router_socket);
                router_socket = -1;
                next_retry = now + 5000;
            } else {
                /* In einem TCP-Segment koennen mehrere Pakete stecken. */
                size_t off = 0;
                while (off + DR_HEADER_LEN <= (size_t)rn) {
                    const uint8_t *cur = pkt + off;
                    if (memcmp(cur, "DRTR", 4) != 0)
                        break;
                    uint32_t clen = read_be32(cur + 48);
                    if (off + DR_HEADER_LEN + clen > (size_t)rn)
                        break;
                    handle_packet(cur, DR_HEADER_LEN + clen);
                    off += DR_HEADER_LEN + clen;
                }
            }

        }

        if (router_socket < 0 && now >= next_retry) {
            if (router_connect() == 0)
                next_announce = 0;
            else
                next_retry = now + 10000;
        }
        if (router_socket >= 0 && now >= next_hb) {
            send_router_heartbeat();
            next_hb = now + 10000;
        }
        if (now >= next_announce) {
            announce();
            next_announce = now + 10000;
        }
    }
}
