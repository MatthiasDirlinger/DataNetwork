/*
 * dmrinterlink - IPSC2 server-to-server (INTLNK) peer client
 *
 * An IPSC2 server marks a peer as INTLNK only on its interlink path, where it
 * hardcodes ROS=2.  A plain 0x96 keepalive is enough to be inserted there; a
 * 0x91 (Motorola repeater) login instead creates a ROS=0 entry which the
 * dashboard then shows as DR3000/M3000 and which never carries voice.
 *
 * Protocol (verified against an IPSC2 server, 2026-12-10):
 *   0x96 + id(4 BE)  every 4 s   -> server replies 0x97 + id
 *                                -> server pushes 0x80..0x84 voice bursts
 *   0x91 must NOT be sent, otherwise the peer shows up as DR3000.
 *
 * Voice burst layout:
 *   [0]     0x80..0x84 type (0x81/0x84 = private call)
 *   [1..4]  repeater id   [5] sequence
 *   [6..8]  source id     [9..11] destination (TG)
 *   [12..15] voice id     [17] slot flag (0x20 = TS2)
 *   last 33 byte        AMBE payload
 *
 * Router side: DRTR type 32, payload = 55 byte DMRD frame.
 */
#include <arpa/inet.h>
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

#include "webapi.h"
#include "ambe.h"
#include "ipscvoice.h"

#define DR_HEADER_LEN        56
#define DR_MAX_PAYLOAD       8192
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_DMR          32
#define DR_ORIGIN            0x00000000u

#define HB_INTERVAL_MS       4000
#define LOSS_WARN_MS         30000
#define MAX_TGS              16
#define MAX_USERS            64
#define USER_TTL_SECONDS     3600

static uint32_t peer_id = 106797;
static int verbose;
static uint16_t api_port = 8031;   /* Webstatistik, 0 = aus */
static int dump_left;                /* --dump N: N Bursts als Hex ausgeben */
static int router_use_tcp = 1;   /* TCP ist der Default */
static int master_socket = -1, router_socket = -1;
static struct sockaddr_in master_addr, router_addr;
static uint64_t last_router_try;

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
        connect(router_socket, (struct sockaddr *)&router_addr,
                sizeof(router_addr)) < 0) {
        close(router_socket);
        router_socket = -1;
        return -1;
    }
    return 0;
}
static uint64_t packet_id = 1;

static uint64_t random_start_id(void)
{
    uint64_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, sizeof(v), 1, f) != 1)
            v = 0;
        fclose(f);
    }
    if (!v)   /* Fallback ohne /dev/urandom, ohne librt */
        v = ((uint64_t)time(NULL) << 32) ^ ((uint64_t)getpid() << 16) ^ 1u;
    return v ? v : 1;
}
static struct { uint64_t hb_sent, hb_rx, voice_rx, to_router, dropped,
                router_hb, announces, voice_tx, tx_fail, not_voice; } stats;
static uint64_t last_rx_ms;
static uint32_t tg_filter;

static uint32_t tg_list[MAX_TGS];
static int tg_count;
/* Subscriber IDs heard from the master.  They are announced as destinations
 * too, so a local user can call them back directly. */
static struct { uint32_t id; time_t last; } user_list[MAX_USERS];
static int user_count;
static uint32_t announce_seq;

/* Header template learned from the first inbound burst.  The IPSC2 voice
 * header carries fields we cannot synthesise reliably (datatype at byte 30,
 * call flags at 16/17), so a real burst is used as the template and only the
 * variable fields are patched. */
/* Vorlage fuer ausgehende Bursts: die ersten 96 Byte eines echten
 * eingehenden Rahmens.  Die Felder werden beim Senden ersetzt, der Rest
 * (Aufbau, Laengenfeld, Abschlussblock) bleibt wie beim Server. */
#define IPSC_TMPL_MAX 96
static uint8_t ipsc_tmpl[IPSC_TMPL_MAX];
static size_t ipsc_tmpl_len;
static uint8_t ipsc_tmpl_src[3];
static uint8_t ipsc_tmpl_dst[3];
static uint32_t ipsc_tmpl_ts;
/* Kopf-Rahmen (Byte 19 = 0xdd): Signalisierung am Rufanfang. */
static uint8_t ipsc_hdr_tmpl[IPSC_TMPL_MAX];
static size_t ipsc_hdr_tmpl_len;
static uint8_t ipsc_hdr_src[3];
static uint8_t ipsc_hdr_dst[3];
static uint32_t last_tx_stream;
static int have_tx_stream;
static uint8_t ipsc_seq;
static uint32_t ipsc_ts;
static int ipsc_hdr_valid;

/* gettimeofday instead of clock_gettime: older glibc keeps the latter in
 * libtr and would need an extra -lrt at link time. */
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

static uint32_t read_be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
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
    pkt[7] = 0;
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

