/*
 * dstarsserver - D-Star-Reflektor fuer den datarouter
 *
 * Nimmt Clients ueber DExtra (Standardport 30001) und DCS (30051) an und
 * schickt jeden Rahmen als DRTR Typ 33 in den Router.  Was aus dem Router
 * kommt, geht an alle Clients des betroffenen Moduls.
 *
 * Wire-Formate (DExtra/DCS):
 *
 *   DExtra Kopf   56 Byte: "DSVT" 10 .. 20, Stream bei 12, Kopf ab 15
 *   DExtra Rahmen 27 Byte: "DSVT" 20 .. 20, Stream bei 12, Flags 14, Daten 15
 *   DExtra Alive   9 Byte: Rufzeichen
 *   DCS          100 Byte: "0001", Kopf 4..42 (39 Byte), Stream 43, Flags 45,
 *                          Daten 46..57, Rest Null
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

#include "dstar.h"
#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_ORIGIN            0x44535452u      /* "DSTR" */

#define MAX_CLIENTS          64
#define CLIENT_TIMEOUT_MS    90000
#define DEXTRA_HEADER_LEN    56
#define DEXTRA_FRAME_LEN     27
#define DEXTRA_ALIVE_LEN     9
#define DCS_PACKET_LEN       100
#define DCS_HEADER_OFF       4
#define DCS_STREAM_OFF       43
#define DCS_FLAG_OFF         45
#define DCS_FRAME_OFF        46

enum { PROTO_DEXTRA = 0, PROTO_DCS = 1, PROTO_DMR = 2, PROTO_PEER = 3 };

struct client {
    int used;
    int proto;
    char callsign[DSTAR_CALLSIGN_LEN + 1];
    char module;
    struct sockaddr_in addr;
    uint64_t last_ms;
    uint64_t next_keepalive;
    uint32_t rx_frames;     /* Sprachrahmen von diesem Client */
    uint32_t tx_frames;     /* Sprachrahmen an diesen Client */
};

static struct client clients[MAX_CLIENTS];
static int dextra_socket = -1, dcs_socket = -1, router_socket = -1;
static struct sockaddr_in router_addr;
static int router_use_tcp = 1;
static uint16_t api_port = 8033;
static int verbose;
static int debug_bad_left = 20;
static int dump_left = 6;      /* erste Rahmen im Hexdump */    /* --debug: erste verworfene Pakete zeigen */
static char modules[27] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static char reflector_call[9] = "XLX030";
static time_t started_at;
static uint64_t packet_id = 1;
static uint32_t announce_seq;
static char router_text[64];

static struct {
    uint64_t rx_header, rx_frame, rx_last, rx_alive, rx_bad;
    uint64_t tx_header, tx_frame, tx_last, tx_alive, tx_fail;
    uint64_t announces, drops, rx_connect, tx_connect, router_hb, keepalives;
} stats;

/* Rucklauf: eigene Streams merken, damit der Absender sein Echo nicht hoert */
struct echo_slot {
    uint16_t stream;
    struct sockaddr_in addr;
    int proto;
    uint64_t when;
};
static struct echo_slot echoes[64];
static int echo_next;

static uint64_t now_ms(void);   /* Definition weiter unten */

/* Je Stream merken, wann zuletzt ein Rahmen kam: daraus ergibt sich, ob
 * ein Rahmen mit Zaehler 0 einen neuen Ruf beginnt oder nur der 21er-Zyklus
 * weiterlaeuft. */
static struct { uint16_t stream; uint64_t when; int used; } callm[32];
static int callm_next;

static int call_is_new(uint16_t stream)
{
    uint64_t now = now_ms();
    for (int i = 0; i < 32; i++) {
        if (!callm[i].used || callm[i].stream != stream)
            continue;
        int neu = (now - callm[i].when) > 1000;
        callm[i].when = now;
        return neu;
    }
    callm[callm_next].stream = stream;
    callm[callm_next].when = now;
    callm[callm_next].used = 1;
    callm_next = (callm_next + 1) % 32;
    return 1;
}

static void call_touch(uint16_t stream)
{
    uint64_t now = now_ms();
    for (int i = 0; i < 32; i++)
        if (callm[i].used && callm[i].stream == stream) {
            callm[i].when = now;
            return;
        }
}

static void echo_touch(uint16_t stream, int proto, const struct sockaddr_in *addr)
{
    echoes[echo_next].stream = stream;
    echoes[echo_next].addr = *addr;
    echoes[echo_next].proto = proto;
    echoes[echo_next].when = now_ms();
    echo_next = (echo_next + 1) % 64;
}

static void fanout(int kind, char module, uint16_t stream,
                   const uint8_t *frame, const uint8_t *hdr,
                   int counter_in, const struct sockaddr_in *origin);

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

/* Rufzeichen des Reflektors je Protokoll: DCS030, XRF030. */
static void proto_call(int proto, char out[8])
{
    memset(out, ' ', 8);
    const char *pfx = (proto == PROTO_DCS) ? "DCS" : "XRF";
    memcpy(out, pfx, 3);
    const char *num = reflector_call;
    size_t len = strlen(num);
    if (len >= 3)
        memcpy(out + 3, num + len - 3, 3);
    else
        memcpy(out + 3, "030", 3);
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* ---------- Letzte Aktivitaet ---------- */

#define MAX_HEARD 100
struct heard_entry {
    char callsign[DSTAR_CALLSIGN_LEN + 1];
    char module;
    uint8_t proto;
    time_t when;
};
static struct heard_entry heard[MAX_HEARD];
static int heard_next;

static void heard_note(const char *callsign, char module, uint8_t proto)
{
    if (!callsign || !callsign[0])
        return;

    /* Rufzeichen ohne Fuellzeichen vergleichen, sonst entstehen Doppel. */
    char norm[DSTAR_CALLSIGN_LEN + 1];
    snprintf(norm, sizeof(norm), "%.8s", callsign);
    for (int i = DSTAR_CALLSIGN_LEN - 1; i >= 0 && norm[i] == ' '; i--)
        norm[i] = 0;
    if (!norm[0])
        return;

    time_t now = time(NULL);
    for (int i = 0; i < MAX_HEARD; i++) {
        if (!heard[i].when)
            continue;
        if (!strcmp(heard[i].callsign, norm) &&
            heard[i].module == module && now - heard[i].when < 60) {
            heard[i].when = now;
            return;
        }
    }
    struct heard_entry *h = &heard[heard_next];
    memset(h, 0, sizeof(*h));
    snprintf(h->callsign, sizeof(h->callsign), "%s", norm);
    h->module = module;
    h->proto = proto;
    h->when = now;
    heard_next = (heard_next + 1) % MAX_HEARD;
}

/* ---------- Clients ---------- */

/* Ein Client wird ueber seine IP erkannt, nicht ueber den Quellport:
 * DCS-Clients kommen nach jeder Neuverbindung von einem anderen Port, und
 * dann entstehen sonst Doppel-Eintraege fuer denselben Funker. */
static struct client *client_find(const struct sockaddr_in *addr, int proto)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used && clients[i].proto == proto &&
            clients[i].addr.sin_addr.s_addr == addr->sin_addr.s_addr)
            return &clients[i];
    return NULL;
}

