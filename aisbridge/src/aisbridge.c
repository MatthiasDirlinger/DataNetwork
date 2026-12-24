/*
 * aisbridge.c - AIS-Objekte aus MQTT als APRS-Objekte in den Router
 *
 * Der OpenWebRX legt seine AIS-Ziele als JSON auf ein MQTT-Topic
 * (Vorgabe openwebrx/AIS).  Jede Meldung enthaelt im Feld "raw" den
 * kompletten AX.25-Rahmen als Hex; darin steht bereits ein fertiges
 * APRS-Objekt (;NAME*DDHHMMz...).  Wir loesen nur die Adressen ab,
 * setzen unseren eigenen Absender (--call) und schicken die Zeile als
 * DRTR Typ 10 in den Router - genau so, wie sie ein Funkgateway
 * einliefern wuerde.
 *
 * Der Absender ist frei konfigurierbar (--call), ebenso Zielruf (--dest),
 * Pfad (--path) und die Mindestpause je Objekt (--min-interval), damit
 * nicht bei jeder Positionsmeldung ein neues Paket rausgeht.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_APRS         10
#define MAX_PACKET           8192
#define MQTT_MAX_TOPIC       256
#define APRS_LINE_MAX        512
#define OBJ_MAX              512

static char mqtt_host[160] = "127.0.0.1";
static uint16_t mqtt_port = 1883;
static char mqtt_user[64];
static char mqtt_pass[64];
static char mqtt_client_id[64] = "aisbridge";
static char sub_topics[512] = "openwebrx/AIS";
static char src_call[16] = "OE3XVR-10";
static char dest_call[16] = "APDW16";
static char aprs_path[128] = "TCPIP*";
static int min_interval = 30;
static uint16_t api_port = 8119;
static int verbose;
static int source_router;         /* 1 = AIS direkt aus dem Router (Typ 16) */
static int router_use_tcp = 1;
static struct sockaddr_in router_addr;
static int router_socket = -1;
static int mqtt_fd = -1;
static uint64_t packet_id = 1;
static time_t started_at;

static struct {
    unsigned long messages;      /* Meldungen vom Broker */
    unsigned long objects;       /* davon AIS-Objekte */
    unsigned long sent;          /* davon an den Router */
    unsigned long dupes;         /* wegen Mindestpause verworfen */
    unsigned long skipped;       /* kein Objekt / nicht lesbar */
    unsigned long send_fail;
    unsigned long heartbeat;
} stats;

struct obj_entry {
    char name[10];
    char call[16];
    time_t last;
    unsigned count;
};
static struct obj_entry objects[OBJ_MAX];
static int obj_next;

static volatile sig_atomic_t keep_running = 1;
static void stop_handler(int s) { (void)s; keep_running = 0; }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void write_be64(uint8_t *p, uint64_t v)
{ for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }

static void write_be32(uint8_t *p, uint32_t v)
{ for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

static uint32_t crc32_calc(const uint8_t *d, size_t n)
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

/* Bewusst nur IPv4-Adressen: die Programme laufen auch als statisch
 * gelinkte Binaries auf alten Zielsystemen, dort fehlt der Resolver. */
static int resolve_host(const char *host, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    return inet_pton(AF_INET, host, &out->sin_addr) == 1 ? 0 : -1;
}

/* ---------------- Router ---------------- */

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
    snprintf(info, sizeof(info), "aisbridge 1.0 %04d-%02d-%02d %s",
             atoi(d + 7), month, atoi(d + 4), __TIME__);
    /* Im Router-Betrieb zusaetzlich Typ 16 anmelden, sonst schickt der
     * Router keine MQTT-Meldungen her. */
    { size_t l = strlen(info);
      snprintf(info + l, sizeof(info) - l, source_router ? "|10,16" : "|10"); }

    uint8_t pkt[DR_HEADER_LEN + sizeof(info)];
    size_t len = strlen(info);
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41495342u);          /* "AISB" */
    write_be64(pkt + 40, 0);
    memcpy(pkt + DR_HEADER_LEN, info, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) == 0)
        stats.heartbeat++;
}

