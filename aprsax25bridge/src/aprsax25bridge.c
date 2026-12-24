/*
 * aprsax25bridge - nimmt AX.25-Rahmen auf UDP (Vorgabe 93) an und schickt
 * sie als APRS-Zeilen ueber den Router (DRTR Typ 10, Rundruf).
 *
 * Ein Datagramm = ein vollstaendiger AX.25-Rahmen, so wie ihn die Endpunkte
 * eines udphub auf Port 93 schicken.  Uebernommen werden UI-Rahmen mit
 * PID 0xF0 (kein Layer 3) - das ist APRS.  Aus
 *
 *   [ZIEL][QUELLE][Digi...] 0x03 0xF0 <Info>
 *
 * wird  QUELLE>ZIEL,Digi1*,Digi2:Info
 *
 *   aprsax25bridge --router 127.0.0.1:4500 [--port 93] [--bind 0.0.0.0]
 *                  [--api 8118] [--udp] [--verbose] [--no-dupe]
 *                  [--test "<hex>"]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_APRS         10

#define AX25_ADDR_LEN        7
#define AX25_MAX_ADDR        10          /* Ziel, Quelle, 8 Digis */
#define AX25_MIN_FRAME       17
#define AX25_MAX_FRAME       338

#define APRS_MAX             512
#define DUPE_ENTRIES         128
#define DUPE_SECONDS         5

static int verbose;
static int udp_socket = -1;
static uint16_t udp_port = 93;
static const char *bind_addr = "0.0.0.0";

static int router_socket = -1;
static int router_use_tcp = 1;
static struct sockaddr_in router_address;
static uint64_t packet_id = 1;
static uint16_t api_port = 8118;            /* 8118: freie Nummer der Familie */
static time_t started_at;

static struct {
    unsigned long long rx_frames, tx_aprs, drops_short, drops_ctrl,
                       drops_pid, drops_build, dupe, send_fail, heartbeat;
} stats;

struct dupe_entry { uint32_t crc; time_t when; };
static struct dupe_entry dupes[DUPE_ENTRIES];
static int dupe_next;
static int dupe_enabled = 1;

static uint32_t crc32_calc(const uint8_t *d, size_t n)
{
    static uint32_t table[256];
    static int init;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
            table[i] = c;
        }
        init = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void write_be64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);     /* Wanduhr: max_age prueft echte Zeit */
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* ---------- AX.25 ---------- */

/* Liest eine 7-Byte-Adresse.  Liefert 0, wenn ok, -1 bei Stoerung.
 * ende = 1, wenn das Rahmenende der Adressliste erreicht ist (Bit 0). */
static int read_addr(const uint8_t *p, char *out, size_t outlen,
                     int *h_bit, int *ende)
{
    char call[7];
    int n = 0;
    for (int i = 0; i < 6; i++) {
        unsigned char c = (unsigned char)(p[i] >> 1);
        if (c == ' ' || c == 0) continue;
        if (!isprint(c)) return -1;
        call[n++] = (char)toupper(c);
    }
    call[n] = 0;
    if (n == 0) return -1;
    int ssid = (p[6] >> 1) & 0x0F;
    *h_bit = (p[6] & 0x80) != 0;
    *ende = (p[6] & 0x01) != 0;
    if (ssid)
        snprintf(out, outlen, "%s-%d", call, ssid);
    else
        snprintf(out, outlen, "%s", call);
    return 0;
}

/* Was ueber Funk hereinkommt - das ist die eigentliche Gehoertenliste
 * dieses Standorts. */
#define AXH_MAX 128
struct ax_heard {
    char call[16];
    char dest[16];
    char path[48];
    time_t last;
    unsigned packets;
};
static struct ax_heard axheard[AXH_MAX];

