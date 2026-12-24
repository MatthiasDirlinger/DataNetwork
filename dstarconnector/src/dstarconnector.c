/*
 * dstarconnector - D-Star-Peering fuer den datarouter
 *
 * Liest die Peerliste (Format wie die alte xlxd.interlink):
 *
 *     XLX232 xlx232.oevsv.at BEFGKWN
 *     XLX019 dcs019.xreflector.net A
 *
 * und haelt je Peer und Modulbuchstabe eine DExtra-Verbindung.  Sprache
 * geht als DRTR Typ 33 in den Router und kommt von dort zurueck.
 *
 * Der Aufbau entspricht dem, was XLXd fuer XRF-Peers macht: Verbindung mit
 * dem eigenen Reflektor-Rufzeichen (XRF...), Modul links und rechts, danach
 * Sprachrahmen im DExtra-Format.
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
#include <fcntl.h>

#include "dstar.h"
#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_ORIGIN            0x4453434eu      /* "DSCN" */

#define MAX_PEERS            32
#define MAX_LINKS            128
#define MAX_MODULES          26
#define DEXTRA_PORT          30001
#define RECONNECT_MS         30000
#define SILENCE_MS           180000

struct peer {
    char name[16];
    char host[64];
    char modules[MAX_MODULES + 1];
    struct sockaddr_in addr;
    int resolved;
};

struct link {
    int used;
    int peer;
    char module;
    int fd;
    int connected;
    int proto;                 /* 0 = DExtra, 1 = DCS */
    int tries;
    uint64_t last_connect, last_rx, last_alive;
    uint64_t frames_in, frames_out;
    uint8_t hdr[DSTAR_HEADER_LEN];
    int has_hdr;
};

static struct peer peers[MAX_PEERS];
static int peer_count;
static uint16_t peer_port = 30001;
static uint16_t peer_port_dcs = 30051;
static struct link links[MAX_LINKS];
static int link_count;

/* ---------- Meldung an die Peers (Port 10002) ---------- */

/* XLXd meldet sich bei den Peers mit einem 39-Byte-Paket:
 *   'L' | Rufzeichen (8) | 0x02 | Anzahl | 0x01 | Modulbuchstaben | 0
 * Der Peer antwortet mit 'A' und derselben Struktur.  Ohne diese Meldung
 * gilt der Reflektor in den Listen der Gegenstellen als offline. */
static int status_fd = -1;
static const char *status_call = "XLX030";
static uint64_t status_rx_total, status_rx_announce, status_rx_answer;
static uint64_t status_tx_total, status_last_rx;
/* Der Sammler der Reflektorlisten (xlxapi.rlx.lu) ist kein Interlink-Peer,
 * nimmt aber dieselbe Meldung entgegen und antwortet mit einem N-Paket. */
static const char *status_registry = "xlxapi.rlx.lu";
static struct sockaddr_in status_registry_addr;
static int status_registry_ok;

/* Wer meldet sich bei uns?  Eine Zeile je Gegenstelle. */
#define STATUS_PEERS 64
struct status_peer_rec {
    uint32_t ip;            /* Netzwerkreihenfolge */
    uint64_t last_seen;     /* time(NULL) */
    uint32_t announces;     /* 'L' */
    uint32_t answers;       /* 'A' */
};
static struct status_peer_rec status_peer_list[STATUS_PEERS];
static int status_peer_used;

