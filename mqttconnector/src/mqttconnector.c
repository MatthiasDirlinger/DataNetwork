/*
 * mqttconnector.c - MQTT-Client (Uplink zu einem externen Broker)
 *
 * Verbindet sich mit einem MQTT-Broker, abonniert die angegebenen Topics
 * und spiegelt sie in den Router (DRTR Typ 16).  Meldungen aus dem Router
 * werden als PUBLISH (QoS0) an den Broker gesendet.
 *
 * Gegenstueck fuer lokale Clients: mqttserver.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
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
#define MAX_PACKET           8192
#define MQTT_MAX_TOPIC       256

static char broker_host[160] = "127.0.0.1";
static uint16_t broker_port = 1883;
static char client_id[64] = "datarouter-connector";
static char broker_user[64];
static char broker_pass[64];
static char sub_topics[512] = "#";
static uint16_t api_port = 8116;
static int verbose;
static int router_use_tcp = 1;
static struct sockaddr_in router_addr;
static int router_socket = -1;
static int broker_fd = -1;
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
static uint64_t total_rx, total_tx;
static time_t started_at;
static volatile sig_atomic_t keep_running = 1;

static void stop_handler(int s) { (void)s; keep_running = 0; }

/* ---- Echo-Schutz (wie im mqttserver) ---- */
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

static int resolve_host(const char *host, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1)
        return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
        return -1;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

/* ---------------- router ---------------- */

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
    int len = snprintf(info, sizeof(info), "mqttconnector 1.0 %04d-%02d-%02d %s",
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
    write_be32(pkt + 28, 0x4D515443);      /* "MQTC" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    send_router_raw(pkt, DR_HEADER_LEN + (size_t)len);
}

static void to_router(const char *topic, const uint8_t *payload, size_t plen)
{
    size_t tlen = strlen(topic);
    if (!tlen || tlen > MQTT_MAX_TOPIC || router_socket < 0)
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
    write_be32(pkt + 28, 0x4D515443);
    write_be64(pkt + 40, 0);
    uint8_t *o = pkt + DR_HEADER_LEN;
    o[0] = (uint8_t)(tlen >> 8);
    o[1] = (uint8_t)tlen;
    memcpy(o + 2, topic, tlen);
    if (plen)
        memcpy(o + 2 + tlen, payload, plen);
    write_be32(pkt + 48, (uint32_t)total);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + total) < 0) {
        if (router_use_tcp) { close(router_socket); router_socket = -1; }
        return;
    }
    total_rx++;
    echo_remember(topic, payload, plen);
}

/* ---------------- broker link ---------------- */

static int broker_send_packet(uint8_t header, const uint8_t *body, size_t len)
{
    uint8_t out[16];
    size_t o = 0;
    out[o++] = header;
    size_t value = len;
    do {
        uint8_t b = (uint8_t)(value % 128);
        value /= 128;
        if (value) b |= 0x80;
        out[o++] = b;
    } while (value);
    if (send_all(broker_fd, out, o) != 0)
        return -1;
    if (len && send_all(broker_fd, body, len) != 0)
        return -1;
    return 0;
}

static int broker_connect(void)
{
    if (broker_fd >= 0) { close(broker_fd); broker_fd = -1; }
    struct sockaddr_in addr;
    if (resolve_host(broker_host, broker_port, &addr) != 0)
        return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    broker_fd = fd;

    uint8_t body[512];
    size_t o = 0;
    const char *proto = "MQTT";
    body[o++] = 0; body[o++] = 4;
    memcpy(body + o, proto, 4); o += 4;
    body[o++] = 4;                                  /* Level 3.1.1 */
    uint8_t flags = 0x02;                           /* clean session */
    size_t idlen = strlen(client_id);
    if (idlen > 23) idlen = 23;
    int have_user = broker_user[0] != 0;
    int have_pass = broker_pass[0] != 0;
    if (have_user) flags |= 0x80;
    if (have_pass) flags |= 0x40;
    body[o++] = flags;
    body[o++] = 0; body[o++] = 30;                  /* keepalive 30 s */
    body[o++] = 0; body[o++] = (uint8_t)idlen;
    memcpy(body + o, client_id, idlen); o += idlen;
    if (have_user) {
        size_t ul = strlen(broker_user);
        body[o++] = 0; body[o++] = (uint8_t)ul;
        memcpy(body + o, broker_user, ul); o += ul;
    }
    if (have_pass) {
        size_t pl = strlen(broker_pass);
        body[o++] = 0; body[o++] = (uint8_t)pl;
        memcpy(body + o, broker_pass, pl); o += pl;
    }
    if (broker_send_packet(0x10, body, o) != 0) {
        close(broker_fd); broker_fd = -1;
        return -1;
    }

    uint8_t ack[4];
    ssize_t n = recv(broker_fd, ack, sizeof(ack), 0);
    if (n < 4 || ack[0] != 0x20 || ack[3] != 0) {
        if (verbose)
            fprintf(stderr, "mqttconnector: broker lehnt Login ab\n");
        close(broker_fd); broker_fd = -1;
        return -1;
    }

    /* Abonnements */
    char list[512];
    snprintf(list, sizeof(list), "%s", sub_topics);
    char *save = NULL;
    int count = 0;
    uint8_t sub[1024];
    size_t so = 2;
    sub[0] = 0; sub[1] = 1;                         /* Packet-ID 1 */
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ') t++;
        size_t tl = strlen(t);
        if (!tl || so + 3 + tl > sizeof(sub))
            continue;
        sub[so++] = 0; sub[so++] = (uint8_t)tl;
        memcpy(sub + so, t, tl); so += tl;
        sub[so++] = 0;                              /* QoS 0 */
        count++;
    }
    if (count && broker_send_packet(0x82, sub, so) != 0) {
        close(broker_fd); broker_fd = -1;
        return -1;
    }
    if (verbose)
        fprintf(stderr, "mqttconnector: broker connected, %d Topic(s)\n", count);
    return 0;
}