/* Baut aus einem AX.25-Rahmen die APRS-Zeile.  0 = ok, sonst Ablehnungsgrund. */
static int frame_to_aprs(const uint8_t *f, size_t len, char *line, size_t linesz)
{
    if (len < AX25_MIN_FRAME) { stats.drops_short++; return -1; }
    if (len > AX25_MAX_FRAME) { stats.drops_short++; return -1; }

    char addr[AX25_MAX_ADDR][16];
    int hbits[AX25_MAX_ADDR];
    int count = 0;
    size_t off = 0;
    for (;;) {
        if (off + AX25_ADDR_LEN > len) { stats.drops_short++; return -1; }
        int hb = 0, ende = 0;
        if (read_addr(f + off, addr[count], sizeof(addr[count]), &hb, &ende) != 0) {
            stats.drops_build++;
            return -1;
        }
        hbits[count] = hb;
        count++;
        off += AX25_ADDR_LEN;
        if (ende) break;
        if (count >= AX25_MAX_ADDR) { stats.drops_build++; return -1; }
    }
    if (count < 2) { stats.drops_build++; return -1; }
    if (off + 2 > len) { stats.drops_short++; return -1; }

    uint8_t ctrl = f[off];
    uint8_t pid  = f[off + 1];
    if ((ctrl & ~0x10) != 0x03) { stats.drops_ctrl++; return -1; }   /* nur UI */
    if (pid != 0xF0) { stats.drops_pid++; return -1; }               /* nur APRS */

    const uint8_t *info = f + off + 2;
    size_t infolen = len - off - 2;
    while (infolen && (info[infolen - 1] == '\r' || info[infolen - 1] == '\n' ||
                       info[infolen - 1] == 0))
        infolen--;
    if (infolen < 1) { stats.drops_build++; return -1; }

    size_t pos = 0;
    int n = snprintf(line + pos, linesz - pos, "%s>%s", addr[1], addr[0]);
    if (n < 0) { stats.drops_build++; return -1; }
    pos += (size_t)n;
    for (int i = 2; i < count; i++) {
        n = snprintf(line + pos, linesz - pos, ",%s%s", addr[i],
                     hbits[i] ? "*" : "");
        if (n < 0 || pos + (size_t)n >= linesz) { stats.drops_build++; return -1; }
        pos += (size_t)n;
    }
    if (pos >= linesz - 2) { stats.drops_build++; return -1; }
    line[pos++] = ':';
    if (pos + infolen >= linesz) infolen = linesz - pos - 1;
    memcpy(line + pos, info, infolen);
    pos += infolen;
    line[pos] = 0;

    /* Fuer die Gehoertenliste merken: Quelle, Ziel, Pfad, Zeit, Anzahl. */
    {
        struct ax_heard *h = NULL, *oldest = &axheard[0];
        for (int i = 0; i < AXH_MAX; i++) {
            if (axheard[i].call[0] && !strcmp(axheard[i].call, addr[1])) {
                h = &axheard[i];
                break;
            }
            if (!axheard[i].call || axheard[i].last < oldest->last)
                oldest = &axheard[i];
        }
        if (!h) {
            h = oldest;
            memset(h, 0, sizeof(*h));
            snprintf(h->call, sizeof(h->call), "%s", addr[1]);
        }
        h->last = time(NULL);
        h->packets++;
        snprintf(h->dest, sizeof(h->dest), "%s", addr[0]);
        size_t pl = 0;
        h->path[0] = 0;
        for (int i = 2; i < count && pl + 20 < sizeof(h->path); i++)
            pl += (size_t)snprintf(h->path + pl, sizeof(h->path) - pl, "%s%s",
                                   i > 2 ? "," : "", addr[i]);
    }
    return 0;
}

/* ---------- Router ---------- */

static int send_all(int fd, const uint8_t *data, size_t len)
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
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static void router_connect(void)
{
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return;
    if (router_use_tcp) {
        if (connect(fd, (struct sockaddr *)&router_address,
                    sizeof(router_address)) != 0) {
            close(fd);
            return;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    router_socket = fd;
    if (verbose)
        fprintf(stderr, "aprsax25bridge: Router verbunden (%s)\n",
                router_use_tcp ? "tcp" : "udp");
}

static int send_router_raw(const uint8_t *pkt, size_t len)
{
    if (router_socket < 0) return -1;
    if (router_use_tcp) return send_all(router_socket, pkt, len);
    ssize_t n = sendto(router_socket, pkt, len, 0,
                       (struct sockaddr *)&router_address, sizeof(router_address));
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
    snprintf(info, sizeof(info), "aprsax25bridge 1.0 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
             atoi(d + 7), month, atoi(d + 4), __TIME__);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|10"); }

    uint8_t pkt[DR_HEADER_LEN + sizeof(info)];
    size_t len = strlen(info);
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41503235u);          /* "AP25" */
    write_be64(pkt + 40, 0);
    memcpy(pkt + DR_HEADER_LEN, info, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) == 0)
        stats.heartbeat++;
}