static void to_router(const char *line, size_t len)
{
    if (router_socket < 0 || !len || len > APRS_LINE_MAX) {
        stats.send_fail++;
        return;
    }
    uint8_t pkt[DR_HEADER_LEN + APRS_LINE_MAX];
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_APRS;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41495342u);          /* "AISB" */
    write_be64(pkt + 40, 0);                    /* Ziel 0 = Rundruf */
    memcpy(pkt + DR_HEADER_LEN, line, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) == 0)
        stats.sent++;
    else
        stats.send_fail++;
}

/* ---------------- JSON (nur die zwei Felder, die wir brauchen) -------- */

static int json_value(const char *json, const char *key, char *out, size_t outsz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    size_t i = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && i + 1 < outsz) {
            if (*p == '\\' && p[1]) p++;
            out[i++] = *p++;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && *p != ' ' && i + 1 < outsz)
            out[i++] = *p++;
    }
    out[i] = 0;
    return i ? 0 : -1;
}

static int hex_decode(const char *hex, uint8_t *out, size_t outsz, size_t *outlen)
{
    size_t n = 0;
    for (const char *p = hex; p[0] && p[1]; p += 2) {
        int hi, lo;
        char a = p[0], b = p[1];
        hi = (a >= '0' && a <= '9') ? a - '0' :
             (a >= 'A' && a <= 'F') ? a - 'A' + 10 :
             (a >= 'a' && a <= 'f') ? a - 'a' + 10 : -1;
        lo = (b >= '0' && b <= '9') ? b - '0' :
             (b >= 'A' && b <= 'F') ? b - 'A' + 10 :
             (b >= 'a' && b <= 'f') ? b - 'a' + 10 : -1;
        if (hi < 0 || lo < 0 || n >= outsz) return -1;
        out[n++] = (uint8_t)((hi << 4) | lo);
    }
    *outlen = n;
    return n ? 0 : -1;
}

/* AX.25-Rahmen: Adressen ueberspringen, Steuerfeld/PID abloesen, Nutzdaten
 * zeigen.  Bei UI-Rahmen (0x03) folgt immer ein PID. */
static int frame_info(const uint8_t *f, size_t n, const char **info, size_t *ilen)
{
    size_t i = 0;
    while (i + 7 <= n) {
        int last = f[i + 6] & 0x01;
        i += 7;
        if (last) break;
    }
    if (i >= n) return -1;
    if (f[i] == 0x03) {                 /* UI */
        i++;
        if (i < n) i++;                 /* PID */
    } else {
        i++;                            /* anderes Steuerfeld, kein PID */
    }
    if (i >= n) return -1;
    *info = (const char *)(f + i);
    *ilen = n - i;
    return 0;
}

/* ---------------- Objekttabelle (Mindestpause je Ziel) ---------------- */

static struct obj_entry *obj_slot(const char *name)
{
    for (int i = 0; i < OBJ_MAX; i++)
        if (objects[i].name[0] && !strcmp(objects[i].name, name))
            return &objects[i];
    struct obj_entry *e = &objects[obj_next];
    obj_next = (obj_next + 1) % OBJ_MAX;
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", name);
    return e;
}

static int obj_allowed(const char *name, const char *call, time_t now)
{
    struct obj_entry *e = obj_slot(name);
    int ok = (min_interval <= 0) || !e->last || (now - e->last) >= min_interval;
    if (!ok) return 0;
    e->last = now;
    e->count++;
    snprintf(e->call, sizeof(e->call), "%s", call);
    return 1;
}

/* ---------------- MQTT ---------------- */

