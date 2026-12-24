/*
 * dapnetserver.c - DAPNET core replacement for the private network
 *
 * Pi-Star's DAPNETGateway is a TCP client that expects the DAPNET core.
 * This program plays that core for the own network: any number of gateways
 * may log in, and messages travel between the sites as DRTR type 9 packets
 * through the datarouter.
 *
 *   gateway --TCP--> dapnetserver --DRTR type 9--> datarouter --> other sites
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
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_POCSAG       9
#define TIMESYNC_SECONDS     60      /* Takt des Sendefensters */
#define POCSAG_MAX           200
#define RECONNECT_SECONDS    10
#define MAX_CLIENTS          32

#define MAX_RIC_PER_CALL 16

struct client {
    int fd;
    char call[16];
    uint32_t ric[MAX_RIC_PER_CALL];
    int nric;
    char line[512];
    size_t used;
    time_t since;
    uint64_t sched_ms;            /* Zeitplan danach senden (0 = nichts offen) */
};

/* callsign -> RICs, from the --ric-file */
struct ric_map {
    char call[16];
    uint32_t ric[MAX_RIC_PER_CALL];
    int nric;
};
static struct ric_map rmap[64];
static int rmap_count;

static struct client clients[MAX_CLIENTS];
static int router_socket = -1;
static int router_use_tcp = 1;   /* TCP ist der Default */
static struct sockaddr_in router_address;
static int listen_fd = -1;
static uint16_t listen_port = 43434;
static uint16_t api_port = 8009;    /* 8000 + DRTR type 9 (POCSAG) */
static time_t   started_at;
static int verbose;
static volatile sig_atomic_t keep_running = 1;
static uint64_t next_packet_id = 1;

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
static time_t last_heartbeat, last_connect_attempt, last_timesync;

static uint32_t next_msg_id = 1;

static int send_router_raw(const uint8_t *pkt, size_t len);

static void stop_handler(int s) { (void)s; keep_running = 0; }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);   /* DRTR timestamps are wall clock */
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint32_t crc32_dr(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return ~crc;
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
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p)
{
    return ((uint64_t)read_be32(p) << 32) | read_be32(p + 4);
}

static void load_ric_map(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "dapnetserver: no ric file %s (all gateways get every message)\n",
                path);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f) && rmap_count < (int)(sizeof(rmap) / sizeof(rmap[0]))) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *save = NULL;
        char *call = strtok_r(line, " \t\r\n", &save);
        if (!call) continue;
        struct ric_map *m = &rmap[rmap_count];
        memset(m, 0, sizeof(*m));
        snprintf(m->call, sizeof(m->call), "%s", call);
        for (char *p = m->call; *p; p++)
            if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 'a' + 'A');
        char *tok;
        while ((tok = strtok_r(NULL, " \t\r\n", &save)) &&
               m->nric < MAX_RIC_PER_CALL) {
            m->ric[m->nric++] = (uint32_t)strtoul(tok, NULL, 10);
        }
        if (m->nric) rmap_count++;
    }
    fclose(f);
    fprintf(stderr, "dapnetserver: %d callsign(s) with RIC mapping loaded from %s\n",
            rmap_count, path);
}

static void client_apply_ric(struct client *c)
{
    c->nric = 0;
    for (int i = 0; i < rmap_count; i++) {
        if (!strcasecmp(rmap[i].call, c->call)) {
            c->nric = rmap[i].nric;
            memcpy(c->ric, rmap[i].ric, sizeof(c->ric[0]) * (size_t)c->nric);
            return;
        }
    }
}