static void peer_status_open(void)
{
    if (status_fd >= 0)
        return;
    status_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (status_fd < 0)
        return;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(10002);
    if (bind(status_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(status_fd);
        status_fd = -1;
        return;
    }
    int fl = fcntl(status_fd, F_GETFL, 0);
    fcntl(status_fd, F_SETFL, fl | O_NONBLOCK);
}

static void peer_status_send(void)
{
    if (status_fd < 0)
        return;

    uint8_t pkt[39];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 'L';
    snprintf((char *)pkt + 1, 9, "%-8.8s", status_call);
    pkt[9] = 0x02;

    char mods[27];
    int nm = 0;
    for (int i = 0; i < link_count && nm < 26; i++) {
        if (!links[i].used || !links[i].connected || !links[i].module)
            continue;
        int seen = 0;
        for (int k = 0; k < nm; k++)
            if (mods[k] == links[i].module) { seen = 1; break; }
        if (!seen)
            mods[nm++] = links[i].module;
    }
    mods[nm] = 0;
    pkt[10] = (uint8_t)nm;
    pkt[11] = 0x01;
    memcpy(pkt + 12, mods, (size_t)(nm < 26 ? nm : 26));

    for (int i = 0; i < peer_count; i++) {
        if (!peers[i].resolved)
            continue;
        struct sockaddr_in to = peers[i].addr;
        to.sin_port = htons(10002);
        if (sendto(status_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to)) > 0)
            status_tx_total++;
    }

    if (!status_registry_ok) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(status_registry, NULL, &hints, &res) == 0 && res) {
            memset(&status_registry_addr, 0, sizeof(status_registry_addr));
            status_registry_addr.sin_family = AF_INET;
            status_registry_addr.sin_port = htons(10002);
            status_registry_addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
            status_registry_ok = 1;
            freeaddrinfo(res);
        }
    }
    if (status_registry_ok) {
        if (sendto(status_fd, pkt, sizeof(pkt), 0,
                   (struct sockaddr *)&status_registry_addr,
                   sizeof(status_registry_addr)) > 0)
            status_tx_total++;
    }
}

/* Antworten der Peers abholen: 'L' = Gegenstelle meldet sich,
 * 'A' = Gegenstelle bestaetigt unsere Meldung. */
static void peer_status_read(void)
{
    if (status_fd < 0)
        return;
    uint8_t buf[2048];
    for (int i = 0; i < 64; i++) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(status_fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&from, &flen);
        if (n <= 0)
            break;
        status_rx_total++;
        status_last_rx = (uint64_t)time(NULL);
        int is_l = (buf[0] == 'L');
        int is_a = (buf[0] == 'A');
        if (is_l)
            status_rx_announce++;
        else if (is_a)
            status_rx_answer++;

        if (!is_l && !is_a)
            continue;
        uint32_t ip = from.sin_addr.s_addr;
        int slot = -1;
        for (int k = 0; k < status_peer_used; k++)
            if (status_peer_list[k].ip == ip) { slot = k; break; }
        if (slot < 0) {
            if (status_peer_used >= STATUS_PEERS)
                continue;
            slot = status_peer_used++;
            memset(&status_peer_list[slot], 0, sizeof(status_peer_list[slot]));
            status_peer_list[slot].ip = ip;
        }
        status_peer_list[slot].last_seen = (uint64_t)time(NULL);
        if (is_l)
            status_peer_list[slot].announces++;
        else
            status_peer_list[slot].answers++;
    }
}

/* ---------- Statusdatei fuer das Dashboard ---------- */

/* XLXd schrieb seinen Zustand regelmaessig nach /var/log/xlxd.xml; das
 * Dashboard liest daraus.  Aufbau und Zeitformat sind vom alten Reflektor
 * uebernommen (erste Zeile Version, dann je ein Block pro Abschnitt). */
static void xml_time(uint64_t ms, char *out, size_t cap)
{
    time_t t = ms ? (time_t)(ms / 1000u) : time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char buf[64];
    strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S %Y", &tmv);
    snprintf(out, cap, "%s %s", tmv.tm_wday == 0 ? "Sunday" :
             tmv.tm_wday == 1 ? "Monday" : tmv.tm_wday == 2 ? "Tuesday" :
             tmv.tm_wday == 3 ? "Wednesday" : tmv.tm_wday == 4 ? "Thursday" :
             tmv.tm_wday == 5 ? "Friday" : "Saturday", buf);
}