static int mqtt_send_packet(uint8_t header, const uint8_t *body, size_t len)
{
    uint8_t out[8];
    size_t o = 0;
    out[o++] = header;
    size_t value = len;
    do {
        uint8_t b = (uint8_t)(value % 128);
        value /= 128;
        if (value) b |= 0x80;
        out[o++] = b;
    } while (value);
    if (send_all(mqtt_fd, out, o) != 0)
        return -1;
    if (len && send_all(mqtt_fd, body, len) != 0)
        return -1;
    return 0;
}

static void mqtt_publish_line(const char *json, size_t jsonlen);
static void mqtt_drop(void);

static int mqtt_connect(void)
{
    if (mqtt_fd >= 0) { close(mqtt_fd); mqtt_fd = -1; }
    struct sockaddr_in addr;
    if (resolve_host(mqtt_host, mqtt_port, &addr) != 0)
        return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    mqtt_fd = fd;

    uint8_t body[512];
    size_t o = 0;
    body[o++] = 0; body[o++] = 4;
    memcpy(body + o, "MQTT", 4); o += 4;
    body[o++] = 4;                              /* 3.1.1 */
    uint8_t flags = 0x02;                       /* clean session */
    size_t idlen = strlen(mqtt_client_id);
    if (idlen > 23) idlen = 23;
    if (mqtt_user[0]) flags |= 0x80;
    if (mqtt_pass[0]) flags |= 0x40;
    body[o++] = flags;
    body[o++] = 0; body[o++] = 30;              /* keepalive 30 s */
    body[o++] = 0; body[o++] = (uint8_t)idlen;
    memcpy(body + o, mqtt_client_id, idlen); o += idlen;
    if (mqtt_user[0]) {
        size_t ul = strlen(mqtt_user);
        body[o++] = 0; body[o++] = (uint8_t)ul;
        memcpy(body + o, mqtt_user, ul); o += ul;
    }
    if (mqtt_pass[0]) {
        size_t pl = strlen(mqtt_pass);
        body[o++] = 0; body[o++] = (uint8_t)pl;
        memcpy(body + o, mqtt_pass, pl); o += pl;
    }
    if (mqtt_send_packet(0x10, body, o) != 0) {
        mqtt_drop();
        return -1;
    }
    uint8_t ack[4];
    ssize_t n = recv(mqtt_fd, ack, sizeof(ack), 0);
    if (n < 4 || ack[0] != 0x20 || ack[3] != 0) {
        if (verbose)
            fprintf(stderr, "aisbridge: Broker lehnt Login ab\n");
        mqtt_drop();
        return -1;
    }

    /* Abonnements: mehrere Topics durch Komma getrennt */
    char list[512];
    snprintf(list, sizeof(list), "%s", sub_topics);
    char *save = NULL;
    int count = 0;
    uint8_t sub[1024];
    size_t so = 2;
    sub[0] = 0; sub[1] = 1;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ') t++;
        size_t tl = strlen(t);
        if (!tl || so + 3 + tl > sizeof(sub))
            continue;
        sub[so++] = 0; sub[so++] = (uint8_t)tl;
        memcpy(sub + so, t, tl); so += tl;
        sub[so++] = 0;
        count++;
    }
    if (count && mqtt_send_packet(0x82, sub, so) != 0) {
        mqtt_drop();
        return -1;
    }
    fprintf(stderr, "aisbridge: %s:%u verbunden, %d Topic(s), Absender %s\n",
            mqtt_host, (unsigned)mqtt_port, count, src_call);
    return 0;
}

static void mqtt_drop(void)
{
    if (mqtt_fd >= 0) close(mqtt_fd);
    mqtt_fd = -1;
}