/* IPSC voice burst -> 55 byte DMRD frame */
static uint32_t last_stream;
static int frame_n;
static uint8_t frame_seq;

static int ipsc_to_dmrd(const uint8_t *p, size_t n, uint8_t *out,
                        uint32_t *src, uint32_t *tg)
{
    /* IPSC-Sprachrahmen: Typ 0x80..0x84, Quelle ab Byte 6, Ziel ab Byte 9,
     * Sprachstrom ab Byte 12, Nutzteil 20 Byte ab Byte 33. */
    if (n < 53 || p[0] < 0x80 || p[0] > 0x84)
        return -1;

    memset(out, 0, 55);
    memcpy(out, "DMRD", 4);
    out[4] = frame_seq++;
    memcpy(out + 5, p + 6, 6);            /* Quelle + Ziel */
    memcpy(out + 11, p + 1, 4);           /* Repeater-Kennung */
    memcpy(out + 16, p + 12, 4);          /* Stream */

    uint32_t stream = ((uint32_t)p[12] << 24) | ((uint32_t)p[13] << 16) |
                      ((uint32_t)p[14] << 8) | (uint32_t)p[15];
    if (stream != last_stream) {
        last_stream = stream;
        frame_n = 0;
    }

    out[15] = (uint8_t)((p[17] & 0x20) ? 0x80 : 0x00);   /* 0x80 = TS2 */
    if (p[0] == 0x81 || p[0] == 0x84)
        out[15] |= 0x40;                                 /* Einzelruf */
    out[15] |= (uint8_t)(frame_n == 0 ? 0x10u : 0x00u);  /* Sprachsynchron */
    out[15] |= (uint8_t)frame_n;
    frame_n = (frame_n + 1) % 6;

    /* 20 Byte IPSC-Nutzteil (drei Rahmen zu 49 Bit) in das DMR-Format
     * umsetzen - Golay-Codierung und Aufteilung wie im Referenzserver. */
    ipsc_payload_to_dmr(p + 33, out + 20);

    *src = read_be24(p + 6);
    *tg  = read_be24(p + 9);
    if (*tg > 4000 && *tg < 5000)                 /* IPSC2 bildet 4xxx auf TG9 ab */
        *tg = 9;
    return 0;
}

/* Echo guard: what we hand to the master must never come back into the
 * router.  The key is built from source, destination, stream id and the
 * 33 byte payload, so it survives the IPSC re-encoding. */
#define ECHO_SLOTS 128
#define ECHO_MS    2000

static struct { uint32_t key; uint64_t when; } echo_sent[ECHO_SLOTS];
static int echo_next;

static uint32_t dmrd_key(const uint8_t *dmrd)
{
    uint32_t crc = crc32_calc(dmrd + 20, 33);
    crc ^= ((uint32_t)dmrd[5] << 24) | ((uint32_t)dmrd[6] << 16) |
           ((uint32_t)dmrd[7] << 8) | dmrd[8];
    crc ^= ((uint32_t)dmrd[9] << 8) | dmrd[10];
    crc ^= crc32_calc(dmrd + 16, 4) << 1;
    return crc;
}

static void echo_remember(const uint8_t *dmrd)
{
    echo_sent[echo_next].key = dmrd_key(dmrd);
    echo_sent[echo_next].when = now_ms();
    echo_next = (echo_next + 1) % ECHO_SLOTS;
}

static int echo_recent(const uint8_t *dmrd)
{
    uint32_t key = dmrd_key(dmrd);
    uint64_t now = now_ms();
    for (int i = 0; i < ECHO_SLOTS; i++)
        if (echo_sent[i].key == key && now - echo_sent[i].when < ECHO_MS)
            return 1;
    return 0;
}


/* ---- Verlustzaehlung nach MMDVM-Massstab -----------------------------
 * MMDVM beurteilt Verlust an der Rahmennummer N im DMRD-Frame: Byte 15,
 * untere vier Bit, 0..5 im Superframe.  Byte 4 ist nur die Sequenz des
 * Netzwerkpakets und sagt nichts ueber Verlust aus.  In Richtung IPSC2
 * liefert der Server gar keinen Zaehler - dort wird nur gezaehlt. */
#define SEQ_TRACK 64
struct seq_track { uint32_t stream; uint8_t last, slot; int used; };
struct seq_dir {
    struct seq_track tab[SEQ_TRACK];
    uint64_t frames, gaps, dups;
};

static struct seq_dir seq_rx;
static struct seq_dir seq_tx;