static struct client *client_touch(const struct sockaddr_in *addr, int proto)
{
    struct client *c = client_find(addr, proto);
    if (c) {
        c->last_ms = now_ms();
        c->addr = *addr;                 /* neuen Port uebernehmen */
        c->next_keepalive = 0;
        return c;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].used)
            continue;
        memset(&clients[i], 0, sizeof(clients[i]));
        clients[i].used = 1;
        clients[i].proto = proto;
        clients[i].addr = *addr;
        clients[i].last_ms = now_ms();
        return &clients[i];
    }
    return NULL;
}

/* Der Reflektor haelt die Verbindung selbst am Leben: DCS alle 5 s,
 * DExtra alle 10 s - wie im Referenzserver.  Ohne das melden sich Clients
 * staendig neu an. */
static void clients_keepalive(void)
{
    uint64_t now = now_ms();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (!c->used)
            continue;
        if (c->next_keepalive && now < c->next_keepalive)
            continue;
        c->next_keepalive = now + (c->proto == PROTO_DCS ? 5000 : 10000);

        char call[8];
        proto_call(c->proto, call);
        if (c->proto == PROTO_DEXTRA) {
            if (dextra_socket >= 0)
                sendto(dextra_socket, call, 8, 0, (struct sockaddr *)&c->addr,
                       sizeof(c->addr));
        } else {
            if (dcs_socket < 0)
                continue;
            uint8_t ka[32];
            memset(ka, 0, sizeof(ka));
            memcpy(ka, call, 8);
            ka[8] = 0;
            sendto(dcs_socket, ka, 9, 0, (struct sockaddr *)&c->addr, sizeof(c->addr));

            /* zweite Form: Reflektor + Modul + Rufzeichen + Module + Kennung */
            memset(ka, 0, sizeof(ka));
            memcpy(ka, call, 7);
            ka[7] = (uint8_t)(c->module ? c->module : ' ');
            ka[8] = ' ';
            char cc[8];
            memset(cc, ' ', 8);
            for (int k = 0; k < 7 && c->callsign[k]; k++)
                cc[k] = c->callsign[k];
            memcpy(ka + 9, cc, 7);
            ka[16] = (uint8_t)(c->module ? c->module : ' ');
            ka[17] = (uint8_t)(c->module ? c->module : ' ');
            ka[18] = 0x0A; ka[19] = 0x00; ka[20] = 0x20; ka[21] = 0x20;
            sendto(dcs_socket, ka, 22, 0, (struct sockaddr *)&c->addr, sizeof(c->addr));
        }
        stats.keepalives++;
    }
}

static void clients_expire(void)
{
    uint64_t now = now_ms();
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used && now - clients[i].last_ms > CLIENT_TIMEOUT_MS) {
            if (verbose)
                fprintf(stderr, "dstarsserver: %s Modul %c abgelaufen\n",
                        clients[i].callsign, clients[i].module);
            clients[i].used = 0;
        }
}

/* ---------- Router ---------- */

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
    snprintf(info, sizeof(info), "dstarsserver 1.0 %04d-%02d-%02d %s",
             atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
    /* Typen fuer den Router: nur diese bekommt das Programm */
    size_t len = strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|33"); }
    len = strlen(info);
    uint8_t packet[DR_HEADER_LEN + 64];
    encode_header(packet, DR_TYPE_HEARTBEAT, 0, 0, 0, (uint32_t)len);
    write_be32(packet + 28, 0x44535352u);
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
    ssize_t n = sendto(router_socket, packet, DR_HEADER_LEN + len, 0,
                       (struct sockaddr *)&router_addr, sizeof(router_addr));
    return n < 0 ? -1 : 0;
}

