/*
 * aprsconnector - APRS-IS uplink for the datarouter
 *
 * Connects to an upstream APRS-IS server (login + optional server side
 * filter), sends every received line into the router as DRTR type 10 and
 * writes lines coming back from the router to the uplink.
 *
 * The local APRS-IS server for clients is aprsserver; this program only
 * does the uplink, so server and connector can be run and restarted
 * independently (same split as dapnetserver/dapnetconnector).
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_APRS         10
#define APRS_MAX             512
#define DUPE_ENTRIES         128

static int keep_running = 1;
static int verbose;
static int router_socket = -1;
static int router_use_tcp = 1;
static struct sockaddr_in router_address;
static int upstream_fd = -1;
static struct sockaddr_in upstream_address;
static char upstream_login[32] = "N0CALL";
static char upstream_pass[16] = "-1";
static char upstream_filter[256];
static char out_filter_text[256];
static uint64_t next_packet_id = 1;
static char upstream_spec_text[160];
static char upstream_addr_text[64];

/* Last-Heard: zuletzt ueber den Connector gesehene APRS-Stationen.
 * from_upstream = 1: vom APRS-IS-Server in den Router,
 * from_upstream = 0: aus dem Router zum APRS-IS-Server. */
#define HEARD_MAX 64
struct heard_entry {
    char call[16];
    char dest[20];
    char path[64];
    int from_upstream;
    time_t last;
    unsigned packets;
};
static struct heard_entry heard[HEARD_MAX];

/* APRS-IS-Filter (gleiche Syntax/Teilmenge wie aprsserver: r/lat/lon/km, r/km,
 * t/p|m|o|w|s) - fuer den Ausgang (Router -> Upstream) lokal angewandt. */
#define MAX_RANGE 8
#define MAX_TYPES 8
struct aprs_filter {
    int nrange;
    struct { double lat, lon, km; } range[MAX_RANGE];
    int ntype;
    char type[MAX_TYPES];
};
static struct aprs_filter out_filter;
static int out_filter_active;
static int in_disabled, out_disabled;
static uint64_t total_filtered;
static double my_lat, my_lon;
static int have_my_pos;
static void filter_parse(const char *text, struct aprs_filter *f);
static int filter_empty(const struct aprs_filter *f);
static int filter_match(const struct aprs_filter *f, const char *line, size_t len);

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
static uint64_t total_up, total_down, total_dupes;
static time_t started_at;
static uint16_t api_port = 8110;         /* 8100 + DRTR type 10 */

struct dupe_entry { uint32_t crc; time_t when; };
static struct dupe_entry dupes[DUPE_ENTRIES];
static int dupe_next;

static void stop_handler(int s) { (void)s; keep_running = 0; }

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
    if (router_use_tcp &&
        connect(fd, (struct sockaddr *)&router_address, sizeof(router_address)) != 0) {
        close(fd);
        return;
    }
    router_socket = fd;
    if (verbose)
        fprintf(stderr, "aprsconnector: datarouter connected (%s)\n",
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
    int len = snprintf(info, sizeof(info), "aprsconnector 1.0 %04d-%02d-%02d %s",
    /* Typen fuer den Router: nur diese bekommt das Programm */
                       atoi(d + 7), month, atoi(d + 4), __TIME__);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|10"); }
    len = (int)strlen(info);
    uint8_t pkt[DR_HEADER_LEN + sizeof(info)];
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0]='D'; pkt[1]='R'; pkt[2]='T'; pkt[3]='R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    write_be64(pkt + 12, next_packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4150434Eu);      /* "APCN" */
    memcpy(pkt + DR_HEADER_LEN, info, (size_t)len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    send_router_raw(pkt, DR_HEADER_LEN + (size_t)len);
}

static int dupe_seen(const char *line, size_t len)
{
    uint32_t crc = crc32_dr((const uint8_t *)line, len);
    time_t now = time(NULL);
    for (int i = 0; i < DUPE_ENTRIES; i++) {
        if (dupes[i].crc == crc && now - dupes[i].when <= 5) return 1;
    }
    dupes[dupe_next].crc = crc;
    dupes[dupe_next].when = now;
    dupe_next = (dupe_next + 1) % DUPE_ENTRIES;
    return 0;
}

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


static void heard_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\r' || s[n-1] == '\n'))
        s[--n] = 0;
}

