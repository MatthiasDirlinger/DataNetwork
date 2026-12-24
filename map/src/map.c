/*
 * map.c - Karte des Router-Netzes aus den Typ-4-Ankuendigungen
 *
 * Das Programm haengt als Endpunkt am Router und meldet im Heartbeat
 * Typ 4 an ("|4").  Daraufhin bekommt es die Routing-Ankuendigungen -
 * auch die, die von anderen Routern weiter gereicht werden.  Aus den
 * Bloecken "N" (Nachbarn) und "S" (eigener Name + Standort) baut es
 * laufend die Karte und schreibt sie als HTML/SVG.
 *
 *   map --router 127.0.0.1:4500 --api 8004
 *
 * Die Website holt sich alles ueber /api/topology; das Programm selbst
 * schreibt keine Dateien.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <math.h>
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
#define DR_TYPE_ROUTING      4
#define DR_MAX_PACKET        8192

#define MAX_NODES 512
#define MAX_EDGES 1024
#define MAX_NAME  64

struct node {
    char name[MAX_NAME];
    double lat, lon;
    int has_pos;
    int up;
    int kind;             /* 0 = Router, 1 = Programm/Endpunkt */
    char parent[MAX_NAME];
    time_t seen;
};

struct edge { int a, b; int up; };

static struct node nodes[MAX_NODES];
static int node_count;
static struct edge edges[MAX_EDGES];
static int edge_count;
static int verbose;
static int stale_after = 90;     /* ab wann ein Knoten als "weg" gilt */
static int drop_after  = 900;    /* ab wann er ganz verschwindet */
static volatile sig_atomic_t keep_running = 1;

static void stop_handler(int s) { (void)s; keep_running = 0; }

static uint32_t rd32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3]; }

static int32_t rdi32(uint32_t v) { return (int32_t)v; }

static int node_find(const char *name)
{
    for (int i = 0; i < node_count; i++)
        if (!strcmp(nodes[i].name, name)) return i;
    return -1;
}

static int node_add(const char *name, int kind, const char *parent)
{
    int i = node_find(name);
    if (i >= 0) return i;
    if (node_count >= MAX_NODES) return -1;
    i = node_count++;
    memset(&nodes[i], 0, sizeof(nodes[i]));
    snprintf(nodes[i].name, sizeof(nodes[i].name), "%s", name);
    nodes[i].kind = kind;
    if (parent) snprintf(nodes[i].parent, sizeof(nodes[i].parent), "%s", parent);
    return i;
}

static void node_pos(int i, double lat, double lon)
{
    if (i < 0) return;
    nodes[i].lat = lat; nodes[i].lon = lon; nodes[i].has_pos = 1;
    nodes[i].seen = time(NULL);
    nodes[i].up = 1;
}

static void edge_add(int a, int b, int up)
{
    if (a < 0 || b < 0 || a == b) return;
    for (int i = 0; i < edge_count; i++)
        if ((edges[i].a == a && edges[i].b == b) ||
            (edges[i].a == b && edges[i].b == a)) {
            edges[i].up = up ? 1 : 0;
            return;
        }
    if (edge_count >= MAX_EDGES) return;
    edges[edge_count].a = a; edges[edge_count].b = b; edges[edge_count].up = up;
    edge_count++;
}

/* ---------------- Ankuendigung auswerten ---------------- */

struct entry {
    char name[MAX_NAME];
    char addr[80];
    char types[64];
    int kind;      /* 'P' oder 'E' */
    int up;
};

