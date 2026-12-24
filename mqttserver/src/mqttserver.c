/*
 * mqttserver.c - minimaler MQTT-Broker fuer MeshCom/MeshCore
 *
 * Lokale Clients (Gateways, Apps) verbinden sich per MQTT 3.1.1, der
 * Broker verteilt Nachrichten unter den Clients und gibt jede Meldung
 * zusaetzlich als DRTR Typ 16 an den Router.  Meldungen vom Router
 * werden an alle passenden Abonnenten zugestellt.
 *
 * Unterstuetzt: CONNECT/CONNACK, SUBSCRIBE/SUBACK, PUBLISH QoS0+1,
 * PUBACK, PINGREQ/PINGRESP, DISCONNECT, Wildcards + und #.
 * Kein Retain, kein QoS2, keine Sessions ueber Verbindungsende hinaus.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_MQTT         16
#define MAX_CLIENTS          32
#define MAX_SUBS             16
#define MAX_PACKET           8192
#define MQTT_MAX_TOPIC       256

struct mqtt_sub { char filter[160]; };

struct mqtt_client {
    int fd;
    int used;
    char id[64];
    char user[32];
    int connected;
    int proto;              /* 4 = MQTT 3.1.1, 5 = MQTT 5 */
    int sniffed;            /* Startbytes schon protokolliert */
    unsigned char in[MAX_PACKET];
    size_t in_len;
    struct mqtt_sub subs[MAX_SUBS];
    int sub_count;
    uint64_t rx_msgs, tx_msgs;
    time_t since;
};

static struct mqtt_client clients[MAX_CLIENTS];
static int listen_fd = -1;
static uint16_t listen_port = 1883;
static uint16_t api_port = 8016;
static char broker_user[64];
static char broker_pass[64];
static int verbose;
static volatile sig_atomic_t keep_running = 1;
static uint64_t total_in, total_out, total_from_router, total_to_router;

static int router_socket = -1;
static struct sockaddr_in router_addr;
static int router_use_tcp = 1;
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
static time_t last_heartbeat;
static time_t started_at;

static void stop_handler(int s) { (void)s; keep_running = 0; }

/* ---- Echo-Schutz ----
 * Eine lokal eingelieferte Meldung kommt ueber den Broker/Router wieder
 * zurueck.  Die letzten Meldungen werden kurz gemerkt (Hash + Zeit),
 * damit sie nicht doppelt an Clients gehen. */
#define ECHO_SLOTS 64
#define ECHO_TTL_S  10

struct echo_entry { uint32_t hash; time_t when; };
static struct echo_entry echo_ring[ECHO_SLOTS];
static int echo_next;

static uint32_t fnv1a(const uint8_t *d, size_t n, uint32_t seed)
{
    uint32_t h = seed ? seed : 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= d[i];
        h *= 16777619u;
    }
    return h;
}

static void echo_remember(const char *topic, const uint8_t *payload, size_t len)
{
    uint32_t h = fnv1a((const uint8_t *)topic, strlen(topic), 0);
    h = fnv1a(payload, len, h);
    echo_ring[echo_next].hash = h;
    echo_ring[echo_next].when = time(NULL);
    echo_next = (echo_next + 1) % ECHO_SLOTS;
}

static int echo_seen(const char *topic, const uint8_t *payload, size_t len)
{
    uint32_t h = fnv1a((const uint8_t *)topic, strlen(topic), 0);
    h = fnv1a(payload, len, h);
    time_t now = time(NULL);
    for (int i = 0; i < ECHO_SLOTS; i++) {
        if (!echo_ring[i].when)
            continue;
        if (now - echo_ring[i].when > ECHO_TTL_S)
            continue;
        if (echo_ring[i].hash == h)
            return 1;
    }
    return 0;
}


static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

static void write_be32(uint8_t *p, uint32_t v)
{ p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }
static void write_be64(uint8_t *p, uint64_t v)
{ for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }

static uint32_t crc32_dr(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int b = 0; b < 8; b++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return ~c;
}

static int send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int resolve(const char *spec, uint16_t def_port, struct sockaddr_in *out)
{
    char host[160];
    uint16_t port = def_port;
    const char *colon = strrchr(spec, ':');
    if (colon) {
        size_t n = (size_t)(colon - spec);
        if (n >= sizeof(host)) return -1;
        memcpy(host, spec, n); host[n] = 0;
        port = (uint16_t)atoi(colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", spec);
    }
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) return 0;
    return -1;
}

/* ---------------- router link ---------------- */

static void router_connect(void)
{
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return;
    if (router_use_tcp &&
        connect(fd, (struct sockaddr *)&router_addr, sizeof(router_addr)) != 0) {
        close(fd);
        return;
    }
    router_socket = fd;
    if (verbose)
        fprintf(stderr, "mqttserver: datarouter connected (%s)\n",
                router_use_tcp ? "tcp" : "udp");
}

static int send_router_raw(const uint8_t *pkt, size_t len)
{
    if (router_socket < 0) return -1;
    if (router_use_tcp) return send_all(router_socket, pkt, len);
    ssize_t n = sendto(router_socket, pkt, len, 0,
                       (struct sockaddr *)&router_addr, sizeof(router_addr));
    return (n == (ssize_t)len) ? 0 : -1;
}