static void mqtt_read(void)
{
    uint8_t buf[2048];
    ssize_t n = recv(mqtt_fd, buf, sizeof(buf), 0);
    if (n <= 0) { mqtt_drop(); return; }

    static unsigned char in[MAX_PACKET];
    static size_t in_len;
    if (in_len + (size_t)n > sizeof(in)) { mqtt_drop(); in_len = 0; return; }
    memcpy(in + in_len, buf, (size_t)n);
    in_len += (size_t)n;

    size_t off = 0;
    while (in_len - off >= 2) {
        uint8_t type = (uint8_t)(in[off] >> 4);
        size_t pos = off + 1, rl = 0, mult = 1, used = 0;
        uint8_t byte;
        do {
            if (pos >= in_len) return;
            byte = in[pos++];
            rl += (size_t)(byte & 0x7F) * mult;
            mult *= 128;
            used++;
        } while ((byte & 0x80) && used < 4);
        if (rl > sizeof(in) || pos + rl > in_len)
            return;
        if (type == 3 && rl >= 2) {
            const uint8_t *b = in + pos;
            size_t tlen = ((size_t)b[0] << 8) | b[1];
            if (tlen && 2 + tlen <= rl) {
                stats.messages++;
                char json[MAX_PACKET];
                size_t jlen = rl - 2 - tlen;
                if (jlen >= sizeof(json)) jlen = sizeof(json) - 1;
                memcpy(json, b + 2 + tlen, jlen);
                json[jlen] = 0;
                mqtt_publish_line(json, jlen);
            }
        }
        off = pos + rl;
    }
    if (off) {
        memmove(in, in + off, in_len - off);
        in_len -= off;
    }
}

/* ---------------- Topics (Filter mit + und #) ---------------- */