static void seq_observe(struct seq_dir *d, uint32_t stream, uint8_t field)
{
    if (!stream)
        return;
    d->frames++;

    uint8_t slot = (field & 0x80) ? 2 : 1;
    int sync = (field & 0x30) != 0;
    uint8_t n = (uint8_t)(field & 0x0F);
    if (n > 5)
        return;

    for (int i = 0; i < SEQ_TRACK; i++) {
        struct seq_track *t = &d->tab[i];
        if (!t->used || t->stream != stream || t->slot != slot)
            continue;
        if (sync) {
            t->last = n;
            return;
        }
        int expect = (t->last + 1) % 6;
        if (n == expect) {
            t->last = n;
        } else if (n == t->last) {
            d->dups++;
        } else {
            d->gaps += (uint64_t)((n - t->last - 1 + 6) % 6);
            t->last = n;
        }
        return;
    }
    for (int i = 0; i < SEQ_TRACK; i++) {
        if (!d->tab[i].used) {
            d->tab[i].used = 1;
            d->tab[i].stream = stream;
            d->tab[i].slot = slot;
            d->tab[i].last = n;
            return;
        }
    }
}

static uint32_t dmrd_stream(const uint8_t *f)
{
    return ((uint32_t)f[16] << 24) | ((uint32_t)f[17] << 16) |
           ((uint32_t)f[18] << 8) | f[19];
}

static char master_text[64];
static char router_text[64];
static time_t started_at;

/* Rufe ueber die Bruecke: Quelle, Ziel, Frames und die Zeitspanne.
 * Ein DMR-Sprachframe kommt alle 60 ms; aus der Spanne ergibt sich die
 * erwartete Framezahl.  Damit laesst sich auch fuer fremde Talkgroups sagen,
 * wie es um die Strecke steht - dort gibt es keinen Zaehler im Protokoll. */
#define CALL_SLOTS 32
struct call_slot {
    uint32_t src, dst;
    uint64_t frames;
    uint64_t gaps;          /* echte Verluste aus der Sequenznummer */
    uint64_t first_ms, last_ms;
    int individual;
    int have_seq;
    uint8_t last_seq;
};
static struct call_slot calls[CALL_SLOTS];

static void call_note(uint32_t src, uint32_t dst, int individual,
                      uint8_t seq_field)
{
    uint64_t now = now_ms();
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < CALL_SLOTS; i++) {
        if (calls[i].frames && calls[i].src == src && calls[i].dst == dst) {
            calls[i].frames++;
            calls[i].last_ms = now;
            calls[i].individual = individual;
            /* Verluste aus der Sequenz zaehlen, nicht aus der Zeit: ein
             * Talkgroup-Ruf ist nicht durchgehend, aus der Spanne laesst
             * sich keine erwartete Framezahl ableiten (das erzeugte
             * Phantomverluste von 50 % und mehr). */
            /* IPSC2 zaehlt die Sequenz als ganzes Byte (0..255), ein
             * Kopf-Rahmen teilt sich die Nummer mit dem folgenden
             * Sprachrahmen.  Also: delta 0 = Kopf/Doppel (ignorieren),
             * delta 1 = in Ordnung, delta 2..127 = Verlust, sonst Neustart. */
            uint8_t n = seq_field;
            if (!calls[i].have_seq) {
                calls[i].last_seq = n;
                calls[i].have_seq = 1;
            } else {
                int delta = (int)((uint8_t)(n - calls[i].last_seq));
                if (delta == 1) {
                    calls[i].last_seq = n;
                } else if (delta > 1 && delta < 128) {
                    calls[i].gaps += (uint64_t)(delta - 1);
                    calls[i].last_seq = n;
                } else if (delta > 128) {
                    calls[i].last_seq = n;      /* Ruecksprung: neuer Ruf */
                }
            }
            return;
        }
        if (!calls[i].frames && free_slot < 0)
            free_slot = i;
        if (calls[i].last_ms < calls[oldest].last_ms)
            oldest = i;
    }
    int i = free_slot >= 0 ? free_slot : oldest;
    calls[i].src = src;
    calls[i].dst = dst;
    calls[i].frames = 1;
    calls[i].gaps = 0;
    calls[i].first_ms = now;
    calls[i].last_ms = now;
    calls[i].individual = individual;
    calls[i].last_seq = seq_field;
    calls[i].have_seq = 1;
}

static void send_to_router(uint32_t src, uint32_t tg, const uint8_t *dmrd)
{
    if (echo_recent(dmrd)) {
        stats.dropped++;
        return;
    }

    uint8_t packet[DR_HEADER_LEN + 64];
    encode_header(packet, DR_TYPE_DMR, 0, src, tg, 55);
    memcpy(packet + DR_HEADER_LEN, dmrd, 55);
    ssize_t n = sendto(router_socket, packet, DR_HEADER_LEN + 55, 0,
                       (struct sockaddr *)&router_addr, sizeof(router_addr));
    if (n < 0) {
        stats.dropped++;
        return;
    }
    stats.to_router++;
}

static void send_heartbeat(void)
{
    uint8_t buf[5];
    buf[0] = 0x96;
    write_be32(buf + 1, peer_id);
    if (sendto(master_socket, buf, 5, 0, (struct sockaddr *)&master_addr,
               sizeof(master_addr)) > 0)
        stats.hb_sent++;
}