/* announce the RICs of all connected gateways as local type 9 destinations */
static void send_ric_routes(void)
{
    if (router_socket < 0) return;
    uint64_t ids[255];
    int count = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) continue;
        for (int k = 0; k < clients[i].nric && count < 255; k++)
            ids[count++] = clients[i].ric[k];
    }
    if (!count) return;

    uint8_t payload[10 + 10 * 255];
    memset(payload, 0, sizeof(payload));
    write_be32(payload, 0x444E5356u);        /* "DNSV" */
    write_be32(payload + 4, (uint32_t)(next_packet_id++));
    payload[8] = 0;
    payload[9] = (uint8_t)count;
    for (int i = 0; i < count; i++) {
        write_be64(payload + 10 + i * 10, ids[i]);
        payload[10 + i * 10 + 8] = DR_TYPE_POCSAG;
        payload[10 + i * 10 + 9] = 0;
    }
    size_t plen = 10u + (size_t)count * 10u;
    uint8_t wire[DR_HEADER_LEN + sizeof(payload)];
    memset(wire, 0, DR_HEADER_LEN);
    wire[0]='D'; wire[1]='R'; wire[2]='T'; wire[3]='R';
    wire[4] = DR_PROTOCOL_VERSION;
    wire[5] = 4;                              /* routing */
    wire[8] = 1;
    write_be64(wire + 12, next_packet_id++);
    write_be64(wire + 20, now_ms());
    write_be32(wire + 28, 0x444E5356u);
    memcpy(wire + DR_HEADER_LEN, payload, plen);
    write_be32(wire + 48, (uint32_t)plen);
    write_be32(wire + 52, crc32_dr(wire, 52));
    send_router_raw(wire, DR_HEADER_LEN + plen);
    if (verbose)
        fprintf(stderr, "dapnetserver: %d RIC(s) announced to the router\n", count);
}

static int send_all(int fd, const void *data, size_t len)
{
    const uint8_t *b = data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, b + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int resolve(const char *host, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1)
        return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = router_use_tcp ? SOCK_STREAM : SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
        return -1;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static int router_connect(void)
{
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (router_use_tcp &&
        connect(fd, (struct sockaddr *)&router_address, sizeof(router_address)) != 0) {
        close(fd);
        return -1;
    }
    router_socket = fd;
    if (verbose)
        fprintf(stderr, "dapnetserver: datarouter connected (%s)\n",
                router_use_tcp ? "tcp" : "udp");
    return 0;
}

static int send_router_raw(const uint8_t *pkt, size_t len)
{
    if (router_socket < 0) return -1;
    if (router_use_tcp) {
        int rc = send_all(router_socket, pkt, len);
        if (rc < 0) {
            close(router_socket);
            router_socket = -1;
        }
        return rc;
    }
    ssize_t n = sendto(router_socket, pkt, len, 0,
                       (struct sockaddr *)&router_address, sizeof(router_address));
    return (n == (ssize_t)len) ? 0 : -1;
}

static void send_heartbeat(void)
{
    if (router_socket < 0) return;
    char info[64];
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;
    int month = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(d, months + i * 3, 3)) { month = i + 1; break; }
    int len = snprintf(info, sizeof(info), "dapnetserver 1.1 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
                       atoi(d + 7), month, atoi(d + 4), __TIME__);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|9"); }
    len = (int)strlen(info);
    uint8_t pkt[DR_HEADER_LEN + 128];   /* Label + Nullbyte + 4 Byte Maske */
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x444E5356u);      /* "DNSV" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    send_router_raw(pkt, DR_HEADER_LEN + (size_t)len);
}

static int client_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) n++;
    return n;
}

/* Zeit- und Slot-Takt fuer einen Gateway.  Zwei Zeilen im Core-Format:
 *   "2:<hex4>"  Zeitabgleich, quittiert den Login
 *   "4:<slots>" Zeitplan mit den erlaubten Sendefenstern (Hex-Ziffern 0..F)
 * Ohne die 4-Zeile bleibt m_schedule im Gateway leer und jede Meldung wird
 * still verworfen - das war die Ursache fuer die volle Warteschlange. */
static void send_time_sync(struct client *c, int verbose_it)
{
    if (!c || c->fd < 0) return;
    char line[32];
    int n = snprintf(line, sizeof(line), "2:%04X\r\n",
                     (unsigned)(time(NULL) & 0xFFFFu));
    if (n <= 0) return;
    if (send_all(c->fd, line, (size_t)n) == 0) {
        /* Der Gateway-Parser verarbeitet pro Lesedurchgang nur eine Zeile;
         * kommen 2: und 4: im selben Block, geht der Zeitplan verloren.
         * Deshalb folgt er eine Sekunde spaeter in eigenem Schreibvorgang. */
        c->sched_ms = now_ms() + 1500;   /* eigener Schreibvorgang noetig */
        if (verbose_it && verbose)
            fprintf(stderr, "dapnetserver: Zeitabgleich %s -> %s\n",
                    line, c->call[0] ? c->call : "?");
    }
}