static int topic_matches(const char *filter, const char *topic)
{
    const char *f = filter, *t = topic;
    while (*f) {
        if (*f == '#')
            return 1;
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

static int topic_wanted(const char *topic)
{
    char list[512];
    snprintf(list, sizeof(list), "%s", sub_topics);
    char *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ') t++;
        if (*t && topic_matches(t, topic))
            return 1;
    }
    return 0;
}

/* ---------------- Meldungen aus dem Router (Typ 16) ---------------- */

/* Payload im Router: [topic_len 2B][topic][payload] */
static void handle_router_input(void)
{
    static unsigned char in[DR_HEADER_LEN + MAX_PACKET];
    static size_t in_len;
    uint8_t buf[2048];
    ssize_t n = recv(router_socket, buf, sizeof(buf), 0);
    if (n <= 0) {
        close(router_socket);
        router_socket = -1;
        in_len = 0;
        return;
    }
    if (in_len + (size_t)n > sizeof(in)) { in_len = 0; return; }
    memcpy(in + in_len, buf, (size_t)n);
    in_len += (size_t)n;

    size_t off = 0;
    while (in_len - off >= DR_HEADER_LEN) {
        if (memcmp(in + off, "DRTR", 4) != 0) { in_len = 0; return; }
        uint32_t plen = ((uint32_t)in[off + 48] << 24) | ((uint32_t)in[off + 49] << 16) |
                        ((uint32_t)in[off + 50] << 8) | in[off + 51];
        if (plen > MAX_PACKET) { in_len = 0; return; }
        if (in_len - off - DR_HEADER_LEN < plen)
            break;
        uint8_t type = in[off + 5];
        const uint8_t *p = in + off + DR_HEADER_LEN;
        if (type == 16 && plen >= 2) {
            size_t tlen = ((size_t)p[0] << 8) | p[1];
            if (tlen && 2 + tlen <= plen) {
                char topic[MQTT_MAX_TOPIC + 1];
                size_t use = tlen > MQTT_MAX_TOPIC ? MQTT_MAX_TOPIC : tlen;
                memcpy(topic, p + 2, use);
                topic[use] = 0;
                if (topic_wanted(topic)) {
                    stats.messages++;
                    char json[MAX_PACKET];
                    size_t jlen = plen - 2 - tlen;
                    if (jlen >= sizeof(json)) jlen = sizeof(json) - 1;
                    memcpy(json, p + 2 + tlen, jlen);
                    json[jlen] = 0;
                    mqtt_publish_line(json, jlen);
                }
            }
        }
        off += DR_HEADER_LEN + plen;
    }
    if (off) {
        memmove(in, in + off, in_len - off);
        in_len -= off;
    }
}

/* Eine Meldung des Brokers: nur AIS-Objekte, Absender umsetzen. */
static void mqtt_publish_line(const char *json, size_t jsonlen)
{
    (void)jsonlen;
    char type[24], raw[2048];
    if (json_value(json, "type", type, sizeof(type)) != 0) { stats.skipped++; return; }
    if (strcmp(type, "object") != 0) { stats.skipped++; return; }
    /* Nur Ziele, die der Empfaenger gerade hoert ("live": false heisst weg) */
    char live[8];
    if (json_value(json, "live", live, sizeof(live)) == 0 && !strcmp(live, "false")) {
        stats.skipped++;
        return;
    }
    if (json_value(json, "raw", raw, sizeof(raw)) != 0) { stats.skipped++; return; }

    uint8_t frame[1024];
    size_t flen = 0;
    if (hex_decode(raw, frame, sizeof(frame), &flen) != 0) { stats.skipped++; return; }

    const char *info = NULL;
    size_t ilen = 0;
    if (frame_info(frame, flen, &info, &ilen) != 0 || !ilen) { stats.skipped++; return; }
    if (info[0] != ';') { stats.skipped++; return; }       /* nur Objekte */

    stats.objects++;

    char name[10] = {0};
    if (ilen >= 10) {
        memcpy(name, info + 1, 9);
        name[9] = 0;
        /* Leerzeichen am Ende abschneiden */
        for (int i = 8; i >= 0; i--) { if (name[i] == ' ') name[i] = 0; else break; }
    }
    if (!name[0]) { stats.skipped++; return; }

    time_t now = time(NULL);
    if (!obj_allowed(name, src_call, now)) { stats.dupes++; return; }

    char line[APRS_LINE_MAX];
    int n;
    if (aprs_path[0])
        n = snprintf(line, sizeof(line), "%s>%s,%s:%.*s",
                     src_call, dest_call, aprs_path, (int)ilen, info);
    else
        n = snprintf(line, sizeof(line), "%s>%s:%.*s",
                     src_call, dest_call, (int)ilen, info);
    if (n <= 0 || (size_t)n >= sizeof(line)) { stats.skipped++; return; }

    if (verbose)
        fprintf(stderr, "aisbridge: -> %s\n", line);
    to_router(line, (size_t)n);
}

/* ---------------- Web-API ---------------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"aisbridge\",\"version\":\"1.0\",\"build\":\"");
        webapi_add(b, __DATE__);
        webapi_add(b, " ");
        webapi_add(b, __TIME__);
        webapi_addf(b, "\",\"uptime\":%ld,\"mqtt\":", (long)(time(NULL) - started_at));
        char spec[200];
        snprintf(spec, sizeof(spec), "%s:%u", mqtt_host, (unsigned)mqtt_port);
        webapi_str(b, spec);
        webapi_add(b, ",\"topic\":");
        webapi_str(b, sub_topics);
        webapi_add(b, ",\"call\":");
        webapi_str(b, src_call);
        webapi_add(b, ",\"dest\":");
        webapi_str(b, dest_call);
        webapi_addf(b, ",\"min_interval\":%d,\"source\":\"%s\",\"mqtt_connected\":%d,\"router_connected\":%d",
                    min_interval, source_router ? "router" : "mqtt",
                    mqtt_fd >= 0 ? 1 : 0, router_socket >= 0 ? 1 : 0);
        webapi_addf(b, ",\"messages\":%lu,\"objects\":%lu,\"sent\":%lu,\"dupes\":%lu"
                       ",\"skipped\":%lu,\"send_fail\":%lu,\"heartbeat\":%lu}",
                    stats.messages, stats.objects, stats.sent, stats.dupes,
                    stats.skipped, stats.send_fail, stats.heartbeat);
        return 0;
    }
    if (!strcmp(path, "/api/objects")) {
        time_t now = time(NULL);
        webapi_add(b, "{\"objects\":[");
        int first = 1;
        for (int i = 0; i < OBJ_MAX; i++) {
            struct obj_entry *e = &objects[i];
            if (!e->name[0] || !e->last)
                continue;
            webapi_addf(b, "%s{\"object\":", first ? "" : ",");
            webapi_str(b, e->name);
            webapi_add(b, ",\"call\":");
            webapi_str(b, e->call);
            webapi_addf(b, ",\"ago\":%ld,\"sent\":%u}", (long)(now - e->last), e->count);
            first = 0;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------------- main ---------------- */

static void usage(const char *prog)
{
    printf("%s - AIS-Objekte aus MQTT als APRS in den Router\n\n", prog);
    printf(
        "  --mqtt <host[:port]>  MQTT-Broker (Vorgabe 127.0.0.1:1883)\n"
        "  --topic <liste>       Topics, mit Komma getrennt (Vorgabe openwebrx/AIS)\n"
        "  --user <name>         MQTT-Benutzer\n"
        "  --pass <passwort>     MQTT-Passwort\n"
        "  --id <name>           MQTT-Client-Kennung (Vorgabe aisbridge)\n"
        "  --call <rufzeichen>   Absender der APRS-Pakete (Vorgabe OE3XVR-10)\n"
        "  --dest <rufzeichen>   Zielruf/TOCALL (Vorgabe APDW16)\n"
        "  --path <pfad>         Pfad hinter dem Zielruf (Vorgabe TCPIP*)\n"
        "  --min-interval <sek>  Mindestpause je Objekt (Vorgabe 30, 0 = aus)\n"
        "  --from-router         AIS aus dem Router (Typ 16) statt direkt vom Broker\n"
        "  --router <host:port>  Router (Vorgabe 127.0.0.1:4500)\n"
        "  --udp                 Router ueber UDP statt TCP\n"
        "  --api <port>          Web-API (Vorgabe 8119, 0 = aus)\n"
        "  --test <json>         eine Meldung nur umwandeln und anzeigen\n"
        "  --verbose             jede Zeile mitschreiben\n");
}

int main(int argc, char **argv)
{
    const char *router_spec = "127.0.0.1:4500";
    const char *mqtt_spec = NULL;
    const char *test_json = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--from-router")) {
            source_router = 1;
        } else if (!strcmp(argv[i], "--mqtt") && i + 1 < argc) {
            mqtt_spec = argv[++i];
        } else if (!strcmp(argv[i], "--topic") && i + 1 < argc) {
            snprintf(sub_topics, sizeof(sub_topics), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--user") && i + 1 < argc) {
            snprintf(mqtt_user, sizeof(mqtt_user), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--pass") && i + 1 < argc) {
            snprintf(mqtt_pass, sizeof(mqtt_pass), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--id") && i + 1 < argc) {
            snprintf(mqtt_client_id, sizeof(mqtt_client_id), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--call") && i + 1 < argc) {
            snprintf(src_call, sizeof(src_call), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--dest") && i + 1 < argc) {
            snprintf(dest_call, sizeof(dest_call), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--path") && i + 1 < argc) {
            snprintf(aprs_path, sizeof(aprs_path), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--min-interval") && i + 1 < argc) {
            min_interval = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--router") && i + 1 < argc) {
            router_spec = argv[++i];
        } else if (!strcmp(argv[i], "--api") && i + 1 < argc) {
            api_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--test") && i + 1 < argc) {
            test_json = argv[++i];
        } else {
            fprintf(stderr, "aisbridge: unbekannte Option %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (test_json) {
        started_at = time(NULL);
        min_interval = 0;
        verbose = 1;
        mqtt_publish_line(test_json, strlen(test_json));
        fprintf(stderr, "aisbridge: Test -> %lu Objekt(e), %lu gesendet (ohne Router %lu Fehler)\n",
                stats.objects, stats.sent, stats.send_fail);
        return 0;
    }

    if (mqtt_spec) {
        const char *colon = strchr(mqtt_spec, ':');
        if (colon) {
            snprintf(mqtt_host, sizeof(mqtt_host), "%.*s", (int)(colon - mqtt_spec), mqtt_spec);
            mqtt_port = (uint16_t)atoi(colon + 1);
        } else {
            snprintf(mqtt_host, sizeof(mqtt_host), "%s", mqtt_spec);
        }
    }
    {
        const char *colon = strrchr(router_spec, ':');
        char host[64] = "127.0.0.1";
        uint16_t port = 4500;
        if (colon) {
            snprintf(host, sizeof(host), "%.*s", (int)(colon - router_spec), router_spec);
            port = (uint16_t)atoi(colon + 1);
        } else {
            snprintf(host, sizeof(host), "%s", router_spec);
        }
        if (resolve_host(host, port, &router_addr) != 0) {
            fprintf(stderr, "aisbridge: Router %s nicht aufloesbar\n", router_spec);
            return 1;
        }
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGPIPE, SIG_IGN);
    started_at = time(NULL);

    if (api_port && webapi_start("aisbridge", api_port, api_handler) == 0 && verbose)
        fprintf(stderr, "aisbridge: Web-API auf Port %u\n", (unsigned)api_port);

    if (source_router)
        fprintf(stderr, "aisbridge: AIS aus Router %s (%s), Topic %s, Absender %s\n",
                router_spec, router_use_tcp ? "tcp" : "udp", sub_topics, src_call);
    else
        fprintf(stderr, "aisbridge: MQTT %s:%u (%s), Router %s (%s), Absender %s\n",
                mqtt_host, (unsigned)mqtt_port, sub_topics, router_spec,
                router_use_tcp ? "tcp" : "udp", src_call);

    time_t last_hb = 0, last_try = 0, last_mqtt_try = 0, last_ping = 0;
    while (keep_running) {
        fd_set rf;
        FD_ZERO(&rf);
        int maxfd = -1;
        if (mqtt_fd >= 0) { FD_SET(mqtt_fd, &rf); maxfd = mqtt_fd; }
        if (router_socket >= 0 && router_use_tcp) {
            FD_SET(router_socket, &rf);
            if (router_socket > maxfd) maxfd = router_socket;
        }
        struct timeval tv = {0, 200000};
        int rc = select(maxfd + 1, &rf, NULL, NULL, &tv);
        time_t now = time(NULL);

        if (router_socket < 0 && now - last_try >= 3) {
            last_try = now;
            router_connect();
            if (router_socket >= 0) last_hb = 0;
        }
        if (!source_router && mqtt_fd < 0 && now - last_mqtt_try >= 3) {
            last_mqtt_try = now;
            mqtt_connect();
        }
        if (router_socket >= 0 && now - last_hb >= 10) {
            last_hb = now;
            send_heartbeat();
        }
        if (!source_router && mqtt_fd >= 0 && now - last_ping >= 20) {
            last_ping = now;
            mqtt_send_packet(0xC0, NULL, 0);
        }
        if (rc <= 0) continue;

        if (!source_router && mqtt_fd >= 0 && FD_ISSET(mqtt_fd, &rf))
            mqtt_read();
        if (router_socket >= 0 && router_use_tcp && FD_ISSET(router_socket, &rf)) {
            if (source_router) {
                handle_router_input();
            } else {
                uint8_t tmp[1024];
                ssize_t n = recv(router_socket, tmp, sizeof(tmp), 0);
                if (n <= 0) {
                    close(router_socket);
                    router_socket = -1;
                }
            }
        }
    }
    if (mqtt_fd >= 0) close(mqtt_fd);
    if (router_socket >= 0) close(router_socket);
    return 0;
}
