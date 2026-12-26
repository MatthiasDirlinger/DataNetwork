/*
 * aprsserver.c - APRS-IS line bridge over the datarouter
 *
 * APRS on the IP side is plain text over TCP (APRS-IS), not AX.25: the
 * server sends one "SRC>DST,PATH:payload" line per packet.  This program
 * takes those lines, ships them to every other site as DRTR type 10 and
 * hands the lines coming back to the local clients (and optionally to the
 * upstream server).
 *
 * Because an APRS line carries no routable destination, the packets are
 * sent with destination id 0: the router floods them to all peers and all
 * local endpoints, which is exactly how APRS works.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_APRS         10
#define APRS_MAX             512
#define MAX_CLIENTS          64
#define RECONNECT_SECONDS    10
#define DUPE_SLOTS           128
#define DUPE_WINDOW_MS       5000

#define MAX_RANGE 8
#define MAX_TYPES 8

struct aprs_filter {
    int nrange;
    struct { double lat, lon, km; } range[MAX_RANGE];
    int ntype;
    char type[MAX_TYPES];
};

static struct aprs_filter router_filter;
static int router_filter_active;

/* default position, used by filters that only give a radius */
static double my_lat, my_lon;
static int have_my_pos;

static void filter_parse(const char *text, struct aprs_filter *f);
static int filter_empty(const struct aprs_filter *f);
static int filter_match(const struct aprs_filter *f, const char *line, size_t len);

struct client {
    int fd;
    char line[APRS_MAX];
    size_t used;
    struct aprs_filter filter;
    char filter_text[160];
    char address[64];                 /* ip:port of the client */
    char callsign[40];                /* from the APRS-IS login line */
    char software[48];                /* "vers ..." aus der Loginzeile */
    time_t connected_at;
    uint64_t lines_in;
    uint64_t lines_out;
    char last_line[100];
};

struct dupe {
    uint32_t hash;
    uint64_t when_ms;
    int used;
};

static struct client clients[MAX_CLIENTS];
static struct dupe dupes[DUPE_SLOTS];
static int router_socket = -1;
static int router_use_tcp;
static struct sockaddr_in router_address;
static int listen_fd = -1;
static uint16_t listen_port = 14580;   /* APRS-IS Standardport */
static char server_call[16] = "";      /* Name in den Statusseiten */
static void track_line(const char *line, size_t len, int from_net);

static uint16_t api_port = 8010;    /* 8000 + DRTR type 10 (APRS) */
static time_t   started_at;
static int upstream_fd = -1;
static struct sockaddr_in upstream_address;
static char upstream_host[160];
static int upstream_configured;
static char login_line[160];
static char filter_line[160];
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
static time_t last_heartbeat, last_connect_attempt, last_upstream_attempt;
static char up_line[APRS_MAX];
static size_t up_used;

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

/* Senden an lokale Clients ohne zu blockieren: liest ein Client nicht
 * (oder ist weg), wird nur er verworfen - der Server laeuft weiter. */
static int send_all_client(int fd, const void *data, size_t len)
{
    const uint8_t *b = data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, b + off, len - off,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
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

static int dupe_seen(const char *line, size_t len)
{
    uint32_t hash = crc32_dr((const uint8_t *)line, len);
    uint64_t now = now_ms();
    int free_slot = 0;
    for (int i = 0; i < DUPE_SLOTS; i++) {
        if (!dupes[i].used) { free_slot = i; continue; }
        if (now - dupes[i].when_ms > DUPE_WINDOW_MS) {
            dupes[i].used = 0;
            free_slot = i;
            continue;
        }
        if (dupes[i].hash == hash)
            return 1;
    }
    dupes[free_slot].hash = hash;
    dupes[free_slot].when_ms = now;
    dupes[free_slot].used = 1;
    return 0;
}

static void router_connect(void)
{
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) return;
    if (router_use_tcp &&
        connect(fd, (struct sockaddr *)&router_address, sizeof(router_address)) != 0) {
        close(fd);
        return;
    }
    router_socket = fd;
    if (verbose)
        fprintf(stderr, "aprsserver: datarouter connected (%s)\n",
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
    char info[64];
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;
    int month = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(d, months + i * 3, 3)) { month = i + 1; break; }
    int len = snprintf(info, sizeof(info), "aprsserver 1.0 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
                       atoi(d + 7), month, atoi(d + 4), __TIME__);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|10"); }
    len = (int)strlen(info);
    uint8_t pkt[DR_HEADER_LEN + 128];   /* Label + Nullbyte + 4 Byte Maske */
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41505253u);      /* "APRS" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    send_router_raw(pkt, DR_HEADER_LEN + (size_t)len);
}

static void to_router(const char *line, size_t len)
{
    if (router_socket < 0 || len == 0 || len > APRS_MAX) return;
    uint8_t pkt[DR_HEADER_LEN + APRS_MAX];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_APRS;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x41505253u);
    write_be64(pkt + 40, 0);                /* broadcast: flood to all sites */
    memcpy(pkt + DR_HEADER_LEN, line, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) == 0 && verbose)
        fprintf(stderr, "aprsserver: %.60s -> router\n", line);
}

static void to_local_clients_except(const char *line, size_t len, int skip_fd)
{
    char out[APRS_MAX + 2];
    if (len > APRS_MAX) len = APRS_MAX;
    memcpy(out, line, len);
    out[len++] = '\r';
    out[len++] = '\n';
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0 || clients[i].fd == skip_fd) continue;
        if (!filter_match(&clients[i].filter, line, len)) continue;
        if (send_all_client(clients[i].fd, out, len) == 0)
            clients[i].lines_out++;
        else {
            close(clients[i].fd);
            clients[i].fd = -1;
        }
    }
}

static void to_local_clients(const char *line, size_t len)
{
    to_local_clients_except(line, len, -1);
}