static void announce_modules(void)
{
    if (router_socket < 0 || !modules[0])
        return;
    int count = (int)strlen(modules);
    uint8_t payload[9 + 1 + 10 * 26];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;
    size_t offset = 9;
    payload[offset++] = (uint8_t)count;
    for (int i = 0; i < count; i++) {
        write_be64(payload + offset, (uint64_t)(unsigned char)modules[i]);
        payload[offset + 8] = DR_TYPE_DSTAR;
        payload[offset + 9] = 0;
        offset += 10;
    }
    write_be32(payload, 0x44535352u);      /* "DSSR" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    encode_header(packet, DR_TYPE_ROUTING, 0, 0, 0, (uint32_t)offset);
    write_be32(packet + 28, 0x44535352u);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    if (sendto(router_socket, packet, DR_HEADER_LEN + offset, 0,
               (struct sockaddr *)&router_addr, sizeof(router_addr)) > 0)
        stats.announces++;
}

/* ---------- Typ 33 senden ---------- */

static void send_to_router(int kind, char module, uint16_t stream,
                           const uint8_t *frame12, const uint8_t *header41)
{
    uint8_t payload[DS_PAYLOAD_BASE + DSTAR_HEADER_LEN];
    size_t len = DS_PAYLOAD_BASE;
    memset(payload, 0, sizeof(payload));
    payload[0] = (uint8_t)kind;
    payload[1] = (uint8_t)module;
    payload[2] = (uint8_t)(stream >> 8);
    payload[3] = (uint8_t)stream;
    if (frame12) {
        memcpy(payload + 4, frame12, DSTAR_FRAME_LEN);
        len = DS_PAYLOAD_BASE;
    }
    if (header41) {
        memcpy(payload + DS_PAYLOAD_BASE, header41, DSTAR_HEADER_LEN);
        len = DS_PAYLOAD_BASE + DSTAR_HEADER_LEN;
    }
    if (router_socket >= 0 &&
        router_send(DR_TYPE_DSTAR, 0, (uint64_t)(unsigned char)module,
                    payload, len) < 0)
        stats.drops++;
}

/* ---------- DExtra ---------- */

static void dextra_handle(const uint8_t *buf, size_t n, const struct sockaddr_in *from)
{
    if (n == DEXTRA_ALIVE_LEN) {
        struct client *c = client_touch(from, PROTO_DEXTRA);
        if (c) {
            memcpy(c->callsign, buf, DSTAR_CALLSIGN_LEN);
            c->callsign[DSTAR_CALLSIGN_LEN] = 0;
            for (int i = DSTAR_CALLSIGN_LEN - 1; i >= 0 && c->callsign[i] == ' '; i--)
                c->callsign[i] = 0;
        }
        stats.rx_alive++;
        return;
    }

    /* Verbindungsanforderung: Rufzeichen (8), eigenes Modul, Zielmodul,
     * Revision.  Der Client erwartet eine Bestaetigung, sonst haengt er. */
    if (n == 11 && buf[9] != ' ') {
        char own = (char)buf[8];
        char want = (char)buf[9];
        if (want >= 'A' && want <= 'Z') {
            struct client *c = client_touch(from, PROTO_DEXTRA);
            if (c) {
                memcpy(c->callsign, buf, 8);
                c->callsign[DSTAR_CALLSIGN_LEN] = 0;
                for (int i = DSTAR_CALLSIGN_LEN - 1; i >= 0 && c->callsign[i] == ' '; i--)
                    c->callsign[i] = 0;
                c->module = want;
            }
            int rev = 0;
            if (buf[10] == 11)
                rev = 1;
            else if (memcmp(buf, "XRF", 3) == 0)
                rev = 2;

            uint8_t ack[16];
            memset(ack, 0, sizeof(ack));
            if (rev == 2) {
                memcpy(ack, reflector_call, 8);
                for (int i = 0; i < 8; i++)
                    if (!ack[i]) ack[i] = ' ';
                ack[8] = (uint8_t)want;
                ack[9] = (uint8_t)own;
                ack[10] = 0;
                if (sendto(dextra_socket, ack, 11, 0, (struct sockaddr *)from,
                           sizeof(*from)) > 0)
                    stats.tx_connect++;
            } else {
                memcpy(ack, buf, 8);
                ack[8] = (uint8_t)own;
                ack[9] = (uint8_t)want;
                memcpy(ack + 10, "ACK", 3);
                ack[13] = 0;
                if (sendto(dextra_socket, ack, 14, 0, (struct sockaddr *)from,
                           sizeof(*from)) > 0)
                    stats.tx_connect++;
            }
            stats.rx_connect++;
            if (verbose)
                fprintf(stderr, "dextra: verbinden %.*s Modul %c (rev %d)\n",
                        8, (const char *)buf, want, rev);
        }
        return;
    }

    if (n == DEXTRA_HEADER_LEN && buf[0] == 'D' && buf[1] == 'S' &&
        buf[2] == 'V' && buf[3] == 'T' && buf[4] == 0x10) {
        const uint8_t *hdr = buf + 15;
        uint16_t stream = (uint16_t)(buf[12] | (buf[13] << 8));
        struct client *c = client_touch(from, PROTO_DEXTRA);
        /* Das Modul kommt aus dem Verbindungspaket.  RPT1 traegt das Modul
         * des *lokalen* Repeaters, nicht das des Reflektors - deshalb hier
         * nur als Notnagel, wenn beim Verbinden keines kam. */
        char module = (c && c->module) ? c->module : (char)hdr[11 + 7];
        if (c) {
            memcpy(c->callsign, hdr + 27, DSTAR_CALLSIGN_LEN);   /* MY */
            c->callsign[DSTAR_CALLSIGN_LEN] = 0;
            /* Kam beim Verbinden kein Modul, gilt das aus RPT1 - sonst
             * werden die Sprachrahmen dieses Clients alle verworfen. */
            if (!c->module && module)
                c->module = module;
        }
        echoes[echo_next].stream = stream;
        echoes[echo_next].addr = *from;
        echoes[echo_next].proto = PROTO_DEXTRA;
        echoes[echo_next].when = now_ms();
        echo_next = (echo_next + 1) % 64;

        send_to_router(DS_KIND_HEADER, module, stream, NULL, hdr);
        fanout(DS_KIND_HEADER, module, stream, NULL, hdr, -1, from);
        heard_note((const char *)(hdr + 27), module, PROTO_DEXTRA);
        stats.rx_header++;
        return;
    }

    if (n == DEXTRA_FRAME_LEN && buf[0] == 'D' && buf[1] == 'S' &&
        buf[2] == 'V' && buf[3] == 'T' && buf[4] == 0x20) {
        uint16_t stream = (uint16_t)(buf[12] | (buf[13] << 8));
        int last = (buf[14] & 0x40) != 0;
        struct client *c = client_touch(from, PROTO_DEXTRA);
        char module = c ? c->module : 0;
        if (!module || module == 0) {
            stats.rx_bad++;
            return;
        }
        c->rx_frames++;
        send_to_router(last ? DS_KIND_LAST : DS_KIND_VOICE, module, stream,
                       buf + 15, NULL);
        fanout(last ? DS_KIND_LAST : DS_KIND_VOICE, module, stream,
               buf + 15, NULL, (int)(buf[14] & 0x1F), from);
        if (last)
            stats.rx_last++;
        else
            stats.rx_frame++;
        return;
    }

    if (debug_bad_left > 0) {
        debug_bad_left--;
        fprintf(stderr, "dextra: verworfen len=%zu bytes=", n);
        for (size_t i = 0; i < n && i < 20; i++)
            fprintf(stderr, "%02x", buf[i]);
        fprintf(stderr, "\n");
    }
    stats.rx_bad++;
}

/* ---------- DCS ---------- */

static void dcs_handle(const uint8_t *buf, size_t n, const struct sockaddr_in *from)
{
    /* Verbindungspaket: Rufzeichen (8), eigenes Modul, Zielmodul, Rest
     * beliebig.  Der Client erwartet eine Bestaetigung. */
    /* Zwei Dialekte: eigenes+Zielmodul in Byte 8/9, oder nur Byte 8 mit
     * Byte 9 = 0 (u. a. K4EVT/E74OF).  Beides annehmen, sonst wird der
     * Peer dauerhaft abgewiesen und jedes Paket landet in rx_bad. */
    /* Kurzform mancher Clients: 17 Byte = Kennung "CALL MOD" (8), 0, dann
     * "REFLECTOR MOD" (8) - z. B. "OE3CDW B" 00 "XLX030 Z".  Wurde bisher
     * verworfen, dadurch blieb das Modul unbekannt und die Sprache lief
     * ueber den RPT1-Notnagel ins falsche Ziel. */
    if (n == 17 && buf[16] >= 'A' && buf[16] <= 'Z') {
        int known = client_find(from, PROTO_DCS) != NULL;
        struct client *c = client_touch(from, PROTO_DCS);
        char own = (char)buf[7];
        char want = (char)buf[16];
        if (c) {
            /* Die 8 Byte sind "CALLSIGN" + Modulbuchstabe ("OE3CDW B");
             * als Name nur die ersten 7 Byte, sonst steht das B im Log. */
            memcpy(c->callsign, buf, DSTAR_CALLSIGN_LEN - 1);
            c->callsign[DSTAR_CALLSIGN_LEN - 1] = 0;
            for (int i = DSTAR_CALLSIGN_LEN - 2; i >= 0 && c->callsign[i] == ' '; i--)
                c->callsign[i] = 0;
            c->module = want;
        }
        uint8_t ack[16];
        memset(ack, 0, sizeof(ack));
        memcpy(ack, buf, DSTAR_CALLSIGN_LEN - 1);
        ack[7] = (uint8_t)' ';
        ack[8] = (uint8_t)own;
        ack[9] = (uint8_t)want;
        memcpy(ack + 10, "ACK", 3);
        ack[13] = 0;
        if (sendto(dcs_socket, ack, 14, 0, (struct sockaddr *)from, sizeof(*from)) > 0)
            stats.tx_connect++;
        if (known)
            stats.keepalives++;
        else {
            stats.rx_connect++;
            if (verbose)
                fprintf(stderr, "dcs: verbinden %.*s Ziel %c (17 Byte)\n", 8,
                        (const char *)buf, want);
        }
        return;
    }

    /* Drei Dialekte: eigenes+Zielmodul in 8/9, nur Byte 8, oder Byte 8 = ' '
     * mit Zielmodul in Byte 9.  Der letzte Fall wurde bisher immer als
     * ungueltig verworfen - dann bleibt das Modul unbekannt und alle
     * Sprachrahmen laufen ins falsche Ziel. */
    if (n == 519 && ((buf[9] >= 'A' && buf[9] <= 'Z') ||
                     (buf[9] == 0 && buf[8] >= 'A' && buf[8] <= 'Z'))) {
        char own = (buf[8] >= 'A' && buf[8] <= 'Z') ? (char)buf[8] : ' ';
        char want = (buf[9] >= 'A' && buf[9] <= 'Z') ? (char)buf[9] : (char)buf[8];
        int known = client_find(from, PROTO_DCS) != NULL;
        struct client *c = client_touch(from, PROTO_DCS);
        if (c) {
            memcpy(c->callsign, buf, DSTAR_CALLSIGN_LEN);
            c->callsign[DSTAR_CALLSIGN_LEN] = 0;
            for (int i = DSTAR_CALLSIGN_LEN - 1; i >= 0 && c->callsign[i] == ' '; i--)
                c->callsign[i] = 0;
            c->module = want;
        }
        uint8_t ack[16];
        memset(ack, 0, sizeof(ack));
        memcpy(ack, buf, DSTAR_CALLSIGN_LEN - 1);
        ack[7] = ' ';
        ack[8] = (uint8_t)own;
        ack[9] = (uint8_t)want;
        memcpy(ack + 10, "ACK", 3);
        ack[13] = 0;
        if (sendto(dcs_socket, ack, 14, 0, (struct sockaddr *)from, sizeof(*from)) > 0)
            stats.tx_connect++;
        if (known)
            stats.keepalives++;
        else {
            stats.rx_connect++;
            fprintf(stderr, "dcs: verbinden %.*s modul=%c byte8=%02x byte9=%02x "
                    "name=%.10s\n", 8, (const char *)buf, want,
                    buf[8], buf[9], (const char *)(buf + 10));
        }
        return;
    }

    /* DudeShield und einige andere Clients halten die Verbindung mit
     * kurzen Keepalive-Pings (Rufzeichen, Modul, 0, Host, 0, Modul) und
     * schicken keine DCS-Kanalkennung. Frueher landeten die in rx_bad und
     * der Client wurde nach 90 s aus der Tabelle geworfen. */
    if (n >= 9 && n < DCS_FRAME_OFF) {
        struct client *kc = client_find(from, PROTO_DCS);
        if (kc) {
            kc->last_ms = now_ms();
            stats.keepalives++;
            return;
        }
    }

    if (n < DCS_FRAME_OFF + DSTAR_FRAME_LEN || buf[0] != '0' || buf[1] != '0' ||
        buf[2] != '0' || buf[3] != '1') {
        if (debug_bad_left > 0) {
            debug_bad_left--;
            fprintf(stderr, "dcs: verworfen len=%zu bytes=", n);
            for (size_t i = 0; i < n && i < 20; i++)
                fprintf(stderr, "%02x", buf[i]);
            fprintf(stderr, "\n");
        }
        stats.rx_bad++;
        return;
    }

    const uint8_t *hdr = buf + DCS_HEADER_OFF;      /* 39 Byte, ohne CRC */
    uint16_t stream = (uint16_t)(buf[DCS_STREAM_OFF] | (buf[DCS_STREAM_OFF + 1] << 8));
    uint8_t flag = buf[DCS_FLAG_OFF];
    int last = (flag & 0x40) != 0;

    struct client *c = client_touch(from, PROTO_DCS);
    char module = (c && c->module) ? c->module : (char)hdr[11 + 7];
    if (c && !c->module) {
        static uint64_t last_warn;
        uint64_t t = now_ms();
        if (t - last_warn > 2000) {
            last_warn = t;
            fprintf(stderr, "dcs: modul unklar %s -> RPT1 '%c'\n",
                    c->callsign[0] ? c->callsign : "?", module ? module : '?');
        }
    }
    if (c) {
        memcpy(c->callsign, hdr + 27, DSTAR_CALLSIGN_LEN);
        c->callsign[DSTAR_CALLSIGN_LEN] = 0;
        c->rx_frames++;
    }

    /* Der Rahmenzaehler laeuft 0..20 und beginnt bei jedem neuen Ruf wieder
     * bei 0 - manche Geraete zaehlen aber durch und stehen damit alle 21
     * Rahmen wieder auf 0.  Wuerden wir das als Rufbeginn deuten, bekommt
     * der Empfaenger mitten im Ruf alle 420 ms einen neuen Kopf vorgesetzt
     * und bricht ab ("Abrisse").  Ein Kopf geht deshalb nur raus, wenn der
     * Stream neu ist oder laenger als eine Sekunde nichts kam. */
    int neuer_ruf = call_is_new(stream);
    if (neuer_ruf) {
        uint8_t full[DSTAR_HEADER_LEN];
        memcpy(full, hdr, 39);
        memset(full + 39, 0, 2);                    /* CRC-Platzhalter */
        send_to_router(DS_KIND_HEADER, module, stream, NULL, full);
        fanout(DS_KIND_HEADER, module, stream, NULL, full, -1, from);
        if (c) heard_note(c->callsign, module, PROTO_DCS);
        echoes[echo_next].stream = stream;
        echoes[echo_next].addr = *from;
        echoes[echo_next].proto = PROTO_DCS;
        echoes[echo_next].when = now_ms();
        echo_next = (echo_next + 1) % 64;
        stats.rx_header++;
    }

    if (dump_left > 0) {
        dump_left--;
        fprintf(stderr, "IN  len=%zu stream=%04x flag=%02x modul=%c voll=",
                n, stream, flag, module ? module : '?');
        for (size_t i = 0; i < n && i < 100; i++)
            fprintf(stderr, "%02x", buf[i]);
        fprintf(stderr, "\n");
    }
    call_touch(stream);
    echo_touch(stream, PROTO_DCS, from);
    send_to_router(last ? DS_KIND_LAST : DS_KIND_VOICE, module, stream,
                   buf + DCS_FRAME_OFF, NULL);
    fanout(last ? DS_KIND_LAST : DS_KIND_VOICE, module, stream,
           buf + DCS_FRAME_OFF, NULL, (int)(flag & 0x1F), from);
    if (last)
        stats.rx_last++;
    else
        stats.rx_frame++;
}

/* ---------- aus dem Router zu den Clients ---------- */

static int is_echo_source(uint16_t stream, int proto, const struct sockaddr_in *addr)
{
    uint64_t now = now_ms();
    for (int i = 0; i < 64; i++) {
        if (!echoes[i].stream || now - echoes[i].when > 5000)
            continue;
        if (echoes[i].stream == stream && echoes[i].proto == proto &&
            same_addr(&echoes[i].addr, addr))
            return 1;
    }
    return 0;
}

static void send_dextra_header(struct client *c, uint16_t stream, const uint8_t *hdr)
{
    uint8_t pkt[DEXTRA_HEADER_LEN];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, "DSVT", 4);
    pkt[4] = 0x10;
    pkt[8] = 0x20;
    pkt[10] = 0x01;
    pkt[11] = 0x02;
    pkt[12] = (uint8_t)(stream & 0xff);
    pkt[13] = (uint8_t)(stream >> 8);
    pkt[14] = 0x80;
    memcpy(pkt + 15, hdr, DSTAR_HEADER_LEN);
    if (sendto(dextra_socket, pkt, sizeof(pkt), 0,
               (struct sockaddr *)&c->addr, sizeof(c->addr)) == (ssize_t)sizeof(pkt))
        stats.tx_header++;
    else
        stats.tx_fail++;
}