static void send_schedule(struct client *c)
{
    if (!c || c->fd < 0) return;
    const char *line = "4:0123456789ABCDEF\r\n";
    if (send_all(c->fd, line, strlen(line)) == 0 && verbose)
        fprintf(stderr, "dapnetserver: Zeitplan -> %s\n",
                c->call[0] ? c->call : "?");
}

static void send_time_sync_all(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0)
            send_time_sync(&clients[i], 1);
}

#define RECENT_CALLS 32
struct recent_call {
    time_t when;
    uint32_t ric;
    unsigned func;
    int gateways;
    char text[POCSAG_MAX];
};
static struct recent_call recent[RECENT_CALLS];
static int recent_next;

static void recent_note(uint32_t ric, unsigned func, const char *text, int gateways)
{
    struct recent_call *r = &recent[recent_next % RECENT_CALLS];
    recent_next++;
    r->when = time(NULL);
    r->ric = ric;
    r->func = func;
    r->gateways = gateways;
    snprintf(r->text, sizeof(r->text), "%s", text);
}

/* deliver one message to every logged in gateway except the source */
static int deliver(const uint8_t *payload, size_t len, int except_fd,
                   uint64_t dst_id)
{
    if (len < 4) return 0;
    uint32_t ric = ((uint32_t)payload[0] << 16) |
                   ((uint32_t)payload[1] << 8) | payload[2];
    (void)dst_id;
    int targeted = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].fd != except_fd)
            for (int k = 0; k < clients[i].nric; k++)
                if (clients[i].ric[k] == ric) { targeted = 1; break; }
    unsigned func = payload[3] & 3u;
    size_t tlen = len - 4;
    char text[POCSAG_MAX];
    if (tlen >= sizeof(text)) tlen = sizeof(text) - 1;
    memcpy(text, payload + 4, tlen);
    text[tlen] = 0;

    char line[520];
    int n = snprintf(line, sizeof(line), "#%02X:0:0:%06X:%u:%s\r\n",
                     (unsigned)(next_msg_id++ & 0xFFu), ric, func, text);
    if (n <= 0) return 0;

    int sent = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0 || clients[i].fd == except_fd) continue;
        if (targeted) {
            int mine = 0;
            for (int k = 0; k < clients[i].nric; k++)
                if (clients[i].ric[k] == ric) { mine = 1; break; }
            if (!mine) continue;
        }
        if (send_all(clients[i].fd, line, (size_t)n) == 0) sent++;
    }
    recent_note(ric, func, text, sent);
    if (verbose)
        fprintf(stderr, "dapnetserver: RIC %u \"%s\" -> %d gateway(s)\n",
                ric, text, sent);
    return sent;
}

static void handle_router_input(void)
{
    uint8_t buf[DR_HEADER_LEN + POCSAG_MAX];
    for (;;) {
        ssize_t r;
        if (router_use_tcp) {
            r = recv(router_socket, buf, sizeof(buf), MSG_DONTWAIT);
            if (r == 0) {                 /* orderly shutdown by the router */
                fprintf(stderr, "dapnetserver: datarouter closed, reconnecting\n");
                close(router_socket);
                router_socket = -1;
                break;
            }
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;                /* nothing to read right now */
                close(router_socket);
                router_socket = -1;
                break;
            }
        } else {
            r = recvfrom(router_socket, buf, sizeof(buf), MSG_DONTWAIT, NULL, NULL);
            if (r <= 0)
                break;
        }
        size_t len = (size_t)r;
        if (len < DR_HEADER_LEN) continue;
        if (memcmp(buf, "DRTR", 4) != 0) continue;
        if (buf[4] != DR_PROTOCOL_VERSION || buf[5] != DR_TYPE_POCSAG) continue;
        uint32_t plen = read_be32(buf + 48);
        if (plen < 4 || plen > POCSAG_MAX) continue;
        if (DR_HEADER_LEN + plen != len) continue;
        if (read_be32(buf + 52) != crc32_dr(buf, 52)) continue;
        deliver(buf + DR_HEADER_LEN, plen, -1, read_be64(buf + 40));
    }
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --port <port>          TCP port for the gateways (default 43434)\n"
        "  --router <host:port>   datarouter data interface (default 127.0.0.1:4500)\n"
        "  --ric-file <path>      callsign -> RIC mapping (default ./ric.map)\n"
        "  --udp / --tcp          transport to the router (default udp)\n"
        "  --api <port>           HTTP JSON API (default 8009, 0 = off)\n"
        "  --verbose              log traffic\n"
        "  --help\n", name);
}