static void handle_router_input(void)
{
    uint8_t buf[DR_HEADER_LEN + APRS_MAX];
    ssize_t last = 1;
    for (;;) {
        ssize_t r;
        if (router_use_tcp)
            r = recv(router_socket, buf, sizeof(buf), MSG_DONTWAIT);
        else
            r = recvfrom(router_socket, buf, sizeof(buf), MSG_DONTWAIT, NULL, NULL);
        last = r;
        if (r <= 0) break;
        size_t len = (size_t)r;
        if (len < DR_HEADER_LEN) continue;
        if (memcmp(buf, "DRTR", 4) != 0) continue;
        if (buf[4] != DR_PROTOCOL_VERSION || buf[5] != DR_TYPE_APRS) continue;
        uint32_t plen = read_be32(buf + 48);
        if (plen == 0 || plen > APRS_MAX || DR_HEADER_LEN + plen != len) continue;
        if (read_be32(buf + 52) != crc32_dr(buf, 52)) continue;
        const char *line = (const char *)(buf + DR_HEADER_LEN);
        if (dupe_seen(line, plen)) continue;
        /* Was ueber den Router kommt, ist an diesem Standort nicht gehoert -
         * es wird nur weitergegeben.  In die Gehoertenliste kommt nur, was
         * hier lokal eintrifft (Funkstelle oder Einspeiser). */
        to_local_clients(line, plen);
        if (upstream_fd >= 0) {
            char out[APRS_MAX + 2];
            memcpy(out, line, plen);
            out[plen] = '\r'; out[plen + 1] = '\n';
            send_all(upstream_fd, out, plen + 2);
        }
        if (verbose)
            fprintf(stderr, "aprsserver: router -> local, %.60s\n", line);
    }

    /* TCP: only a real EOF (0) means the router closed the link.  EAGAIN just
     * means "nothing more to read" and must not tear the connection down. */
    if (router_use_tcp && last == 0) {
        close(router_socket);
        router_socket = -1;
    }
}

/* APRS-IS data lines always look like "SRC>DST,PATH:payload".
 * Login ("user ...") and "filter ..." lines must never reach the router. */
static int is_aprs_line(const char *line, size_t len)
{
    if (len < 4 || line[0] == '#') return 0;
    for (size_t i = 0; i < len && line[i] != ' '; i++)
        if (line[i] == '>') return 1;
    return 0;
}


/* ------------------------------------------------------------------ */
/* APRS-IS filters                                                     */
/* ------------------------------------------------------------------ */

static char packet_type(const char *line, size_t len)
{
    const char *colon = memchr(line, ':', len);
    if (!colon || colon + 1 >= line + len) return 0;
    return colon[1];
}

/* Mic-E: latitude lives in the destination call, longitude in the first
 * three payload bytes (both offset by 28).  Reference: APRS spec ch.10. */
static int decode_mice(const char *dst, size_t dlen, const char *body,
                       size_t blen, double *lat, double *lon)
{
    if (dlen < 6 || blen < 3) return 0;
    char d[7];
    for (int i = 0; i < 6; i++) {
        char c = dst[i];
        if (c == 'K' || c == 'L' || c == 'Z') d[i] = ' ';
        else if (c > 'L') d[i] = (char)(c - 32);      /* P..Y -> 0..9 */
        else if (c > '9') d[i] = (char)(c - 17);      /* A..J -> 0..9 */
        else if (c >= '0' && c <= '9') d[i] = c;
        else return 0;
    }
    d[6] = 0;
    int amb = 0;
    for (int i = 5; i >= 0 && d[i] == ' '; i--) amb++;
    if (amb >= 6) return 0;
    if (amb >= 4) d[2] = '3';
    else if (amb > 0) d[6 - amb] = '5';
    for (int i = 0; i < 6; i++) if (d[i] == ' ') d[i] = '0';

    double la = (d[0]-'0')*10 + (d[1]-'0');
    double lmin = (d[2]-'0')*10 + (d[3]-'0') +
                  ((d[4]-'0')*10 + (d[5]-'0')) / 100.0;
    la += lmin / 60.0;
    if (dst[3] <= 'L') la = -la;                     /* south */

    int ldeg = (unsigned char)body[0] - 28;
    if (dst[4] >= 0x50) ldeg += 100;
    if (ldeg >= 180 && ldeg <= 189) ldeg -= 80;
    else if (ldeg >= 190 && ldeg <= 199) ldeg -= 190;
    double lminutes = (unsigned char)body[1] - 28;
    if (lminutes >= 60) lminutes -= 60;
    lminutes += ((unsigned char)body[2] - 28) / 100.0;
    double lo = ldeg + lminutes / 60.0;
    if (dst[5] >= 0x50) lo = -lo;                    /* west */

    *lat = la;
    *lon = lo;
    return 1;
}