/* The outbound voice header is learned from the first inbound burst.  Persist
 * it so a restart does not need a fresh call from the master before the
 * return direction works. */
#define HDR_FILE "/var/tmp/dmrinterlink.hdr"

struct hdr_file {
    uint32_t magic;
    uint8_t  len;
    uint8_t  tmpl[IPSC_TMPL_MAX];
    uint8_t  src[3];
    uint8_t  dst[3];
    uint32_t ts;
    uint8_t  hlen;
    uint8_t  htmpl[IPSC_TMPL_MAX];
    uint8_t  hsrc[3];
    uint8_t  hdst[3];
};

static void hdr_save(void)
{
    struct hdr_file h;
    memset(&h, 0, sizeof(h));
    h.magic = 0x44494c4bu;            /* "DILK" */
    h.len = (uint8_t)ipsc_tmpl_len;
    memcpy(h.tmpl, ipsc_tmpl, sizeof(h.tmpl));
    memcpy(h.src, ipsc_tmpl_src, 3);
    memcpy(h.dst, ipsc_tmpl_dst, 3);
    h.ts = ipsc_tmpl_ts;
    h.hlen = (uint8_t)ipsc_hdr_tmpl_len;
    memcpy(h.htmpl, ipsc_hdr_tmpl, sizeof(h.htmpl));
    memcpy(h.hsrc, ipsc_hdr_src, 3);
    memcpy(h.hdst, ipsc_hdr_dst, 3);
    FILE *f = fopen(HDR_FILE, "wb");
    if (!f)
        return;
    fwrite(&h, 1, sizeof(h), f);
    fclose(f);
}

static void hdr_load(void)
{
    struct hdr_file h;
    FILE *f = fopen(HDR_FILE, "rb");
    if (!f)
        return;
    if (fread(&h, 1, sizeof(h), f) == sizeof(h) && h.magic == 0x44494c4bu &&
        h.len >= 53 && h.len <= IPSC_TMPL_MAX) {
        ipsc_tmpl_len = h.len;
        memcpy(ipsc_tmpl, h.tmpl, sizeof(ipsc_tmpl));
        memcpy(ipsc_tmpl_src, h.src, 3);
        memcpy(ipsc_tmpl_dst, h.dst, 3);
        ipsc_tmpl_ts = h.ts;
        ipsc_ts = h.ts;
        if (h.hlen >= 53 && h.hlen <= IPSC_TMPL_MAX) {
            ipsc_hdr_tmpl_len = h.hlen;
            memcpy(ipsc_hdr_tmpl, h.htmpl, sizeof(ipsc_hdr_tmpl));
            memcpy(ipsc_hdr_src, h.hsrc, 3);
            memcpy(ipsc_hdr_dst, h.hdst, 3);
        }
        ipsc_hdr_valid = 1;
        if (verbose)
            fprintf(stderr, "dmrinterlink: burst template loaded from %s\n", HDR_FILE);
    }
    fclose(f);
}