static void apply_announcement(const uint8_t *p, size_t len)
{
    if (len < 10) return;
    size_t off = 0;
    uint32_t origin = rd32(p); off += 4;
    (void)origin;
    off += 4;                       /* seq */
    uint8_t count = p[off++];
    off += (size_t)count * 2u;      /* Typen */
    if (off >= len) return;
    uint8_t dst_count = p[off++];
    off += (size_t)dst_count * 10u; /* Ziele */
    if (off > len) return;

    char self_name[MAX_NAME] = "";
    double self_lat = 0, self_lon = 0;
    int self_pos = 0;
    struct entry ents[128];
    int ent_count = 0;

    while (off < len) {
        uint8_t marker = p[off++];
        if (marker == 'N') {
            if (off >= len) break;
            uint8_t n = p[off++];
            for (int i = 0; i < n; i++) {
                if (off + 3 > len) break;
                uint8_t kind = p[off++];
                uint8_t flags = p[off++];
                uint8_t nl = p[off++];
                if (off + nl + 1 > len) break;
                char nm[MAX_NAME];
                size_t nn = nl < sizeof(nm) - 1 ? nl : sizeof(nm) - 1;
                memcpy(nm, p + off, nn); nm[nn] = 0; off += nl;
                uint8_t al = p[off++];
                if (off + al + 1 > len) break;
                char ad[80];
                size_t an = al < sizeof(ad) - 1 ? al : sizeof(ad) - 1;
                memcpy(ad, p + off, an); ad[an] = 0; off += al;
                uint8_t tl = p[off++];
                if (off + tl > len) break;
                char ty[64];
                size_t tn = tl < sizeof(ty) - 1 ? tl : sizeof(ty) - 1;
                memcpy(ty, p + off, tn); ty[tn] = 0; off += tl;
                if (ent_count < 128) {
                    /* Dienstnamen auf das Programm kuerzen: der Heartbeat
                     * traegt "<programm> <version> <datum>", sonst entsteht
                     * bei jedem Neustart ein neuer Knoten. */
                    if (kind == 'E') {
                        char shortname[MAX_NAME];
                        size_t k2 = 0;
                        while (nm[k2] && nm[k2] != ' ' && k2 + 1 < sizeof(shortname)) {
                            shortname[k2] = nm[k2];
                            k2++;
                        }
                        shortname[k2] = 0;
                        if (k2)
                            snprintf(nm, sizeof(nm), "%s", shortname);
                    }
                    snprintf(ents[ent_count].name, sizeof(ents[0].name), "%s", nm);
                    snprintf(ents[ent_count].addr, sizeof(ents[0].addr), "%s", ad);
                    snprintf(ents[ent_count].types, sizeof(ents[0].types), "%s", ty);
                    ents[ent_count].kind = kind;
                    ents[ent_count].up = flags & 1;
                    ent_count++;
                }
            }
        } else if (marker == 'S') {
            if (off >= len) break;
            uint8_t nl = p[off++];
            if (off + nl + 9 > len) break;
            size_t nn = nl < sizeof(self_name) - 1 ? nl : sizeof(self_name) - 1;
            memcpy(self_name, p + off, nn); self_name[nn] = 0; off += nl;
            int32_t la = rdi32(rd32(p + off)); off += 4;
            int32_t lo = rdi32(rd32(p + off)); off += 4;
            self_pos = p[off++];
            if (self_pos) {
                self_lat = la / 100000.0;
                self_lon = lo / 100000.0;
            }
        } else {
            break;                  /* unbekannter Block: Ende */
        }
    }

    if (!self_name[0]) return;
    int ri = node_add(self_name, 0, NULL);
    if (self_pos) node_pos(ri, self_lat, self_lon);
    nodes[ri].up = 1;
    nodes[ri].seen = time(NULL);

    for (int i = 0; i < ent_count; i++) {
        if (!ents[i].up) {
            /* Als "down" gemeldete Nachbarn neu nicht anlegen und die
             * Lebenszeit nicht verlaengern: ein Peer, der nicht mehr
             * antwortet, muss aus der Karte verschwinden koennen. */
            int ei = node_find(ents[i].name);
            if (ei < 0) continue;
            nodes[ei].up = 0;
            edge_add(ri, ei, 0);
            continue;
        }
        int ni = node_add(ents[i].name, ents[i].kind == 'E' ? 1 : 0, self_name);
        nodes[ni].up = 1;
        nodes[ni].seen = time(NULL);
        edge_add(ri, ni, 1);
        /* Dienste stehen am selben Standort wie ihr Router: sie uebernehmen
         * dessen Koordinaten (z. B. alle KS0NOD-Dienste in Egelsee). */
        if (self_pos && ents[i].kind == 'E')
            node_pos(ni, self_lat, self_lon);
    }
    if (verbose)
        fprintf(stderr, "map: %s mit %d Nachbarn\n", self_name, ent_count);
}