static void send_heartbeat(void)
{
    if (router_socket < 0) return;
    char info[72];
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;
    int month = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(d, months + i * 3, 3)) { month = i + 1; break; }
    int len = snprintf(info, sizeof(info), "mqttserver 1.0 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
                       atoi(d + 7), month, atoi(d + 4), __TIME__);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|16"); }
    len = (int)strlen(info);
    uint8_t pkt[DR_HEADER_LEN + sizeof(info)];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4D515453);      /* "MQTS" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    send_router_raw(pkt, DR_HEADER_LEN + (size_t)len);
}

/* Payload im Router: [topic_len 2B][topic][payload] */
static void publish_to_router(const char *topic, const uint8_t *payload,
                              size_t plen)
{
    size_t tlen = strlen(topic);
    if (tlen == 0 || tlen > MQTT_MAX_TOPIC)
        return;
    if (router_socket < 0)
        return;
    size_t total = 2 + tlen + plen;
    if (total > MAX_PACKET)
        return;
    uint8_t pkt[DR_HEADER_LEN + MAX_PACKET];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_MQTT;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4D515453);
    write_be64(pkt + 40, 0);               /* Broadcast */
    uint8_t *o = pkt + DR_HEADER_LEN;
    o[0] = (uint8_t)(tlen >> 8);
    o[1] = (uint8_t)tlen;
    memcpy(o + 2, topic, tlen);
    if (plen)
        memcpy(o + 2 + tlen, payload, plen);
    write_be32(pkt + 48, (uint32_t)total);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + total) == 0) {
        total_to_router++;
        echo_remember(topic, payload, plen);
    }
}


/* Routen-Ankuendigung (Typ 4): ohne sie kennt der Router den Broker nur als
 * Interface. Standard ist die Broadcast-Route (dst 0, Typ 16); mit
 * --announce lassen sich zusaetzliche IDs ankuendigen. */
static uint64_t announce_ids[32];
static int announce_count;
static uint32_t announce_seq;
static time_t last_announce;


/* Topic-Hash: bindet einen Filter an eine 64-Bit-ID, damit der Router
 * Abonnements als Routen fuehren kann. */
static uint64_t topic_hash(const char *s)
{
    uint64_t h = 1469598103934665603ull;
    while (*s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= 1099511628211ull;
    }
    return h ? h : 1;
}

static int filter_is_wildcard(const char *f)
{
    return strchr(f, '+') != NULL || strchr(f, '#') != NULL;
}

/* Alle Filter der verbundenen Clients, ohne Doppelte. */
static int collect_filters(char out[][160], int max)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].used)
            continue;
        for (int s = 0; s < clients[i].sub_count; s++) {
            const char *f = clients[i].subs[s].filter;
            int have = 0;
            for (int k = 0; k < n; k++)
                if (!strcmp(out[k], f)) { have = 1; break; }
            if (!have && n < max)
                snprintf(out[n++], 160, "%s", f);
        }
    }
    return n;
}
static void send_announce(void)
{
    if (router_socket < 0)
        return;
    /* Angekuendigt wird, was tatsaechlich abonniert ist:
     *  - exakte Filter als eigene Route (Hash der Topic)
     *  - Filter mit + oder # als Broadcast-Route (dst 0), weil sich
     *    Muster nicht auf eine ID abbilden lassen */
    char filters[48][160];
    int fcount = collect_filters(filters, 48);
    uint64_t ids[50];
    int n = 0;
    int wildcard = 0;
    for (int i = 0; i < fcount; i++) {
        if (filter_is_wildcard(filters[i])) {
            wildcard = 1;
            continue;
        }
        uint64_t h = topic_hash(filters[i]);
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (ids[k] == h) { dup = 1; break; }
        if (!dup && n < 49)
            ids[n++] = h;
    }
    for (int i = 0; i < announce_count && n < 49; i++) {
        uint64_t id = announce_ids[i];
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (ids[k] == id) { dup = 1; break; }
        if (!dup)
            ids[n++] = id;
    }
    if (wildcard)
        ids[n++] = 0;                   /* Muster: Broadcast */
    if (!n)
        return;                         /* nichts abonniert */
    uint8_t payload[9 + 1 + 51 * 10];
    memset(payload, 0, sizeof(payload));
    size_t offset = 9;
    payload[8] = 0;                     /* keine Typ-Eintraege */
    payload[offset++] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        write_be64(payload + offset, ids[i]);
        payload[offset + 8] = DR_TYPE_MQTT;
        payload[offset + 9] = 0;        /* Metrik */
        offset += 10;
    }
    write_be32(payload, 0x4D515453);   /* "MQTS" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t pkt[DR_HEADER_LEN + sizeof(payload)];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = 4;                     /* Routing-Information */
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4D515453);
    write_be32(pkt + 48, (uint32_t)offset);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    memcpy(pkt + DR_HEADER_LEN, payload, offset);
    if (send_router_raw(pkt, DR_HEADER_LEN + offset) < 0) {
        if (router_use_tcp) { close(router_socket); router_socket = -1; }
        return;
    }
    if (verbose)
        fprintf(stderr, "mqttserver: %d Ziel(e) angekuendigt (Typ 16)\n", n);
}
/* ---------------- topic matching ---------------- */

static int topic_matches(const char *filter, const char *topic)
{
    const char *f = filter, *t = topic;
    while (*f) {
        if (*f == '#') {
            return 1;              /* matches everything that is left */
        }
        if (*f == '+') {
            while (*t && *t != '/') t++;
            f++;
            if (*f == '/' && *t == '/') { f++; t++; continue; }
            if (*f == 0 && *t == 0) return 1;
            if (*f == 0) return 0;
            continue;
        }
        if (*f != *t)
            return 0;
        f++; t++;
    }
    return *t == 0;
}

