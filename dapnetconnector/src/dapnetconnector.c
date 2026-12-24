/*
 * dapnetconnector.c - DAPNET core client that feeds the datarouter
 *
 * Connects (TCP) to the DAPNET core, logs in with callsign and auth key,
 * answers the time synchronisation request and turns incoming messages
 * into DRTR type 9 packets.
 *
 * Wire formats
 *   login    : "[DAPNETGateway v1.0 <callsign> <authkey>]\r\n"
 *   message  : "#<id>:<type>:<x>:<ric hex>:<func>:<text>\r\n"
 *   ack      : "#<id> +\r\n"
 *   time     : any line starting with '2', answered with the line plus
 *              ":0000" and then "+\r\n"
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_POCSAG       9
#define POCSAG_MAX           200
#define RECONNECT_SECONDS    10

static int router_socket = -1;
static int router_use_tcp = 1;
static int dapnet_socket = -1;
/* Jede Logzeile bekommt vorn die Uhrzeit, damit im Mitschnitt die
 * zeitliche Abfolge erkennbar ist. */
static void dlog(const char *fmt, ...)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d.%03d ", tm.tm_hour, tm.tm_min,
            tm.tm_sec, (int)(tv.tv_usec / 1000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static int verbose;
static struct sockaddr_in router_address;
static struct sockaddr_in dapnet_address;
static char dapnet_host[160] = "dapnet.db0sda.ampr.org";
static uint16_t dapnet_port = 43434;
static char callsign[16] = "OE3MUC";
static uint16_t api_port = 8109;         /* 8100 + DRTR type 9 */
static time_t started_at;
static char authkey[64];
static volatile sig_atomic_t keep_running = 1;
static time_t last_core_rx;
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
static time_t last_heartbeat, last_connect_attempt;
static int relay_mode;
/* POCSAG hat kein routbares Ziel: die RIC steht im Nutzteil, nicht in der
 * Ziel-ID.  Wird die RIC als Ziel-ID gesetzt, findet der Router keine
 * Route und verwirft das Paket (Zaehler "dropped no route") - dann kommt
 * beim Gateway nichts an.  Vorgabe ist deshalb Rundruf (Ziel 0). */
static int broadcast = 1;  /* dst id 0: der Router flutet an alle Standorte */
static int listen_fd = -1;
static int client_fd = -1;
static uint16_t listen_port;
static char client_line[256];
static size_t client_used;
static char tap_line[512];
static size_t tap_used;

static void stop_handler(int s) { (void)s; keep_running = 0; }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

static uint32_t crc32_datarouter(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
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

static int send_all(int fd, const void *data, size_t len)
{
    const uint8_t *b = data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, b + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int resolve(const char *host, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

#define RECENT_CALLS 32
struct recent_call {
    time_t when;
    uint32_t ric;
    unsigned func;
    int dir;              /* 0 = Core -> Router, 1 = Router -> Gateway */
    char text[POCSAG_MAX];
    char raw[512];
};
static char recent_raw[512];
static char raw_lines[16][512];
static int raw_lines_next;
static struct recent_call recent[RECENT_CALLS];
static int recent_next;

static void recent_note(uint32_t ric, unsigned func, const char *text, int dir)
{
    struct recent_call *r = &recent[recent_next % RECENT_CALLS];
    recent_next++;
    r->when = time(NULL);
    r->ric = ric;
    r->func = func;
    r->dir = dir;
    snprintf(r->text, sizeof(r->text), "%s", text);
    snprintf(r->raw, sizeof(r->raw), "%s", recent_raw);
    recent_raw[0] = 0;
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{");
        webapi_addf(b, "\"program\":\"dapnetconnector\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"callsign\":\"%s\",", callsign);
        webapi_addf(b, "\"router_connected\":%s,", router_socket >= 0 ? "true" : "false");
        webapi_addf(b, "\"dapnet_connected\":%s,", dapnet_socket >= 0 ? "true" : "false");
        webapi_addf(b, "\"dapnet_port\":%u", (unsigned)dapnet_port);
        webapi_addf(b, ",\"relay\":%s", relay_mode ? "true" : "false");
        webapi_addf(b, ",\"core_age\":%ld}", last_core_rx ? (long)(time(NULL) - last_core_rx) : -1);
        return 0;
    }
    if (!strcmp(path, "/api/raw")) {
        webapi_add(b, "{\"lines\":[");
        int cnt = raw_lines_next < 16 ? raw_lines_next : 16;
        for (int n = 0; n < cnt; n++) {
            int idx = (raw_lines_next - 1 - n) % 16;
            if (idx < 0) idx += 16;
            if (n) webapi_add(b, ",");
            webapi_str(b, raw_lines[idx]);
        }
        webapi_add(b, "]}");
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
            webapi_addf(b, "{\"ric\":%u,\"func\":%u,\"dir\":\"%s\",\"when\":%ld,\"ago\":%ld,\"text\":",
                        r->ric, r->func, r->dir ? "router" : "core", (long)r->when, (long)(now - r->when));
            webapi_str(b, r->text);
            webapi_add(b, ",\"raw\":");
            webapi_str(b, r->raw);
            webapi_add(b, "}");
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

static int router_connect(void)
{
    last_connect_attempt = time(NULL);
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&router_address,
                sizeof(router_address)) != 0) {
        if (verbose)
            dlog("dapnetconnector: router connect: %s\n",
                    strerror(errno));
        close(fd);
        return -1;
    }
    router_socket = fd;
    dlog("dapnetconnector: datarouter connected (%s)\n",
            router_use_tcp ? "tcp" : "udp");
    return 0;
}

static int send_router_raw(const uint8_t *pkt, size_t len)
{
    if (router_socket < 0) return -1;
    if (router_use_tcp) return send_all(router_socket, pkt, len);
    ssize_t n = send(router_socket, pkt, len, 0);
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
    int len = snprintf(info, sizeof(info), "dapnetconnector 1.0 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
                       atoi(d + 7), month, atoi(d + 4), __TIME__);
    /* Typ 9 nur anmelden, wenn wir ihn auch weitergeben koennen. */
    if (relay_mode) {
        size_t l = strlen(info);
        snprintf(info + l, sizeof(info) - l, "|9");
    }
    len = (int)strlen(info);
    uint8_t pkt[DR_HEADER_LEN + 128];   /* Label + Nullbyte + Maske */
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4441504eu);   /* "DAPN" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_datarouter(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + (size_t)len) < 0 && router_use_tcp) {
        close(router_socket);
        router_socket = -1;
    }
}

static void forward_message(unsigned int ric, unsigned int func,
                            const char *text)
{
    size_t text_len = strlen(text);
    if (text_len > POCSAG_MAX - 4)
        text_len = POCSAG_MAX - 4;
    uint8_t payload[POCSAG_MAX];
    payload[0] = (uint8_t)(ric >> 16);
    payload[1] = (uint8_t)(ric >> 8);
    payload[2] = (uint8_t)ric;
    payload[3] = (uint8_t)(func & 3);
    memcpy(payload + 4, text, text_len);
    size_t len = 4 + text_len;

    uint8_t pkt[DR_HEADER_LEN + POCSAG_MAX];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_POCSAG;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4441504eu);
    write_be64(pkt + 32, ric);
    write_be64(pkt + 40, broadcast ? 0 : ric);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_datarouter(pkt, 52));
    memcpy(pkt + DR_HEADER_LEN, payload, len);
    if (send_router_raw(pkt, DR_HEADER_LEN + len) == 0) {
        recent_note(ric, func, text, 0);
        if (verbose)
            dlog("dapnetconnector: RIC %u \"%s\" -> router\n", ric, text);
    }
}

/* A type 9 packet from the datarouter is rendered back into the DAPNET
 * wire format and handed to the gateway, so the stock Pi-Star gateway
 * stays the only component that talks to MMDVMHost. */
static uint32_t next_client_msg_id = 1;

static void client_send_pocsag(const uint8_t *payload, size_t len)
{
    if (client_fd < 0 || len < 4) return;
    uint32_t ric = ((uint32_t)payload[0] << 16) |
                   ((uint32_t)payload[1] << 8) | payload[2];
    unsigned func = payload[3] & 3u;
    size_t tlen = len - 4;
    char text[POCSAG_MAX];
    if (tlen >= sizeof(text)) tlen = sizeof(text) - 1;
    memcpy(text, payload + 4, tlen);
    text[tlen] = 0;
    char line[520];
    int n = snprintf(line, sizeof(line), "#%02X:0:0:%06X:%u:%s\r\n",
                     (unsigned)(next_client_msg_id++ & 0xFFu), ric, func, text);
    if (n <= 0) return;
    if (send_all(client_fd, line, (size_t)n) == 0) {
        recent_note(ric, func, text, 1);
        if (verbose)
            dlog("dapnetconnector: router RIC %u \"%s\" -> gateway\n",
                    ric, text);
    }
}

static void handle_router_input(void)
{
    uint8_t buf[DR_HEADER_LEN + POCSAG_MAX];
    for (;;) {
        ssize_t r;
        if (router_use_tcp)
            r = recv(router_socket, buf, sizeof(buf), MSG_DONTWAIT);
        else
            r = recvfrom(router_socket, buf, sizeof(buf), MSG_DONTWAIT,
                         NULL, NULL);
        if (r <= 0) break;
        size_t len = (size_t)r;
        if (len < DR_HEADER_LEN) continue;
        if (memcmp(buf, "DRTR", 4) != 0) continue;
        if (buf[4] != DR_PROTOCOL_VERSION || buf[5] != DR_TYPE_POCSAG) continue;
        uint32_t plen = read_be32(buf + 48);
        if (plen < 4 || plen > POCSAG_MAX) continue;
        if (DR_HEADER_LEN + plen != len) continue;
        if (read_be32(buf + 52) != crc32_datarouter(buf, 52)) continue;
        client_send_pocsag(buf + DR_HEADER_LEN, plen);
    }
}

static void handle_line(char *line)
{
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = 0;

    if (!len)
        return;

    if (line[0] == '2') {
        char reply[600];
        snprintf(reply, sizeof(reply), "%s:0000\r\n", line);
        send_all(dapnet_socket, reply, strlen(reply));
        send_all(dapnet_socket, "+\r\n", 3);
        if (verbose)
            dlog("dapnetconnector: time sync answered\n");
        return;
    }

    /* the core acknowledges its own lines with '+' ; 3: and 4: are
     * answered with a bare '+' by the reference gateway */
    if (line[0] == '3' || line[0] == '4') {
        send_all(dapnet_socket, "+\r\n", 3);
        if (verbose)
            dlog("dapnetconnector: ack for '%c:'\n", line[0]);
        return;
    }

    if (line[0] == '#') {
        char rawbuf[512];
        snprintf(rawbuf, sizeof(rawbuf), "%s", line);
        snprintf(raw_lines[raw_lines_next % 16], 512, "%s", rawbuf);
        raw_lines_next++;
        /* DAPNET-Core-Format (siehe Referenz-Gateway):
         *   "#<2 hex id><1 Zeichen>:<typ>:<x>:<ric hex>:<func>:<text>"
         * Die ID wird hex bis zum ersten Nicht-Hex gelesen, die Felder
         * beginnen bei Byte 4. */
        char *save = NULL;
        unsigned int msg_id = (unsigned int)strtoul(line + 1, NULL, 16);
        char *type = (strlen(line) > 4) ? strtok_r(line + 4, ":\r\n", &save) : NULL;
        char *x = strtok_r(NULL, ":\r\n", &save);
        char *ric = strtok_r(NULL, ":\r\n", &save);
        char *func = strtok_r(NULL, ":\r\n", &save);
        char *text = strtok_r(NULL, "\r\n", &save);
        snprintf(recent_raw, sizeof(recent_raw), "%s", rawbuf);
        if (type && ric && func && text) {
            unsigned int r = (unsigned int)strtoul(ric, NULL, 16);
            unsigned int f = (unsigned int)strtoul(func, NULL, 10);
            forward_message(r, f, text);
            (void)x;
        }
        if (!relay_mode) {
            char ack[32];
            snprintf(ack, sizeof(ack), "#%02X +\r\n",
                     (msg_id + 1U) % 256U);
            send_all(dapnet_socket, ack, strlen(ack));
        }
        return;
    }

    if (line[0] == '7') {
        dlog("dapnetconnector: login failed: %s\n", line);
        return;
    }
    if (line[0] == '-' ) {
        dlog("dapnetconnector: server error: %s\n", line);
        return;
    }
    if (line[0] == '+')
        return;

    if (verbose)
        dlog("dapnetconnector: unknown line: %s\n", line);
    /* Referenz-Gateway antwortet auf unbekannte Zeilen mit einer Fehlerquittung */
    if (dapnet_socket >= 0)
        send_all(dapnet_socket, "-\r\n", 3);
}

static void set_keepalive(int fd)
{
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    int idle = 30, intvl = 10, cnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int dapnet_connect(int send_login)
{
    if (dapnet_socket >= 0) { close(dapnet_socket); dapnet_socket = -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&dapnet_address,
                sizeof(dapnet_address)) != 0) {
        if (verbose)
            dlog("dapnetconnector: DAPNET connect: %s\n",
                    strerror(errno));
        close(fd);
        return -1;
    }
    if (send_login) {
        char login[256];
        char lower[16];
        snprintf(lower, sizeof(lower), "%s", callsign);
        for (char *p = lower; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        int n = snprintf(login, sizeof(login),
                         "[DAPNETGateway v20250408_PS4 %s %s]\r\n",
                         lower, authkey);
        if (send_all(fd, login, (size_t)n) != 0) {
            close(fd);
            return -1;
        }
    }
    set_keepalive(fd);
    last_core_rx = time(NULL);
    dapnet_socket = fd;
    dlog("dapnetconnector: connected to %s:%u as %s\n",
            dapnet_host, dapnet_port, callsign);
    return 0;
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --dapnet <host:port>   DAPNET core (default "
                                  "dapnet.db0sda.ampr.org:43434)\n"
        "  --callsign <call>      DAPNET callsign\n"
        "  --authkey <key>        DAPNET auth key\n"
        "  --router <host:port>   datarouter data interface "
                                  "(default 127.0.0.1:4500)\n"
        "  --udp / --tcp          transport to the router (default tcp)\n"
        "  --port <port>          relay mode: accept a DAPNETGateway\n"
        "                           and hold the single core session\n"
        "  --no-broadcast         Typ 9 an die RIC adressieren statt an alle\n"
        "                         Standorte (nur fuer Sonderfaelle)\n"
        "  --verbose              log traffic\n"
        "  --help\n", name);
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    if (resolve("127.0.0.1", 4710, &router_address) != 0) {
        dlog("dapnetconnector: bad default router address\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]); return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--broadcast")) {
            broadcast = 1;
        } else if (!strcmp(argv[i], "--no-broadcast")) {
            broadcast = 0;   /* Sonderfall: RIC als Ziel-ID */
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--tcp")) {
            router_use_tcp = 1;
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            listen_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--api") && i + 1 < argc) {
            api_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--callsign") && i + 1 < argc) {
            snprintf(callsign, sizeof(callsign), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--authkey") && i + 1 < argc) {
            snprintf(authkey, sizeof(authkey), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--dapnet") && i + 1 < argc) {
            char spec[160];
            snprintf(spec, sizeof(spec), "%s", argv[++i]);
            char *colon = strrchr(spec, ':');
            if (colon) { *colon = 0; dapnet_port = (uint16_t)atoi(colon + 1); }
            snprintf(dapnet_host, sizeof(dapnet_host), "%s", spec);
        } else if ((!strcmp(argv[i], "--router") || !strcmp(argv[i], "-router"))
                   && i + 1 < argc) {
            char spec[160];
            snprintf(spec, sizeof(spec), "%s", argv[++i]);
            char *colon = strrchr(spec, ':');
            uint16_t port = 4710;
            if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
            if (resolve(spec, port, &router_address) != 0) {
                dlog("dapnetconnector: bad router address\n");
                return 1;
            }
        } else {
            dlog("dapnetconnector: unknown option %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (!authkey[0]) {
        dlog("dapnetconnector: --authkey is required\n");
        return 1;
    }
    if (resolve(dapnet_host, dapnet_port, &dapnet_address) != 0) {
        dlog("dapnetconnector: cannot resolve %s\n", dapnet_host);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    next_packet_id = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() << 8) ^ 1u;
    router_connect();

    if (listen_port) {
        relay_mode = 1;
        listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) {
            dlog("dapnetconnector: socket: %s\n", strerror(errno));
            return 1;
        }
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in local;
        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(listen_port);
        if (bind(listen_fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
            listen(listen_fd, 4) != 0) {
            dlog("dapnetconnector: listen %u: %s\n", listen_port,
                    strerror(errno));
            return 1;
        }
        dlog("dapnetconnector: relaying for gateways on tcp %u\n",
                listen_port);
    }
    started_at = time(NULL);
    if (api_port && webapi_start("dapnetconnector", api_port, api_handler) != 0)
        dlog("dapnetconnector: cannot bind api port %u\n", api_port);

    /* the relay owns the single core session; gateways only get a simulated
     * login answer and never reach the core themselves */
    dapnet_connect(1);
    last_heartbeat = 0;

    while (keep_running) {
        struct pollfd fds[4];
        int n = 0;
        int idx_core = -1, idx_client = -1, idx_listen = -1;
        int idx_router = -1;

        if (dapnet_socket >= 0) {
            idx_core = n;
            fds[n].fd = dapnet_socket;
            fds[n].events = POLLIN; fds[n].revents = 0; n++;
        }
        if (client_fd >= 0) {
            idx_client = n;
            fds[n].fd = client_fd;
            fds[n].events = POLLIN; fds[n].revents = 0; n++;
        }
        if (listen_fd >= 0 && client_fd < 0) {
            idx_listen = n;
            fds[n].fd = listen_fd;
            fds[n].events = POLLIN; fds[n].revents = 0; n++;
        }

        /* Den Router-Eingang IMMER mitlesen. Ohne das faellt der Router
         * in einen Endpunkt hinein, der nicht liest: seine Schreibpuffer
         * laufen voll und der ganze Router steht (13.12.2026, 04:00). */
        if (router_socket >= 0) {
            idx_router = n;
            fds[n].fd = router_socket;
            fds[n].events = POLLIN; fds[n].revents = 0; n++;
        }

        int ready = poll(fds, (nfds_t)n, 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (idx_listen >= 0 && (fds[idx_listen].revents & POLLIN)) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int fd = accept(listen_fd, (struct sockaddr *)&from, &fl);
            if (fd >= 0) {
                if (client_fd >= 0)
                    close(client_fd);
                client_fd = fd;
                client_used = 0;
                set_keepalive(client_fd);
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                dlog("dapnetconnector: gateway connected from %s:%u\n",
                        ip, ntohs(from.sin_port));
            }
        }

        if (idx_core >= 0 && (fds[idx_core].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            char buf[256];
            ssize_t r = recv(dapnet_socket, buf, sizeof(buf), 0);
            if (r > 0) last_core_rx = time(NULL);
            if (r <= 0) {
                dlog("dapnetconnector: core connection closed\n");
                close(dapnet_socket);
                dapnet_socket = -1;
            } else {
                for (ssize_t i = 0; i < r; i++) {
                    if (tap_used < sizeof(tap_line) - 1)
                        tap_line[tap_used++] = buf[i];
                    if (buf[i] != '\n')
                        continue;
                    tap_line[tap_used] = 0;
                    if (tap_line[0] == '2' || tap_line[0] == '3' ||
                        tap_line[0] == '4') {
                        /* answered here, the gateway must not see it */
                        handle_line(tap_line);
                    } else if (client_fd >= 0) {
                        send_all(client_fd, tap_line, tap_used);
                    }
                    if (tap_line[0] == '#')
                        handle_line(tap_line);
                    tap_used = 0;
                }
            }
        }

        if (idx_client >= 0 && (fds[idx_client].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            char buf[256];
            ssize_t r = recv(client_fd, buf, sizeof(buf), 0);
            if (r <= 0) {
                dlog("dapnetconnector: gateway disconnected\n");
                close(client_fd);
                client_fd = -1;
            } else {
                for (ssize_t i = 0; i < r; i++) {
                    if (client_used < sizeof(client_line) - 1)
                        client_line[client_used++] = buf[i];
                    if (buf[i] == '\n') {
                        client_line[client_used] = 0;
                        if (client_line[0] == '[') {
                            /* we hold the core session; let the gateway think
                             * it logged in so it starts working */
                            char ts[40];
                            snprintf(ts, sizeof(ts), "2%lu\r\n",
                                     (unsigned long)time(NULL));
                            send_all(client_fd, ts, strlen(ts));
                        } else if (client_line[0] == '2' ||
                                   client_line[0] == '+') {
                            /* answers to our synthetic time sync */
                        } else if (dapnet_socket >= 0) {
                            send_all(dapnet_socket, client_line, client_used);
                        }
                        client_used = 0;
                    }
                }
            }
        }

        if (idx_router >= 0 && (fds[idx_router].revents &
                                (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            if (fds[idx_router].revents & POLLIN)
                handle_router_input();
            if (fds[idx_router].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                close(router_socket);
                router_socket = -1;
            }
        }

        time_t now = time(NULL);
        if (dapnet_socket < 0 &&
            now - last_connect_attempt >= RECONNECT_SECONDS) {
            last_connect_attempt = now;
            dapnet_connect(1);
        }
        if (router_socket < 0 &&
            now - last_connect_attempt >= RECONNECT_SECONDS)
            router_connect();
        if (now - last_heartbeat >= 10) { send_heartbeat(); last_heartbeat = now; }
    }

    if (dapnet_socket >= 0) close(dapnet_socket);
    if (router_socket >= 0) close(router_socket);
    dlog("dapnetconnector: stopped\n");
    return 0;
}