/* Knoten entfernen und alle Kanten darauf mitnehmen. */
static void remove_node(int idx)
{
    for (int i = 0; i < edge_count; ) {
        if (edges[i].a == idx || edges[i].b == idx) {
            edges[i] = edges[edge_count - 1];
            edge_count--;
            continue;
        }
        i++;
    }
    for (int i = 0; i < edge_count; i++) {
        if (edges[i].a > idx) edges[i].a--;
        if (edges[i].b > idx) edges[i].b--;
    }
    for (int i = idx; i + 1 < node_count; i++)
        nodes[i] = nodes[i + 1];
    node_count--;
}

/* Knoten, die lange nicht mehr angekuendigt wurden, gelten als weg -
 * nach drop_after verschwinden sie ganz. */
static void expire_nodes(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < node_count; ) {
        if (nodes[i].seen && now - nodes[i].seen > drop_after) {
            if (verbose) {
                fprintf(stderr, "map: %s seit %lds nicht mehr gehoert - entfernt\n",
                        nodes[i].name, (long)(now - nodes[i].seen));
            }
            remove_node(i);
            continue;
        }
        if (nodes[i].up && nodes[i].seen &&
            now - nodes[i].seen > stale_after) {
            nodes[i].up = 0;
        }
        i++;
    }
}

/* ---------------- Router-Verbindung ---------------- */

static int router_fd = -1;
static struct sockaddr_in router_addr;
static char router_spec[96] = "127.0.0.1:4500";
static uint64_t packet_id = 1;
static time_t started_at;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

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

static int router_connect(void)
{
    if (router_fd >= 0) { close(router_fd); router_fd = -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Nicht blockierend verbinden, hoechstens 3 s warten: sonst haengt der
     * Start (und ein killall wirkt erst spaeter) an einem toten Router. */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&router_addr, sizeof(router_addr));
    if (rc != 0 && errno == EINPROGRESS) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        rc = poll(&pfd, 1, 3000);
        if (rc > 0) {
            int err = 0;
            socklen_t el = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
            rc = err ? -1 : 0;
        } else {
            rc = -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    if (rc != 0) {
        close(fd);
        return -1;
    }
    router_fd = fd;
    return 0;
}

static void send_heartbeat(void)
{
    if (router_fd < 0) return;
    char info[96];
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *bd = __DATE__;
    int bmonth = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(bd, months + i * 3, 3)) { bmonth = i + 1; break; }
    snprintf(info, sizeof(info), "map 1.0 %04d-%02d-%02d %s|4",
             atoi(bd + 7), bmonth, atoi(bd + 4), __TIME__);
    size_t len = strlen(info);
    uint8_t pkt[DR_HEADER_LEN + sizeof(info)];
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_HEARTBEAT;
    pkt[8] = 32;
    for (int i = 0; i < 8; i++) pkt[12 + i] = (uint8_t)(packet_id >> (56 - 8 * i));
    packet_id++;
    uint64_t ms = now_ms();
    for (int i = 0; i < 8; i++) pkt[20 + i] = (uint8_t)(ms >> (56 - 8 * i));
    pkt[28] = 'M'; pkt[29] = 'A'; pkt[30] = 'P';
    pkt[48] = (uint8_t)(len >> 24); pkt[49] = (uint8_t)(len >> 16);
    pkt[50] = (uint8_t)(len >> 8);  pkt[51] = (uint8_t)len;
    uint32_t crc = crc32_calc(pkt, 52);
    pkt[52] = (uint8_t)(crc >> 24); pkt[53] = (uint8_t)(crc >> 16);
    pkt[54] = (uint8_t)(crc >> 8);  pkt[55] = (uint8_t)crc;
    memcpy(pkt + DR_HEADER_LEN, info, len);
    if (send_all(router_fd, pkt, DR_HEADER_LEN + len) != 0) {
        close(router_fd);
        router_fd = -1;
    }
}