static void write_status_xml(const char *path, const char *name)
{
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    fprintf(f, "<Version>2.5.1</Version>\n");

    fprintf(f, "<%s  linked peers>\n", name);
    for (int i = 0; i < link_count; i++) {
        struct link *l = &links[i];
        if (!l->used || !l->connected)
            continue;
        char ip[32], ct[80], lt[80];
        inet_ntop(AF_INET, &peers[l->peer].addr.sin_addr, ip, sizeof(ip));
        xml_time(l->last_connect, ct, sizeof(ct));
        xml_time(l->last_rx ? l->last_rx : l->last_connect, lt, sizeof(lt));
        fprintf(f, "<PEER>\n\t<Callsign>%-8.8s</Callsign>\n\t<IP>%s</IP>\n"
                   "\t<LinkedModule>%c</LinkedModule>\n\t<Protocol>%s</Protocol>\n"
                   "\t<ConnectTime>%s</ConnectTime>\n"
                   "\t<LastHeardTime>%s</LastHeardTime>\n</PEER>\n",
                peers[l->peer].name, ip, l->module,
                l->proto == 0 ? "XLX" : "DCS", ct, lt);
    }
    fprintf(f, "</%s  linked peers>\n", name);

    fprintf(f, "<%s  linked nodes>\n</%s  linked nodes>\n", name, name);
    fprintf(f, "<%s  heard users>\n</%s  heard users>\n", name, name);
    fclose(f);
}


static int router_socket = -1;
static struct sockaddr_in router_addr;
static int router_use_tcp = 1;
static char reflector_call[9] = "XRF030";
static char interlink_file[256] = "/programs/dstarconnector/interlink";
static uint16_t api_port = 8133;
static int verbose;
static time_t started_at;
static uint64_t packet_id = 1;
static uint32_t announce_seq;
static char router_text[64];

static struct {
    uint64_t rx_frames, tx_frames, rx_header, tx_header, connects, disc, bad;
    uint64_t router_hb;
} stats;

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

/* ---------- Peerliste ---------- */

static int parse_interlink(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "dstarconnector: %s nicht lesbar\n", path);
        return -1;
    }
    char line[512];
    peer_count = 0;
    while (fgets(line, sizeof(line), f) && peer_count < MAX_PEERS) {
        char *p = line;
        while (*p && isspace((unsigned char)*p))
            p++;
        if (*p == '#' || *p == 0)
            continue;
        char name[16] = "", host[64], mods[MAX_MODULES + 1] = "";
        if (sscanf(p, "%15s %63s %26s", name, host, mods) < 2)
            continue;
        struct peer *pe = &peers[peer_count];
        memset(pe, 0, sizeof(*pe));
        snprintf(pe->name, sizeof(pe->name), "%s", name);
        snprintf(pe->host, sizeof(pe->host), "%s", host);
        snprintf(pe->modules, sizeof(pe->modules), "%s", mods);
        peer_count++;
    }
    fclose(f);
    return peer_count;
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

static int peer_resolve(struct peer *pe)
{
    if (pe->resolved)
        return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(pe->host, NULL, &hints, &res) != 0 || !res)
        return -1;
    memset(&pe->addr, 0, sizeof(pe->addr));
    pe->addr.sin_family = AF_INET;
    pe->addr.sin_port = htons(peer_port);
    pe->addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    pe->resolved = 1;
    return 0;
}

/* ---------- Links ---------- */


/* DCS-Rufzeichen: aus XRF030 wird DCS030 (wie im Referenzserver). */
static void dcs_callsign(char out[8])
{
    memset(out, ' ', 8);
    out[0] = 'D';
    out[1] = 'C';
    out[2] = 'S';
    const char *num = reflector_call;
    size_t len = strlen(num);
    if (len >= 3)
        memcpy(out + 3, num + len - 3, 3);
    else
        memcpy(out + 3, "030", 3);
}

static int link_open(int peer_idx, char module)
{
    if (link_count >= MAX_LINKS)
        return -1;
    struct link *l = &links[link_count];
    memset(l, 0, sizeof(*l));
    l->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (l->fd < 0)
        return -1;
    l->used = 1;
    l->peer = peer_idx;
    l->module = module;
    link_count++;
    return 0;
}