static int decode_pos(const char *line, size_t len, double *lat, double *lon)
{
    const char *colon = memchr(line, ':', len);
    if (!colon) return 0;
    const char *p = colon + 1;
    size_t left = (size_t)(line + len - p);
    if (left < 9) return 0;
    char t = p[0];
    if (t == '`' || t == '\'') {
        /* Mic-E: destination call from the header, rest after the DTI */
        const char *gt = memchr(line, '>', len);
        if (!gt || gt > colon) return 0;
        const char *comma = memchr(gt, ',', (size_t)(colon - gt));
        const char *de = comma ? comma : colon;
        return decode_mice(gt + 1, (size_t)(de - gt - 1), p + 1,
                           left - 1, lat, lon);
    }
    /* Objekte: ";NAME..... *DDHHMMz" - Position beginnt bei Byte 18.
     * Ohne diesen Zweig hatten Objekte (z. B. die AIS-Schiffe) keine
     * Position und fielen durch jeden Bereichsfilter (r/lat/lon/km). */
    if (t == ';') {
        if (left < 18) return 0;
        size_t oi = 18;
        if (oi + 8 > left) return 0;
        if (!(p[oi] >= '0' && p[oi] <= '9')) return 0;
        if (oi + 19 > left) return 0;
        int olatd = (p[oi]-'0')*10 + (p[oi+1]-'0');
        int olatm = (p[oi+2]-'0')*10 + (p[oi+3]-'0');
        int olath = (p[oi+5]-'0')*10 + (p[oi+6]-'0');
        char olatn = p[oi+7];
        int olond = (p[oi+9]-'0')*100 + (p[oi+10]-'0')*10 + (p[oi+11]-'0');
        int olonm = (p[oi+12]-'0')*10 + (p[oi+13]-'0');
        int olonh = (p[oi+15]-'0')*10 + (p[oi+16]-'0');
        char olone = p[oi+17];
        if (olatn != 'N' && olatn != 'S') return 0;
        if (olone != 'E' && olone != 'W') return 0;
        double ola = olatd + olatm / 60.0 + olath / 6000.0;
        double olo = olond + olonm / 60.0 + olonh / 6000.0;
        if (olatn == 'S') ola = -ola;
        if (olone == 'W') olo = -olo;
        *lat = ola; *lon = olo;
        return 1;
    }
    if (t != '!' && t != '=' && t != '/' && t != '@') return 0;
    size_t i = 1;
    if (t == '/' || t == '@') i += 7;          /* timestamp */
    if (i + 8 > left) return 0;

    if (p[i] >= '0' && p[i] <= '9') {           /* uncompressed */
        if (i + 19 > left) return 0;
        int latd = (p[i]-'0')*10 + (p[i+1]-'0');
        int latm = (p[i+2]-'0')*10 + (p[i+3]-'0');
        int lath = (p[i+5]-'0')*10 + (p[i+6]-'0');
        char latn = p[i+7];
        int lond = (p[i+9]-'0')*100 + (p[i+10]-'0')*10 + (p[i+11]-'0');
        int lonm = (p[i+12]-'0')*10 + (p[i+13]-'0');
        int lonh = (p[i+15]-'0')*10 + (p[i+16]-'0');
        char lone = p[i+17];
        if ((latn != 'N' && latn != 'S') || (lone != 'E' && lone != 'W'))
            return 0;
        double la = latd + latm / 60.0 + lath / 6000.0;
        double lo = lond + lonm / 60.0 + lonh / 6000.0;
        if (latn == 'S') la = -la;
        if (lone == 'W') lo = -lo;
        *lat = la; *lon = lo;
        return 1;
    }

    /* compressed: table + 4 base91 lat + 4 base91 lon */
    if (i + 9 > left) return 0;
    long y = 0, x = 0;
    for (int k = 0; k < 4; k++) {
        int c = (unsigned char)p[i + 1 + k] - 33;
        if (c < 0 || c > 90) return 0;
        y = y * 91 + c;
        int c2 = (unsigned char)p[i + 5 + k] - 33;
        if (c2 < 0 || c2 > 90) return 0;
        x = x * 91 + c2;
    }
    *lat = 90.0 - (double)y / 380926.0;
    *lon = -180.0 + (double)x / 190463.0;
    return 1;
}

static double km_distance(double lat1, double lon1, double lat2, double lon2)
{
    const double r = 6371.0, d2r = 3.14159265358979 / 180.0;
    double dlat = (lat2 - lat1) * d2r;
    double dlon = (lon2 - lon1) * d2r;
    double a = sin(dlat/2)*sin(dlat/2) +
               cos(lat1*d2r)*cos(lat2*d2r)*sin(dlon/2)*sin(dlon/2);
    return 2 * r * asin(sqrt(a));
}

static void filter_parse(const char *text, struct aprs_filter *f)
{
    memset(f, 0, sizeof(*f));
    const char *p = text;
    while (*p && *p == ' ') p++;
    if (!strncmp(p, "filter ", 7)) p += 7;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", p);
    char *save = NULL;
    for (char *tok = strtok_r(buf, " \t\r\n", &save); tok;
         tok = strtok_r(NULL, " \t\r\n", &save)) {
        if (tok[0] == 'r' && tok[1] == '/') {
            double la, lo, km;
            if (sscanf(tok + 2, "%lf/%lf/%lf", &la, &lo, &km) == 3 &&
                f->nrange < MAX_RANGE) {
                f->range[f->nrange].lat = la;
                f->range[f->nrange].lon = lo;
                f->range[f->nrange].km = km;
                f->nrange++;
            } else if (have_my_pos &&
                       sscanf(tok + 2, "%lf", &km) == 1 &&
                       f->nrange < MAX_RANGE) {
                /* shorthand "r/50": radius around --position */
                f->range[f->nrange].lat = my_lat;
                f->range[f->nrange].lon = my_lon;
                f->range[f->nrange].km = km;
                f->nrange++;
            }
        } else if (tok[0] == 't' && tok[1] == '/' && f->ntype < MAX_TYPES) {
            f->type[f->ntype++] = tok[2];
        }
    }
}

static int filter_empty(const struct aprs_filter *f)
{
    return f->nrange == 0 && f->ntype == 0;
}

static int filter_match(const struct aprs_filter *f, const char *line, size_t len)
{
    if (filter_empty(f)) return 1;
    double lat = 0, lon = 0;
    int have_pos = decode_pos(line, len, &lat, &lon);
    char type = packet_type(line, len);

    if (f->ntype && type) {
        for (int i = 0; i < f->ntype; i++) {
            char want = f->type[i];
            if (want == 'p' &&
                (type == '!' || type == '=' || type == '/' || type == '@'))
                return 1;
            if (want == 'm' && type == ':') return 1;
            if (want == 'o' && type == ';') return 1;
            if (want == 'w' && (type == '_' || type == 'x')) return 1;
            if (want == 's' && type == '>') return 1;
        }
    }
    if (f->nrange && have_pos) {
        for (int i = 0; i < f->nrange; i++)
            if (km_distance(f->range[i].lat, f->range[i].lon, lat, lon) <=
                f->range[i].km)
                return 1;
    }
    return 0;
}

/* ---------- Mithoeren: gehoerte Stationen und Nachrichten ---------- */

#define HEARD_MAX   128
#define MSG_MAX     96
#define HEARD_TTL   (24 * 3600)

struct heard_entry {
    char call[12];
    char dest[16];
    char path[48];
    int  from_net;              /* 0 = ueber Funk/Client, 1 = ueber das Netz */
    time_t last;
    unsigned packets;
    unsigned junk;
    int has_pos;
    double lat, lon;
};