static void send_dextra_frame(struct client *c, uint16_t stream, int last,
                              uint8_t counter, const uint8_t *frame)
{
    uint8_t pkt[DEXTRA_FRAME_LEN];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, "DSVT", 4);
    pkt[4] = 0x20;
    pkt[8] = 0x20;
    pkt[12] = (uint8_t)(stream & 0xff);
    pkt[13] = (uint8_t)(stream >> 8);
    pkt[14] = (uint8_t)((counter & 0x1F) | (last ? 0x40 : 0x00));
    if (last) {
        static const uint8_t eot[12] = {
            0x55, 0xC8, 0x7A, 0, 0, 0, 0, 0, 0, 0x25, 0x1A, 0xC6
        };
        memcpy(pkt + 15, eot, 12);
    } else {
        memcpy(pkt + 15, frame, DSTAR_FRAME_LEN);
    }
    if (sendto(dextra_socket, pkt, sizeof(pkt), 0,
               (struct sockaddr *)&c->addr, sizeof(c->addr)) == (ssize_t)sizeof(pkt)) {
        if (last) stats.tx_last++; else stats.tx_frame++;
    } else {
        stats.tx_fail++;
    }
}

/* Merker: kommt der gerade verteilte Rahmen aus dem Router (also von der
 * Bruecke)? Nur dann duerfen wir den Slow-Data-Kanal ergaenzen. */