static void link_send_connect(struct link *l)
{
    struct peer *pe = &peers[l->peer];
    if (peer_resolve(pe) < 0)
        return;

    if (l->proto == 0) {
        uint8_t pkt[11];
        memset(pkt, 0, sizeof(pkt));
        char call[8];
        memset(call, ' ', sizeof(call));
        for (int i = 0; i < 8 && reflector_call[i]; i++)
            call[i] = reflector_call[i];
        memcpy(pkt, call, 8);
        pkt[8] = (uint8_t)l->module;
        pkt[9] = (uint8_t)l->module;
        pkt[10] = 0;
        pe->addr.sin_port = htons(peer_port);
        sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&pe->addr, sizeof(pe->addr));
    } else {
        uint8_t pkt[519];
        memset(pkt, 0, sizeof(pkt));
        char call[8];
        dcs_callsign(call);
        memcpy(pkt, call, 8);
        pkt[8] = (uint8_t)l->module;
        pkt[9] = (uint8_t)l->module;
        pe->addr.sin_port = htons(peer_port_dcs);
        sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&pe->addr, sizeof(pe->addr));
    }
    l->last_connect = now_ms();
    l->tries++;
}

/* DCS-Peer-Keepalive: 17 Byte, eigenes und fremdes Rufzeichen mit Modul. */
static void link_send_alive(struct link *l)
{
    struct peer *pe = &peers[l->peer];
    if (l->proto == 0) {
        char call[8];
        memset(call, ' ', sizeof(call));
        for (int i = 0; i < 8 && reflector_call[i]; i++)
            call[i] = reflector_call[i];
        sendto(l->fd, call, 8, 0, (struct sockaddr *)&pe->addr, sizeof(pe->addr));
    } else {
        uint8_t pkt[17];
        memset(pkt, 0, sizeof(pkt));
        char call[8];
        dcs_callsign(call);
        call[7] = (char)l->module;
        memcpy(pkt, call, 8);
        char pc[8];
        memset(pc, ' ', sizeof(pc));
        snprintf(pc, sizeof(pc), "%-7.7s", pe->name);
        pc[7] = (char)l->module;
        memcpy(pkt + 8, pc, 8);
        pkt[16] = 0;
        sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&pe->addr, sizeof(pe->addr));
    }
    l->last_alive = now_ms();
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
    snprintf(info, sizeof(info), "dstarconnector 1.0 %04d-%02d-%02d %s",
             atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
    /* Typen fuer den Router: nur diese bekommt das Programm */
    size_t len = strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|33"); }
    len = strlen(info);
    uint8_t packet[DR_HEADER_LEN + 64];
    encode_header(packet, DR_TYPE_HEARTBEAT, 0, 0, 0, (uint32_t)len);
    write_be32(packet + 28, 0x4453434eu);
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

static void announce_modules(void)
{
    if (router_socket < 0)
        return;
    int n = 0;
    char mods[MAX_MODULES + 1];
    for (int i = 0; i < link_count; i++) {
        if (!links[i].used || !links[i].connected)
            continue;
        int seen = 0;
        for (int k = 0; k < n; k++)
            if (mods[k] == links[i].module) seen = 1;
        if (!seen && n < MAX_MODULES)
            mods[n++] = links[i].module;
    }
    if (!n)
        return;

    uint8_t payload[9 + 1 + 10 * MAX_MODULES];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;
    size_t offset = 9;
    payload[offset++] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        write_be64(payload + offset, (uint64_t)(unsigned char)mods[i]);
        payload[offset + 8] = DR_TYPE_DSTAR;
        payload[offset + 9] = 0;
        offset += 10;
    }
    write_be32(payload, 0x4453434eu);      /* "DSCN" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    encode_header(packet, DR_TYPE_ROUTING, 0, 0, 0, (uint32_t)offset);
    write_be32(packet + 28, 0x4453434eu);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    sendto(router_socket, packet, DR_HEADER_LEN + offset, 0,
           (struct sockaddr *)&router_addr, sizeof(router_addr));
}

/* ---------- Typ 33 ---------- */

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
    if (frame12)
        memcpy(payload + 4, frame12, DSTAR_FRAME_LEN);
    if (header41) {
        memcpy(payload + DS_PAYLOAD_BASE, header41, DSTAR_HEADER_LEN);
        len = DS_PAYLOAD_BASE + DSTAR_HEADER_LEN;
    }
    if (router_socket >= 0)
        router_send(DR_TYPE_DSTAR, 0, (uint64_t)(unsigned char)module, payload, len);
}