struct msg_entry {
    char from[12];
    char to[12];
    time_t when;
    char text[96];
    char ack[8];
};

static struct heard_entry heard[HEARD_MAX];
static struct msg_entry messages[MSG_MAX];
static int msg_next;

static void trim_spaces(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

/* Eine APRS-IS-Zeile "SRC>DST,PATH:payload" in die Tabellen uebernehmen. */
static void track_line(const char *line, size_t len, int from_net)
{
    if (len < 5 || len > APRS_MAX) return;
    const char *gt = memchr(line, '>', len);
    if (!gt) return;
    const char *colon = memchr(gt, ':', (size_t)(line + len - gt));
    if (!colon) return;

    char src[12];
    size_t slen = (size_t)(gt - line);
    if (slen == 0 || slen >= sizeof(src)) return;
    memcpy(src, line, slen); src[slen] = 0;
    trim_spaces(src);

    char dest[16];
    const char *comma = memchr(gt + 1, ',', (size_t)(colon - gt - 1));
    size_t dlen = comma ? (size_t)(comma - gt - 1) : (size_t)(colon - gt - 1);
    if (dlen >= sizeof(dest)) dlen = sizeof(dest) - 1;
    memcpy(dest, gt + 1, dlen); dest[dlen] = 0;
    trim_spaces(dest);

    char path[48] = "";
    if (comma) {
        size_t plen = (size_t)(colon - comma - 1);
        if (plen >= sizeof(path)) plen = sizeof(path) - 1;
        memcpy(path, comma + 1, plen); path[plen] = 0;
        trim_spaces(path);
    }

    time_t now = time(NULL);

    /* Station suchen oder anlegen (aeltesten Eintrag ersetzen, wenn voll). */
    struct heard_entry *h = NULL;
    struct heard_entry *oldest = &heard[0];
    for (int i = 0; i < HEARD_MAX; i++) {
        if (heard[i].call[0] && !strcmp(heard[i].call, src) &&
            heard[i].from_net == from_net) {
            h = &heard[i];
            break;
        }
        if (heard[i].last < oldest->last || !heard[i].call[0])
            oldest = &heard[i];
    }
    if (!h) {
        h = oldest;
        memset(h, 0, sizeof(*h));
        snprintf(h->call, sizeof(h->call), "%s", src);
        h->from_net = from_net;
    }
    h->last = now;
    h->packets++;
    snprintf(h->dest, sizeof(h->dest), "%s", dest);
    snprintf(h->path, sizeof(h->path), "%s", path);

    double lat, lon;
    if (decode_pos(line, len, &lat, &lon)) {
        h->has_pos = 1;
        h->lat = lat;
        h->lon = lon;
    }

    /* Nachricht?  ":ADDRESSEE:text" - Adressat sind immer 9 Zeichen. */
    const char *pay = colon + 1;
    size_t paylen = (size_t)(line + len - pay);
    if (paylen > 11 && pay[0] == ':') {
        char to[12];
        size_t tlen = paylen < 10 ? paylen - 1 : 9;
        memcpy(to, pay + 1, tlen); to[tlen] = 0;
        trim_spaces(to);

        struct msg_entry *m = NULL;
        for (int i = 0; i < MSG_MAX; i++)
            if (messages[i].from[0] && !strcmp(messages[i].from, src) &&
                !strcmp(messages[i].to, to) && messages[i].when == now) {
                m = &messages[i];
                break;
            }
        if (!m) {
            m = &messages[msg_next];
            msg_next = (msg_next + 1) % MSG_MAX;
            memset(m, 0, sizeof(*m));
            snprintf(m->from, sizeof(m->from), "%s", src);
            snprintf(m->to, sizeof(m->to), "%s", to);
            m->when = now;
            size_t tl = paylen - 11;
            if (tl >= sizeof(m->text)) tl = sizeof(m->text) - 1;
            memcpy(m->text, pay + 11, tl); m->text[tl] = 0;
            trim_spaces(m->text);
            /* Bestaetigung/Position am Ende: ...{AB}  oder  ":ACKID" */
            char *brace = strchr(m->text, '{');
            if (brace) *brace = 0;
            if (m->text[0] == ':') {
                /* Umweg ueber einen Puffer: Quelle und Ziel liegt im selben
                 * Feld, snprintf mit Ueberlappung ist undefiniert. */
                char ack[sizeof(m->ack)];
                snprintf(ack, sizeof(ack), "%s", m->text + 1);
                memcpy(m->ack, ack, sizeof(m->ack));
                m->ack[sizeof(m->ack) - 1] = 0;
                m->text[0] = 0;
            }
        }
    }
}

/* "37m 5s" wie in der Vorlage */
static void fmt_ago(char *out, size_t outlen, time_t when)
{
    long s = (long)(time(NULL) - when);
    if (s < 0) s = 0;
    if (s < 60) snprintf(out, outlen, "%lds", s);
    else if (s < 3600) snprintf(out, outlen, "%ldm %lds", s / 60, s % 60);
    else if (s < 86400) snprintf(out, outlen, "%ldh%02ldm %lds", s / 3600,
                                 (s % 3600) / 60, s % 60);
    else snprintf(out, outlen, "%ldd%02ldh", s / 86400, (s % 86400) / 3600);
}

static void page_head(webapi_buf *b, const char *title, const char *head)
{
    webapi_add(b, "<html><head><meta charset=\"utf-8\">");
    webapi_addf(b, "<title>%s</title>", title);
    webapi_add(b,
        "<style>"
        "body{font-family:Verdana,Geneva,sans-serif;font-size:10px;margin:0;"
        "background:#fff;color:#000}"
        "div.c{text-align:center}"
        "h3{text-shadow:0 -1px 1px #333;border-radius:5px;border:1px solid #999;"
        "color:#ddd;font-size:16px;padding:10px 0;margin:5px 0 10px;"
        "background:linear-gradient(top,#fff 0,#777 40%,#777 100%);"
        "background:-webkit-linear-gradient(top,#fff 0,#777 40%,#777 100%)}"
        "table{font-size:11px;border-collapse:separate;border-spacing:1px;"
        "background:#000;margin:0 auto}"
        "th{text-align:left;padding:3px 6px;color:#000;background:linear-gradient"
        "(top,#fff 0,#d5c0b5 40%,#d5c0b5 100%)}"
        "td{padding:3px 6px;background:#c0e0c0;text-align:right}"
        "td.l{text-align:left}th.t{text-align:center;background:#a9eeff}"
        "a{color:#009;text-decoration:none}"
        ".nav a{border:1px solid #999;border-radius:4px;padding:2px 8px;"
        "background:linear-gradient(top,#fff,#ddd);color:#009;margin:0 2px}"
        "</style></head><body>");
    webapi_addf(b, "<div class=\"c\"><h3>%s</h3></div>", head);
    webapi_add(b, "<div class=\"c nav\">"
                  "<a href=\"/\">CONNECTS</a> <a href=\"/mh\">HEARD</a> "
                  "<a href=\"/msg\">MSGRELAY</a></div>");
}

static void page_connects(webapi_buf *b)
{
    char head[160];
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) n++;
    snprintf(head, sizeof(head), "Server %s  Port %u [aprsserver] Clients %d",
             server_call[0] ? server_call : "APRS", (unsigned)listen_port, n);
    page_head(b, "CONNECTS", head);
    webapi_add(b, "<table><tr><th class=t colspan=9>Server Connections</th></tr>"
                  "<tr><th>Dir</th><th>IPnum</th><th>Port</th><th>Call</th>"
                  "<th>Filter</th><th>RxFr</th><th>TxFr</th><th>bit/s</th>"
                  "<th>Up</th></tr>");
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->fd < 0) continue;
        char ip[96] = "", port[8] = "";
        char addr[96];
        snprintf(addr, sizeof(addr), "%s", c->address);
        char *cp = strrchr(addr, ':');
        if (cp) { *cp = 0; snprintf(port, sizeof(port), "%s", cp + 1); }
        snprintf(ip, sizeof(ip), "%s", addr);
        char up[32];
        fmt_ago(up, sizeof(up), c->connected_at);
        webapi_addf(b, "<tr><td>in</td><td class=l>%s</td><td>%s</td>"
                       "<td class=l>%s</td><td class=l>%s</td><td>%llu</td>"
                       "<td>%llu</td><td>0</td><td>%s</td></tr>",
                    ip, port, c->callsign[0] ? c->callsign : "?",
                    c->filter_text, (unsigned long long)c->lines_in,
                    (unsigned long long)c->lines_out, up);
    }
    webapi_add(b, "</table></body></html>");
}