static void announce_tgs(void)
{
    /* Subscriber IDs heard from the master expire after a while. */
    time_t now = time(NULL);
    int keep = 0;
    for (int i = 0; i < user_count; i++)
        if (now - user_list[i].last <= USER_TTL_SECONDS)
            user_list[keep++] = user_list[i];
    user_count = keep;

    int total = tg_count + user_count;
    if (!total)
        return;
    uint8_t payload[9 + 1 + 10 * (MAX_TGS + MAX_USERS)];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;
    size_t offset = 9;
    payload[offset++] = (uint8_t)total;
    for (int i = 0; i < tg_count; i++) {
        write_be64(payload + offset, tg_list[i]);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;
        offset += 10;
    }
    /* learned subscriber IDs, so they can be called back directly */
    for (int i = 0; i < user_count; i++) {
        write_be64(payload + offset, user_list[i].id);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;
        offset += 10;
    }
    write_be32(payload, 0x4452494cu);      /* origin "DRIL" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    encode_header(packet, DR_TYPE_ROUTING, 0, 0, 0, (uint32_t)offset);
    write_be32(packet + 28, 0x4452494cu);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    if (sendto(router_socket, packet, DR_HEADER_LEN + offset, 0,
               (struct sockaddr *)&router_addr, sizeof(router_addr)) > 0)
        stats.announces++;
    if (verbose)
        fprintf(stderr, "dmrinterlink: announced %d TGs, %d IDs\n",
                tg_count, user_count);
}

/* Remember a subscriber heard from the master and re-announce right away. */
static void user_learn(uint32_t id)
{
    if (!id)
        return;
    time_t now = time(NULL);
    for (int i = 0; i < user_count; i++)
        if (user_list[i].id == id) {
            user_list[i].last = now;
            return;
        }
    if (user_count >= MAX_USERS)
        return;
    user_list[user_count].id = id;
    user_list[user_count].last = now;
    user_count++;
    if (verbose)
        fprintf(stderr, "dmrinterlink: learned id %u\n", id);
    announce_tgs();
}

/* DMRD frame (55 byte) -> IPSC2 voice burst (66 byte) */
/* Baut aus einer gelernten Vorlage einen ausgehenden Rahmen.  Kopf- und
 * Sprachrahmen unterscheiden sich nur in Byte 19 und im Nutzteil: beim
 * Kopf bleibt der Nutzteil (die Signalisierung) aus der Vorlage stehen. */
static int ipsc_build(const uint8_t *tmpl, size_t tlen, const uint8_t *d,
                      const uint8_t *tsrc, const uint8_t *tdst,
                      int is_header, uint8_t *out, size_t *out_len)
{
    if (tlen < 53)
        return -1;

    size_t len = tlen;
    memcpy(out, tmpl, len);

    int priv  = (d[15] & 0x40) != 0;
    int slot2 = (d[15] & 0x80) != 0;

    out[0] = (uint8_t)(priv ? (slot2 ? 0x84 : 0x81) : 0x80);
    out[5] = 0x01;
    memcpy(out + 6, d + 5, 6);            /* Quelle + Ziel */
    memcpy(out + 12, d + 16, 4);          /* Stream */
    out[17] = (uint8_t)(slot2 ? 0x20 : 0x00);
    out[18] = 0x80;
    out[19] = (uint8_t)(is_header ? 0xdd : 0x5d);

    /* Der Kopf-Rahmen gehoert zum selben Zeitpunkt wie der erste
     * Sprachrahmen, deshalb zaehlen nur Sprachrahmen den Takt hoch. */
    if (!is_header) {
        ipsc_seq++;
        ipsc_ts += 480;                   /* 480 x 125 us = 60 ms */
    }
    out[21] = ipsc_seq;
    out[22] = tmpl[22];
    out[23] = (uint8_t)((ipsc_ts >> 16) & 0xff);
    out[24] = (uint8_t)((ipsc_ts >> 8) & 0xff);
    out[25] = (uint8_t)(ipsc_ts & 0xff);

    if (!is_header) {
        uint8_t payload20[20];
        dmr_payload_to_ipsc(d + 20, payload20);
        out[31] = 20;
        memcpy(out + 33, payload20, 19);  /* 152 Bit Nutzdaten */
        out[52] = tmpl[52];               /* letztes Byte ist Kennung */
    }

    /* Im Abschlussblock steht die Adressierung noch einmal. */
    for (size_t i = 53; i + 3 <= len; i++) {
        if (memcmp(tmpl + i, tdst, 3) == 0)
            memcpy(out + i, d + 8, 3);
        else if (memcmp(tmpl + i, tsrc, 3) == 0)
            memcpy(out + i, d + 5, 3);
    }

    *out_len = len;
    return 0;
}

static int dmrd_to_ipsc(const uint8_t *d, uint8_t *out, size_t *out_len)
{
    if (!ipsc_hdr_valid) {
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "dmrinterlink: no voice burst seen yet - outbound "
                            "voice waits for one inbound burst\n");
        }
        return -1;
    }
    return ipsc_build(ipsc_tmpl, ipsc_tmpl_len, d,
                      ipsc_tmpl_src, ipsc_tmpl_dst, 0, out, out_len);
}

/* Kopf-Rahmen am Rufanfang.  Gibt -1 zurueck, wenn noch keine Vorlage da ist. */
static int ipsc_build_header(const uint8_t *d, uint8_t *out, size_t *out_len)
{
    if (!ipsc_hdr_tmpl_len)
        return -1;
    return ipsc_build(ipsc_hdr_tmpl, ipsc_hdr_tmpl_len, d,
                      ipsc_hdr_src, ipsc_hdr_dst, 1, out, out_len);
}

static int month_from_date(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    for (int i = 0; i < 12; i++)
        if (!strncmp(__DATE__, months + i * 3, 3))
            return i + 1;
    return 1;
}

static void send_router_heartbeat(void)
{
    char info[64];
    snprintf(info, sizeof(info), "dmrinterlink 1.0 %04d-%02d-%02d %s",
             atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
    /* Typen fuer den Router: nur diese bekommt das Programm */
    size_t len = strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|32"); }
    len = strlen(info);
    uint8_t packet[DR_HEADER_LEN + 64];
    encode_header(packet, DR_TYPE_HEARTBEAT, 0, 0, 0, (uint32_t)len);
    write_be32(packet + 28, 0x4452494cu);   /* origin "DRIL" */
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, info, len);
    if (sendto(router_socket, packet, DR_HEADER_LEN + len, 0,
               (struct sockaddr *)&router_addr, sizeof(router_addr)) > 0)
        stats.router_hb++;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --master <host:port> --id <dmr-id> --router <host:port> [options]\n"
        "  --master   IPSC2 interlink endpoint (usually port 50020)\n"
        "  --id       interlink peer id (must exist in the remote key file)\n"
        "  --router   datarouter data endpoint\n"
        "  --udp      router transport is UDP (default)\n"
        "  --tcp      router transport is TCP\n"
        "  --local-port <port>  bind the master socket to a fixed port\n"
        "  --tg <list>  talkgroups to subscribe (comma separated)\n"
        "  --api <port>    web statistics and /api/status (default 8031, 0 off)\n"        "  --dump <n>      hex dump the first n inbound bursts\n"
        "  --verbose  per frame logging\n", prog);
}