static void handle_router_data(void)
{
    static uint8_t buf[DR_MAX_PACKET * 2];
    static size_t used;
    uint8_t tmp[4096];
    ssize_t n = recv(router_fd, tmp, sizeof(tmp), 0);
    if (n <= 0) {
        close(router_fd);
        router_fd = -1;
        used = 0;
        return;
    }
    if (used + (size_t)n > sizeof(buf)) { used = 0; return; }
    memcpy(buf + used, tmp, (size_t)n);
    used += (size_t)n;

    size_t off = 0;
    while (used - off >= DR_HEADER_LEN) {
        if (memcmp(buf + off, "DRTR", 4) != 0) { used = 0; return; }
        uint32_t plen = rd32(buf + off + 48);
        if (plen > DR_MAX_PACKET) { used = 0; return; }
        if (used - off - DR_HEADER_LEN < plen) break;
        uint8_t type = buf[off + 5];
        if (type == DR_TYPE_ROUTING)
            apply_announcement(buf + off + DR_HEADER_LEN, plen);
        off += DR_HEADER_LEN + plen;
    }
    if (off) {
        memmove(buf, buf + off, used - off);
        used -= off;
    }
}

/* ---------------- Web-API ---------------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"drtrmap\",\"version\":\"1.0\",\"build\":\"");
        webapi_add(b, __DATE__);
        webapi_add(b, " ");
        webapi_add(b, __TIME__);
        webapi_addf(b, "\",\"uptime\":%ld,\"router_connected\":%d",
                    (long)(time(NULL) - started_at), router_fd >= 0 ? 1 : 0);
        webapi_addf(b, ",\"nodes\":%d,\"edges\":%d}", node_count, edge_count);
        return 0;
    }
    if (!strcmp(path, "/api/topology")) {
        webapi_add(b, "{\"generated\":");
        webapi_addf(b, "%lld", (long long)time(NULL));
        webapi_add(b, ",\"nodes\":[");
        for (int i = 0; i < node_count; i++) {
            webapi_addf(b, "%s{\"name\":", i ? "," : "");
            webapi_str(b, nodes[i].name);
            webapi_addf(b, ",\"kind\":\"%s\",\"up\":%d",
                        nodes[i].kind ? "service" : "router", nodes[i].up ? 1 : 0);
            if (nodes[i].has_pos)
                webapi_addf(b, ",\"lat\":%.5f,\"lon\":%.5f",
                            nodes[i].lat, nodes[i].lon);
            else
                webapi_add(b, ",\"lat\":null,\"lon\":null");
            if (nodes[i].parent[0]) {
                webapi_add(b, ",\"parent\":");
                webapi_str(b, nodes[i].parent);
            }
            webapi_add(b, "}");
        }
        webapi_add(b, "],\"edges\":[");
        for (int i = 0; i < edge_count; i++) {
            webapi_addf(b, "%s{\"from\":", i ? "," : "");
            webapi_str(b, nodes[edges[i].a].name);
            webapi_add(b, ",\"to\":");
            webapi_str(b, nodes[edges[i].b].name);
            webapi_addf(b, ",\"up\":%d}", edges[i].up ? 1 : 0);
        }
        webapi_add(b, "],\"routers\":[");
        int first = 1;
        for (int i = 0; i < node_count; i++) {
            if (nodes[i].kind != 0)
                continue;
            webapi_addf(b, "%s{\"name\":", first ? "" : ",");
            webapi_str(b, nodes[i].name);
            webapi_addf(b, ",\"up\":%d", nodes[i].up ? 1 : 0);
            if (nodes[i].has_pos)
                webapi_addf(b, ",\"lat\":%.5f,\"lon\":%.5f",
                            nodes[i].lat, nodes[i].lon);
            else
                webapi_add(b, ",\"lat\":null,\"lon\":null");
            webapi_add(b, ",\"services\":[");
            int sf = 1;
            for (int k = 0; k < edge_count; k++) {
                int other = -1;
                if (edges[k].a == i) other = edges[k].b;
                else if (edges[k].b == i) other = edges[k].a;
                if (other < 0 || nodes[other].kind != 1)
                    continue;
                webapi_addf(b, "%s", sf ? "" : ",");
                webapi_str(b, nodes[other].name);
                sf = 0;
            }
            webapi_add(b, "],\"peers\":[");
            int pf = 1;
            for (int k = 0; k < edge_count; k++) {
                int other = -1;
                if (edges[k].a == i) other = edges[k].b;
                else if (edges[k].b == i) other = edges[k].a;
                if (other < 0 || nodes[other].kind != 0)
                    continue;
                webapi_addf(b, "%s", pf ? "" : ",");
                webapi_str(b, nodes[other].name);
                pf = 0;
            }
            webapi_add(b, "]}");
            first = 0;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------------- main ---------------- */