static void page_heard(webapi_buf *b)
{
    char head[160];
    snprintf(head, sizeof(head), "%s %.4f/%.4f [aprsserver] Heard",
             server_call[0] ? server_call : "APRS", my_lat, my_lon);
    page_head(b, "HEARD", head);

    int rf = 0, net = 0;
    for (int i = 0; i < HEARD_MAX; i++) {
        if (!heard[i].call[0] || !heard[i].last) continue;
        if (time(NULL) - heard[i].last > HEARD_TTL) continue;
        if (heard[i].from_net) net++; else rf++;
    }
    char title[64];
    snprintf(title, sizeof(title), "%d Heard Stations Since Last 24h", rf);
    webapi_addf(b, "<table><tr><th class=t colspan=9>%s</th></tr>", title);
    webapi_add(b, "<tr><th>Call</th><th>Ago</th><th>Pack</th><th>Junk</th>"
                  "<th>QRB km</th><th>Az</th><th>Data</th><th>Path</th></tr>");
    for (int i = 0; i < HEARD_MAX; i++) {
        struct heard_entry *h = &heard[i];
        if (!h->call[0] || !h->last || h->from_net) continue;
        if (time(NULL) - h->last > HEARD_TTL) continue;
        char ago[24];
        fmt_ago(ago, sizeof(ago), h->last);
        char qrb[16] = "", az[8] = "";
        if (h->has_pos) {
            double d = km_distance(my_lat, my_lon, h->lat, h->lon);
            snprintf(qrb, sizeof(qrb), "%.1f", d);
            double dy = h->lat - my_lat;
            double dx = (h->lon - my_lon) * 0.66;
            double a = atan2(dx, dy) * 180.0 / 3.14159265358979;
            if (a < 0) a += 360;
            if (d < 0.1) a = 0;
            snprintf(az, sizeof(az), "%.0f°", a);
        }
        webapi_addf(b, "<tr><td class=l>%s</td><td>%s</td><td>%u</td><td>%u</td>"
                       "<td>%s</td><td>%s</td><td class=l>%s</td>"
                       "<td class=l>%s</td></tr>",
                    h->call, ago, h->packets, h->junk, qrb, az, h->dest, h->path);
    }
    webapi_add(b, "</table>");

    if (net) {
        snprintf(title, sizeof(title), "%d Via TCP Connected Stations", net);
        webapi_addf(b, "<table><tr><th class=t colspan=9>%s</th></tr>", title);
        webapi_add(b, "<tr><th>Call</th><th>Ago</th><th>Pack</th><th>QRB km</th>"
                      "<th>Data</th><th>Path</th></tr>");
        for (int i = 0; i < HEARD_MAX; i++) {
            struct heard_entry *h = &heard[i];
            if (!h->call[0] || !h->last || !h->from_net) continue;
            if (time(NULL) - h->last > HEARD_TTL) continue;
            char ago[24];
            fmt_ago(ago, sizeof(ago), h->last);
            char qrb[16] = "";
            if (h->has_pos)
                snprintf(qrb, sizeof(qrb), "%.1f",
                         km_distance(my_lat, my_lon, h->lat, h->lon));
            webapi_addf(b, "<tr><td class=l>%s</td><td>%s</td><td>%u</td>"
                           "<td>%s</td><td class=l>%s</td><td class=l>%s</td></tr>",
                        h->call, ago, h->packets, qrb, h->dest, h->path);
        }
        webapi_add(b, "</table>");
    }
    webapi_add(b, "</body></html>");
}