static int parse_addr(const char *text, struct sockaddr_in *out, int default_port)
{
    char host[128];
    const char *colon = strrchr(text, ':');
    int port = default_port;
    size_t len;
    if (!colon)
        return -1;
    len = (size_t)(colon - text);
    if (len >= sizeof(host))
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


/* ---- Web-API und Statistikseite --------------------------------------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"dmrinterlink\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"master\":\"%s\",", master_text);
        webapi_addf(b, "\"router\":\"%s\",", router_text);
        webapi_addf(b, "\"voice_rx\":%llu,\"voice_tx\":%llu,",
                    (unsigned long long)stats.voice_rx,
                    (unsigned long long)stats.voice_tx);
        webapi_addf(b, "\"to_router\":%llu,\"from_router\":%llu,",
                    (unsigned long long)stats.to_router,
                    (unsigned long long)seq_tx.frames);
        webapi_addf(b, "\"dropped\":%llu,\"tx_fail\":%llu,\"not_voice\":%llu,",
                    (unsigned long long)stats.dropped,
                    (unsigned long long)stats.tx_fail,
                    (unsigned long long)stats.not_voice);
        webapi_addf(b, "\"rx_frames\":%llu,", (unsigned long long)seq_rx.frames);
        webapi_addf(b, "\"tx_frames\":%llu,\"tx_gaps\":%llu,\"tx_dups\":%llu,",
                    (unsigned long long)seq_tx.frames,
                    (unsigned long long)seq_tx.gaps,
                    (unsigned long long)seq_tx.dups);
        webapi_addf(b, "\"talkgroups\":%d,", tg_count);
        webapi_add(b, "\"calls\":[");
        int written = 0;
        for (int i = 0; i < CALL_SLOTS; i++) {
            if (!calls[i].frames)
                continue;
            uint64_t span = calls[i].last_ms - calls[i].first_ms;
            uint64_t expect = calls[i].frames + calls[i].gaps;
            int loss = 0;
            if (expect > 0)
                loss = (int)(calls[i].gaps * 100 / expect);
            webapi_addf(b, "%s{\"src\":%u,\"dst\":%u,\"frames\":%llu,"
                        "\"expected\":%llu,\"loss\":%d,"
                        "\"individual\":%d,\"span\":%.1f,\"age\":%ld}",
                        written ? "," : "", calls[i].src, calls[i].dst,
                        (unsigned long long)calls[i].frames,
                        (unsigned long long)expect, loss,
                        calls[i].individual, (double)span / 1000.0,
                        (long)((now_ms() - calls[i].last_ms) / 1000));
            written++;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *master_arg = NULL, *router_arg = NULL;
    int local_port = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--master") && i + 1 < argc)
            master_arg = argv[++i];
        else if (!strcmp(argv[i], "--router") && i + 1 < argc)
            router_arg = argv[++i];
        else if (!strcmp(argv[i], "--id") && i + 1 < argc)
            peer_id = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--local-port") && i + 1 < argc)
            local_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tg") && i + 1 < argc) {
            char *list = argv[++i];
            char *p = list;
            while (*p && tg_count < MAX_TGS) {
                tg_list[tg_count++] = (uint32_t)strtoul(p, &p, 10);
                if (*p == ',') p++;
                else break;
            }
        }
        else if (!strcmp(argv[i], "--udp"))
            router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp"))
            router_use_tcp = 1;
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
            dump_left = atoi(argv[++i]);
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

    /* Adressen fuer die Statistik merken, API starten */
    snprintf(master_text, sizeof(master_text), "%s",
             master_arg ? master_arg : "-");
    snprintf(router_text, sizeof(router_text), "%s",
             router_arg ? router_arg : "-");
    started_at = time(NULL);
    if (api_port) {
        webapi_set_endpoints("\"/api/status\"");
        webapi_start("dmrinterlink", api_port, api_handler);
    }

    if (!master_arg || !router_arg) {
        usage(argv[0]);
        return 1;
    }
    if (parse_addr(master_arg, &master_addr, 50020) < 0 ||
        parse_addr(router_arg, &router_addr, 4500) < 0) {
        fprintf(stderr, "dmrinterlink: bad address\n");
        return 1;
    }

    master_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (master_socket < 0) {
        perror("socket");
        return 1;
    }
    if (local_port) {
        struct sockaddr_in local;
        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons((uint16_t)local_port);
        if (bind(master_socket, (struct sockaddr *)&local, sizeof(local)) < 0) {
            perror("bind");
            return 1;
        }
    }

    if (router_connect() < 0)
        fprintf(stderr, "dmrinterlink: router not reachable, will retry\n");

    signal(SIGPIPE, SIG_IGN);
    char m_ip[32], r_ip[32];
    inet_ntop(AF_INET, &master_addr.sin_addr, m_ip, sizeof(m_ip));
    inet_ntop(AF_INET, &router_addr.sin_addr, r_ip, sizeof(r_ip));
    fprintf(stderr, "dmrinterlink: id %u -> %s:%u, router %s:%u, heartbeat %d ms\n",
            peer_id, m_ip, ntohs(master_addr.sin_port),
            r_ip, ntohs(router_addr.sin_port), HB_INTERVAL_MS);

    uint64_t started = now_ms();
    uint64_t next_hb = started;
    uint64_t next_router_hb = started;
    ambe_init();
    hdr_load();
    uint64_t next_announce = started;
    uint64_t next_stats = started + 30000;
    last_rx_ms = started;

    for (;;) {
        uint64_t now = now_ms();
        if (now >= next_hb) {
            send_heartbeat();
            next_hb = now + HB_INTERVAL_MS;
        }
        if (now >= next_router_hb) {
            send_router_heartbeat();
            next_router_hb = now + 10000;
        }
        if (now >= next_announce) {
            announce_tgs();
            next_announce = now + 10000;
        }
        if (now >= next_stats) {
            fprintf(stderr, "dmrinterlink: hb rx=%llu tx=%llu voice=%llu "
                    "router=%llu rhb=%llu ann=%llu vtx=%llu txf=%llu "
                    "drop=%llu silence=%llus\n",
                    (unsigned long long)stats.hb_rx,
                    (unsigned long long)stats.hb_sent,
                    (unsigned long long)stats.voice_rx,
                    (unsigned long long)stats.to_router,
                    (unsigned long long)stats.router_hb,
                    (unsigned long long)stats.announces,
                    (unsigned long long)stats.voice_tx,
                    (unsigned long long)stats.tx_fail,
                    (unsigned long long)stats.dropped,
                    (unsigned long long)((now - last_rx_ms) / 1000));
            next_stats = now + 30000;
        }

        if (router_socket < 0 && now - last_router_try >= 10000) {
            last_router_try = now;
            if (router_connect() == 0 && verbose)
                fprintf(stderr, "dmrinterlink: router connected\n");
        }

        struct pollfd pfd[2];
        pfd[0].fd = master_socket;
        pfd[0].events = POLLIN;
        pfd[1].fd = router_socket;
        pfd[1].events = POLLIN;
        int wait_ms = (int)(next_hb - now);
        if (wait_ms < 0) wait_ms = 0;
        if (wait_ms > 1000) wait_ms = 1000;
        int rc = poll(pfd, 2, wait_ms);
        if (rc <= 0)
            continue;

        /* ---- router -> IPSC2 (transmit direction) ---- */
        if (pfd[1].revents & POLLIN) {
            uint8_t pkt[1600];
            ssize_t rn = recv(router_socket, pkt, sizeof(pkt), 0);
            if (rn <= 0) {
                close(router_socket);
                router_socket = -1;
                last_router_try = now;
                continue;
            }
            if (rn >= (ssize_t)(DR_HEADER_LEN + 55) &&
                memcmp(pkt, "DRTR", 4) == 0 && pkt[5] == DR_TYPE_DMR) {
                uint32_t plen = ((uint32_t)pkt[48] << 24) | ((uint32_t)pkt[49] << 16) |
                                ((uint32_t)pkt[50] << 8) | pkt[51];
                if (plen >= 55) {
                    uint8_t frame[66];
                    size_t flen = 0;
                    const uint8_t *in = pkt + DR_HEADER_LEN;
                    seq_observe(&seq_tx, dmrd_stream(in), in[15]);
                    /* Am Rufanfang einmal den Kopf-Rahmen voranstellen. */
                    uint32_t tx_stream = ((uint32_t)in[16] << 24) |
                                         ((uint32_t)in[17] << 16) |
                                         ((uint32_t)in[18] << 8) | in[19];
                    if ((!have_tx_stream || tx_stream != last_tx_stream)) {
                        uint8_t hframe[96];
                        size_t hlen = 0;
                        if (ipsc_build_header(in, hframe, &hlen) == 0) {
                            if (sendto(master_socket, hframe, hlen, 0,
                                       (struct sockaddr *)&master_addr,
                                       sizeof(master_addr)) > 0)
                                stats.voice_tx++;
                        }
                        last_tx_stream = tx_stream;
                        have_tx_stream = 1;
                    }

                    if (dmrd_to_ipsc(in, frame, &flen) < 0) {
                        stats.tx_fail++;
                    } else if (sendto(master_socket, frame, flen, 0,
                                      (struct sockaddr *)&master_addr,
                                      sizeof(master_addr)) > 0) {
                        echo_remember(pkt + DR_HEADER_LEN);
                        stats.voice_tx++;
                        if (verbose)
                            fprintf(stderr, "dmrinterlink: tx tg=%u\n",
                                    ((uint32_t)frame[9] << 16) |
                                    ((uint32_t)frame[10] << 8) | frame[11]);
                    } else {
                        stats.tx_fail++;
                    }
                }
            }
            continue;
        }

        uint8_t buf[1500];
        ssize_t n = recv(master_socket, buf, sizeof(buf), 0);
        if (n <= 0)
            continue;
        last_rx_ms = now_ms();

        if (dump_left > 0) {
            dump_left--;
            fprintf(stderr, "dump type=%02x len=%zd\n", buf[0], n);
            for (ssize_t o = 0; o < n; o += 16) {
                fprintf(stderr, "  %04zd:", o);
                for (ssize_t k = o; k < o + 16 && k < n; k++)
                    fprintf(stderr, " %02x", buf[k]);
                fprintf(stderr, "\n");
            }
        }

        switch (buf[0]) {
        case 0x97:
            stats.hb_rx++;
            break;
        case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: {
            uint8_t dmrd[55];
            uint32_t src = 0, tg = 0;
            if (ipsc_to_dmrd(buf, (size_t)n, dmrd, &src, &tg) < 0) {
                stats.dropped++;
                break;
            }
            stats.voice_rx++;
            /* Messung: IPSC2 liefert keinen brauchbaren Frame-Zaehler. Byte 5
             * bleibt 0, und Byte 1..4 ist die Repeater-ID (konstant).  In
             * dieser Richtung wird daher nur gezaehlt, nicht auf Luecken
             * geprueft - sonst entstehen lauter falsche Doppel. */
            seq_rx.frames++;
            /* Kopf-Rahmen (0xdd) getrennt merken: er traegt die
             * Signalisierung und wird am Rufanfang gesendet. */
            if (!ipsc_hdr_tmpl_len && n >= 53 && buf[18] == 0x80 && buf[19] == 0xdd) {
                ipsc_hdr_tmpl_len = (size_t)n <= IPSC_TMPL_MAX ? (size_t)n : IPSC_TMPL_MAX;
                memcpy(ipsc_hdr_tmpl, buf, ipsc_hdr_tmpl_len);
                memcpy(ipsc_hdr_src, buf + 6, 3);
                memcpy(ipsc_hdr_dst, buf + 9, 3);
                hdr_save();
                if (verbose)
                    fprintf(stderr, "dmrinterlink: learned header template (%zu byte)\n",
                            ipsc_hdr_tmpl_len);
            }

            /* Als Sprachvorlage nur einen echten Sprachrahmen nehmen. */
            if (!ipsc_hdr_valid && n >= 53 && buf[18] == 0x80 && buf[19] == 0x5d) {
                ipsc_tmpl_len = (size_t)n <= IPSC_TMPL_MAX ? (size_t)n : IPSC_TMPL_MAX;
                memcpy(ipsc_tmpl, buf, ipsc_tmpl_len);
                memcpy(ipsc_tmpl_src, buf + 6, 3);
                memcpy(ipsc_tmpl_dst, buf + 9, 3);
                ipsc_tmpl_ts = ((uint32_t)buf[23] << 16) | ((uint32_t)buf[24] << 8) | buf[25];
                ipsc_ts = ipsc_tmpl_ts;
                ipsc_seq = buf[21];
                ipsc_hdr_valid = 1;
                hdr_save();
                if (verbose)
                    fprintf(stderr, "dmrinterlink: learned burst template (%zu byte, saved)\n",
                            ipsc_tmpl_len);
            }
            user_learn(src);
            int individual = (buf[0] == 0x81 || buf[0] == 0x84);
            if (tg_filter && tg != tg_filter && !individual)
                break;
            call_note(src, tg, individual, (uint8_t)buf[21]);
            /* Nur echte Sprachrahmen tragen AMBE-Daten bei Byte 33.  Der
             * Kopf-Rahmen (0xdd) enthaelt die Signalisierung, ein anderer
             * Aufbau.  Er wird nicht als Sprache umgesetzt. */
            if (n >= 53 && !(buf[18] == 0x80 && buf[19] == 0x5d)) {
                stats.not_voice++;
                break;
            }
            send_to_router(src, tg, dmrd);
            if (verbose)
                fprintf(stderr, "dmrinterlink: voice src=%u tg=%u len=%zd slot=%s\n",
                        src, tg, n, (buf[17] & 0x20) ? "TS2" : "TS1");
            break;
        }
        default:
            break;
        }
    }
    return 0;
}
