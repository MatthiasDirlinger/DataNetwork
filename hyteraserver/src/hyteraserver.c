/*
 * hyteraserver.c - capture tool for Hytera IP Site Connect (IPSC)
 *
 * TellusAgent (git.brandmeister.network/public/tellusagent) turned out to be
 * a transparent proxy: it forwards the raw repeater datagrams to the
 * BrandMeister core inside a "REWIND01" wrapper.  It contains no Hytera
 * protocol code, so the packet layout has to come from a real repeater.
 *
 * This program listens on the three IPSC ports the repeater talks to
 * (peer / RDAC / media), prints every datagram with timestamp, and parses
 * the MMDVM-like TG options so they can be reused later.
 */
#include <arpa/inet.h>
#include <errno.h>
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

#define MAX_PORTS 3
#define MAX_TG    64
#define MAX_RPTR  32

/* A Hytera repeater announces its three service ports in the TELLUS
 * registration (datagram bytes 8/9 = 0x02 0x02):
 *   [18..19] SRV (0x10)  [20..21] AUDIO (0x12)  [22..23] RDAC (0x11)
 * Port numbers are announced, not fixed; the reference server stores them
 * per repeater and talks back to exactly those ports. */
struct repeater {
    int      used;
    char     ip[64];
    uint16_t tellus_port;
    uint16_t srv_port;
    uint16_t audio_port;
    uint16_t rdac_port;
    time_t   first_seen;
    time_t   last_seen;
    uint64_t packets;
};

static struct repeater repeaters[MAX_RPTR];

static struct repeater *rptr_find(const char *ip, uint16_t port, int create)
{
    for (int i = 0; i < MAX_RPTR; i++) {
        struct repeater *r = &repeaters[i];
        if (r->used && !strcmp(r->ip, ip) && r->tellus_port == port)
            return r;
    }
    if (!create)
        return NULL;
    for (int i = 0; i < MAX_RPTR; i++) {
        struct repeater *r = &repeaters[i];
        if (!r->used) {
            memset(r, 0, sizeof(*r));
            r->used = 1;
            snprintf(r->ip, sizeof(r->ip), "%s", ip);
            r->tellus_port = port;
            r->first_seen = time(NULL);
            return r;
        }
    }
    return NULL;
}

struct tg_entry {
    int timeslot;
    int index;
    int tg;
};

static struct tg_entry tgs[MAX_TG];
static int tg_count;
static int verbose = 1;
static volatile sig_atomic_t keep_running = 1;

static void stop_handler(int s) { (void)s; keep_running = 0; }

/* "TS1_1=262", "TG1_1=262" or "1_1=262" -> timeslot/index/talkgroup */
static int parse_tg(const char *spec)
{
    const char *p = spec;
    if (!strncasecmp(p, "TS", 2)) p += 2;
    else if (!strncasecmp(p, "TG", 2)) p += 2;
    char *end = NULL;
    long ts = strtol(p, &end, 10);
    if (!end || *end != '_') return -1;
    long idx = strtol(end + 1, &end, 10);
    if (!end || *end != '=') return -1;
    long tg = strtol(end + 1, &end, 10);
    if (ts < 1 || ts > 2 || idx < 1 || tg < 0 || tg > 16777215)
        return -1;
    if (tg_count >= MAX_TG) return -1;
    tgs[tg_count].timeslot = (int)ts;
    tgs[tg_count].index = (int)idx;
    tgs[tg_count].tg = (int)tg;
    tg_count++;
    return 0;
}

static void dump(const char *name, const uint8_t *buf, size_t len,
                 const struct sockaddr_in *from)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip));
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    printf("%02d:%02d:%02d %-8s %s:%-5u len=%3zu  ",
           tm.tm_hour, tm.tm_min, tm.tm_sec, name, ip,
           ntohs(from->sin_port), len);
    size_t shown = len > 48 ? 48 : len;
    for (size_t i = 0; i < shown; i++) printf("%02x", buf[i]);
    if (len > shown) printf("..");
    printf("  |");
    for (size_t i = 0; i < shown; i++) {
        unsigned char c = buf[i];
        putchar((c >= 32 && c < 127) ? c : '.');
    }
    printf("|");
    /* Hytera IPSC starts the transport with "HMTP" */
    if (len >= 4 && !memcmp(buf, "HMTP", 4))
        printf("  [HMTP]");
    printf("\n");
    fflush(stdout);
}