static void page_messages(webapi_buf *b)
{
    char head[160];
    snprintf(head, sizeof(head), "MsgCall %s [aprsserver] Nachrichtenrelay",
             server_call[0] ? server_call : "APRS");
    page_head(b, "MSGRELAY", head);
    webapi_add(b, "<table><tr><th class=t colspan=6>Heard Messages</th></tr>"
                  "<tr><th>From</th><th>To</th><th>Ago</th><th>Ack</th>"
                  "<th>Text</th></tr>");
    for (int k = 0; k < MSG_MAX; k++) {
        int i = (msg_next + k) % MSG_MAX;
        struct msg_entry *m = &messages[i];
        if (!m->when) continue;
        char ago[24];
        fmt_ago(ago, sizeof(ago), m->when);
        webapi_addf(b, "<tr><td class=l>%s</td><td class=l>%s</td><td>%s</td>"
                       "<td>%s</td><td class=l>%s</td></tr>",
                    m->from, m->to, ago, m->ack, m->text);
    }
    webapi_add(b, "</table></body></html>");
}

static void line_from_local(const char *line, size_t len, int origin_fd)
{
    if (len == 0 || !is_aprs_line(line, len)) return;
    track_line(line, len, 0);
    if (router_filter_active && !filter_match(&router_filter, line, len))
        return;
    if (dupe_seen(line, len)) return;
    to_router(line, len);
    /* Auch an die anderen lokalen Clients: in einem APRS-IS-Server hoert
     * jede Station mit.  Der Absender bekommt seine eigene Zeile nicht
     * zurueck, sonst schleifen Bridges ihre Pakete. */
    to_local_clients_except(line, len, origin_fd);
}