/* ---- HTTP POST /api/send: POCSAG-Nachricht an die Gateways schicken ---- */
static void url_decode(char *dst, size_t cap, const char *src, size_t len)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        char c = src[i];
        if (c == '+')
            c = ' ';
        else if (c == '%' && i + 2 < len) {
            char hex[3] = { src[i + 1], src[i + 2], 0 };
            c = (char)strtol(hex, NULL, 16);
            i += 2;
        }
        dst[o++] = c;
    }
    dst[o] = 0;
}

static int form_value(const char *body, size_t len, const char *key,
                      char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p < body + len) {
        const char *end = memchr(p, '&', (size_t)(body + len - p));
        size_t seg = end ? (size_t)(end - p) : (size_t)(body + len - p);
        if (seg > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            url_decode(out, cap, p + klen + 1, seg - klen - 1);
            return 1;
        }
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}

static int api_send(webapi_buf *b, const char *path, const char *body,
                    size_t body_len)
{
    if (strcmp(path, "/api/send") != 0)
        return -1;
    char ric_text[16] = {0}, func_text[8] = {0}, text[POCSAG_MAX] = {0};
    form_value(body, body_len, "ric", ric_text, sizeof(ric_text));
    form_value(body, body_len, "func", func_text, sizeof(func_text));
    form_value(body, body_len, "text", text, sizeof(text));
    if (!ric_text[0]) {
        webapi_add(b, "{\"error\":\"ric missing\"}");
        return 0;
    }
    long ric = strtol(ric_text, NULL, 0);
    if (ric <= 0 || ric > 0xFFFFFF) {
        webapi_add(b, "{\"error\":\"ric out of range\"}");
        return 0;
    }
    int func = func_text[0] ? atoi(func_text) : 0;
    if (func < 0 || func > 3)
        func = 0;
    size_t tlen = strlen(text);
    if (tlen > POCSAG_MAX - 5)
        tlen = POCSAG_MAX - 5;
    uint8_t payload[POCSAG_MAX];
    payload[0] = (uint8_t)((ric >> 16) & 0xFF);
    payload[1] = (uint8_t)((ric >> 8) & 0xFF);
    payload[2] = (uint8_t)(ric & 0xFF);
    payload[3] = (uint8_t)func;
    memcpy(payload + 4, text, tlen);
    int sent = deliver(payload, 4 + tlen, -1, 0);
    webapi_addf(b, "{\"sent\":%d,\"ric\":%ld,\"func\":%d}", sent, ric, func);
    return 0;
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        int gateways = 0, rics = 0;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0)
                continue;
            gateways++;
            rics += clients[i].nric;
        }
        int mapped = rmap_count;
        webapi_add(b, "{\"service\":\"dapnetserver\",\"version\":\"1.0\"");
        webapi_addf(b, ",\"build\":\"%s %s\"", __DATE__, __TIME__);
        webapi_addf(b, ",\"uptime\":%lld", (long long)(time(NULL) - started_at));
        webapi_addf(b, ",\"listen_port\":%u", listen_port);
        webapi_addf(b, ",\"gateways\":%d", gateways);
        webapi_addf(b, ",\"gateway_rics\":%d", rics);
        webapi_addf(b, ",\"ric_map_entries\":%d", mapped);
        webapi_addf(b, ",\"router\":%s", router_socket >= 0 ? "true" : "false");
        webapi_add(b, "}");
        return 0;
    }
    if (!strcmp(path, "/api/calls")) {
        webapi_add(b, "{\"calls\":[");
        int count = recent_next < RECENT_CALLS ? recent_next : RECENT_CALLS;
        int first = 1;
        time_t now = time(NULL);
        for (int n = 0; n < count; n++) {
            int idx = (recent_next - 1 - n) % RECENT_CALLS;
            if (idx < 0) idx += RECENT_CALLS;
            struct recent_call *r = &recent[idx];
            if (!r->when) continue;
            if (!first) webapi_add(b, ",");
            first = 0;
            webapi_addf(b, "{\"ric\":%u,\"func\":%u,\"gateways\":%d,\"when\":%ld,\"ago\":%ld,\"text\":", r->ric, r->func, r->gateways, (long)r->when, (long)(now - r->when));
            webapi_str(b, r->text);
            webapi_add(b, "}");
        }
        webapi_add(b, "]}");
        return 0;
    }
    if (!strcmp(path, "/api/gateways")) {
        webapi_add(b, "[");
        int first = 1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0)
                continue;
            if (!first) webapi_add(b, ",");
            first = 0;
            webapi_add(b, "{\"call\":");
            webapi_str(b, c->call);
            webapi_addf(b, ",\"connected_since\":%lld", (long long)c->since);
            webapi_add(b, ",\"rics\":[");
            for (int r = 0; r < c->nric; r++)
                webapi_addf(b, "%s%u", r ? "," : "", c->ric[r]);
            webapi_add(b, "]}");
        }
        webapi_add(b, "]");
        return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *router_spec = "127.0.0.1:4500";
    const char *ric_file = "ric.map";
    router_use_tcp = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--udp")) router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp")) router_use_tcp = 1;
        else if (!strcmp(argv[i], "--port") && i + 1 < argc)
            listen_port = (uint16_t)atoi(argv[++i]);
        else if ((!strcmp(argv[i], "--router") || !strcmp(argv[i], "-router")) && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--ric-file") && i + 1 < argc) ric_file = argv[++i];
        else if (!strcmp(argv[i], "--api") && i + 1 < argc) api_port = (uint16_t)atoi(argv[++i]);
        else { fprintf(stderr, "dapnetserver: unknown option %s\n", argv[i]); usage(argv[0]); return 1; }
    }

    char host[160]; uint16_t port = 4760;
    snprintf(host, sizeof(host), "%s", router_spec);
    char *colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
    if (resolve(host, port, &router_address) != 0) {
        fprintf(stderr, "dapnetserver: bad router address %s\n", host);
        return 1;
    }

    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    load_ric_map(ric_file);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    next_packet_id = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() << 8) ^ 1u;
    started_at = time(NULL);
    if (api_port && webapi_start_post("dapnetserver", api_port, api_handler,
                                      api_send) == 0)
        fprintf(stderr, "dapnetserver: api on port %u\n", api_port);
    else if (api_port)
        fprintf(stderr, "dapnetserver: cannot bind api port %u\n", api_port);

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }
    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(listen_port);
    if (bind(listen_fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
        listen(listen_fd, 8) != 0) {
        fprintf(stderr, "dapnetserver: listen %u: %s\n", listen_port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "dapnetserver: core replacement on tcp %u, router %s:%u (%s)\n",
            listen_port, host, port, router_use_tcp ? "tcp" : "udp");

    if (router_connect() != 0)
        fprintf(stderr, "dapnetserver: datarouter not reachable yet, retrying "
                        "every %d s\n", RECONNECT_SECONDS);

    while (keep_running) {
        struct pollfd fds[1 + MAX_CLIENTS + 1];
        int map[1 + MAX_CLIENTS + 1];
        int n = 0;

        fds[n].fd = listen_fd; fds[n].events = POLLIN; fds[n].revents = 0;
        map[n] = -1; n++;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) continue;
            fds[n].fd = clients[i].fd; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = i; n++;
        }
        int idx_router = -1;
        if (router_socket >= 0) {
            idx_router = n;
            fds[n].fd = router_socket; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = -2; n++;
        }

        int ready = poll(fds, (nfds_t)n, 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & POLLIN) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int fd = accept(listen_fd, (struct sockaddr *)&from, &fl);
            if (fd >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].fd < 0) { slot = i; break; }
                if (slot < 0) {
                    fprintf(stderr, "dapnetserver: no free client slot\n");
                    close(fd);
                } else {
                    clients[slot].fd = fd;
                    clients[slot].used = 0;
                    clients[slot].since = time(NULL);
                    clients[slot].call[0] = 0;
                    char ip[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                    fprintf(stderr, "dapnetserver: gateway connected from %s:%u\n",
                            ip, ntohs(from.sin_port));
                }
            }
        }

        for (int k = 1; k < n; k++) {
            if (map[k] < 0) continue;
            int i = map[k];
            if (!(fds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            struct client *c = &clients[i];
            char buf[256];
            ssize_t r = recv(c->fd, buf, sizeof(buf), 0);
            if (r <= 0) {
                fprintf(stderr, "dapnetserver: gateway %s disconnected\n",
                        c->call[0] ? c->call : "?");
                close(c->fd);
                c->fd = -1;
                continue;
            }
            for (ssize_t b = 0; b < r; b++) {
                if (c->used < sizeof(c->line) - 1)
                    c->line[c->used++] = buf[b];
                if (buf[b] != '\n') continue;
                c->line[c->used] = 0;
                if (c->line[0] == '[') {
                    /* "[DAPNETGateway <version> <callsign> <key>]" */
                    char tmp[512], *save = NULL;
                    snprintf(tmp, sizeof(tmp), "%s", c->line + 1);
                    strtok_r(tmp, " ]", &save);            /* DAPNETGateway */
                    strtok_r(NULL, " ]", &save);           /* version */
                    const char *call = strtok_r(NULL, " ]", &save);
                    if (call) {
                        snprintf(c->call, sizeof(c->call), "%s", call);
                        for (char *p = c->call; *p; p++)
                            if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 'a' + 'A');
                    }
                    /* Zeitabgleich im Core-Format: "2:" + vier Hex-Ziffern.
                     * Vorher stand hier "2" mit Dezimalzeit ohne Doppelpunkt -
                     * das Gateway konnte die Zeile nicht zuordnen. */
                    send_time_sync(c, 0);
                    client_apply_ric(c);
                    fprintf(stderr, "dapnetserver: login from %s answered (%d RIC)\n",
                            c->call, c->nric);
                    send_ric_routes();
                }
                /* '2', '3', '4' and '+' are the gateway's own acks */
                c->used = 0;
            }
        }

        if (idx_router >= 0 && (fds[idx_router].revents & POLLIN))
            handle_router_input();

        time_t now = time(NULL);
        if (router_socket < 0 && now - last_connect_attempt >= RECONNECT_SECONDS) {
            last_connect_attempt = now;
            router_connect();
        }
        if (router_socket >= 0 && now - last_heartbeat >= 10) {
            send_heartbeat();
            send_ric_routes();
            last_heartbeat = now;
        }

        /* Sendefenster: der Core gibt den Takt vor. Ohne diese Zeile bleibt
         * jede Meldung in der Warteschlange des Gateways liegen. */
        if (now - last_timesync >= TIMESYNC_SECONDS) {
            send_time_sync_all();
            last_timesync = now;
        }

        uint64_t nowm = now_ms();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0 || !clients[i].sched_ms)
                continue;
            if (nowm >= clients[i].sched_ms) {
                clients[i].sched_ms = 0;
                send_schedule(&clients[i]);
            }
        }
        (void)client_count;
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) close(clients[i].fd);
    if (listen_fd >= 0) close(listen_fd);
    if (router_socket >= 0) close(router_socket);
    fprintf(stderr, "dapnetserver: stopped\n");
    return 0;
}