/* ---------- Empfang vom Peer ---------- */

static void link_handle(struct link *l, const uint8_t *buf, size_t n)
{
    if (n <= 22) {
        /* Kleine Steuerpakete: Verbindungsbestaetigung (11/14 Byte) oder
         * Keepalives in verschiedenen Groessen (DExtra/DCS). Alle halten
         * den Link am Leben, sonst wuerden ruhige Module periodisch
         * getrennt und neu verbunden. */
        if ((n == 11 || n == 14) && !l->connected) {
            l->connected = 1;
            stats.connects++;
            if (verbose)
                fprintf(stderr, "dstarconnector: %s Modul %c verbunden\n",
                        peers[l->peer].name, l->module);
        }
        l->last_rx = now_ms();
        return;
    }
    if (n >= 58 && buf[0] == '0' && buf[1] == '0' && buf[2] == '0' && buf[3] == '1') {
        /* DCS-Sprachrahmen: Stream bei 43, Flags bei 45, Daten ab 46 */
        uint16_t stream = (uint16_t)(buf[43] | (buf[44] << 8));
        uint8_t flag = buf[45];
        int last = (flag & 0x40) != 0;
        if ((flag & 0x1F) == 0) {
            uint8_t full[DSTAR_HEADER_LEN];
            memcpy(full, buf + 4, 39);
            memset(full + 39, 0, 2);
            send_to_router(DS_KIND_HEADER, l->module, stream, NULL, full);
            stats.rx_header++;
        }
        send_to_router(last ? DS_KIND_LAST : DS_KIND_VOICE, l->module, stream,
                       buf + 46, NULL);
        l->last_rx = now_ms();
        l->frames_in++;
        stats.rx_frames++;
        return;
    }
    if (n == 56 && buf[0] == 'D' && buf[1] == 'S' && buf[2] == 'V' && buf[3] == 'T' &&
        buf[4] == 0x10) {
        uint16_t stream = (uint16_t)(buf[12] | (buf[13] << 8));
        send_to_router(DS_KIND_HEADER, l->module, stream, NULL, buf + 15);
        l->last_rx = now_ms();
        l->frames_in++;
        stats.rx_header++;
        return;
    }
    if (n == 27 && buf[0] == 'D' && buf[1] == 'S' && buf[2] == 'V' && buf[3] == 'T' &&
        buf[4] == 0x20) {
        uint16_t stream = (uint16_t)(buf[12] | (buf[13] << 8));
        int last = (buf[14] & 0x40) != 0;
        send_to_router(last ? DS_KIND_LAST : DS_KIND_VOICE, l->module, stream,
                       buf + 15, NULL);
        l->last_rx = now_ms();
        l->frames_in++;
        stats.rx_frames++;
        return;
    }
    /* Nur zaehlen, solange der Link noch nicht steht - sonst ueberfluten
     * die Text-Antworten fremder DCS-Server den Zaehler. */
    if (!l->connected)
        stats.bad++;
}

/* ---------- Senden zum Peer ---------- */

static void link_send_header(struct link *l, uint16_t stream, const uint8_t *hdr)
{
    if (l->proto == 1) {
        /* DCS: kein separates Kopf-Paket. Kopf merken, er wird in jedes
         * Sprachpaket eingebettet (wie im xlxd-Original). */
        memcpy(l->hdr, hdr, DSTAR_HEADER_LEN);
        l->has_hdr = 1;
        return;
    }
    uint8_t pkt[56];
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
    if (sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&peers[l->peer].addr,
               sizeof(peers[l->peer].addr)) > 0) {
        l->frames_out++;
        stats.tx_header++;
    }
}