static int fanout_from_router;

/* DCS schickt den 39-Byte-Kopf in JEDEM Sprachpaket mit. Wir merken uns den
 * letzten Kopf je Modul und legen ihn beim Senden wieder dazu - sonst sieht
 * ein Funkgeraet keinen Ruf (keine Signalisierung, kein Ton). */
#define HDR_SLOTS 32
struct hdr_slot { uint16_t stream; uint8_t hdr[DSTAR_HEADER_LEN]; int ok; };
static struct hdr_slot hdr_slots[HDR_SLOTS];
static int hdr_next;

static struct hdr_slot *hdr_slot_get(uint16_t stream, int create)
{
    for (int i = 0; i < HDR_SLOTS; i++)
        if (hdr_slots[i].ok && hdr_slots[i].stream == stream)
            return &hdr_slots[i];
    if (!create)
        return NULL;
    struct hdr_slot *h = &hdr_slots[hdr_next];
    hdr_next = (hdr_next + 1) % HDR_SLOTS;
    memset(h, 0, sizeof(*h));
    h->stream = stream;
    return h;
}

static void send_dcs(struct client *c, uint16_t stream, int kind, uint8_t counter,
                     const uint8_t *frame, const uint8_t *hdr41)
{
    uint8_t pkt[DCS_PACKET_LEN];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, "0001", 4);
    if (hdr41)
        memcpy(pkt + DCS_HEADER_OFF, hdr41, 39);     /* ohne CRC */
    pkt[DCS_STREAM_OFF] = (uint8_t)(stream & 0xff);
    pkt[DCS_STREAM_OFF + 1] = (uint8_t)(stream >> 8);
    pkt[DCS_FLAG_OFF] = (uint8_t)((counter & 0x1F) | (kind == DS_KIND_LAST ? 0x40 : 0));
    if (hdr41 == NULL && frame) {
        struct hdr_slot *h = hdr_slot_get(stream, 0);
        if (h && h->ok)
            /* Nur die 39 Byte Kopf ohne CRC: das DCS-Paket hat dort keinen
             * Platz fuer die zwei CRC-Byte, sie wuerden Stream (43/44) und
             * Flag (45) ueberschreiben. */
            memcpy(pkt + DCS_HEADER_OFF, h->hdr, 39);
    }
    /* XLXD setzt fuer DCS-Clients RPTR2 auf das DCS-Protokoll-
     * Rufzeichen (z.B. "DCS030 Z"), nicht auf "XLX030 Z". DStarGateway
     * verwirft DCS-Daten sonst still (m_reflector != rpt2). */
    if (pkt[7] != 0) {
        char base[9];
        snprintf(base, sizeof(base), "%s", reflector_call);
        if (!strncmp(base, "XLX", 3))
            memcpy(base, "DCS", 3);
        char rpt[8];
        memset(rpt, ' ', sizeof(rpt));
        size_t bn = strlen(base);
        if (bn > 7) bn = 7;
        memcpy(rpt, base, bn);
        char dm = ' ';
        if (pkt[DCS_HEADER_OFF + 10] >= 'A' && pkt[DCS_HEADER_OFF + 10] <= 'Z')
            dm = (char)pkt[DCS_HEADER_OFF + 10];
        else if (c->module)
            dm = c->module;
        rpt[7] = dm;
        memcpy(pkt + 7, rpt, 8);
    }
    if (frame)
        memcpy(pkt + DCS_FRAME_OFF, frame, DSTAR_FRAME_LEN);
    if (kind == DS_KIND_LAST) {
        static const uint8_t eot[12] = {
            0x55, 0xC8, 0x7A, 0, 0, 0, 0, 0, 0, 0x25, 0x1A, 0xC6
        };
        memcpy(pkt + DCS_FRAME_OFF, eot, 12);
    }
    /* DCS-Format wie xlxd: Sequenz-Tail, Format-Marker 0x01, Textfeld mit
     * 0x21-Trenner und "<Suffix> via <Reflektor> <Modul>" in 64..83. */
    {
        const uint8_t *hh = hdr41;
        if (!hh) {
            struct hdr_slot *hs = hdr_slot_get(stream, 0);
            if (hs && hs->ok) hh = hs->hdr;
        }
        pkt[61] = 0x01;
        pkt[63] = 0x21;
        char text[21];
        memset(text, ' ', 20);
        text[20] = 0;
        if (hh) {
            char sm[5];
            for (int i = 0; i < 4; i++) {
                uint8_t b = hh[35 + i];
                sm[i] = (b >= 0x20 && b < 0x7F) ? (char)b : ' ';
            }
            sm[4] = 0;
            char dm = (hh[10] >= 'A' && hh[10] <= 'Z') ? (char)hh[10] : (c->module ? c->module : ' ');
            char comp[48];
            snprintf(comp, sizeof(comp), "%.4s via %s %c", sm, reflector_call, dm);
            size_t n = strlen(comp);
            if (n > 20) n = 20;
            memcpy(text, comp, n);
        }
        memcpy(pkt + 64, text, 20);
    }

    /* Der Slow-Data-Kanal (letzte drei Byte je Rahmen) laeuft in einem
     * 21-Rahmen-Zyklus: am Anfang das Sync-Muster 55 2D 16, dann der Text
     * mit Pruefsummen, danach ein Fuellmuster.  Der Zyklus hier ist von
     * einem echten Geraet mitgeschnitten (OE3CDW).  Ohne ihn bricht ein
     * Funkgeraet den Ruf nach dem ersten Ton ab. */
    if (frame && fanout_from_router && kind != DS_KIND_LAST) {
        static const uint8_t slow[21][3] = {
            {0x55,0x2D,0x16}, {0x30,0x00,0xC3}, {0x35,0x01,0xB3},
            {0x31,0x0B,0xBE}, {0x23,0x3B,0xF2}, {0x32,0x3D,0xB3},
            {0x28,0x1D,0xD5}, {0x33,0x7F,0xA0}, {0x40,0x6F,0xB3},
            {0x16,0x29,0xF5}, {0x16,0x29,0xF5}, {0x16,0x29,0xF5},
            {0x16,0x29,0xF5}, {0x16,0x29,0xF5}, {0x16,0x29,0xF5},
            {0x16,0x29,0xF5}, {0x16,0x29,0xF5}, {0x16,0x29,0xF5},
            {0x16,0x29,0xF5}, {0x16,0x29,0xF5}, {0x16,0x29,0xF5},
        };
        int idx = counter % 21;
        pkt[DCS_FRAME_OFF + 9]  = slow[idx][0];
        pkt[DCS_FRAME_OFF + 10] = slow[idx][1];
        pkt[DCS_FRAME_OFF + 11] = slow[idx][2];
    }
    if (dump_left > 0) {
        fprintf(stderr, "OUT an %s stream=%04x flag=%02x daten=",
                c->callsign[0] ? c->callsign : "?", stream, pkt[DCS_FLAG_OFF]);
        for (int i = DCS_FRAME_OFF; i < DCS_FRAME_OFF + 12; i++)
            fprintf(stderr, "%02x", pkt[i]);
        fprintf(stderr, "\n");
    }
    if (sendto(dcs_socket, pkt, sizeof(pkt), 0,
               (struct sockaddr *)&c->addr, sizeof(c->addr)) == (ssize_t)sizeof(pkt)) {
        if (kind == DS_KIND_HEADER) stats.tx_header++;
        else if (kind == DS_KIND_LAST) stats.tx_last++;
        else stats.tx_frame++;
    } else {
        stats.tx_fail++;
    }
}