static void deliver_local(const char *topic, const uint8_t *payload, size_t len,
                          int except_fd)
{
    uint8_t out[MAX_PACKET + 16];
    size_t tlen = strlen(topic);
    if (!tlen || tlen > MQTT_MAX_TOPIC)
        return;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].used || clients[i].fd < 0)
            continue;
        if (clients[i].fd == except_fd)
            continue;
        int match = 0;
        for (int s = 0; s < clients[i].sub_count; s++)
            if (topic_matches(clients[i].subs[s].filter, topic)) { match = 1; break; }
        if (!match)
            continue;

        /* MQTT5 schreibt zwischen Topic und Nutzdaten ein Properties-Feld
         * (Laenge 0, wenn keine gesetzt sind). Ohne das Byte verwirft der
         * Client das Paket. */
        size_t props = (clients[i].proto == 5) ? 1 : 0;
        size_t rl = 2 + tlen + props + len;
        if (rl > MAX_PACKET)
            continue;
        size_t o = 0;
        out[o++] = 0x30;                 /* PUBLISH, QoS 0 */
        size_t v = rl;
        do {
            uint8_t byte = (uint8_t)(v % 128);
            v /= 128;
            if (v) byte |= 0x80;
            out[o++] = byte;
        } while (v);
        out[o++] = (uint8_t)(tlen >> 8);
        out[o++] = (uint8_t)tlen;
        memcpy(out + o, topic, tlen); o += tlen;
        if (props)
            out[o++] = 0x00;             /* leere Properties */
        if (len) { memcpy(out + o, payload, len); o += len; }

        if (send_all(clients[i].fd, out, o) == 0) {
            clients[i].tx_msgs++;
            total_out++;
        } else {
            close(clients[i].fd);
            clients[i].fd = -1;
        }
    }
}

/* ---------------- MQTT packet handling ---------------- */

static void send_connack(int fd, int accepted, int level)
{
    if (level == 5) {
        /* MQTT5: Reason-Code plus leere Properties */
        uint8_t p[5] = { 0x20, 0x03, 0x00, (uint8_t)(accepted ? 0x00 : 0x86), 0x00 };
        send_all(fd, p, sizeof(p));
        return;
    }
    uint8_t p[4] = { 0x20, 0x02, 0x00, (uint8_t)(accepted ? 0x00 : 0x05) };
    send_all(fd, p, sizeof(p));
}

static void send_suback(int fd, uint16_t pid, int count, int level)
{
    uint8_t p[16];
    size_t o = 0;
    p[o++] = 0x90;
    /* MQTT5: Properties-Laenge 0 vor den Reason-Codes */
    p[o++] = (uint8_t)(2 + (level == 5 ? 1 : 0) + count);
    p[o++] = (uint8_t)(pid >> 8);
    p[o++] = (uint8_t)pid;
    if (level == 5)
        p[o++] = 0x00;
    for (int i = 0; i < count; i++)
        p[o++] = 0x00;                 /* QoS 0 bewilligt */
    send_all(fd, p, o);
}

static void send_puback(int fd, uint16_t pid)
{
    uint8_t p[4] = { 0x40, 0x02, (uint8_t)(pid >> 8), (uint8_t)pid };
    send_all(fd, p, sizeof(p));
}