static void usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --port <port>          IPSC peer/connect port   (default 50000)\n"
        "  --rdac-port <port>     IPSC RDAC/control port   (default 50001)\n"
        "  --media-port <port>    IPSC media port          (default 50002)\n"
        "  --tg <TSx_y=TG>        talkgroup map, repeatable, e.g. --tg TS1_1=262\n"
        "  --verbose / --quiet\n"
        "  --help\n", name);
}

int main(int argc, char **argv)
{
    uint16_t ports[MAX_PORTS] = { 50000, 50001, 50002 };
    const char *names[MAX_PORTS] = { "peer", "rdac", "media" };

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--port") && i + 1 < argc)
            ports[0] = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rdac-port") && i + 1 < argc) ports[1] = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--media-port") && i + 1 < argc) ports[2] = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tg") && i + 1 < argc) {
            if (parse_tg(argv[++i]) != 0) {
                fprintf(stderr, "hyteraserver: bad --tg %s (expected TS1_1=262)\n", argv[i]);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--quiet")) verbose = 0;
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else { fprintf(stderr, "hyteraserver: unknown option %s\n", argv[i]); usage(argv[0]); return 1; }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    int fds[MAX_PORTS];
    for (int i = 0; i < MAX_PORTS; i++) {
        fds[i] = socket(AF_INET, SOCK_DGRAM, 0);
        if (fds[i] < 0) { perror("socket"); return 1; }
        int reuse = 1;
        setsockopt(fds[i], SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(ports[i]);
        if (bind(fds[i], (struct sockaddr *)&a, sizeof(a)) < 0) {
            fprintf(stderr, "hyteraserver: bind %u: %s\n", ports[i], strerror(errno));
            return 1;
        }
        fprintf(stderr, "hyteraserver: %s port %u\n", names[i], ports[i]);
    }

    for (int i = 0; i < tg_count; i++)
        fprintf(stderr, "hyteraserver: TG map TS%d_%d = %d\n",
                tgs[i].timeslot, tgs[i].index, tgs[i].tg);
    if (!tg_count)
        fprintf(stderr, "hyteraserver: no TG map given (--tg TS1_1=262 ...)\n");

    while (keep_running) {
        struct pollfd pfd[MAX_PORTS];
        for (int i = 0; i < MAX_PORTS; i++) {
            pfd[i].fd = fds[i];
            pfd[i].events = POLLIN;
            pfd[i].revents = 0;
        }
        int ready = poll(pfd, MAX_PORTS, 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < MAX_PORTS; i++) {
            if (!(pfd[i].revents & POLLIN)) continue;
            uint8_t buf[2048];
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            ssize_t n = recvfrom(fds[i], buf, sizeof(buf), 0,
                                 (struct sockaddr *)&from, &fl);
            if (n <= 0) continue;

            /* TELLUS registration: bytes 8/9 = 0x02 0x02, the repeater
             * announces SRV/AUDIO/RDAC in bytes 18..23 */
            if (n >= 24 && buf[8] == 0x02 && buf[9] == 0x02) {
                char ip[INET_ADDRSTRLEN] = "-";
                inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                uint16_t tport = ntohs(from.sin_port);
                struct repeater *r = rptr_find(ip, tport, 1);
                if (r) {
                    uint16_t srv = (uint16_t)((buf[18] << 8) | buf[19]);
                    uint16_t audio = (uint16_t)((buf[20] << 8) | buf[21]);
                    uint16_t rdac = (uint16_t)((buf[22] << 8) | buf[23]);
                    if (!r->last_seen)
                        fprintf(stderr, "hyteraserver: TELLUS registration from %s:%u\n", ip, tport);
                    if (r->srv_port != srv || r->audio_port != audio || r->rdac_port != rdac)
                        fprintf(stderr, "hyteraserver: %s srv=%u audio=%u rdac=%u\n",
                                ip, srv, audio, rdac);
                    r->srv_port = srv;
                    r->audio_port = audio;
                    r->rdac_port = rdac;
                    r->last_seen = time(NULL);
                }
                continue;
            }
            if (verbose) dump(names[i], buf, (size_t)n, &from);
        }
    }

    for (int i = 0; i < MAX_PORTS; i++) close(fds[i]);
    fprintf(stderr, "hyteraserver: stopped\n");
    return 0;
}