/* Verteilt einen Rahmen an alle Clients eines Moduls.  origin = Absender,
 * der bekommt nichts zurueck; NULL = aus dem Router, dann greift nur die
 * Echo-Sperre fuer eigene Streams. */
static void fanout(int kind, char module, uint16_t stream,
                   const uint8_t *frame, const uint8_t *hdr,
                   int counter_in, const struct sockaddr_in *origin)
{
    if (kind == DS_KIND_HEADER && hdr) {
        struct hdr_slot *h = hdr_slot_get(stream, 1);
        if (h) {
            memcpy(h->hdr, hdr, DSTAR_HEADER_LEN);
            h->ok = 1;
        }
    }
    /* Der erste Sprachrahmen nach dem Kopf traegt Flag 0 - dort steht im
     * Slow-Data-Kanal das Sync-Muster. Vorher zaehlten wir ab 1, dadurch
     * bekam kein Rahmen je das Flag 0. int, damit -1 darstellbar ist. */
    static struct { uint16_t stream; int val; int used; } ctr[32];
    static int ctr_next;
    int *cv = NULL;
    for (int i = 0; i < 32; i++)
        if (ctr[i].used && ctr[i].stream == stream) { cv = &ctr[i].val; break; }
    if (!cv) {
        cv = &ctr[ctr_next].val;
        ctr[ctr_next].stream = stream;
        ctr[ctr_next].used = 1;
        ctr_next = (ctr_next + 1) % 32;
        *cv = -1;
    }
    uint8_t counter;
    if (kind == DS_KIND_HEADER) {
        *cv = -1;
        counter = 0;
    } else if (counter_in >= 0) {
        counter = (uint8_t)(counter_in % 21);
        *cv = counter;
    } else {
        *cv = (*cv + 1) % 21;
        counter = (uint8_t)*cv;
    }

    int sent = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].used || clients[i].module != module)
            continue;
        if (origin && same_addr(&clients[i].addr, origin))
            continue;
        if (!origin && is_echo_source(stream, clients[i].proto, &clients[i].addr))
            continue;
        if (clients[i].proto == PROTO_DEXTRA) {
            if (kind == DS_KIND_HEADER) {
                /* DExtra: Kopf separat, wie xlxd fuenfmal wiederholt */
                for (int r = 0; r < 5; r++)
                    send_dextra_header(&clients[i], stream, hdr);
            } else {
                send_dextra_frame(&clients[i], stream, kind == DS_KIND_LAST,
                                  counter, frame);
            }
        } else {
            /* DCS: kein separates Kopf-Paket; der Kopf steckt in jedem
             * Sprachpaket (send_dcs holt ihn aus dem hdr_slot). */
            if (kind == DS_KIND_HEADER)
                continue;
            send_dcs(&clients[i], stream, kind, counter, frame, NULL);
        }
        if (kind != DS_KIND_HEADER)
            clients[i].tx_frames++;
        sent++;
    }
    if (verbose)
        fprintf(stderr, "verteile Art=%d Modul=%c Stream=%04x an %d\n",
                kind, module ? module : '-', stream, sent);
}