static int is_dupe(const char *line, size_t len)
{
    uint32_t crc = crc32_calc((const uint8_t *)line, len);
    time_t now = time(NULL);
    for (int i = 0; i < DUPE_ENTRIES; i++)
        if (dupes[i].crc == crc && dupes[i].when &&
            now - dupes[i].when <= DUPE_SECONDS)
            return 1;
    dupes[dupe_next].crc = crc;
    dupes[dupe_next].when = now;
    dupe_next = (dupe_next + 1) % DUPE_ENTRIES;
    return 0;
}

static void to_router(const char *line, size_t len)
{
    if (router_socket < 0 || len == 0 || len > APRS_MAX) {
        stats.send_fail++;
        return;
    }
    uint8_t pkt[DR_HEADER_LEN + APRS_MAX];
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_APRS;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41503235u);          /* "AP25" */
    write_be64(pkt + 40, 0);                    /* Rundruf: alle Standorte */
    memcpy(pkt + DR_HEADER_LEN, line, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) < 0) {
        stats.send_fail++;
        if (router_use_tcp) { close(router_socket); router_socket = -1; }
        return;
    }
    stats.tx_aprs++;
    if (verbose)
        fprintf(stderr, "aprsax25bridge: hoch %.90s\n", line);
}

/* ---------- Web-API ---------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/heard")) {
        time_t now = time(NULL);
        webapi_add(b, "[{\"heard\":[");
        int first = 1;
        for (int i = 0; i < AXH_MAX; i++) {
            struct ax_heard *h = &axheard[i];
            if (!h->call[0] || !h->last)
                continue;
            webapi_addf(b, "%s{\"call\":", first ? "" : ",");
            webapi_str(b, h->call);
            webapi_addf(b, ",\"ago\":%ld,\"packets\":%u,",
                        (long)(now - h->last), h->packets);
            webapi_add(b, "\"dest\":");
            webapi_str(b, h->dest);
            webapi_add(b, ",\"path\":");
            webapi_str(b, h->path);
            webapi_add(b, "}");
            first = 0;
        }
        webapi_add(b, "]}]");
        return 0;
    }
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"aprsax25bridge\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"udp_port\":%u,\"bind\":\"%s\",",
                    (unsigned)udp_port, bind_addr);
        webapi_addf(b, "\"router_socket\":%d,\"router_tcp\":%d,",
                    router_socket, router_use_tcp);
        webapi_addf(b, "\"rx_frames\":%llu,\"tx_aprs\":%llu,",
                    stats.rx_frames, stats.tx_aprs);
        webapi_addf(b, "\"drops_short\":%llu,\"drops_ctrl\":%llu,"
                    "\"drops_pid\":%llu,\"drops_build\":%llu,",
                    stats.drops_short, stats.drops_ctrl,
                    stats.drops_pid, stats.drops_build);
        webapi_addf(b, "\"dupes\":%llu,\"send_fail\":%llu,\"heartbeat\":%llu}",
                    stats.dupe, stats.send_fail, stats.heartbeat);
        return 0;
    }
    return -1;
}

/* ---------- Hauptschleife ---------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Aufruf: %s --router <host:port> [Optionen]\n"
        "\n"
        "  --router <host:port>  datarouter (Vorgabe 127.0.0.1:4500)\n"
        "  --port <n>            UDP-Port fuer AX.25 (Vorgabe 93)\n"
        "  --bind <adresse>      Adresse zum Lauschen (Vorgabe 0.0.0.0)\n"
        "  --udp                 Router ueber UDP statt TCP ansprechen\n"
        "  --api <port>          Web-API (Vorgabe 8118, 0 = aus)\n"
        "  --no-dupe             Dublettenfilter aus\n"
        "  --verbose             jeden Rahmhen mitschreiben\n"
        "  --test <hex>          Rahmen nur umwandeln und anzeigen\n",
        prog);
}

static void open_udp(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); exit(1); }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(udp_port);
    if (inet_pton(AF_INET, bind_addr, &a.sin_addr) != 1) {
        fprintf(stderr, "aprsax25bridge: ungueltige Bindeadresse\n");
        exit(1);
    }
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        fprintf(stderr, "aprsax25bridge: bind udp/%u: %s\n",
                (unsigned)udp_port, strerror(errno));
        exit(1);
    }
    udp_socket = fd;
}

int main(int argc, char **argv)
{
    const char *router_spec = "127.0.0.1:4500";
    const char *test_hex = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--no-dupe")) {
            dupe_enabled = 0;
        } else if (!strcmp(argv[i], "--router") && i + 1 < argc) {
            router_spec = argv[++i];
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            udp_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--bind") && i + 1 < argc) {
            bind_addr = argv[++i];
        } else if (!strcmp(argv[i], "--api") && i + 1 < argc) {
            api_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--test") && i + 1 < argc) {
            test_hex = argv[++i];
        } else {
            fprintf(stderr, "aprsax25bridge: unbekannte Option %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (test_hex) {
        uint8_t buf[AX25_MAX_FRAME * 2];
        size_t n = 0;
        for (const char *p = test_hex; p[0] && p[1] && n < sizeof(buf); p += 2) {
            unsigned v;
            if (sscanf(p, "%2x", &v) != 1) break;
            buf[n++] = (uint8_t)v;
        }
        char line[APRS_MAX];
        if (frame_to_aprs(buf, n, line, sizeof(line)) == 0)
            printf("%s\n", line);
        else
            fprintf(stderr, "aprsax25bridge: Rahmen nicht verwendbar\n");
        return 0;
    }

    if (resolve(router_spec, 4500, &router_address) != 0) {
        fprintf(stderr, "aprsax25bridge: Routeradresse '%s' ungueltig\n",
                router_spec);
        return 1;
    }
    started_at = time(NULL);
    signal(SIGPIPE, SIG_IGN);
    open_udp();
    router_connect();

    if (api_port && webapi_start("aprsax25bridge", api_port, api_handler) == 0 &&
        verbose)
        fprintf(stderr, "aprsax25bridge: Web-API auf Port %u\n",
                (unsigned)api_port);

    fprintf(stderr, "aprsax25bridge: UDP %u, Router %s (%s)\n",
            (unsigned)udp_port, router_spec, router_use_tcp ? "tcp" : "udp");

    time_t last_hb = 0, last_try = 0;
    uint8_t buf[2048];
    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(udp_socket, &rf);
        int maxfd = udp_socket;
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
        }
        if (router_socket >= 0 && now - last_hb >= 10) {
            last_hb = now;
            send_heartbeat();
        }
        if (rc <= 0) continue;

        if (router_socket >= 0 && router_use_tcp && FD_ISSET(router_socket, &rf)) {
            uint8_t tmp[1024];
            ssize_t n = recv(router_socket, tmp, sizeof(tmp), 0);
            if (n <= 0) {                 /* Router weg: neu verbinden */
                close(router_socket);
                router_socket = -1;
            }
        }
        if (!FD_ISSET(udp_socket, &rf)) continue;

        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n = recvfrom(udp_socket, buf, sizeof(buf), 0,
                             (struct sockaddr *)&from, &fromlen);
        if (n <= 0) continue;
        stats.rx_frames++;

        char line[APRS_MAX];
        if (frame_to_aprs(buf, (size_t)n, line, sizeof(line)) != 0)
            continue;
        size_t len = strlen(line);
        if (dupe_enabled && is_dupe(line, len)) { stats.dupe++; continue; }
        to_router(line, len);
    }
}