static void heard_track(const char *line, size_t len, int from_upstream)
{
    const char *gt = memchr(line, '>', len);
    if (!gt) return;
    const char *colon = memchr(gt, ':', (size_t)(line + len - gt));
    if (!colon) return;
    char call[16];
    size_t clen = (size_t)(gt - line);
    if (clen == 0 || clen >= sizeof(call)) return;
    memcpy(call, line, clen); call[clen] = 0;
    heard_trim(call);

    char dest[20];
    const char *comma = memchr(gt + 1, ',', (size_t)(colon - gt - 1));
    size_t dlen = comma ? (size_t)(comma - gt - 1) : (size_t)(colon - gt - 1);
    if (dlen >= sizeof(dest)) dlen = sizeof(dest) - 1;
    memcpy(dest, gt + 1, dlen); dest[dlen] = 0;
    heard_trim(dest);

    char path[64] = "";
    if (comma) {
        size_t plen = (size_t)(colon - comma - 1);
        if (plen >= sizeof(path)) plen = sizeof(path) - 1;
        memcpy(path, comma + 1, plen); path[plen] = 0;
        heard_trim(path);
    }

    time_t now = time(NULL);
    struct heard_entry *h = NULL;
    struct heard_entry *oldest = &heard[0];
    for (int i = 0; i < HEARD_MAX; i++) {
        if (heard[i].call[0] && !strcmp(heard[i].call, call) &&
            heard[i].from_upstream == from_upstream) { h = &heard[i]; break; }
        if (heard[i].last < oldest->last || !heard[i].call[0]) oldest = &heard[i];
    }
    if (!h) {
        h = oldest;
        memset(h, 0, sizeof(*h));
        snprintf(h->call, sizeof(h->call), "%s", call);
        h->from_upstream = from_upstream;
    }
    h->last = now;
    h->packets++;
    snprintf(h->dest, sizeof(h->dest), "%s", dest);
    snprintf(h->path, sizeof(h->path), "%s", path);
}

static int is_aprs_line(const char *line, size_t len)
{
    /* APRS-IS payload: SRC>DST,PATH:body */
    const char *gt = memchr(line, '>', len);
    if (!gt) return 0;
    const char *colon = memchr(gt, ':', (size_t)(line + len - gt));
    return colon != NULL;
}

static int out_allowed(const char *line, size_t len)
{
    if (out_disabled) return 0;
    if (out_filter_active && !filter_match(&out_filter, line, len)) return 0;
    return 1;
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
    write_be32(pkt + 28, 0x4150434Eu);
    write_be64(pkt + 40, 0);                /* broadcast: flood to all sites */
    memcpy(pkt + DR_HEADER_LEN, line, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    if (send_router_raw(pkt, DR_HEADER_LEN + len) < 0) {
        if (router_use_tcp) { close(router_socket); router_socket = -1; }
        return;
    }
    total_up++;
    if (verbose)
        fprintf(stderr, "aprsconnector: up %.70s\n", line);
}

static void to_upstream(const char *line, size_t len)
{
    if (upstream_fd < 0 || len == 0) return;
    char out[APRS_MAX + 2];
    if (len > APRS_MAX) len = APRS_MAX;
    memcpy(out, line, len);
    out[len++] = '\r'; out[len++] = '\n';
    if (send_all(upstream_fd, out, len) < 0) {
        close(upstream_fd);
        upstream_fd = -1;
        return;
    }
    total_down++;
    if (verbose)
        fprintf(stderr, "aprsconnector: down %.*s\n", (int)(len - 2), line);
}

static void upstream_connect(void)
{
    if (upstream_fd >= 0) return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    if (connect(fd, (struct sockaddr *)&upstream_address, sizeof(upstream_address)) != 0) {
        close(fd);
        return;
    }
    char login[512];
    int n;
    if (!upstream_filter[0] && verbose)
        fprintf(stderr, "aprsconnector: kein Filter gesetzt - der Upstream "
                        "(Port 14580) liefert ohne Filter keine Daten\n");
    if (upstream_filter[0])
        n = snprintf(login, sizeof(login),
                     "user %s pass %s vers aprsconnector 1.0 filter %s\r\n",
                     upstream_login, upstream_pass, upstream_filter);
    else
        n = snprintf(login, sizeof(login),
                     "user %s pass %s vers aprsconnector 1.0\r\n",
                     upstream_login, upstream_pass);
    if (send_all(fd, login, (size_t)n) != 0) { close(fd); return; }
    upstream_fd = fd;
    if (verbose)
        fprintf(stderr, "aprsconnector: upstream connected as %s\n", upstream_login);
}

static void handle_router_input(void)
{
    uint8_t buf[DR_HEADER_LEN + APRS_MAX + 64];
    ssize_t n;
    if (router_use_tcp == 0) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        n = recvfrom(router_socket, buf, sizeof(buf), 0,
                     (struct sockaddr *)&from, &fromlen);
    } else {
        n = recv(router_socket, buf, sizeof(buf), 0);
    }
    if (n <= 0) {
        if (router_use_tcp) { close(router_socket); router_socket = -1; }
        return;
    }
    size_t off = 0;
    while (off + DR_HEADER_LEN <= (size_t)n) {
        uint32_t plen;
        memcpy(&plen, buf + off + 48, 4);
        plen = (plen >> 24) | ((plen >> 8) & 0xFF00) | ((plen << 8) & 0xFF0000) | (plen << 24);
        if (off + DR_HEADER_LEN + plen > (size_t)n) break;
        const uint8_t *pkt = buf + off;
        if (!memcmp(pkt, "DRTR", 4) && pkt[4] == DR_PROTOCOL_VERSION &&
            pkt[5] == DR_TYPE_APRS && plen > 0 && plen <= APRS_MAX) {
            uint32_t crc;
            memcpy(&crc, pkt + 52, 4);
            crc = (crc >> 24) | ((crc >> 8) & 0xFF00) | ((crc << 8) & 0xFF0000) | (crc << 24);
            if (crc == crc32_dr(pkt, 52)) {
                const char *line = (const char *)(pkt + DR_HEADER_LEN);
                if (is_aprs_line(line, plen) && !dupe_seen(line, plen)) {
                    if (out_allowed(line, plen)) {
                        heard_track(line, plen, 0);
                        to_upstream(line, plen);
                    } else
                        total_filtered++;
                } else
                    total_dupes++;
            }
        }
        off += DR_HEADER_LEN + plen;
    }
}