static void router_handle(const uint8_t *pkt, size_t len)
{
    if (len < DR_HEADER_LEN || memcmp(pkt, "DRTR", 4) != 0 ||
        pkt[4] != DR_PROTOCOL_VERSION || pkt[5] != DR_TYPE_DSTAR)
        return;
    uint32_t plen = read_be32(pkt + 48);
    if (plen < DS_PAYLOAD_BASE || DR_HEADER_LEN + plen > len)
        return;

    const uint8_t *p = pkt + DR_HEADER_LEN;
    int kind = p[0];
    char module = (char)p[1];
    uint16_t stream = (uint16_t)((p[2] << 8) | p[3]);
    const uint8_t *frame = p + 4;
    const uint8_t *hdr = (kind == DS_KIND_HEADER && plen >= DS_PAYLOAD_BASE + DSTAR_HEADER_LEN)
                         ? p + DS_PAYLOAD_BASE : NULL;

    /* Kommt ein Paket mit unserer eigenen Kennung zurueck, ist es das Echo
     * des Routers: wir haben es lokal schon verteilt.  Ohne diese Sperre
     * bekommt jeder Client jeden Sprachrahmen doppelt. */
    if (read_be32(pkt + 28) == DR_ORIGIN)
        return;

    if (hdr) {
        uint32_t origin = read_be32(pkt + 28);
        uint8_t from = PROTO_DMR;                 /* unbekannt: ueber den Router */
        if (origin == 0x4453434eu)                /* "DSCN" = Connector */
            from = PROTO_PEER;
        else if (origin == 0x44533244u)           /* "DS2D" = Bruecke */
            from = PROTO_DMR;
        heard_note((const char *)(hdr + 27), module, from);
    }

    fanout_from_router = 1;
    fanout(kind, module, stream, frame, hdr, -1, NULL);
    fanout_from_router = 0;
}

/* ---------- Web-API ---------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"dstarsserver\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"reflector\":\"%s\",\"router\":\"%s\",",
                    reflector_call, router_text);
        webapi_addf(b, "\"dextra_port\":%d,\"dcs_port\":%d,",
                    dextra_socket >= 0 ? 30001 : 0, dcs_socket >= 0 ? 30051 : 0);
        webapi_addf(b, "\"modules\":\"%s\",", modules);
        int active = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].used)
                active++;
        webapi_addf(b, "\"clients\":%d,", active);
        webapi_addf(b, "\"keepalives\":%llu,", (unsigned long long)stats.keepalives);
        webapi_addf(b, "\"rx_connect\":%llu,\"tx_connect\":%llu,",
                    (unsigned long long)stats.rx_connect,
                    (unsigned long long)stats.tx_connect);
        webapi_addf(b, "\"rx_header\":%llu,\"rx_frame\":%llu,\"rx_last\":%llu,"
                    "\"rx_alive\":%llu,\"rx_bad\":%llu,",
                    (unsigned long long)stats.rx_header,
                    (unsigned long long)stats.rx_frame,
                    (unsigned long long)stats.rx_last,
                    (unsigned long long)stats.rx_alive,
                    (unsigned long long)stats.rx_bad);
        webapi_addf(b, "\"tx_header\":%llu,\"tx_frame\":%llu,\"tx_last\":%llu,"
                    "\"tx_fail\":%llu}",
                    (unsigned long long)stats.tx_header,
                    (unsigned long long)stats.tx_frame,
                    (unsigned long long)stats.tx_last,
                    (unsigned long long)stats.tx_fail);
        return 0;
    }
    if (!strcmp(path, "/api/heard")) {
        webapi_add(b, "{\"heard\":[");
        time_t now = time(NULL);
        int written = 0;
        for (int k = 0; k < MAX_HEARD; k++) {
            int i = (heard_next - 1 - k + MAX_HEARD * 2) % MAX_HEARD;
            if (!heard[i].when)
                continue;
            webapi_addf(b, "%s{\"callsign\":", written ? "," : "");
            webapi_str(b, heard[i].callsign);
            webapi_addf(b, ",\"module\":\"%c\",\"proto\":\"%s\",\"age\":%ld}",
                        heard[i].module ? heard[i].module : '-',
                        heard[i].proto == PROTO_DEXTRA ? "DExtra" :
                        heard[i].proto == PROTO_DCS ? "DCS" :
                        heard[i].proto == PROTO_PEER ? "Peer" : "DMR",
                        (long)(now - heard[i].when));
            written++;
            if (written >= 40)
                break;
        }
        webapi_add(b, "]}");
        return 0;
    }
    if (!strcmp(path, "/api/clients")) {
        webapi_add(b, "{\"clients\":[");
        int written = 0;
        uint64_t now = now_ms();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].used)
                continue;
            char ip[32];
            inet_ntop(AF_INET, &clients[i].addr.sin_addr, ip, sizeof(ip));
            webapi_addf(b, "%s{\"callsign\":", written ? "," : "");
            webapi_str(b, clients[i].callsign[0] ? clients[i].callsign : "?");
            webapi_addf(b, ",\"module\":\"%c\",\"proto\":\"%s\","
                        "\"address\":\"%s:%u\",\"seen\":%lld,"
                        "\"rx\":%u,\"tx\":%u}",
                        clients[i].module ? clients[i].module : '-',
                        clients[i].proto == PROTO_DEXTRA ? "DExtra" : "DCS",
                        ip, ntohs(clients[i].addr.sin_port),
                        (long long)((now - clients[i].last_ms) / 1000),
                        clients[i].rx_frames, clients[i].tx_frames);
            written++;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------- Start ---------- */