static void broker_publish(const char *topic, const uint8_t *payload, size_t len)
{
    if (broker_fd < 0)
        return;
    size_t tlen = strlen(topic);
    if (!tlen || 2 + tlen + len > MAX_PACKET)
        return;
    uint8_t body[MAX_PACKET];
    body[0] = (uint8_t)(tlen >> 8);
    body[1] = (uint8_t)tlen;
    memcpy(body + 2, topic, tlen);
    if (len)
        memcpy(body + 2 + tlen, payload, len);
    if (broker_send_packet(0x30, body, 2 + tlen + len) != 0) {
        close(broker_fd); broker_fd = -1;
        return;
    }
    total_tx++;
}

static void broker_read(void)
{
    uint8_t buf[2048];
    ssize_t n = recv(broker_fd, buf, sizeof(buf), 0);
    if (n <= 0) {
        close(broker_fd); broker_fd = -1;
        return;
    }
    static unsigned char in[MAX_PACKET];
    static size_t in_len;
    if (in_len + (size_t)n > sizeof(in)) {
        close(broker_fd); broker_fd = -1; in_len = 0;
        return;
    }
    memcpy(in + in_len, buf, (size_t)n);
    in_len += (size_t)n;

    size_t off = 0;
    while (in_len - off >= 2) {
        uint8_t type = (uint8_t)(in[off] >> 4);
        size_t pos = off + 1;
        size_t rl = 0, mult = 1, used = 0;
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
            if (tlen && 2 + tlen <= rl && tlen <= MQTT_MAX_TOPIC) {
                char topic[MQTT_MAX_TOPIC + 1];
                memcpy(topic, b + 2, tlen);
                topic[tlen] = 0;
                to_router(topic, b + 2 + tlen, rl - 2 - tlen);
            }
        }
        off = pos + rl;
    }
    if (off) {
        memmove(in, in + off, in_len - off);
        in_len -= off;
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
        uint32_t plen = ((uint32_t)pkt[off + 48] << 24) |
                        ((uint32_t)pkt[off + 49] << 16) |
                        ((uint32_t)pkt[off + 50] << 8) | pkt[off + 51];
        if (off + DR_HEADER_LEN + plen > (size_t)n)
            break;
        if (!memcmp(pkt + off, "DRTR", 4) && pkt[off + 4] == DR_PROTOCOL_VERSION &&
            pkt[off + 5] == DR_TYPE_MQTT && plen >= 2) {
            const uint8_t *b = pkt + off + DR_HEADER_LEN;
            uint16_t tlen = (uint16_t)(((size_t)b[0] << 8) | b[1]);
            if (tlen && 2u + tlen <= plen && tlen <= MQTT_MAX_TOPIC) {
                char topic[MQTT_MAX_TOPIC + 1];
                memcpy(topic, b + 2, tlen);
                topic[tlen] = 0;
                if (!echo_seen(topic, b + 2 + tlen, plen - 2 - tlen))
                    broker_publish(topic, b + 2 + tlen, plen - 2 - tlen);
            }
        }
        off += DR_HEADER_LEN + plen;
    }
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{");
        webapi_addf(b, "\"program\":\"mqttconnector\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        char broker_desc[200];
        snprintf(broker_desc, sizeof(broker_desc), "%s:%u", broker_host, (unsigned)broker_port);
        webapi_add(b, "\"broker\":");
        webapi_str(b, broker_desc);
        webapi_add(b, ",");
        webapi_addf(b, "\"broker_connected\":%s,", broker_fd >= 0 ? "true" : "false");
        webapi_addf(b, "\"router_connected\":%s,", router_socket >= 0 ? "true" : "false");
        webapi_add(b, "\"subscribe\":");
        webapi_str(b, sub_topics);
        webapi_addf(b, ",\"to_router\":%llu,\"to_broker\":%llu}",
                    (unsigned long long)total_rx,
                    (unsigned long long)total_tx);
        return 0;
    }
    if (!strcmp(path, "/metrics")) {
        b->text_mode = 1;
        webapi_add(b, "# HELP mqttconnector_broker_up Verbindung zum MQTT-Broker\n");
        webapi_add(b, "# TYPE mqttconnector_broker_up gauge\n");
        webapi_addf(b, "mqttconnector_broker_up %d\n", broker_fd >= 0 ? 1 : 0);
        webapi_add(b, "# HELP mqttconnector_router_up Verbindung zum datarouter\n");
        webapi_add(b, "# TYPE mqttconnector_router_up gauge\n");
        webapi_addf(b, "mqttconnector_router_up %d\n", router_socket >= 0 ? 1 : 0);
        webapi_add(b, "# HELP mqttconnector_to_router Nachrichten vom Broker in den Router\n");
        webapi_add(b, "# TYPE mqttconnector_to_router counter\n");
        webapi_addf(b, "mqttconnector_to_router %llu\n", (unsigned long long)total_rx);
        webapi_add(b, "# HELP mqttconnector_to_broker Nachrichten vom Router zum Broker\n");
        webapi_add(b, "# TYPE mqttconnector_to_broker counter\n");
        webapi_addf(b, "mqttconnector_to_broker %llu\n", (unsigned long long)total_tx);
        return 0;
    }
    return -1;
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --broker <host:port>   MQTT broker (default 127.0.0.1:1883)\n"
        "  --client-id <id>       client id (default datarouter-connector)\n"
        "  --user <name> / --pass <pass>\n"
        "  --subscribe <topics>   comma separated (default #)\n"
        "  --router <host:port>   datarouter interface (default 127.0.0.1:4500)\n"
        "  --udp | --tcp          transport to the router (default tcp)\n"
        "  --api <port>           HTTP JSON API (default 8116, 0 = off)\n"
        "  --verbose\n", name);
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *router_spec = "127.0.0.1:4500";
    const char *broker_spec = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--udp")) router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp")) router_use_tcp = 1;
        else if (!strcmp(argv[i], "--broker") && i + 1 < argc) broker_spec = argv[++i];
        else if (!strcmp(argv[i], "--client-id") && i + 1 < argc)
            snprintf(client_id, sizeof(client_id), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--user") && i + 1 < argc)
            snprintf(broker_user, sizeof(broker_user), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--pass") && i + 1 < argc)
            snprintf(broker_pass, sizeof(broker_pass), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--subscribe") && i + 1 < argc)
            snprintf(sub_topics, sizeof(sub_topics), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--router") && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--api") && i + 1 < argc) api_port = (uint16_t)atoi(argv[++i]);
        else { usage(argv[0]); return 1; }
    }

    if (broker_spec) {
        const char *colon = strrchr(broker_spec, ':');
        if (colon) {
            size_t n = (size_t)(colon - broker_spec);
            if (n >= sizeof(broker_host)) n = sizeof(broker_host) - 1;
            memcpy(broker_host, broker_spec, n);
            broker_host[n] = 0;
            broker_port = (uint16_t)atoi(colon + 1);
        } else {
            snprintf(broker_host, sizeof(broker_host), "%s", broker_spec);
        }
    }

    {
        char host[160];
        uint16_t port = 4500;
        snprintf(host, sizeof(host), "%s", router_spec);
        char *colon = strrchr(host, ':');
        if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
        if (resolve_host(host, port, &router_addr) != 0) {
            fprintf(stderr, "mqttconnector: bad router address\n");
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);

    started_at = time(NULL);
    webapi_set_endpoints("\"/api/status\",\"/metrics\"");
    if (api_port && webapi_start("mqttconnector", api_port, api_handler) == 0 && verbose)
        fprintf(stderr, "mqttconnector: api on %u\n", api_port);

    fprintf(stderr, "mqttconnector 1.0 build %s %s, pid %ld\n",
            __DATE__, __TIME__, (long)getpid());
    router_connect();
    broker_connect();

    time_t last_retry = 0;
    time_t last_ping = time(NULL);
    time_t last_heartbeat = 0;

    while (keep_running) {
        struct pollfd pfd[2];
        int n = 0;
        if (broker_fd >= 0) {
            pfd[n].fd = broker_fd; pfd[n].events = POLLIN; pfd[n].revents = 0; n++;
        }
        if (router_socket >= 0) {
            pfd[n].fd = router_socket; pfd[n].events = POLLIN; pfd[n].revents = 0; n++;
        }
        int rc = poll(pfd, (nfds_t)n, 500);
        if (rc > 0) {
            int i = 0;
            if (broker_fd >= 0) {
                if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))
                    broker_read();
                i++;
            }
            if (router_socket >= 0) {
                if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))
                    handle_router_input();
            }
        }

        time_t now = time(NULL);
        if (router_socket < 0)
            router_connect();
        if (broker_fd < 0 && now - last_retry >= 10) {
            last_retry = now;
            if (broker_connect() == 0 && verbose)
                fprintf(stderr, "mqttconnector: broker connected\n");
        }
        if (broker_fd >= 0 && now - last_ping >= 25) {
            last_ping = now;
            if (broker_send_packet(0xC0, NULL, 0) != 0) {
                close(broker_fd); broker_fd = -1;
            }
        }
        if (now - last_heartbeat >= 10) {
            last_heartbeat = now;
            send_heartbeat();
        }
    }

    if (broker_fd >= 0) {
        broker_send_packet(0xC0, NULL, 0);
        close(broker_fd);
    }
    if (router_socket >= 0) close(router_socket);
    return 0;
}