static void upstream_read(void)
{
    char buf[APRS_MAX + 8];
    ssize_t n = recv(upstream_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        close(upstream_fd); upstream_fd = -1;
        return;
    }
    buf[n] = 0;
    char *p = buf;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (!nl) break;
        *nl = 0;
        size_t len = strlen(p);
        while (len && (p[len-1] == '\r')) p[--len] = 0;
        if (in_disabled) {
            if (len) total_filtered++;
        } else if (len && is_aprs_line(p, len) && !dupe_seen(p, len)) {
            heard_track(p, len, 1);
            to_router(p, len);
        } else if (len)
            total_dupes++;
        p = nl + 1;
    }
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{");
        webapi_addf(b, "\"program\":\"aprsconnector\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%s %s\",", __DATE__, __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"router_connected\":%s,", router_socket >= 0 ? "true" : "false");
        webapi_addf(b, "\"upstream_connected\":%s,", upstream_fd >= 0 ? "true" : "false");
        webapi_add(b, "\"server\":");
        webapi_str(b, upstream_addr_text);
        webapi_add(b, ",\"server_spec\":");
        webapi_str(b, upstream_spec_text);
        webapi_addf(b, ",\"login\":\"%s\",", upstream_login);
        webapi_addf(b, "\"filter\":\"%s\",", upstream_filter);
        webapi_add(b, "\"in_filter\":");
        webapi_str(b, upstream_filter);
        webapi_addf(b, ",\"out_filter\":\"%s\",", out_filter_text);
        webapi_addf(b, "\"in_only\":%s,\"out_only\":%s,",
                    out_disabled && !in_disabled ? "true" : "false",
                    in_disabled && !out_disabled ? "true" : "false");
        webapi_addf(b, "\"to_router\":%llu,\"to_upstream\":%llu,\"dupes\":%llu,\"filtered\":%llu,",
                    (unsigned long long)total_up,
                    (unsigned long long)total_down,
                    (unsigned long long)total_dupes,
                    (unsigned long long)total_filtered);
        webapi_add(b, "\"last_heard\":[");
        int order[HEARD_MAX], on = 0;
        time_t now = time(NULL);
        for (int i = 0; i < HEARD_MAX; i++)
            if (heard[i].call[0] && heard[i].last) order[on++] = i;
        for (int i = 1; i < on; i++) {
            int v = order[i], j = i - 1;
            while (j >= 0 && heard[order[j]].last < heard[v].last) {
                order[j + 1] = order[j];
                j--;
            }
            order[j + 1] = v;
        }
        for (int k = 0; k < on && k < 32; k++) {
            struct heard_entry *h = &heard[order[k]];
            webapi_addf(b, "%s{\"call\":", k ? "," : "");
            webapi_str(b, h->call);
            webapi_add(b, ",\"dest\":");
            webapi_str(b, h->dest);
            webapi_add(b, ",\"path\":");
            webapi_str(b, h->path);
            webapi_addf(b, ",\"ago\":%ld,\"packets\":%u,\"from_upstream\":%d}",
                        (long)(now - h->last), h->packets, h->from_upstream);
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s --upstream <host:port> [options]\n"
        "  --upstream <host:port>  APRS-IS server (required)\n"
        "  --login <call-ssid>     login name (default N0CALL)\n"
        "  --passcode <code>       passcode, -1 = receive only\n"
        "  --filter <text>         APRS-IS filter sent with the login (== --in-filter)\n"
        "  --in-filter <text>      APRS-IS filter for upstream -> router (server side)\n"
        "  --out-filter <text>     APRS-IS filter (r/lat/lon/km, r/km, t/...) for router -> upstream\n"
        "  --position <lat>/<lon>  position for the r/<km> shorthand in --out-filter\n"
        "  --in-only               only upstream -> router (ignore router -> upstream)\n"
        "  --out-only              only router -> upstream (ignore upstream -> router)\n"
        "  --router <host:port>    datarouter interface (default 127.0.0.1:4500)\n"
        "  --udp | --tcp           transport to the router (default tcp)\n"
        "  --api <port>            HTTP JSON API (default 8110, 0 = off)\n"
        "  --verbose               log every line\n", name);
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *router_spec = "127.0.0.1:4500";
    const char *upstream_spec = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--udp")) router_use_tcp = 0;
        else if (!strcmp(argv[i], "--tcp")) router_use_tcp = 1;
        else if (!strcmp(argv[i], "--router") && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--upstream") && i + 1 < argc) upstream_spec = argv[++i];
        else if (!strcmp(argv[i], "--login") && i + 1 < argc)
            snprintf(upstream_login, sizeof(upstream_login), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--passcode") && i + 1 < argc)
            snprintf(upstream_pass, sizeof(upstream_pass), "%s", argv[++i]);
        else if ((!strcmp(argv[i], "--filter") || !strcmp(argv[i], "--in-filter")) &&
                 i + 1 < argc)
            snprintf(upstream_filter, sizeof(upstream_filter), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--out-filter") && i + 1 < argc)
            snprintf(out_filter_text, sizeof(out_filter_text), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--position") && i + 1 < argc) {
            double la, lo;
            if (sscanf(argv[++i], "%lf/%lf", &la, &lo) == 2) {
                my_lat = la; my_lon = lo; have_my_pos = 1;
            }
        }
        else if (!strcmp(argv[i], "--in-only")) out_disabled = 1;
        else if (!strcmp(argv[i], "--out-only")) in_disabled = 1;
        else if (!strcmp(argv[i], "--api") && i + 1 < argc)
            api_port = (uint16_t)atoi(argv[++i]);
        else { usage(argv[0]); return 1; }
    }

    if (!upstream_spec) { usage(argv[0]); return 1; }
    snprintf(upstream_spec_text, sizeof(upstream_spec_text), "%s", upstream_spec);
    if (resolve(upstream_spec, 14580, &upstream_address) != 0) {
        fprintf(stderr, "aprsconnector: bad upstream address\n");
        return 1;
    }
    {
        char ip[48];
        inet_ntop(AF_INET, &upstream_address.sin_addr, ip, sizeof(ip));
        snprintf(upstream_addr_text, sizeof(upstream_addr_text), "%s:%u",
                 ip, (unsigned)ntohs(upstream_address.sin_port));
    }
    if (resolve(router_spec, 4780, &router_address) != 0) {
        fprintf(stderr, "aprsconnector: bad router address\n");
        return 1;
    }

    if (out_filter_text[0]) {
        filter_parse(out_filter_text, &out_filter);
        out_filter_active = !filter_empty(&out_filter);
        if (!out_filter_active)
            fprintf(stderr, "aprsconnector: out-filter '%s' not understood, sending all\n",
                    out_filter_text);
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGPIPE, SIG_IGN);

    started_at = time(NULL);
    if (api_port && webapi_start("aprsconnector", api_port, api_handler) != 0)
        fprintf(stderr, "aprsconnector: cannot bind api port %u\n", api_port);

    router_connect();
    send_heartbeat();
    upstream_connect();

    time_t last_heartbeat = time(NULL);
    time_t last_upstream = time(NULL);
    time_t last_router = time(NULL);

    while (keep_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (router_socket >= 0) {
            FD_SET(router_socket, &rfds);
            if (router_socket > maxfd) maxfd = router_socket;
        }
        if (upstream_fd >= 0) {
            FD_SET(upstream_fd, &rfds);
            if (upstream_fd > maxfd) maxfd = upstream_fd;
        }
        struct timeval tv = { 1, 0 };
        int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);

        if (rc > 0) {
            if (router_socket >= 0 && FD_ISSET(router_socket, &rfds))
                handle_router_input();
            if (upstream_fd >= 0 && FD_ISSET(upstream_fd, &rfds))
                upstream_read();
        }

        time_t now = time(NULL);
        if (router_socket < 0 && now - last_router >= 10) {
            router_connect();
            last_router = now;
        }
        if (upstream_fd < 0 && now - last_upstream >= 10) {
            upstream_connect();
            last_upstream = now;
        }
        if (now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
    }

    if (upstream_fd >= 0) close(upstream_fd);
    if (router_socket >= 0) close(router_socket);
    if (verbose)
        fprintf(stderr, "aprsconnector: up=%llu down=%llu dupes=%llu\n",
                (unsigned long long)total_up, (unsigned long long)total_down,
                (unsigned long long)total_dupes);
    return 0;
}