static void link_send_frame(struct link *l, uint16_t stream, int last,
                            uint8_t counter, const uint8_t *frame)
{
    static const uint8_t eot[12] = {
        0x55, 0xC8, 0x7A, 0, 0, 0, 0, 0, 0, 0x25, 0x1A, 0xC6
    };
    if (l->proto == 1) {
        uint8_t pkt[100];
        memset(pkt, 0, sizeof(pkt));
        memcpy(pkt, "0001", 4);
        if (l->has_hdr)
            memcpy(pkt + 4, l->hdr, 39);
        pkt[43] = (uint8_t)(stream & 0xff);
        pkt[44] = (uint8_t)(stream >> 8);
        pkt[45] = (uint8_t)((counter & 0x1F) | (last ? 0x40 : 0));
        memcpy(pkt + 46, last ? eot : frame, DSTAR_FRAME_LEN);
        pkt[61] = 0x01;
        pkt[63] = 0x21;
        if (sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&peers[l->peer].addr,
                   sizeof(peers[l->peer].addr)) > 0) {
            l->frames_out++;
            stats.tx_frames++;
        }
        return;
    }
    uint8_t pkt[27];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, "DSVT", 4);
    pkt[4] = 0x20;
    pkt[8] = 0x20;
    pkt[12] = (uint8_t)(stream & 0xff);
    pkt[13] = (uint8_t)(stream >> 8);
    pkt[14] = (uint8_t)((counter & 0x1F) | (last ? 0x40 : 0));
    memcpy(pkt + 15, last ? eot : frame, DSTAR_FRAME_LEN);
    if (sendto(l->fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&peers[l->peer].addr,
               sizeof(peers[l->peer].addr)) > 0) {
        l->frames_out++;
        stats.tx_frames++;
    }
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
    /* Module kommen von aussen; eigene nur ueber die Peer-Kennung
     * unterscheidbar, daher hier ohne Ruecklaufsperre. */
    static uint8_t counter;
    if (kind == DS_KIND_HEADER)
        counter = 0;
    else
        counter = (uint8_t)((counter + 1) % 21);

    for (int i = 0; i < link_count; i++) {
        struct link *l = &links[i];
        if (!l->used || !l->connected || l->module != module)
            continue;
        if (kind == DS_KIND_HEADER) {
            if (l->proto == 1)
                link_send_header(l, stream, hdr);
            else
                for (int r = 0; r < 5; r++)
                    link_send_header(l, stream, hdr);
        } else {
            link_send_frame(l, stream, kind == DS_KIND_LAST, counter, frame);
        }
    }
}