static void usage(const char *p)
{
    printf("%s - Karte aus den Typ-4-Ankuendigungen\n\n"
           "  --router <host:port>  Router (Vorgabe 127.0.0.1:4500)\n"

           "  --api <port>          Web-API (Vorgabe 8004, 0 = aus)\n"
           "  --stale <sek>         ab wann ein Knoten als weg gilt (Vorgabe 90)\n"
           "  --drop <sek>          ab wann er entfernt wird (Vorgabe 900)\n"
           "  --verbose             jede Ankuendigung mitschreiben\n", p);
}

int main(int argc, char **argv)
{
    uint16_t api_port = 8004;
    const char *router_host = "127.0.0.1";
    unsigned router_port = 4500;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc) {
            snprintf(router_spec, sizeof(router_spec), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--api") && i + 1 < argc) {
            api_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--stale") && i + 1 < argc) {
            stale_after = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--drop") && i + 1 < argc) {
            drop_after = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        }
    }

    const char *colon = strrchr(router_spec, ':');
    if (colon) {
        static char host[96];
        snprintf(host, sizeof(host), "%.*s", (int)(colon - router_spec), router_spec);
        router_host = host;
        router_port = (unsigned)atoi(colon + 1);
    }

    memset(&router_addr, 0, sizeof(router_addr));
    router_addr.sin_family = AF_INET;
    router_addr.sin_port = htons((uint16_t)router_port);
    if (inet_pton(AF_INET, router_host, &router_addr.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(router_host, NULL, &hints, &res) != 0 || !res) {
            fprintf(stderr, "map: Router %s nicht aufloesbar\n", router_spec);
            return 1;
        }
        router_addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGPIPE, SIG_IGN);
    started_at = time(NULL);

    if (api_port) {
        if (webapi_start("map", api_port, api_handler) == 0)
            fprintf(stderr, "map: Web-API auf Port %u\n", (unsigned)api_port);
        else {
            fprintf(stderr, "map: Web-API Port %u belegt - laeuft schon eine "
                            "andere Instanz? Abbruch.\n", (unsigned)api_port);
            return 1;
        }
    }
    fprintf(stderr, "map: Router %s\n", router_spec);

    time_t last_hb = 0, last_try = 0;
    while (keep_running) {
        fd_set rf;
        FD_ZERO(&rf);
        int maxfd = -1;
        if (router_fd >= 0) { FD_SET(router_fd, &rf); maxfd = router_fd; }
        struct timeval tv = {0, 200000};
        select(maxfd + 1, &rf, NULL, NULL, &tv);

        time_t now = time(NULL);
        if (router_fd < 0 && now - last_try >= 3) {
            last_try = now;
            if (router_connect() == 0) {
                last_hb = 0;
                if (verbose) fprintf(stderr, "map: Router verbunden\n");
            }
        }
        if (router_fd >= 0 && now - last_hb >= 10) {
            last_hb = now;
            send_heartbeat();
        }
        if (router_fd >= 0 && FD_ISSET(router_fd, &rf))
            handle_router_data();
        expire_nodes();
    }
    if (router_fd >= 0) close(router_fd);
    return 0;
}