static void upstream_connect(void)
{
    if (!upstream_configured) return;
    if (upstream_fd >= 0) { close(upstream_fd); upstream_fd = -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    if (connect(fd, (struct sockaddr *)&upstream_address,
                sizeof(upstream_address)) != 0) {
        close(fd);
        return;
    }
    upstream_fd = fd;
    up_used = 0;
    if (login_line[0]) send_all(fd, login_line, strlen(login_line));
    if (filter_line[0]) send_all(fd, filter_line, strlen(filter_line));
    if (verbose) fprintf(stderr, "aprsserver: upstream connected\n");
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --router <host:port>     datarouter data interface (default 127.0.0.1:4500)\n"
        "  --udp / --tcp            transport to the router (default udp)\n"
        "  --port <port>            TCP port for local APRS-IS clients (default 14580)\n"
        "  (APRS-IS uplink moved to aprsconnector)\n"
        "  --filter <filter>        APRS-IS filter (e.g. r/48.2/16.3/300, or r/50\n"
        "                           around --position)\n"
        "  --position <lat>/<lon>   own position for relative filters\n"
        "  --test-mice <line>       decode a Mic-E packet and print its position\n"
        "  --verbose\n"
        "  --help\n", name);
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        page_connects(b);
        return 0;
    }
    if (!strcmp(path, "/mh")) {
        page_heard(b);
        return 0;
    }
    if (!strcmp(path, "/msg")) {
        page_messages(b);
        return 0;
    }
    if (!strcmp(path, "/api/heard")) {
        webapi_add(b, "[{\"heard\":[");
        int first = 1;
        for (int i = 0; i < HEARD_MAX; i++) {
            struct heard_entry *h = &heard[i];
            if (!h->call[0] || !h->last) continue;
            webapi_addf(b, "%s{\"call\":", first ? "" : ",");
            webapi_str(b, h->call);
            webapi_addf(b, ",\"net\":%d,\"ago\":%ld,\"packets\":%u,\"junk\":%u,",
                        h->from_net, (long)(time(NULL) - h->last),
                        h->packets, h->junk);
            webapi_addf(b, "\"lat\":%.5f,\"lon\":%.5f,\"has_pos\":%d,",
                        h->lat, h->lon, h->has_pos);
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
    if (!strcmp(path, "/api/messages")) {
        webapi_add(b, "[{\"messages\":[");
        int first = 1;
        for (int k = 0; k < MSG_MAX; k++) {
            struct msg_entry *m = &messages[(msg_next + k) % MSG_MAX];
            if (!m->when) continue;
            webapi_addf(b, "%s{\"from\":", first ? "" : ",");
            webapi_str(b, m->from);
            webapi_add(b, ",\"to\":");
            webapi_str(b, m->to);
            webapi_addf(b, ",\"ago\":%ld,\"ack\":", (long)(time(NULL) - m->when));
            webapi_str(b, m->ack);
            webapi_add(b, ",\"text\":");
            webapi_str(b, m->text);
            webapi_add(b, "}");
            first = 0;
        }
        webapi_add(b, "]}]");
        return 0;
    }
    if (!strcmp(path, "/api/status")) {
        int connected = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].fd >= 0)
                connected++;
        webapi_add(b, "{\"service\":\"aprsserver\",\"version\":\"1.0\"");
        webapi_addf(b, ",\"build\":\"%s %s\"", __DATE__, __TIME__);
        webapi_addf(b, ",\"uptime\":%lld", (long long)(time(NULL) - started_at));
        webapi_addf(b, ",\"listen_port\":%u", listen_port);
        webapi_addf(b, ",\"clients\":%d", connected);
        webapi_add(b, ",\"upstream\":");
        webapi_str(b, upstream_host[0] ? upstream_host : "");
        webapi_addf(b, ",\"router\":%s", router_socket >= 0 ? "true" : "false");
        webapi_add(b, "}");
        return 0;
    }
    if (!strcmp(path, "/api/clients")) {
        webapi_add(b, "[");
        int first = 1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0)
                continue;
            if (!first) webapi_add(b, ",");
            first = 0;
            webapi_add(b, "{\"id\":");
            webapi_addf(b, "%d", i);
            webapi_add(b, ",\"address\":");
            webapi_str(b, c->address);
            webapi_add(b, ",\"callsign\":");
            webapi_str(b, c->callsign);
            webapi_addf(b, ",\"connected_at\":%lld",
                        (long long)c->connected_at);
            webapi_addf(b, ",\"lines_in\":%llu,\"lines_out\":%llu",
                        (unsigned long long)c->lines_in,
                        (unsigned long long)c->lines_out);
            webapi_add(b, ",\"last_line\":");
            webapi_str(b, c->last_line);
            webapi_add(b, ",\"software\":");
            webapi_str(b, c->software);
            webapi_add(b, ",\"filter\":");
            webapi_str(b, c->filter_text);
            webapi_add(b, "}");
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
    const char *upstream_spec = NULL;
    const char *login = "N0CALL";
    const char *passcode = "-1";
    const char *filter = NULL;
    router_use_tcp = 1;          /* TCP ist der Default */

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--test-mice") && i + 1 < argc) {
            const char *l = argv[++i];
            double la = 0, lo = 0;
            if (!decode_pos(l, strlen(l), &la, &lo)) {
                printf("kein Mic-E/Positionspaket\n");
                return 2;
            }
            printf("%.4f %.4f\n", la, lo);
            return 0;
        }
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--udp")) router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp")) router_use_tcp = 1;
        else if (!strcmp(argv[i], "--router") && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--call") && i + 1 < argc)
            snprintf(server_call, sizeof(server_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc)
            listen_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--api") && i + 1 < argc) api_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--login") && i + 1 < argc) login = argv[++i];
        else if (!strcmp(argv[i], "--passcode") && i + 1 < argc) passcode = argv[++i];
        else if (!strcmp(argv[i], "--filter") && i + 1 < argc) filter = argv[++i];
        else if (!strcmp(argv[i], "--position") && i + 1 < argc) {
            const char *spec = argv[++i];
            if (sscanf(spec, "%lf/%lf", &my_lat, &my_lon) == 2 ||
                sscanf(spec, "%lf,%lf", &my_lat, &my_lon) == 2) {
                have_my_pos = 1;
            } else {
                fprintf(stderr, "aprsserver: bad --position %s (use lat/lon)\n", spec);
                return 1;
            }
        }
        else { fprintf(stderr, "aprsserver: unknown option %s\n", argv[i]); usage(argv[0]); return 1; }
    }

    char host[160]; uint16_t port = 4780;
    snprintf(host, sizeof(host), "%s", router_spec);
    char *colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
    if (resolve(host, port, &router_address) != 0) {
        fprintf(stderr, "aprsserver: bad router address %s\n", host);
        return 1;
    }

    if (upstream_spec) {
        char uhost[160]; uint16_t uport = 14580;
        snprintf(uhost, sizeof(uhost), "%s", upstream_spec);
        char *uc = strrchr(uhost, ':');
        if (uc) { *uc = 0; uport = (uint16_t)atoi(uc + 1); }
        if (resolve(uhost, uport, &upstream_address) != 0) {
            fprintf(stderr, "aprsserver: bad upstream address %s\n", uhost);
            return 1;
        }
        snprintf(upstream_host, sizeof(upstream_host), "%s", uhost);
        upstream_configured = 1;
        snprintf(login_line, sizeof(login_line),
                 "user %s pass %s vers aprsserver 1.0\r\n", login, passcode);
        if (filter) {
            snprintf(filter_line, sizeof(filter_line), "filter %s\r\n", filter);
            filter_parse(filter, &router_filter);
            router_filter_active = !filter_empty(&router_filter);
            if (!router_filter_active)
                fprintf(stderr, "aprsserver: filter '%s' not understood, sending all\n", filter);
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;

    started_at = time(NULL);
    if (api_port && webapi_start("aprsserver", api_port, api_handler) == 0)
        fprintf(stderr, "aprsserver: api on port %u\n", api_port);
    else if (api_port)
        fprintf(stderr, "aprsserver: cannot bind api port %u\n", api_port);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    next_packet_id = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() << 8) ^ 1u;

    if (listen_port) {
        listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) { perror("socket"); return 1; }
        int reuse = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(listen_port);
        if (bind(listen_fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
            listen(listen_fd, 8) != 0) {
            fprintf(stderr, "aprsserver: listen %u: %s\n", listen_port, strerror(errno));
            return 1;
        }
    }

    fprintf(stderr, "aprsserver: router %s:%u (%s)%s%s\n", host, port,
            router_use_tcp ? "tcp" : "udp",
            listen_port ? ", listening on tcp " : "",
            listen_port ? "" : "");
    if (listen_port) fprintf(stderr, "aprsserver: local APRS-IS clients on tcp %u\n", listen_port);
    if (upstream_configured)
        fprintf(stderr, "aprsserver: upstream %s (login %s)\n", upstream_host, login);
    if (have_my_pos)
        fprintf(stderr, "aprsserver: own position %.4f/%.4f\n", my_lat, my_lon);

    while (keep_running) {
        struct pollfd fds[1 + MAX_CLIENTS + 2];
        int map[1 + MAX_CLIENTS + 2];
        int n = 0;

        if (router_socket >= 0) {
            fds[n].fd = router_socket; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = -1; n++;
        }
        if (listen_fd >= 0) {
            fds[n].fd = listen_fd; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = -2; n++;
        }
        if (upstream_fd >= 0) {
            fds[n].fd = upstream_fd; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = -3; n++;
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) continue;
            fds[n].fd = clients[i].fd; fds[n].events = POLLIN; fds[n].revents = 0;
            map[n] = i; n++;
        }

        int ready = poll(fds, (nfds_t)n, 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int k = 0; k < n; k++) {
            if (!(fds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;

            if (map[k] == -1) {
                handle_router_input();
                continue;
            }

            if (map[k] == -2) {
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                int fd = accept(listen_fd, (struct sockaddr *)&from, &fl);
                if (fd >= 0) {
                    int slot = -1;
                    for (int i = 0; i < MAX_CLIENTS; i++)
                        if (clients[i].fd < 0) { slot = i; break; }
                    if (slot < 0) { close(fd); continue; }
                    clients[slot].fd = fd;
                    clients[slot].used = 0;
                    clients[slot].filter_text[0] = 0;
                    clients[slot].callsign[0] = 0;
                    clients[slot].last_line[0] = 0;
                    clients[slot].lines_in = 0;
                    clients[slot].lines_out = 0;
                    clients[slot].connected_at = time(NULL);
                    char ip[32];
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                    snprintf(clients[slot].address,
                             sizeof(clients[slot].address), "%s:%u", ip,
                             (unsigned)ntohs(from.sin_port));
                    if (verbose) fprintf(stderr, "aprsserver: local client connected\n");
                }
                continue;
            }

            if (map[k] == -3) {
                char buf[1024];
                ssize_t r = recv(upstream_fd, buf, sizeof(buf), 0);
                if (r <= 0) { close(upstream_fd); upstream_fd = -1; continue; }
                for (ssize_t b = 0; b < r; b++) {
                    if (buf[b] == '\n') {
                        up_line[up_used] = 0;
                        if (up_used && up_line[up_used - 1] == '\r') up_line[up_used - 1] = 0;
                        /* skip server banners and acks (start with '#') */
                        if (up_used > 5)
                            line_from_local(up_line, strlen(up_line), -1);
                        up_used = 0;
                    } else if (up_used < sizeof(up_line) - 1) {
                        up_line[up_used++] = buf[b];
                    }
                }
                continue;
            }

            int i = map[k];
            char buf[1024];
            ssize_t r = recv(clients[i].fd, buf, sizeof(buf), 0);
            if (r <= 0) {
                close(clients[i].fd);
                clients[i].fd = -1;
                if (verbose) fprintf(stderr, "aprsserver: local client gone\n");
                continue;
            }
            for (ssize_t b = 0; b < r; b++) {
                if (buf[b] == '\n') {
                    clients[i].line[clients[i].used] = 0;
                    if (clients[i].used && clients[i].line[clients[i].used - 1] == '\r')
                        clients[i].line[clients[i].used - 1] = 0;
                    if (!strncmp(clients[i].line, "filter ", 7)) {
                        size_t fl = strlen(clients[i].line);
                        if (fl >= sizeof(clients[i].filter_text))
                            fl = sizeof(clients[i].filter_text) - 1;
                        memcpy(clients[i].filter_text, clients[i].line, fl);
                        clients[i].filter_text[fl] = 0;
                        filter_parse(clients[i].line, &clients[i].filter);
                        fprintf(stderr, "aprsserver: client filter: %s (%d range, %d type)\n",
                                clients[i].filter_text, clients[i].filter.nrange,
                                clients[i].filter.ntype);
                    } else if (!strncmp(clients[i].line, "user ", 5)) {
                        /* answer the login like an APRS-IS server does, some
                         * clients wait for logresp before showing data */
                        char call[32];
                        snprintf(call, sizeof(call), "%s", clients[i].line + 5);
                        char *sp = strchr(call, ' ');
                        if (sp) *sp = 0;
                        char reply[160];
                        int rl = snprintf(reply, sizeof(reply),
                                          "# aprsserver 1.0\r\n"
                                          "# logresp %s verified, server APRSBRIDGE\r\n",
                                          call);
                        (void)send_all_client(clients[i].fd, reply, (size_t)rl);
                        snprintf(clients[i].callsign,
                                 sizeof(clients[i].callsign), "%s", call);
                        /* Many clients put the filter into the login line:
                         * "user CALL pass X vers Y filter r/48/16/100" */
                        /* Software aus "user CALL pass X vers NAME 1.0 ..." */
                        char *vers = strstr(clients[i].line, " vers ");
                        if (vers) {
                            vers += 6;
                            char *end = strstr(vers, " filter ");
                            size_t vlen = end ? (size_t)(end - vers) : strlen(vers);
                            while (vlen && (vers[vlen - 1] == ' ' || vers[vlen - 1] == '\r' ||
                                            vers[vlen - 1] == '\n'))
                                vlen--;
                            if (vlen >= sizeof(clients[i].software))
                                vlen = sizeof(clients[i].software) - 1;
                            memcpy(clients[i].software, vers, vlen);
                            clients[i].software[vlen] = 0;
                        }

                        char *flt = strstr(clients[i].line, " filter ");
                        if (flt) {
                            flt++;
                            snprintf(clients[i].filter_text,
                                     sizeof(clients[i].filter_text), "%s", flt);
                            filter_parse(flt, &clients[i].filter);
                            if (verbose)
                                fprintf(stderr, "aprsserver: filter from login: %s (%d range, %d type)\n",
                                        clients[i].filter_text,
                                        clients[i].filter.nrange,
                                        clients[i].filter.ntype);
                        }
                        if (verbose)
                            fprintf(stderr, "aprsserver: login from %s answered\n", call);
                    } else if (clients[i].used > 5) {
                        clients[i].lines_in++;
                        char last[sizeof(clients[i].last_line)];
                        snprintf(last, sizeof(last), "%.99s", clients[i].line);
                        memcpy(clients[i].last_line, last, sizeof(last));
                        line_from_local(clients[i].line, strlen(clients[i].line), clients[i].fd);
                    }
                    clients[i].used = 0;
                } else if (clients[i].used < sizeof(clients[i].line) - 1) {
                    clients[i].line[clients[i].used++] = buf[b];
                }
            }
        }

        time_t now = time(NULL);
        if (router_socket < 0 && now - last_connect_attempt >= RECONNECT_SECONDS) {
            last_connect_attempt = now;
            router_connect();
        }
        if (upstream_configured && upstream_fd < 0 &&
            now - last_upstream_attempt >= RECONNECT_SECONDS) {
            last_upstream_attempt = now;
            upstream_connect();
        }
        if (router_socket >= 0 && now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) close(clients[i].fd);
    if (listen_fd >= 0) close(listen_fd);
    if (upstream_fd >= 0) close(upstream_fd);
    if (router_socket >= 0) close(router_socket);
    fprintf(stderr, "aprsserver: stopped\n");
    return 0;
}