static void client_drop(struct mqtt_client *c)
{
    if (c->fd >= 0) {
        if (verbose)
            fprintf(stderr, "mqttserver: client weg: %s (fd %d)\n",
                    c->id[0] ? c->id : "?", c->fd);
        close(c->fd);
    }
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

/* MQTT5-Properties: Varint-Laenge, danach die Bytes. 0 = keine. */
static int skip_props(const uint8_t *body, size_t len, size_t *o)
{
    size_t pos = *o, value = 0, mult = 1;
    int used = 0;
    uint8_t byte;
    do {
        if (pos >= len || used >= 4)
            return -1;
        byte = body[pos++];
        value += (size_t)(byte & 0x7F) * mult;
        mult *= 128;
        used++;
    } while (byte & 0x80);
    if (pos + value > len)
        return -1;
    *o = pos + value;
    return 0;
}

static uint32_t read_uint(const uint8_t *p, int len)
{
    uint32_t v = 0;
    for (int i = 0; i < len; i++)
        v = (v << 8) | p[i];
    return v;
}

static void handle_packet(struct mqtt_client *c, uint8_t type, uint8_t flags,
                          const uint8_t *body, size_t len)
{
    (void)flags;
    switch (type) {
    case 1: {                              /* CONNECT */
        if (len < 12)
            break;
        size_t o = 0;
        uint16_t proto_len = (uint16_t)read_uint(body + o, 2); o += 2 + proto_len;
        if (o + 4 > len)
            break;
        int level = body[o];
        if (level != 4 && level != 5) {
            if (verbose)
                fprintf(stderr, "mqttserver: Protokoll-Level %d nicht unterstuetzt\n", level);
            send_connack(c->fd, 0, 4);
            client_drop(c);
            return;
        }
        c->proto = level;
        uint8_t conn_flags = body[o + 1];
        o += 4;                            /* level + flags + keepalive */
        if (level == 5 && skip_props(body, len, &o) != 0)
            break;
        uint16_t id_len = (uint16_t)read_uint(body + o, 2); o += 2;
        if (o + id_len > len)
            break;
        if (id_len && id_len < sizeof(c->id)) {
            memcpy(c->id, body + o, id_len);
            c->id[id_len] = 0;
        }
        o += id_len;
        c->user[0] = 0;
        if (conn_flags & 0x04) {           /* will */
            uint16_t wl = (uint16_t)read_uint(body + o, 2); o += 2 + wl;
            uint16_t wp = (uint16_t)read_uint(body + o, 2); o += 2 + wp;
        }
        if ((conn_flags & 0x80) && o + 2 <= len) {
            uint16_t ul = (uint16_t)read_uint(body + o, 2); o += 2;
            if (o + ul > len) break;
            if (ul < sizeof(c->user)) { memcpy(c->user, body + o, ul); c->user[ul] = 0; }
            o += ul;
        }
        int accepted = 1;
        if (broker_user[0]) {
            if (strcmp(c->user, broker_user) != 0)
                accepted = 0;
        }
        if (accepted && broker_pass[0]) {
            /* Passwort nur vergleichen, nie speichern */
            if (!(conn_flags & 0x40) || o + 2 > len) {
                accepted = 0;
            } else {
                uint16_t pl = (uint16_t)read_uint(body + o, 2); o += 2;
                if (o + pl > len || pl >= 64)
                    accepted = 0;
                else {
                    char pass[64];
                    memcpy(pass, body + o, pl);
                    pass[pl] = 0;
                    if (strcmp(pass, broker_pass) != 0)
                        accepted = 0;
                    memset(pass, 0, sizeof(pass));
                }
            }
        }
        c->connected = accepted;
        c->since = time(NULL);
        send_connack(c->fd, accepted, c->proto);
        if (verbose)
            fprintf(stderr, "mqttserver: CONNECT %s user=%s %s\n",
                    c->id[0] ? c->id : "?", c->user, accepted ? "ok" : "abgelehnt");
        break;
    }
    case 8: {                              /* SUBSCRIBE */
        if (len < 2)
            break;
        uint16_t pid = (uint16_t)read_uint(body, 2);
        size_t o = 2;
        if (c->proto == 5 && skip_props(body, len, &o) != 0)
            break;
        int granted = 0, added = 0;
        while (o + 3 <= len && c->sub_count < MAX_SUBS) {
            uint16_t flen = (uint16_t)read_uint(body + o, 2); o += 2;
            if (o + flen + 1 > len)
                break;
            if (flen && flen < sizeof(c->subs[0].filter)) {
                memcpy(c->subs[c->sub_count].filter, body + o, flen);
                c->subs[c->sub_count].filter[flen] = 0;
                c->sub_count++;
                added++;
            }
            o += flen + 1;
        }
        (void)granted;
        send_suback(c->fd, pid, added, c->proto);
        if (verbose)
            fprintf(stderr, "mqttserver: SUBSCRIBE %s (%d Filter)\n",
                    c->id[0] ? c->id : "?", added);
        break;
    }
    case 3: {                              /* PUBLISH */
        if (len < 2)
            break;
        uint8_t qos = (uint8_t)((flags >> 1) & 0x03);
        uint16_t tlen = (uint16_t)read_uint(body, 2);
        size_t o = 2;
        if (tlen == 0 || o + tlen > len)
            break;
        char topic[MQTT_MAX_TOPIC + 1];
        if (tlen > MQTT_MAX_TOPIC)
            break;
        memcpy(topic, body + o, tlen);
        topic[tlen] = 0;
        o += tlen;
        uint16_t pid = 0;
        if (qos > 0) {
            if (o + 2 > len) break;
            pid = (uint16_t)read_uint(body + o, 2);
            o += 2;
        }
        if (c->proto == 5 && skip_props(body, len, &o) != 0)
            break;
        const uint8_t *payload = body + o;
        size_t plen = len - o;
        c->rx_msgs++;
        total_in++;
        if (verbose)
            fprintf(stderr, "mqttserver: PUBLISH %s aus %s (%zu Bytes, QoS %u)\n",
                    topic, c->id[0] ? c->id : "?", plen, (unsigned)qos);
        deliver_local(topic, payload, plen, c->fd);
        publish_to_router(topic, payload, plen);
        if (qos == 1)
            send_puback(c->fd, pid);
        break;
    }
    case 12:                               /* PINGREQ */
    { uint8_t p = 0xD0; send_all(c->fd, &p, 1); }
        break;
    case 14:                               /* DISCONNECT */
        client_drop(c);
        break;
    default:
        break;
    }
}

static void clients_accept(int fd)
{
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (!clients[i].used) { slot = i; break; }
    if (slot < 0) {
        close(fd);
        return;
    }
    memset(&clients[slot], 0, sizeof(clients[slot]));
    clients[slot].used = 1;
    clients[slot].fd = fd;
    if (verbose)
        fprintf(stderr, "mqttserver: client verbunden\n");
}

static void client_read(struct mqtt_client *c)
{
    uint8_t buf[2048];
    ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
    if (n <= 0) {
        client_drop(c);
        return;
    }
    if (c->in_len + (size_t)n > sizeof(c->in)) {
        client_drop(c);
        return;
    }
    memcpy(c->in + c->in_len, buf, (size_t)n);
    c->in_len += (size_t)n;

    /* Beim ersten Paket nachsehen, was der Client eigentlich spricht.
     * Ein TLS- oder HTTP-Client auf dem MQTT-Port antwortet sonst nur mit
     * einem stummen Verbindungsabbruch. */
    if (!c->sniffed && c->in_len >= 1) {
        c->sniffed = 1;
        unsigned char b0 = c->in[0];
        if (b0 == 0x16) {
            fprintf(stderr, "mqttserver: %s spricht TLS auf dem MQTT-Port "
                    "(Client auf 8883/ssl umstellen oder stunnel davor)\n",
                    c->id[0] ? c->id : "Client");
        } else if (b0 == 'G' || b0 == 'P' || b0 == 'H') {
            fprintf(stderr, "mqttserver: %s schickt HTTP/WebSocket statt MQTT "
                    "(anderer Port oder ws-Transport)\n",
                    c->id[0] ? c->id : "Client");
        } else if (b0 != 0x10) {
            fprintf(stderr, "mqttserver: erstes Byte 0x%02x (kein CONNECT): "
                    "%02x %02x %02x %02x %02x %02x %02x\n", b0,
                    c->in_len > 1 ? c->in[1] : 0, c->in_len > 2 ? c->in[2] : 0,
                    c->in_len > 3 ? c->in[3] : 0, c->in_len > 4 ? c->in[4] : 0,
                    c->in_len > 5 ? c->in[5] : 0, c->in_len > 6 ? c->in[6] : 0,
                    c->in_len > 7 ? c->in[7] : 0);
        }
    }

    size_t off = 0;
    while (c->in_len - off >= 2) {
        uint8_t type = (uint8_t)(c->in[off] >> 4);
        uint8_t flags = (uint8_t)(c->in[off] & 0x0F);
        size_t pos = off + 1;
        size_t rl = 0, mult = 1, used = 0;
        uint8_t byte;
        do {
            if (pos >= c->in_len) return;
            byte = c->in[pos++];
            rl += (size_t)(byte & 0x7F) * mult;
            mult *= 128;
            used++;
        } while ((byte & 0x80) && used < 4);
        if (rl > sizeof(c->in) || pos + rl > c->in_len)
            return;                          /* noch unvollstaendig */
        handle_packet(c, type, flags, c->in + pos, rl);
        if (c->fd < 0)
            return;
        off = pos + rl;
    }
    if (off) {
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
    }
}

static void handle_router_input(void)
{
    uint8_t pkt[DR_HEADER_LEN + MAX_PACKET];
    ssize_t n = recv(router_socket, pkt, sizeof(pkt), 0);
    if (n <= 0) {
        close(router_socket);
        router_socket = -1;
        return;
    }
    size_t off = 0;
    while (off + DR_HEADER_LEN <= (size_t)n) {
        uint32_t plen = read_uint(pkt + off + 48, 4);
        if (off + DR_HEADER_LEN + plen > (size_t)n)
            break;
        if (!memcmp(pkt + off, "DRTR", 4) &&
            pkt[off + 4] == DR_PROTOCOL_VERSION &&
            pkt[off + 5] == DR_TYPE_MQTT && plen >= 2) {
            const uint8_t *body = pkt + off + DR_HEADER_LEN;
            uint16_t tlen = (uint16_t)read_uint(body, 2);
            if (tlen && 2u + tlen <= plen) {
                char topic[MQTT_MAX_TOPIC + 1];
                if (tlen <= MQTT_MAX_TOPIC) {
                    memcpy(topic, body + 2, tlen);
                    topic[tlen] = 0;
                    if (echo_seen(topic, body + 2 + tlen, plen - 2 - tlen)) {
                        if (verbose)
                            fprintf(stderr, "mqttserver: Echo unterdrueckt: %s\n", topic);
                    } else {
                        deliver_local(topic, body + 2 + tlen, plen - 2 - tlen, -1);
                        total_from_router++;
                    }
                }
            }
        }
        off += DR_HEADER_LEN + plen;
    }
}

static const char PAGE_MQTT[] =
    "<!DOCTYPE html>\n"
    "<html lang=\"de\"><head><meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>mqttserver</title>\n"
    "<style>\n"
    ":root{--bg:#0f1113;--panel:#171a1d;--line:#242a2f;--fg:#dfe4e8;--dim:#8b959d;--acc:#6fb3d2;--ok:#5fbf7f;--bad:#d1685f}\n"
    "*{box-sizing:border-box}\n"
    "body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 system-ui,-apple-system,Segoe UI,sans-serif}\n"
    "header{display:flex;align-items:center;gap:12px;padding:16px 22px;border-bottom:1px solid var(--line);background:var(--panel)}\n"
    "h1{font-size:16px;font-weight:600;margin:0;letter-spacing:.2px}\n"
    ".sub{color:var(--dim);font-size:12px}\n"
    ".dot{width:9px;height:9px;border-radius:50%;background:var(--bad);box-shadow:0 0 8px var(--bad)}\n"
    ".dot.on{background:var(--ok);box-shadow:0 0 8px var(--ok)}\n"
    "#state{color:var(--dim);font-size:12px}\n"
    "main{padding:20px 22px;max-width:1100px}\n"
    ".cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px;margin-bottom:18px}\n"
    ".card{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px 14px}\n"
    ".card .k{color:var(--dim);font-size:11px;text-transform:uppercase;letter-spacing:.6px}\n"
    ".card .v{font-size:22px;font-weight:600;margin-top:4px;font-variant-numeric:tabular-nums}\n"
    "h2{font-size:13px;font-weight:600;color:var(--dim);text-transform:uppercase;letter-spacing:.7px;margin:22px 0 8px}\n"
    "table{width:100%;border-collapse:collapse;background:var(--panel);border:1px solid var(--line);border-radius:8px;overflow:hidden}\n"
    "th,td{text-align:left;padding:9px 12px;border-bottom:1px solid var(--line);vertical-align:top}\n"
    "th{font-size:11px;text-transform:uppercase;letter-spacing:.6px;color:var(--dim);font-weight:600}\n"
    "tr:last-child td{border-bottom:none}\n"
    "td.num{text-align:right;font-variant-numeric:tabular-nums;color:var(--dim)}\n"
    ".chip{display:inline-block;background:#20303a;color:#a8d3e8;border-radius:4px;padding:1px 7px;margin:1px 3px 1px 0;font:12px ui-monospace,monospace}\n"
    ".empty{color:var(--dim);font-style:italic;padding:14px 12px}\n"
    "footer{color:var(--dim);font-size:12px;padding:18px 22px;border-top:1px solid var(--line);margin-top:26px}\n"
    "footer a{color:var(--acc);text-decoration:none;margin-right:14px}\n"
    "</style></head><body>\n"
    "<header>\n"
    "  <span class=\"dot\" id=\"dot\"></span>\n"
    "  <div><h1>mqttserver <span class=\"sub\" id=\"port\"></span></h1>\n"
    "  <div class=\"sub\" id=\"state\">verbinde...</div></div>\n"
    "</header>\n"
    "<main>\n"
    "  <div class=\"cards\" id=\"cards\"></div>\n"
    "  <h2>Clients</h2>\n"
    "  <table><thead><tr><th>#</th><th>Client-ID</th><th>Benutzer</th><th>Abonnements</th><th>rx</th><th>tx</th><th>seit</th></tr></thead>\n"
    "  <tbody id=\"rows\"><tr><td colspan=\"7\" class=\"empty\">lade...</td></tr></tbody></table>\n"
    "  <h2>Topics</h2>\n"
    "  <div class=\"card\"><div id=\"topics\" class=\"empty\">lade...</div></div>\n"
    "</main>\n"
    "<footer id=\"foot\">\n"
    "  <a href=\"/api/status\">/api/status</a><a href=\"/api/clients\">/api/clients</a><a href=\"/metrics\">/metrics</a>\n"
    "  <span id=\"build\"></span>\n"
    "</footer>\n"
    "<script>\n"
    "var fmt=function(n){return (n===undefined||n===null)?\"-\":n.toLocaleString(\"de-AT\")};\n"
    "var clock=function(t){if(!t)return \"-\";try{return new Date(t*1000).toLocaleTimeString(\"de-AT\")}catch(e){return t}};\nvar dur=function(s){if(s<60)return s+\" s\";var m=Math.floor(s/60);if(m<60)return m+\" min \"+(s%60)+\" s\";\n"
    "  var h=Math.floor(m/60);return h+\" h \"+(m%60)+\" min\"};\n"
    "var esc=function(t){return String(t).replace(/[&<>\"]/g,function(c){return {\"&\":\"&amp;\",\"<\":\"&lt;\",\">\":\"&gt;\",\"\\\"\":\"&quot;\"}[c]})};\n"
    "function cards(s){\n"
    "  var items=[[\"Clients\",s.clients],[\"Abos\",s.subscriptions],[\"von Clients\",s.from_clients],\n"
    "    [\"vom Router\",s.from_router],[\"an Clients\",s.to_clients],[\"an Router\",s.to_router]];\n"
    "  document.getElementById(\"cards\").innerHTML=items.map(function(i){\n"
    "    return \"<div class=card><div class=k>\"+i[0]+\"</div><div class=v>\"+fmt(i[1])+\"</div></div>\"}).join(\"\");\n"
    "}\n"
    "function rows(list){\n"
    "  var t=document.getElementById(\"rows\");\n"
    "  if(!list.length){t.innerHTML=\"<tr><td colspan=7 class=empty>keine Clients verbunden</td></tr>\";return}\n"
    "  t.innerHTML=list.map(function(c){\n"
    "    var topics=(c.topics&&c.topics.length)?c.topics.map(function(x){return \"<span class=chip>\"+esc(x)+\"</span>\"}).join(\"\"):\"<span class=sub>keine</span>\";\n"
    "    return \"<tr><td class=num>\"+c.id+\"</td><td>\"+(c.client?esc(c.client):\"<span class=sub>anonym</span>\")+\"</td><td>\"+(c.user?esc(c.user):\"<span class=sub>-</span>\")+\"</td><td>\"+topics+\"</td><td class=num>\"+fmt(c.rx)+\"</td><td class=num>\"+fmt(c.tx)+\"</td><td class=num>\"+clock(c.since)+\"</td></tr>\"}).join(\"\");\n"
    "}\n"
    "function topics(list){\n"
    "  var all=[];list.forEach(function(c){(c.topics||[]).forEach(function(t){if(all.indexOf(t)<0)all.push(t)})});\n"
    "  var el=document.getElementById(\"topics\");\n"
    "  if(!all.length){el.className=\"empty\";el.textContent=\"keine Abonnements\";return}\n"
    "  all.sort();el.className=\"\";el.innerHTML=all.map(function(t){return \"<span class=chip>\"+esc(t)+\"</span>\"}).join(\"\");\n"
    "}\n"
    "function tick(){\n"
    "  fetch(\"/api/status\").then(function(r){return r.json()}).then(function(s){\n"
    "    document.getElementById(\"dot\").className=\"dot on\";\n"
    "    document.getElementById(\"state\").textContent=\"Broker laeuft \\u00b7 Router \"+(s.router_connected?\"verbunden\":\"getrennt\");\n"
    "    document.getElementById(\"port\").textContent=\"TCP \"+s.port;\n"
    "    document.getElementById(\"build\").textContent=\"Build \"+s.build+\" \\u00b7 Uptime \"+dur(s.uptime);\n"
    "    cards(s);\n"
    "  }).catch(function(){\n"
    "    document.getElementById(\"dot\").className=\"dot\";\n"
    "    document.getElementById(\"state\").textContent=\"API nicht erreichbar\";\n"
    "  });\n"
    "  fetch(\"/api/clients\").then(function(r){return r.json()}).then(function(j){\n"
    "    var list=j.clients||[];rows(list);topics(list);\n"
    "  }).catch(function(){});\n"
    "}\n"
    "tick();setInterval(tick,3000);\n"
    "</script></body></html>\n";

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{");
        webapi_addf(b, "\"program\":\"mqttserver\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"port\":%u,", (unsigned)listen_port);
        int used = 0;
        for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].used) used++;
        webapi_addf(b, "\"clients\":%d,", used);
        int subs_total = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].used)
                subs_total += clients[i].sub_count;
        webapi_addf(b, "\"subscriptions\":%d,", subs_total);
        webapi_addf(b, "\"router_connected\":%s,", router_socket >= 0 ? "true" : "false");
        webapi_addf(b, "\"from_clients\":%llu,\"from_router\":%llu,",
                    (unsigned long long)total_in,
                    (unsigned long long)total_from_router);
        webapi_addf(b, "\"to_clients\":%llu,\"to_router\":%llu}",
                    (unsigned long long)total_out,
                    (unsigned long long)total_to_router);
        return 0;
    }
    if (!strcmp(path, "/metrics")) {
        int used = 0;
        unsigned long long sub_total = 0;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].used)
                continue;
            used++;
            sub_total += (unsigned long long)clients[i].sub_count;
        }
        b->text_mode = 1;
        webapi_add(b, "# HELP mqttserver_clients MQTT-Clients am Broker\n");
        webapi_add(b, "# TYPE mqttserver_clients gauge\n");
        webapi_addf(b, "mqttserver_clients %d\n", used);
        webapi_add(b, "# HELP mqttserver_subscriptions Abonnements aller Clients\n");
        webapi_add(b, "# TYPE mqttserver_subscriptions gauge\n");
        webapi_addf(b, "mqttserver_subscriptions %llu\n", sub_total);
        webapi_add(b, "# HELP mqttserver_router_up Verbindung zum datarouter\n");
        webapi_add(b, "# TYPE mqttserver_router_up gauge\n");
        webapi_addf(b, "mqttserver_router_up %d\n", router_socket >= 0 ? 1 : 0);
        webapi_add(b, "# HELP mqttserver_messages_from_clients Nachrichten von Clients\n");
        webapi_add(b, "# TYPE mqttserver_messages_from_clients counter\n");
        webapi_addf(b, "mqttserver_messages_from_clients %llu\n",
                    (unsigned long long)total_in);
        webapi_add(b, "# HELP mqttserver_messages_from_router Nachrichten vom Router\n");
        webapi_add(b, "# TYPE mqttserver_messages_from_router counter\n");
        webapi_addf(b, "mqttserver_messages_from_router %llu\n",
                    (unsigned long long)total_from_router);
        webapi_add(b, "# HELP mqttserver_messages_to_clients an Clients verteilt\n");
        webapi_add(b, "# TYPE mqttserver_messages_to_clients counter\n");
        webapi_addf(b, "mqttserver_messages_to_clients %llu\n",
                    (unsigned long long)total_out);
        webapi_add(b, "# HELP mqttserver_messages_to_router an den Router\n");
        webapi_add(b, "# TYPE mqttserver_messages_to_router counter\n");
        webapi_addf(b, "mqttserver_messages_to_router %llu\n",
                    (unsigned long long)total_to_router);
        return 0;
    }
    if (!strcmp(path, "/api/topics")) {
        /* Filter mit Hash, damit das Frontend Routen wieder Namen zuordnen
         * kann (die Route traegt nur die 64-Bit-ID). */
        char filters[48][160];
        int fcount = collect_filters(filters, 48);
        b->text_mode = 0;
        webapi_add(b, "{\"topics\":[");
        for (int i = 0; i < fcount; i++) {
            int users = 0;
            for (int k = 0; k < MAX_CLIENTS; k++) {
                if (!clients[k].used)
                    continue;
                for (int s = 0; s < clients[k].sub_count; s++)
                    if (!strcmp(clients[k].subs[s].filter, filters[i])) { users++; break; }
            }
            uint64_t h = topic_hash(filters[i]);
            webapi_addf(b, "%s{\"filter\":", i ? "," : "");
            webapi_str(b, filters[i]);
            webapi_addf(b, ",\"wildcard\":%s,\"clients\":%d,\"hash\":\"%016llx\"}",
                        filter_is_wildcard(filters[i]) ? "true" : "false",
                        users, (unsigned long long)h);
        }
        webapi_add(b, "]}");
        return 0;
    }
    if (!strcmp(path, "/api/clients")) {
        webapi_add(b, "{\"clients\":[");
        int first = 1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].used) continue;
            webapi_addf(b, "%s{\"id\":%d,\"proto\":%d,\"client\":",
                        first ? "" : ",", i, clients[i].proto ? clients[i].proto : 4);
            webapi_str(b, clients[i].id);
            webapi_addf(b, ",\"user\":");
            webapi_str(b, clients[i].user);
            webapi_addf(b, ",\"since\":%lld,\"rx\":%llu,\"tx\":%llu,\"topics\":[",
                        (long long)clients[i].since,
                        (unsigned long long)clients[i].rx_msgs,
                        (unsigned long long)clients[i].tx_msgs);
            for (int s = 0; s < clients[i].sub_count; s++) {
                if (s) webapi_add(b, ",");
                webapi_str(b, clients[i].subs[s].filter);
            }
            webapi_add(b, "]}");
            first = 0;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --port <n>            MQTT listen port (default 1883)\n"
        "  --user <name>         required user name (optional)\n"
        "  --pass <pass>         required password (optional)\n"
        "  --router <host:port>  datarouter interface (default 127.0.0.1:4500)\n"
        "  --udp | --tcp         transport to the router (default tcp)\n"
        "  --api <port>          HTTP JSON API (default 8016, 0 = off)\n"
        "  --announce <ids>      zusaetzliche Ziele als Typ 16 ankuendigen\n"
        "  --verbose\n", name);
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *router_spec = "127.0.0.1:4500";

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--udp")) router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp")) router_use_tcp = 1;
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) listen_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) snprintf(broker_user, sizeof(broker_user), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--pass") && i + 1 < argc) snprintf(broker_pass, sizeof(broker_pass), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--router") && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--api") && i + 1 < argc) api_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--announce") && i + 1 < argc) {
            char list[256];
            snprintf(list, sizeof(list), "%s", argv[++i]);
            char *save = NULL;
            for (char *t = strtok_r(list, ",", &save); t && announce_count < 32;
                 t = strtok_r(NULL, ",", &save))
                announce_ids[announce_count++] = strtoull(t, NULL, 0);
        }
        else { usage(argv[0]); return 1; }
    }

    if (resolve(router_spec, 4500, &router_addr) != 0) {
        fprintf(stderr, "mqttserver: bad router address\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);

    started_at = time(NULL);

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }
    {
        int one = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(listen_port);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "mqttserver: bind %u: %s\n", listen_port, strerror(errno));
        return 1;
    }
    if (listen(listen_fd, 8) != 0) { perror("listen"); return 1; }
    if (verbose) fprintf(stderr, "mqttserver: MQTT on tcp %u\n", listen_port);

    webapi_set_endpoints("\"/api/status\",\"/api/clients\",\"/api/topics\",\"/metrics\"");
    webapi_set_page(PAGE_MQTT, sizeof(PAGE_MQTT) - 1);
    if (api_port && webapi_start("mqttserver", api_port, api_handler) == 0 && verbose)
        fprintf(stderr, "mqttserver: api on %u\n", api_port);

    fprintf(stderr, "mqttserver 1.0 build %s %s, pid %ld\n",
            __DATE__, __TIME__, (long)getpid());
    router_connect();
    send_heartbeat();
    send_announce();
    last_announce = time(NULL);

    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;

    while (keep_running) {
        struct pollfd fds[2 + MAX_CLIENTS];
        int kind[2 + MAX_CLIENTS];      /* -1 Listener, -2 Router, >=0 Client-Slot */
        int n = 0;

        fds[n].fd = listen_fd; fds[n].events = POLLIN; fds[n].revents = 0;
        kind[n] = -1; n++;
        if (router_socket >= 0) {
            fds[n].fd = router_socket; fds[n].events = POLLIN; fds[n].revents = 0;
            kind[n] = -2; n++;
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].used || clients[i].fd < 0)
                continue;
            fds[n].fd = clients[i].fd; fds[n].events = POLLIN; fds[n].revents = 0;
            kind[n] = i; n++;
        }

        int rc = poll(fds, (nfds_t)n, 500);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        /* Nach Position abarbeiten: zwischen Aufbau und Auswertung kann ein
         * Client wegfallen, deshalb nie ueber die Client-Indizes iterieren. */
        for (int k = 0; rc > 0 && k < n; k++) {
            if (!fds[k].revents)
                continue;
            if (kind[k] == -1) {
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                int fd = accept(listen_fd, (struct sockaddr *)&from, &fl);
                if (fd >= 0)
                    clients_accept(fd);
                continue;
            }
            if (kind[k] == -2) {
                handle_router_input();
                continue;
            }
            int i = kind[k];
            if (clients[i].used && clients[i].fd == fds[k].fd)
                client_read(&clients[i]);
        }
        time_t now = time(NULL);
        if (router_socket < 0) router_connect();
        if (now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
        if (now - last_announce >= 10) {
            send_announce();
            last_announce = now;
        }
    }

    if (listen_fd >= 0) close(listen_fd);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used) client_drop(&clients[i]);
    if (router_socket >= 0) close(router_socket);
    return 0;
}