static int open_socket(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --router <host:port> [options]\n"
        "  --router     datarouter data endpoint (default tcp)\n"
        "  --udp        router transport is UDP\n"
        "  --reflector  eigener Name (default %s)\n"
        "  --modules    Module, die bedient werden (default A..Z)\n"
        "  --dextra <port>  DExtra-Port (default 30001, 0 = aus)\n"
        "  --dcs <port>     DCS-Port (default 30051, 0 = aus)\n"
        "  --api <port>     Webstatistik (default 8033, 0 = aus)\n"
        "  --verbose        jede Rahmenzeile\n", prog, reflector_call);
}

int main(int argc, char **argv)
{
    const char *router_arg = NULL;
    int dextra_port = 30001, dcs_port = 30051;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc)
            router_arg = argv[++i];
        else if (!strcmp(argv[i], "--udp"))
            router_use_tcp = 0;
        else if (!strcmp(argv[i], "--reflector") && i + 1 < argc)
            snprintf(reflector_call, sizeof(reflector_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--modules") && i + 1 < argc)
            snprintf(modules, sizeof(modules), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--dextra") && i + 1 < argc)
            dextra_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dcs") && i + 1 < argc)
            dcs_port = atoi(argv[++i]);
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
        fprintf(stderr, "dstarsserver: bad router address\n");
        return 1;
    }
    snprintf(router_text, sizeof(router_text), "%s", router_arg);
    started_at = time(NULL);

    signal(SIGPIPE, SIG_IGN);

    if (dextra_port) {
        dextra_socket = open_socket((uint16_t)dextra_port);
        if (dextra_socket < 0)
            fprintf(stderr, "dstarsserver: DExtra port %d nicht belegbar\n", dextra_port);
    }
    if (dcs_port) {
        dcs_socket = open_socket((uint16_t)dcs_port);
        if (dcs_socket < 0)
            fprintf(stderr, "dstarsserver: DCS port %d nicht belegbar\n", dcs_port);
    }

    router_connect();

    fprintf(stderr, "dstarsserver: %s, Module %s, DExtra %d, DCS %d, Router %s\n",
            reflector_call, modules, dextra_port, dcs_port, router_arg);

    if (api_port) {
        webapi_set_endpoints("\"/api/status\",\"/api/clients\",\"/api/heard\"");
        webapi_start("dstarsserver", api_port, api_handler);
    }

    uint64_t next_announce = now_ms();
    uint64_t next_hb = now_ms();
    uint64_t next_router_try = now_ms();
    uint64_t next_expire = now_ms();
    uint64_t next_keepalive = now_ms();

    for (;;) {
        struct pollfd pfd[3];
        int nfd = 0;
        int idx_dextra = -1, idx_dcs = -1, idx_router = -1;
        if (dextra_socket >= 0) {
            idx_dextra = nfd;
            pfd[nfd].fd = dextra_socket;
            pfd[nfd].events = POLLIN;
            nfd++;
        }
        if (dcs_socket >= 0) {
            idx_dcs = nfd;
            pfd[nfd].fd = dcs_socket;
            pfd[nfd].events = POLLIN;
            nfd++;
        }
        if (router_socket >= 0) {
            idx_router = nfd;
            pfd[nfd].fd = router_socket;
            pfd[nfd].events = POLLIN;
            nfd++;
        }

        int rc = poll(pfd, (nfds_t)nfd, 200);
        uint64_t now = now_ms();

        if (rc > 0) {
            if (idx_dextra >= 0 && (pfd[idx_dextra].revents & POLLIN)) {
                uint8_t buf[1024];
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                ssize_t n = recvfrom(dextra_socket, buf, sizeof(buf), 0,
                                     (struct sockaddr *)&from, &fl);
                if (n > 0)
                    dextra_handle(buf, (size_t)n, &from);
            }
            if (idx_dcs >= 0 && (pfd[idx_dcs].revents & POLLIN)) {
                uint8_t buf[1024];
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                ssize_t n = recvfrom(dcs_socket, buf, sizeof(buf), 0,
                                     (struct sockaddr *)&from, &fl);
                if (n > 0)
                    dcs_handle(buf, (size_t)n, &from);
            }
            if (idx_router >= 0 && (pfd[idx_router].revents & (POLLIN | POLLHUP | POLLERR))) {
                uint8_t pkt[2048];
                ssize_t rn = recv(router_socket, pkt, sizeof(pkt), 0);
                if (rn <= 0) {
                    close(router_socket);
                    router_socket = -1;
                    next_router_try = now + 5000;
                } else {
                    router_handle(pkt, (size_t)rn);
                }
            }
        }

        if (router_socket < 0 && now >= next_router_try) {
            if (router_connect() == 0) {
                next_announce = now;
                if (verbose)
                    fprintf(stderr, "dstarsserver: router connected\n");
            } else {
                next_router_try = now + 10000;
            }
        }

        if (router_socket >= 0 && now >= next_hb) {
            send_router_heartbeat();
            next_hb = now + 10000;
        }
        if (now >= next_announce) {
            announce_modules();
            next_announce = now + 10000;
        }
        if (now >= next_keepalive) {
            clients_keepalive();
            next_keepalive = now + 1000;
        }
        if (now >= next_expire) {
            clients_expire();
            next_expire = now + 5000;
        }
    }
}