/* ---------- Web-API ---------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status_peers")) {
        webapi_add(b, "{\"peers\":[");
        int written = 0;
        uint64_t now = (uint64_t)time(NULL);
        for (int i = 0; i < status_peer_used; i++) {
            char ip[32];
            inet_ntop(AF_INET, &status_peer_list[i].ip, ip, sizeof(ip));
            webapi_addf(b, "%s{\"address\":\"%s\",\"seen\":%llu,"
                        "\"announce\":%u,\"answer\":%u}",
                        written ? "," : "", ip,
                        (unsigned long long)(now - status_peer_list[i].last_seen),
                        status_peer_list[i].announces,
                        status_peer_list[i].answers);
            written++;
        }
        webapi_add(b, "],");
        webapi_addf(b, "\"last\":%llu}", (unsigned long long)status_last_rx);
        return 0;
    }

    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"dstarconnector\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"reflector\":\"%s\",\"router\":\"%s\",",
                    reflector_call, router_text);
        webapi_addf(b, "\"interlink\":\"%s\",", interlink_file);
        int up = 0;
        for (int i = 0; i < link_count; i++)
            if (links[i].used && links[i].connected)
                up++;
        webapi_addf(b, "\"links\":%d,\"links_up\":%d,", link_count, up);
        webapi_addf(b, "\"rx_header\":%llu,\"rx_frames\":%llu,",
                    (unsigned long long)stats.rx_header,
                    (unsigned long long)stats.rx_frames);
        webapi_addf(b, "\"tx_header\":%llu,\"tx_frames\":%llu,",
                    (unsigned long long)stats.tx_header,
                    (unsigned long long)stats.tx_frames);
        webapi_addf(b, "\"peer_tx\":%llu,\"peer_rx\":%llu,",
                    (unsigned long long)status_tx_total,
                    (unsigned long long)status_rx_total);
        webapi_addf(b, "\"peer_announce\":%llu,\"peer_answer\":%llu,",
                    (unsigned long long)status_rx_announce,
                    (unsigned long long)status_rx_answer);
        webapi_addf(b, "\"connects\":%llu,\"disc\":%llu,\"bad\":%llu}",
                    (unsigned long long)stats.connects,
                    (unsigned long long)stats.disc,
                    (unsigned long long)stats.bad);
        return 0;
    }
    if (!strcmp(path, "/api/links")) {
        webapi_add(b, "{\"links\":[");
        int written = 0;
        uint64_t now = now_ms();
        for (int i = 0; i < link_count; i++) {
            struct link *l = &links[i];
            if (!l->used)
                continue;
            webapi_addf(b, "%s{\"peer\":", written ? "," : "");
            webapi_str(b, peers[l->peer].name);
            webapi_addf(b, ",\"host\":");
            webapi_str(b, peers[l->peer].host);
            {
                char pip[32];
                inet_ntop(AF_INET, &peers[l->peer].addr.sin_addr, pip, sizeof(pip));
                webapi_addf(b, ",\"ip\":\"%s\"", pip);
            }
            webapi_addf(b, ",\"module\":\"%c\",\"connected\":%s,"
                        "\"rx\":%llu,\"tx\":%llu,\"seen\":%lld}",
                        l->module,
                        l->connected ? "true" : "false",
                        (unsigned long long)l->frames_in,
                        (unsigned long long)l->frames_out,
                        l->last_rx ? (long long)((now - l->last_rx) / 1000) : -1LL);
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
        "  --router      Router-Endpunkt (TCP Default, --udp erzwingt UDP)\n"
        "  --interlink   Peerliste (Default %s)\n"
        "  --reflector   eigenes Rufzeichen fuer die Peers (Default %s)\n"
        "  --modules     nur diese Module verlinken (Default: wie in der Datei)\n"
        "  --peer-port   DExtra-Port der Peers (Default %d)\n"
        "  --peer-port-dcs  DCS-Port der Peers (Default 30051)\n"
        "  --api <port>  Webstatistik (Default %u, 0 = aus)\n"
        "  --verbose     Verbindungsaufbau und Rahmen loggen\n",
        prog, interlink_file, reflector_call, peer_port, api_port);
}

int main(int argc, char **argv)
{
    const char *router_arg = NULL;
    const char *only_modules = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc)
            router_arg = argv[++i];
        else if (!strcmp(argv[i], "--udp"))
            router_use_tcp = 0;
        else if (!strcmp(argv[i], "--interlink") && i + 1 < argc)
            snprintf(interlink_file, sizeof(interlink_file), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--reflector") && i + 1 < argc)
            snprintf(reflector_call, sizeof(reflector_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--modules") && i + 1 < argc)
            only_modules = argv[++i];
        else if (!strcmp(argv[i], "--peer-port") && i + 1 < argc)
            peer_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--peer-port-dcs") && i + 1 < argc)
            peer_port_dcs = (uint16_t)atoi(argv[++i]);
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
    if (parse_interlink(interlink_file) <= 0) {
        fprintf(stderr, "dstarconnector: keine Peers in %s\n", interlink_file);
        return 1;
    }
    if (parse_addr(router_arg, &router_addr, 4500) < 0) {
        fprintf(stderr, "dstarconnector: bad router address\n");
        return 1;
    }
    snprintf(router_text, sizeof(router_text), "%s", router_arg);
    started_at = time(NULL);
    signal(SIGPIPE, SIG_IGN);

    /* Links anlegen */
    for (int p = 0; p < peer_count; p++) {
        const char *mods = only_modules ? only_modules : peers[p].modules;
        for (const char *m = mods; *m; m++) {
            if (*m < 'A' || *m > 'Z')
                continue;
            if (link_open(p, *m) < 0)
                break;
        }
    }
    if (!link_count) {
        fprintf(stderr, "dstarconnector: keine Module zum Verlinken\n");
        return 1;
    }
    fprintf(stderr, "dstarconnector: %d Peers, %d Links, Rufzeichen %s\n",
            peer_count, link_count, reflector_call);

    router_connect();

    if (api_port) {
        webapi_set_endpoints("\"/api/status\",\"/api/links\",\"/api/status_peers\"");
        webapi_start("dstarconnector", api_port, api_handler);
    }

    uint64_t next_announce = 0;
    uint64_t next_status = 0;
    const char *status_path = "/var/log/xlxd.xml";
    const char *status_name = "XLX030";
    uint64_t next_hb = 0;
    uint64_t next_router_try = 0;

    for (;;) {
        struct pollfd pfd[MAX_LINKS + 1];
        int idx[MAX_LINKS + 1];
        int nfd = 0;
        for (int i = 0; i < link_count; i++) {
            pfd[nfd].fd = links[i].fd;
            pfd[nfd].events = POLLIN;
            idx[nfd] = i;
            nfd++;
        }
        if (router_socket >= 0) {
            pfd[nfd].fd = router_socket;
            pfd[nfd].events = POLLIN;
            idx[nfd] = -1;
            nfd++;
        }

        int rc = poll(pfd, (nfds_t)nfd, 200);
        uint64_t now = now_ms();

        if (status_fd < 0)
            peer_status_open();
        peer_status_read();
        if (now >= next_status) {
            write_status_xml(status_path, status_name);
            peer_status_open();
            peer_status_send();
            next_status = now + 30000;
        }

        if (rc > 0) {
            for (int i = 0; i < nfd; i++) {
                if (!(pfd[i].revents & (POLLIN | POLLHUP | POLLERR)))
                    continue;
                if (idx[i] < 0) {
                    uint8_t pkt[2048];
                    ssize_t rn = recv(router_socket, pkt, sizeof(pkt), 0);
                    if (rn <= 0) {
                        close(router_socket);
                        router_socket = -1;
                        next_router_try = now + 5000;
                    } else {
                        router_handle(pkt, (size_t)rn);
                    }
                } else {
                    struct link *l = &links[idx[i]];
                    uint8_t buf[1024];
                    ssize_t rn = recv(l->fd, buf, sizeof(buf), 0);
                    if (rn > 0)
                        link_handle(l, buf, (size_t)rn);
                }
            }
        }

        if (router_socket < 0 && now >= next_router_try) {
            if (router_connect() == 0)
                next_announce = 0;
            else
                next_router_try = now + 10000;
        }

        if (router_socket >= 0 && now >= next_hb) {
            send_router_heartbeat();
            next_hb = now + 10000;
        }
        if (now >= next_announce) {
            announce_modules();
            next_announce = now + 10000;
        }

        /* Frische Uhrzeit nach dem Paketempfang: link_handle() setzt
         * last_rx waehrend des Durchlaufs auf now_ms(). Mit dem alten
         * "now" von vor dem poll wuerde now - last_rx unterlaufen
         * (uint64_t) und der Silence-Timeout sofort feuern. */
        uint64_t mnow = now_ms();
        for (int i = 0; i < link_count; i++) {
            struct link *l = &links[i];
            if (!l->used)
                continue;
            if (!l->connected && mnow - l->last_connect > RECONNECT_MS) {
                /* Zwei Versuche ueber DExtra, danach dasselbe per DCS. */
                if (l->tries >= 2 && l->proto == 0) {
                    l->proto = 1;
                    l->tries = 0;
                    if (verbose)
                        fprintf(stderr, "dstarconnector: %s Modul %c auf DCS\n",
                                peers[l->peer].name, l->module);
                }
                link_send_connect(l);
            }
            if (l->connected && mnow - l->last_alive > RECONNECT_MS)
                link_send_alive(l);
            if (l->connected && l->last_rx && l->last_rx < mnow &&
                mnow - l->last_rx > SILENCE_MS) {
                l->connected = 0;
                l->last_connect = 0;
                stats.disc++;
            }
        }
    }
}
