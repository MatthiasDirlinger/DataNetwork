/*
 * posyncd - PoSync-Bruecke zwischen unserem Winlink-Netz (DRTR Typ 11) und
 * externen RMS-Relay-Knoten (Post Office Sync, TCP 8780).
 *
 * Eigener Datenordner (--data): calls.dat (gelernte Calls, TTL --call-ttl),
 * eingangs.laufende Nachrichten (inbox/), ausgehende Transaktionen (out/),
 * processed.txt (bereits verarbeitete Transaktions-IDs).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "lzhuf.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_WINLINK      11
#define MAX_PACKET           8192
#define CHUNK                6000
#define MAX_PEERS            8
#define MAX_CALLS            512
#define MAX_PRESENCE         512
#define MAX_PROCESSED        4096

static char my_call[24] = "OE3XKV";
static char my_password[64] = "";
static int my_port = 8780;
static char data_dir[256] = "posync-data";
static char router_spec[64] = "127.0.0.1:4500";
static int call_ttl_days = 30;
static int send_interval = 5;
static int verbose;
static volatile sig_atomic_t keep_running = 1;

struct peer {
    char call[24];
    char host[64];
    int port;
    char password[64];
};
static struct peer peers[MAX_PEERS];
static int peer_count;

static char self_pc[24]; /* PoSync-Form unseres Calls ( '-' -> '_' ) */

/* DRTR Router */
static int router_socket = -1;
static pthread_mutex_t router_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t packet_id = 1;

/* Zufallsstart gegen ID-Kollisionen: mehrere Instanzen nutzen dieselbe
 * Origin-Kennung, der Router verwirft sonst fremde Pakete mit gleicher
 * Paket-ID als Loop (cache_seen ueber origin+id). */
static uint64_t random_start_id(void)
{
    uint64_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, sizeof(v), 1, f) != 1)
            v = 0;
        fclose(f);
    }
    if (!v)
        v = ((uint64_t)time(NULL) << 32) ^ ((uint64_t)getpid() << 16) ^ 1u;
    return v ? v : 1;
}
static uint32_t announce_seq;
static volatile sig_atomic_t want_announce;

/* Calls-Tabelle */
struct known_call { char call[24]; uint64_t id; time_t last_seen; };
static struct known_call calls[MAX_CALLS];
static int call_count;
static pthread_mutex_t calls_lock = PTHREAD_MUTEX_INITIALIZER;

/* Presence (nur im Speicher) */
struct presence_entry { char call[24]; time_t seen; };
static struct presence_entry presence[MAX_PRESENCE];
static pthread_mutex_t presence_lock = PTHREAD_MUTEX_INITIALIZER;
static int presence_ttl = 3600;

/* verarbeitete Transaktions-IDs */
static char processed[MAX_PROCESSED][96];
static int processed_count;
static pthread_mutex_t processed_lock = PTHREAD_MUTEX_INITIALIZER;

/* RX-Chunks fuer Typ-11-MSG */
struct rx_chunk { int used; char mid[24]; int parts, got; unsigned char *data; size_t len, cap; time_t when; };
static struct rx_chunk rx[64];
static pthread_mutex_t rx_lock = PTHREAD_MUTEX_INITIALIZER;

static void logmsg(const char *fmt, ...)
{
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "posyncd: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    fflush(stderr);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static uint32_t crc32_calc(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return ~c;
}

static void write_be32(uint8_t *p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void write_be64(uint8_t *p, uint64_t v)
{ for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }
static uint32_t read_be32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

/* Call-ID AX.25-kompatibel: 6 Zeichen ASCII in den Bytes 6..1, SSID (0-15)
 * im Low-Nibble von Byte 0. Passt in das 64-Bit-Ziel des Routers und laesst
 * sich in Routenlisten wieder als Rufzeichen lesen. */
static uint64_t call_fnv(const char *call)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = call; *p; p++) {
        unsigned char c = (unsigned char)toupper((unsigned char)*p);
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static uint64_t call_id(const char *call)
{
    while (*call && isspace((unsigned char)*call)) call++;
    const char *dash = strchr(call, '-');
    size_t len = dash ? (size_t)(dash - call) : strlen(call);
    while (len > 0 && isspace((unsigned char)call[len - 1])) len--;
    if (len == 0 || len > 6) return call_fnv(call);
    uint64_t id = 0;
    for (size_t i = 0; i < 6; i++) {
        unsigned char c = (i < len) ? (unsigned char)toupper((unsigned char)call[i])
                                    : (unsigned char)' ';
        id |= (uint64_t)c << (8 * (6 - i));
    }
    unsigned ssid = 0;
    if (dash) ssid = (unsigned)strtoul(dash + 1, NULL, 10);
    id = (id & ~0xFULL) | (uint64_t)(ssid & 0x0F);
    return id ? id : 1;
}

static void normalize_call(char *out, size_t cap, const char *in)
{
    size_t o = 0;
    while (*in && isspace((unsigned char)*in)) in++;
    while (*in && o + 1 < cap) {
        char c = *in++;
        if (isspace((unsigned char)c)) break;
        out[o++] = (char)toupper((unsigned char)c);
    }
    out[o] = 0;
}

static void posync_callsign(char *out, size_t cap, const char *call)
{
    size_t o = 0;
    for (const char *p = call; *p && o + 1 < cap; p++)
        out[o++] = (*p == '-') ? '_' : (char)toupper((unsigned char)*p);
    out[o] = 0;
}

/* ---------------------------------------------------------------- MD5 */

struct md5_ctx { uint32_t a, b, c, d; uint64_t len; unsigned char buf[64]; size_t blen; };
static void md5_block(struct md5_ctx *c, const unsigned char *p);
static void md5_init(struct md5_ctx *c)
{
    c->a = 0x67452301; c->b = 0xefcdab89; c->c = 0x98badcfe; c->d = 0x10325476;
    c->len = 0; c->blen = 0;
}
static void md5_update(struct md5_ctx *c, const void *data, size_t n)
{
    const unsigned char *p = data;
    c->len += n * 8;
    while (n) {
        size_t take = 64 - c->blen;
        if (take > n) take = n;
        memcpy(c->buf + c->blen, p, take);
        c->blen += take;
        p += take;
        n -= take;
        if (c->blen == 64) { md5_block(c, c->buf); c->blen = 0; }
    }
}
static void md5_final(struct md5_ctx *c, unsigned char out[16])
{
    uint64_t bits = c->len;
    unsigned char pad[72];
    size_t padlen = (c->blen < 56) ? (56 - c->blen) : (120 - c->blen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (int i = 0; i < 8; i++) pad[padlen + i] = (unsigned char)(bits >> (8 * i));
    md5_update(c, pad, padlen + 8);
    uint32_t v[4] = { c->a, c->b, c->c, c->d };
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) out[i * 4 + k] = (unsigned char)(v[i] >> (8 * k));
}
static void md5_block(struct md5_ctx *c, const unsigned char *p)
{
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };
    uint32_t M[16];
    for (int i = 0; i < 16; i++)
        M[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) | ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t a = c->a, b = c->b, cc = c->c, d = c->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) { f = (b & cc) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) % 16; }
        else { f = cc ^ (b | ~d); g = (7 * i) % 16; }
        static const int RS[4][4] = {
            { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 }
        };
        int rot = RS[i / 16][i % 4];
        uint32_t sum = f + a + K[i] + M[g];
        uint32_t tmp = d;
        d = cc; cc = b;
        b = b + ((sum << rot) | (sum >> (32 - rot)));
        a = tmp;
    }
    c->a += a; c->b += b; c->c += cc; c->d += d;
}

static const unsigned char WINLINK_SALT[64] = {
    77, 197, 101, 206, 190, 249, 93, 200, 51, 243,
    93, 237, 71, 94, 239, 138, 68, 108, 70, 185,
    225, 137, 217, 16, 51, 122, 193, 48, 194, 195,
    198, 175, 172, 169, 70, 84, 61, 62, 104, 186,
    114, 52, 61, 168, 66, 129, 192, 208, 187, 249,
    232, 193, 41, 113, 41, 45, 240, 16, 29, 228,
    208, 228, 61, 20
};

static void challenge_response(const char *challenge, const char *password, char out[9])
{
    struct md5_ctx c;
    md5_init(&c);
    md5_update(&c, challenge, strlen(challenge));
    md5_update(&c, password, strlen(password));
    md5_update(&c, WINLINK_SALT, sizeof(WINLINK_SALT));
    unsigned char h[16];
    md5_final(&c, h);
    uint32_t v = (uint32_t)(h[0] | (h[1] << 8) | (h[2] << 16) | ((uint32_t)(h[3] & 0x3F) << 24));
    char t[16];
    snprintf(t, sizeof(t), "%010u", v);
    memcpy(out, t + 2, 8);
    out[8] = 0;
}

/* ---------------------------------------------------------------- Dateien */

static void path_join(char *out, size_t cap, const char *dir, const char *name)
{
    snprintf(out, cap, "%s/%s", dir, name);
}

/* ---------------------------------------------------------------- Calls */

static void calls_save_locked(void)
{
    char tmp[420], file[420];
    path_join(tmp, sizeof(tmp), data_dir, "calls.dat.tmp");
    path_join(file, sizeof(file), data_dir, "calls.dat");
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < call_count; i++)
        if (calls[i].call[0]) fprintf(f, "%s %ld\n", calls[i].call, (long)calls[i].last_seen);
    fclose(f);
    rename(tmp, file);
    chmod(file, 0666);
}

static void calls_load(void)
{
    char file[420];
    path_join(file, sizeof(file), data_dir, "calls.dat");
    FILE *f = fopen(file, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char call[24]; long ts = 0;
        if (sscanf(line, "%23s %ld", call, &ts) == 2 && call_count < MAX_CALLS) {
            char n[24];
            normalize_call(n, sizeof(n), call);
            if (!n[0]) continue;
            snprintf(calls[call_count].call, sizeof(calls[0].call), "%s", n);
            calls[call_count].id = call_id(n);
            calls[call_count].last_seen = (time_t)ts;
            call_count++;
        }
    }
    fclose(f);
}

static void call_learn(const char *call)
{
    char n[24];
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return;
    time_t now = time(NULL);
    pthread_mutex_lock(&calls_lock);
    int found = 0;
    for (int i = 0; i < call_count; i++) {
        if (!strcasecmp(calls[i].call, n)) { calls[i].last_seen = now; found = 1; break; }
    }
    if (!found && call_count < MAX_CALLS) {
        snprintf(calls[call_count].call, sizeof(calls[0].call), "%s", n);
        calls[call_count].id = call_id(n);
        calls[call_count].last_seen = now;
        call_count++;
    }
    calls_save_locked();
    pthread_mutex_unlock(&calls_lock);
    want_announce = 1;
}

/* ---------------------------------------------------------------- Presence */

static void presence_add(const char *call)
{
    char n[24];
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return;
    time_t now = time(NULL);
    pthread_mutex_lock(&presence_lock);
    int slot = -1, oldest = -1;
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (presence[i].call[0] && !strcasecmp(presence[i].call, n)) { slot = i; break; }
        if (!presence[i].call[0] && slot < 0) slot = i;
        if (presence[i].call[0] && (oldest < 0 || presence[i].seen < presence[oldest].seen)) oldest = i;
    }
    if (slot < 0) slot = oldest;
    if (slot >= 0) {
        snprintf(presence[slot].call, sizeof(presence[slot].call), "%s", n);
        presence[slot].seen = now;
    }
    pthread_mutex_unlock(&presence_lock);
}

static int presence_contains(const char *call)
{
    char n[24];
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return 0;
    time_t now = time(NULL);
    int found = 0;
    pthread_mutex_lock(&presence_lock);
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (!presence[i].call[0]) continue;
        if (now - presence[i].seen > presence_ttl) { presence[i].call[0] = 0; continue; }
        if (!strcasecmp(presence[i].call, n)) { found = 1; break; }
    }
    pthread_mutex_unlock(&presence_lock);
    return found;
}

/* ---------------------------------------------------------------- Router */

static int router_send(uint8_t type, uint64_t dst, const uint8_t *payload, size_t len)
{
    if (router_socket < 0 || len > MAX_PACKET) return -1;
    uint8_t pkt[DR_HEADER_LEN + MAX_PACKET];
    memset(pkt, 0, DR_HEADER_LEN);
    memcpy(pkt, "DRTR", 4);
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = type;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x504f5359u); /* "POSY" */
    write_be64(pkt + 40, dst);
    memcpy(pkt + DR_HEADER_LEN, payload, len);
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
    pthread_mutex_lock(&router_lock);
    ssize_t n = send(router_socket, pkt, DR_HEADER_LEN + len, MSG_NOSIGNAL);
    pthread_mutex_unlock(&router_lock);
    return n == (ssize_t)(DR_HEADER_LEN + len) ? 0 : -1;
}

static void router_connect(void)
{
    if (router_socket >= 0) { close(router_socket); router_socket = -1; }
    char host[64] = "127.0.0.1";
    int port = 4500;
    const char *colon = strrchr(router_spec, ':');
    if (colon) {
        size_t hl = (size_t)(colon - router_spec);
        if (hl >= sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, router_spec, hl); host[hl] = 0;
        port = atoi(colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", router_spec);
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return; }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    router_socket = fd;
}

static void send_heartbeat(void)
{
    const char *info = "posyncd 1.0|11";
    if (router_send(DR_TYPE_HEARTBEAT, 0, (const uint8_t *)info, strlen(info)) == 0) { }
}

static void announce_calls(void)
{
    uint64_t ids[MAX_CALLS];
    int n = 0;
    time_t now = time(NULL);
    time_t ttl = (time_t)call_ttl_days * 86400;
    pthread_mutex_lock(&calls_lock);
    for (int i = 0; i < call_count; i++) {
        if (!calls[i].call[0]) continue;
        if (ttl > 0 && now - calls[i].last_seen > ttl) continue;
        if (n < MAX_CALLS) ids[n++] = calls[i].id;
    }
    pthread_mutex_unlock(&calls_lock);
    for (int base = 0; base < n; base += 500) {
        int cnt = n - base;
        if (cnt > 500) cnt = 500;
        uint8_t payload[9 + 1 + 10 * 500];
        memset(payload, 0, sizeof(payload));
        memcpy(payload, "POSY", 4);
        write_be32(payload + 4, ++announce_seq);
        payload[8] = 0;
        payload[9] = (uint8_t)cnt;
        size_t off = 10;
        for (int i = 0; i < cnt; i++) {
            write_be64(payload + off, ids[base + i]);
            payload[off + 8] = DR_TYPE_WINLINK;
            payload[off + 9] = 0;
            off += 10;
        }
        router_send(DR_TYPE_ROUTING, 0, payload, off);
    }
    want_announce = 0;
}

/* ---------------------------------------------------------------- TX-Queue */

static void tx_file_paths(const char *txid, char *xml, size_t xcap, char *mime, size_t mcap)
{
    char n1[200], n2[200];
    snprintf(n1, sizeof(n1), "%s.xml", txid);
    snprintf(n2, sizeof(n2), "%s.mime", txid);
    path_join(xml, xcap, data_dir, n1);
    path_join(mime, mcap, data_dir, n2);
}

static int tx_enqueue(const char *txid, const char *xml, size_t xmllen,
                      const char *mime, size_t mimelen)
{
    char xf[420], mf[420];
    tx_file_paths(txid, xf, sizeof(xf), mf, sizeof(mf));
    if (access(xf, F_OK) == 0) return 0; /* schon eingereiht */
    char tmp[460];
    snprintf(tmp, sizeof(tmp), "%s.tmp", xf);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    fwrite(xml, 1, xmllen, f);
    fclose(f);
    rename(tmp, xf);
    chmod(xf, 0666);
    snprintf(tmp, sizeof(tmp), "%s.tmp", mf);
    f = fopen(tmp, "wb");
    if (f) {
        if (mimelen) fwrite(mime, 1, mimelen, f);
        fclose(f);
        rename(tmp, mf);
        chmod(mf, 0666);
    }
    if (verbose) fprintf(stderr, "posyncd: TX eingereiht %s (xml %zu, mime %zu)\n", txid, xmllen, mimelen);
    return 0;
}

static int tx_already_sent(const char *peer_call, const char *txid)
{
    char name[128], file[420], line[128];
    snprintf(name, sizeof(name), "sent_%s.txt", peer_call);
    path_join(file, sizeof(file), data_dir, name);
    FILE *f = fopen(file, "r");
    if (!f) return 0;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l-1]=='\n' || line[l-1]=='\r')) line[--l] = 0;
        if (!strcmp(line, txid)) { found = 1; break; }
    }
    fclose(f);
    return found;
}

static void tx_mark_sent(const char *peer_call, const char *txid)
{
    char name[128], file[420];
    snprintf(name, sizeof(name), "sent_%s.txt", peer_call);
    path_join(file, sizeof(file), data_dir, name);
    FILE *f = fopen(file, "a");
    if (f) { fprintf(f, "%s\n", txid); fclose(f); }
}

static int tx_is_sent_all(const char *txid)
{
    for (int i = 0; i < peer_count; i++)
        if (!tx_already_sent(peers[i].call, txid)) return 0;
    return 1;
}

/* ---------------------------------------------------------------- RX-Chunks */

static struct rx_chunk *rx_find_locked(const char *mid)
{
    for (int i = 0; i < 64; i++)
        if (rx[i].used && !strcmp(rx[i].mid, mid)) return &rx[i];
    return NULL;
}

static void rx_append(struct rx_chunk *c, const unsigned char *d, size_t n)
{
    if (c->len + n > c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 8192;
        while (nc < c->len + n) nc *= 2;
        unsigned char *nb = realloc(c->data, nc);
        if (!nb) return;
        c->data = nb;
        c->cap = nc;
    }
    memcpy(c->data + c->len, d, n);
    c->len += n;
}

/* ---------------------------------------------------------------- XML/Message */

static int parse_header(const char *data, size_t len, const char *name, char *out, size_t cap)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\n%s:", name);
    const char *p = memmem(data, len, pat, strlen(pat));
    if (!p) {
        snprintf(pat, sizeof(pat), "%s:", name);
        if (!strncasecmp(data, pat, strlen(pat)))
            p = data - 1 + 1; /* data beginnt mit name */
        else
            return -1;
        p = data;
        p += strlen(pat);
    } else {
        p += strlen(pat);
    }
    while (*p == ' ' || *p == '\t') p++;
    size_t i = 0;
    while (i + 1 < cap && (size_t)(p - data) + i < len && *p != '\r' && *p != '\n')
        out[i++] = *p++;
    out[i] = 0;
    return 0;
}

static void xml_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 6 < cap; p++) {
        switch (*p) {
        case '&': memcpy(out + o, "&amp;", 5); o += 5; break;
        case '<': memcpy(out + o, "&lt;", 4); o += 4; break;
        case '>': memcpy(out + o, "&gt;", 4); o += 4; break;
        case '"': memcpy(out + o, "&quot;", 6); o += 6; break;
        default: out[o++] = *p; break;
        }
    }
    out[o] = 0;
}

/* Einfache XML-Tag-Wert-Suche: <tag>wert</tag>. */
static int xml_tag(const char *xml, size_t len, const char *tag, char *out, size_t cap)
{
    char open[64], close[64];
    snprintf(open, sizeof(open), "<%s>", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    const char *p = memmem(xml, len, open, strlen(open));
    if (!p) return -1;
    p += strlen(open);
    size_t rem = len - (size_t)(p - xml);
    const char *e = memmem(p, rem, close, strlen(close));
    if (!e) return -1;
    size_t vl = (size_t)(e - p);
    if (vl >= cap) vl = cap - 1;
    size_t o = 0;
    for (size_t i = 0; i < vl && o + 1 < cap; i++) {
        if (!strncmp(p + i, "&amp;", 5)) { out[o++] = '&'; i += 4; }
        else if (!strncmp(p + i, "&lt;", 4)) { out[o++] = '<'; i += 3; }
        else if (!strncmp(p + i, "&gt;", 4)) { out[o++] = '>'; i += 3; }
        else if (!strncmp(p + i, "&quot;", 6)) { out[o++] = '"'; i += 5; }
        else out[o++] = p[i];
    }
    out[o] = 0;
    return 0;
}

static void net_time(char *out, size_t cap)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(out, cap, "%Y%m%d%H%M%S", &tm);
}

/* ---------------------------------------------------------------- Processed TX */

static int processed_contains(const char *txid)
{
    int found = 0;
    pthread_mutex_lock(&processed_lock);
    for (int i = 0; i < processed_count; i++)
        if (!strcmp(processed[i], txid)) { found = 1; break; }
    pthread_mutex_unlock(&processed_lock);
    return found;
}

static void processed_add(const char *txid)
{
    if (processed_contains(txid)) return;
    pthread_mutex_lock(&processed_lock);
    if (processed_count >= MAX_PROCESSED) {
        memmove(processed[0], processed[MAX_PROCESSED / 2],
                sizeof(processed[0]) * (MAX_PROCESSED / 2));
        processed_count = MAX_PROCESSED / 2;
    }
    snprintf(processed[processed_count++], 96, "%s", txid);
    char file[420];
    path_join(file, sizeof(file), data_dir, "processed.txt");
    FILE *f = fopen(file, "a");
    if (f) { fprintf(f, "%s\n", txid); fclose(f); }
    pthread_mutex_unlock(&processed_lock);
}

static void processed_load(void)
{
    char file[420], line[128];
    path_join(file, sizeof(file), data_dir, "processed.txt");
    FILE *f = fopen(file, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f) && processed_count < MAX_PROCESSED) {
        size_t l = strlen(line);
        while (l && (line[l-1]=='\n' || line[l-1]=='\r')) line[--l] = 0;
        if (l) snprintf(processed[processed_count++], 96, "%s", line);
    }
    fclose(f);
}

/* ---------------------------------------------------------------- Inbox (eingehende Peer-Nachrichten) */

static void mark_safe(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        char c = *p;
        if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.') out[o++] = c;
        else out[o++] = '_';
    }
    out[o] = 0;
}

/* Nachricht aus Router-MSG-Chunks an den Ziel-call_id ausliefern. */
static void send_msg_to_call(const char *call, const char *mid, const unsigned char *data, size_t len)
{
    char n[24];
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return;
    uint64_t dst = call_id(n);
    size_t off = 0;
    int totals = (int)((len + CHUNK - 1) / CHUNK);
    if (totals == 0) totals = 1;
    for (int k = 1; k <= totals; k++) {
        size_t take = len - off;
        if (take > CHUNK) take = CHUNK;
        uint8_t payload[DR_HEADER_LEN + 64 + CHUNK];
        int hl = snprintf((char *)payload, sizeof(payload), "MSG %s %d %d %zu\r\n", mid, k, totals, take);
        memcpy(payload + hl, data + off, take);
        router_send(DR_TYPE_WINLINK, dst, payload, (size_t)hl + take);
        off += take;
    }
}

static void inbox_paths(const char *mid, char *msgf, size_t mcap, char *callf, size_t ccap)
{
    char name[160];
    snprintf(name, sizeof(name), "inbox_%s.msg", mid);
    path_join(msgf, mcap, data_dir, name);
    snprintf(name, sizeof(name), "inbox_%s.call", mid);
    path_join(callf, ccap, data_dir, name);
}

static void inbox_store(const char *mid, const char *call, const char *data, size_t len)
{
    char msgf[420], callf[420], tmp[460];
    inbox_paths(mid, msgf, sizeof(msgf), callf, sizeof(callf));
    snprintf(tmp, sizeof(tmp), "%s.tmp", msgf);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fwrite(data, 1, len, f);
    fclose(f);
    rename(tmp, msgf);
    chmod(msgf, 0666);
    snprintf(tmp, sizeof(tmp), "%s.tmp", callf);
    f = fopen(tmp, "w");
    if (f) { fprintf(f, "%s\n", call); fclose(f); }
    rename(tmp, callf);
    chmod(callf, 0666);
}

/* Alle Inbox-Nachrichten fuer dieses Call an die Route schicken. */
static void flush_inbox(const char *call)
{
    char n[24];
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return;
    DIR *d = opendir(data_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 12 || strncmp(e->d_name, "inbox_", 6) || strcmp(e->d_name + l - 4, ".msg")) continue;
        char mid[128];
        snprintf(mid, sizeof(mid), "%.*s", (int)(l - 6 - 4), e->d_name + 6);
        char msgf[420], callf[420], buf[64];
        inbox_paths(mid, msgf, sizeof(msgf), callf, sizeof(callf));
        FILE *fc = fopen(callf, "r");
        if (!fc) continue;
        if (!fgets(buf, sizeof(buf), fc)) { fclose(fc); continue; }
        fclose(fc);
        size_t bl = strlen(buf);
        while (bl && (buf[bl-1]=='\n' || buf[bl-1]=='\r')) buf[--bl] = 0;
        char rc[24];
        normalize_call(rc, sizeof(rc), buf);
        if (strcasecmp(rc, n)) continue;
        FILE *fm = fopen(msgf, "rb");
        if (!fm) continue;
        fseek(fm, 0, SEEK_END); long sz = ftell(fm); fseek(fm, 0, SEEK_SET);
        unsigned char *data = malloc((size_t)(sz > 0 ? sz : 1));
        if (!data) { fclose(fm); continue; }
        size_t rn = fread(data, 1, (size_t)(sz > 0 ? sz : 0), fm);
        fclose(fm);
        send_msg_to_call(n, mid, data, rn);
        unlink(msgf);
        unlink(callf);
        free(data);
        logmsg("inbox %s -> %s zugestellt", mid, n);
    }
    closedir(d);
}

/* Inbox-Dateien zu einer MID entfernen. */
static void inbox_remove(const char *mid)
{
    char msgf[420], callf[420];
    inbox_paths(mid, msgf, sizeof(msgf), callf, sizeof(callf));
    unlink(msgf);
    unlink(callf);
}

/* ---------------------------------------------------------------- XML erzeugen */

static int queue_remove_tx(const char *mid)
{
    char txid[160], ts[32], orig[24], xml[1024], m[64];
    net_time(ts, sizeof(ts));
    posync_callsign(orig, sizeof(orig), my_call);
    snprintf(txid, sizeof(txid), "Remove_%s", mid);
    /* bereits eingereiht? */
    char xf[420], mf[420];
    tx_file_paths(txid, xf, sizeof(xf), mf, sizeof(mf));
    if (access(xf, F_OK) == 0) return 0;
    snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\"?>\r\n"
        "<sync_record>\r\n"
        "  <po_sync>\r\n"
        "    <transaction_type>remove_message</transaction_type>\r\n"
        "    <timestamp>%s</timestamp>\r\n"
        "    <originating_station>%s</originating_station>\r\n"
        "  </po_sync>\r\n"
        "  <remove_message>\r\n"
        "    <MessageId>%s</MessageId>\r\n"
        "  </remove_message>\r\n"
        "</sync_record>\r\n", ts, orig, mid);
    (void)m;
    return tx_enqueue(txid, xml, strlen(xml), "", 0);
}

static int queue_add_tx(const char *mid, const char *from, const char *to,
                        const char *subject, const unsigned char *mime, size_t mimelen)
{
    char txid[160];
    snprintf(txid, sizeof(txid), "AddMessage_%s", mid);
    char xf[420], mf[420];
    tx_file_paths(txid, xf, sizeof(xf), mf, sizeof(mf));
    if (access(xf, F_OK) == 0) return 0;
    char ts[32], orig[24], midc[96], fromc[96], toc[96], subjc[300];
    net_time(ts, sizeof(ts));
    posync_callsign(orig, sizeof(orig), my_call);
    xml_escape(mid, midc, sizeof(midc));
    xml_escape(from, fromc, sizeof(fromc));
    xml_escape(to, toc, sizeof(toc));
    xml_escape(subject, subjc, sizeof(subjc));
    char xml[2048];
    snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\"?>\r\n"
        "<sync_record>\r\n"
        "  <po_sync>\r\n"
        "    <transaction_type>add_message</transaction_type>\r\n"
        "    <timestamp>%s</timestamp>\r\n"
        "    <originating_station>%s</originating_station>\r\n"
        "  </po_sync>\r\n"
        "  <add_message>\r\n"
        "    <register_entry>\r\n"
        "      <MessageId>%s</MessageId>\r\n"
        "      <Time>%s</Time>\r\n"
        "      <Sender>%s</Sender>\r\n"
        "      <Source>%s</Source>\r\n"
        "      <Precedence>Routine</Precedence>\r\n"
        "      <Attachment>False</Attachment>\r\n"
        "      <CSize>%zu</CSize>\r\n"
        "      <Subject>%s</Subject>\r\n"
        "      <RMSOriginator>%s</RMSOriginator>\r\n"
        "      <RMSDestination></RMSDestination>\r\n"
        "    </register_entry>\r\n"
        "    <destinations>\r\n"
        "      <destination>\r\n"
        "        <MessageId>%s</MessageId>\r\n"
        "        <Priority>0</Priority>\r\n"
        "        <Destination>%s</Destination>\r\n"
        "        <ForwardedTo></ForwardedTo>\r\n"
        "        <DeliveredVia>0</DeliveredVia>\r\n"
        "        <SentToCMS>False</SentToCMS>\r\n"
        "        <SentViaRadio>False</SentViaRadio>\r\n"
        "        <SentViaTelnet>False</SentViaTelnet>\r\n"
        "        <LocalOnly>False</LocalOnly>\r\n"
        "      </destination>\r\n"
        "    </destinations>\r\n"
        "    <misc>\r\n"
        "      <Local>True</Local>\r\n"
        "      <LocalOnly>False</LocalOnly>\r\n"
        "    </misc>\r\n"
        "  </add_message>\r\n"
        "</sync_record>\r\n",
        ts, orig, midc, ts, fromc, orig, mimelen, subjc, orig, midc, toc);
    return tx_enqueue(txid, xml, strlen(xml), (const char *)mime, mimelen);
}

/* ---------------------------------------------------------------- PoSync-Transaktion verarbeiten (eingehend) */

static void process_add_message_xml(const char *xml, size_t xmllen, const unsigned char *mime, size_t mimelen)
{
    char mid[160] = "", sender[64] = "", dest[64] = "", subject[300] = "";
    xml_tag(xml, xmllen, "MessageId", mid, sizeof(mid));
    xml_tag(xml, xmllen, "Sender", sender, sizeof(sender));
    xml_tag(xml, xmllen, "Subject", subject, sizeof(subject));
    if (xml_tag(xml, xmllen, "Destination", dest, sizeof(dest)) != 0)
        snprintf(dest, sizeof(dest), "%s", sender);
    char nd[24];
    normalize_call(nd, sizeof(nd), dest);
    if (!mid[0] || !nd[0]) { logmsg("add_message unvollstaendig, verworfen"); return; }
    if (!mimelen) { logmsg("add_message %s ohne MIME", mid); return; }

    /* Sicherstellen, dass die Nachricht To/From/Subject-Header traegt. */
    unsigned char *msg = NULL;
    size_t mlen = 0;
    char probe[64];
    int has_to = (parse_header((const char *)mime, mimelen, "To", probe, sizeof(probe)) == 0);
    if (!has_to) {
        char hdr[768];
        int hl = snprintf(hdr, sizeof(hdr),
            "From: %s\r\nTo: %s\r\nSubject: %s\r\nMid: %s\r\n\r\n%s",
            sender, nd, subject, mid, "");
        /* Body direkt anhaengen */
        mlen = (size_t)hl + mimelen;
        msg = malloc(mlen + 1);
        if (!msg) return;
        memcpy(msg, hdr, (size_t)hl);
        memcpy(msg + hl, mime, mimelen);
        msg[mlen] = 0;
    } else {
        msg = malloc(mimelen + 1);
        if (!msg) return;
        memcpy(msg, mime, mimelen);
        msg[mimelen] = 0;
        mlen = mimelen;
    }
    if (sender[0]) call_learn(sender);
    inbox_store(mid, nd, (const char *)msg, mlen);
    logmsg("add_message %s von %s an %s empfangen", mid, sender, nd);
    if (presence_contains(nd))
        flush_inbox(nd);
    free(msg);
}

static int process_transaction(const char *txid, const char *xml, size_t xmllen,
                               const unsigned char *mime, size_t mimelen)
{
    if (processed_contains(txid)) return 0;
    char ttype[64] = "";
    xml_tag(xml, xmllen, "transaction_type", ttype, sizeof(ttype));
    if (!strcmp(ttype, "add_message")) {
        process_add_message_xml(xml, xmllen, mime, mimelen);
    } else if (!strcmp(ttype, "remove_message") || !strcmp(ttype, "delivered")) {
        char mid[160] = "";
        xml_tag(xml, xmllen, "MessageId", mid, sizeof(mid));
        if (mid[0]) {
            char payload[200];
            int n = snprintf(payload, sizeof(payload), "PICKED %s\r\n", mid);
            if (n > 0) router_send(DR_TYPE_WINLINK, 0, (const uint8_t *)payload, (size_t)n);
            inbox_remove(mid);
            logmsg("Peer-Meldung %s: %s -> PICKED an Router", ttype, mid);
        }
    } else if (!strcmp(ttype, "reached_rms") || !strcmp(ttype, "request_sync") ||
               !strcmp(ttype, "request_sync_reply") || !strcmp(ttype, "rms_location") ||
               !strcmp(ttype, "imap_property_update")) {
        logmsg("PoSync %s ignoriert", ttype);
    } else {
        logmsg("unbekannter PoSync-Typ '%s' (%s)", ttype, txid);
    }
    processed_add(txid);
    return 0;
}

/* ---------------------------------------------------------------- Line/puffer IO */

struct rbuf { int fd; unsigned char buf[4096]; size_t len, pos; };

static void rb_init(struct rbuf *r, int fd) { memset(r, 0, sizeof(*r)); r->fd = fd; }

static int rb_line(struct rbuf *r, char *out, size_t cap)
{
    size_t o = 0;
    for (;;) {
        if (r->pos >= r->len) {
            ssize_t n = recv(r->fd, r->buf, sizeof(r->buf), 0);
            if (n <= 0) return -1;
            r->len = (size_t)n; r->pos = 0;
        }
        unsigned char c = r->buf[r->pos++];
        if (c == '\r') {
            if (r->pos < r->len && r->buf[r->pos] == '\n') r->pos++;
            out[o] = 0;
            return 0;
        }
        if (c == '\n') { out[o] = 0; return 0; }
        if (o + 1 < cap) out[o++] = (char)c;
    }
}

static int rb_read(struct rbuf *r, unsigned char *out, size_t n)
{
    size_t o = 0;
    while (o < n) {
        if (r->pos >= r->len) {
            ssize_t k = recv(r->fd, r->buf, sizeof(r->buf), 0);
            if (k <= 0) return -1;
            r->len = (size_t)k; r->pos = 0;
        }
        size_t take = r->len - r->pos;
        if (take > n - o) take = n - o;
        memcpy(out + o, r->buf + r->pos, take);
        r->pos += take; o += take;
    }
    return 0;
}

static int send_all(int fd, const void *data, size_t n)
{
    const unsigned char *p = data;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

static int send_line(int fd, const char *s)
{
    if (send_all(fd, s, strlen(s)) < 0) return -1;
    return send_all(fd, "\r", 1);
}

/* ---------------------------------------------------------------- PoSync Server */

struct conn_ctx { int fd; char peer_ip[64]; };

static void *server_conn_thread(void *arg)
{
    struct conn_ctx *ctx = arg;
    int fd = ctx->fd;
    free(ctx);
    struct rbuf r;
    rb_init(&r, fd);
    struct timeval tv = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char challenge[16] = "", line[512], selfc[24];
    posync_callsign(selfc, sizeof(selfc), my_call);
    if (my_password[0]) {
        snprintf(challenge, sizeof(challenge), "%08d", (int)(random() % 100000000));
        char hello[128];
        snprintf(hello, sizeof(hello), "POSYNCHELLO %s %s", selfc, challenge);
        send_line(fd, hello);
    } else {
        char hello[128];
        snprintf(hello, sizeof(hello), "POSYNCHELLO %s", selfc);
        send_line(fd, hello);
    }

    if (rb_line(&r, line, sizeof(line)) < 0) { close(fd); return NULL; }
    char verb[32] = "", call[32] = "", resp[32] = "";
    sscanf(line, "%31s %31s %31s", verb, call, resp);
    if (strcasecmp(verb, "POSYNCLOGON") || !call[0]) {
        send_line(fd, "ERROR Invalid logon request");
        close(fd);
        return NULL;
    }
    if (my_password[0]) {
        char expect[16];
        challenge_response(challenge, my_password, expect);
        if (strcmp(resp, expect)) {
            send_line(fd, "ERROR Incorrect password received");
            close(fd);
            return NULL;
        }
    }
    send_line(fd, "OK");
    logmsg("PoSync-Eingang von %s", call);

    for (;;) {
        if (rb_line(&r, line, sizeof(line)) < 0) break;
        if (!strcasecmp(line, "BYE")) break;
        if (!strncasecmp(line, "TR ", 3)) {
            char txid[160] = "";
            long plen = 0, xmllen = 0, mimelen = 0;
            char comp[16] = "";
            if (sscanf(line + 3, "%159s %ld %ld %ld %15s", txid, &plen, &xmllen, &mimelen, comp) < 5 ||
                plen <= 0 || plen > 20 * 1024 * 1024 || xmllen < 0 || mimelen < 0 ||
                xmllen + mimelen > 20 * 1024 * 1024) {
                send_line(fd, "ERROR Invalid TR request");
                break;
            }
            if (processed_contains(txid)) {
                send_line(fd, "NO");
                continue;
            }
            send_line(fd, "OK");
            unsigned char *data = malloc((size_t)plen);
            if (!data) break;
            if (rb_read(&r, data, (size_t)plen) < 0) { free(data); break; }
            unsigned char *plain = data;
            size_t plainlen = (size_t)plen;
            if (!strcasecmp(comp, "True")) {
                unsigned char *out = NULL; size_t outlen = 0;
                if (lzhuf_decompress(data, (size_t)plen, 0, &out, &outlen) != 0) {
                    send_line(fd, "ERROR Decompression failed");
                    free(data);
                    break;
                }
                plain = out;
                plainlen = outlen;
            }
            if (plainlen >= (size_t)(xmllen + mimelen)) {
                char *xml = malloc((size_t)xmllen + 1);
                if (xml) {
                    memcpy(xml, plain, (size_t)xmllen);
                    xml[xmllen] = 0;
                    process_transaction(txid, xml, (size_t)xmllen,
                                        plain + xmllen, (size_t)mimelen);
                    free(xml);
                }
            }
            if (plain != data) free(plain);
            free(data);
            send_line(fd, "OK");
        } else {
            /* unbekannte Zeile: ignorieren */
            continue;
        }
    }
    close(fd);
    logmsg("PoSync-Eingang %s beendet", call);
    return NULL;
}

static void *server_thread(void *arg)
{
    (void)arg;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return NULL;
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)my_port);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lfd, 8) != 0) {
        fprintf(stderr, "posyncd: bind %d: %s\n", my_port, strerror(errno));
        close(lfd);
        return NULL;
    }
    logmsg("PoSync-Server hoert auf %d", my_port);
    while (keep_running) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof(ca);
        int fd = accept(lfd, (struct sockaddr *)&ca, &cl);
        if (fd < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
        struct conn_ctx *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) { close(fd); continue; }
        ctx->fd = fd;
        inet_ntop(AF_INET, &ca.sin_addr, ctx->peer_ip, sizeof(ctx->peer_ip));
        pthread_t t;
        if (pthread_create(&t, NULL, server_conn_thread, ctx) == 0)
            pthread_detach(t);
        else { free(ctx); close(fd); }
    }
    close(lfd);
    return NULL;
}

/* ---------------------------------------------------------------- PoSync Peer-Client */

static int tcp_dial(const char *host, int port, int timeout_s)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) return -1;
        memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof(sa.sin_addr));
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd pfd = { fd, POLLOUT, 0 };
        rc = poll(&pfd, 1, timeout_s * 1000);
        if (rc > 0) {
            int soerr = 0; socklen_t sl = sizeof(soerr);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
            rc = soerr ? -1 : 0;
        } else rc = -1;
    }
    if (rc != 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

/* Offene Transaktionen fuer einen Peer auflisten. */
static int tx_list_for_peer(const char *peer_call, char ids[][160], int max)
{
    int n = 0;
    DIR *d = opendir(data_dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcmp(e->d_name + l - 4, ".xml")) continue;
        char txid[160];
        snprintf(txid, sizeof(txid), "%.*s", (int)(l - 4), e->d_name);
        if (tx_already_sent(peer_call, txid)) {
            if (tx_is_sent_all(txid)) {
                char xf[420], mf[420];
                tx_file_paths(txid, xf, sizeof(xf), mf, sizeof(mf));
                unlink(xf); unlink(mf);
            }
            continue;
        }
        snprintf(ids[n++], 160, "%s", txid);
    }
    closedir(d);
    return n;
}

static void send_pending_to_peer(struct peer *p)
{
    char ids[64][160];
    int n = tx_list_for_peer(p->call, ids, 64);
    if (n == 0) return;
    int fd = tcp_dial(p->host, p->port, 8);
    if (fd < 0) { logmsg("Peer %s (%s:%d) nicht erreichbar", p->call, p->host, p->port); return; }
    struct rbuf r;
    rb_init(&r, fd);
    char line[512];
    if (rb_line(&r, line, sizeof(line)) < 0 || strncasecmp(line, "POSYNCHELLO", 11)) {
        logmsg("Peer %s: ungueltiger Hello", p->call);
        close(fd); return;
    }
    char selfc[24], logon[256];
    posync_callsign(selfc, sizeof(selfc), my_call);
    char challenge[32] = "";
    sscanf(line + 11, "%31s", challenge);
    if (challenge[0]) {
        char resp[16];
        challenge_response(challenge, p->password[0] ? p->password : my_password, resp);
        snprintf(logon, sizeof(logon), "POSYNCLOGON %s %s", selfc, resp);
    } else {
        snprintf(logon, sizeof(logon), "POSYNCLOGON %s", selfc);
    }
    send_line(fd, logon);
    if (rb_line(&r, line, sizeof(line)) < 0 || strncasecmp(line, "OK", 2)) {
        logmsg("Peer %s: Logon abgelehnt: %s", p->call, line);
        close(fd); return;
    }
    for (int i = 0; i < n; i++) {
        char xf[420], mf[420];
        tx_file_paths(ids[i], xf, sizeof(xf), mf, sizeof(mf));
        FILE *fx = fopen(xf, "rb");
        if (!fx) continue;
        fseek(fx, 0, SEEK_END); long xl = ftell(fx); fseek(fx, 0, SEEK_SET);
        unsigned char *xml = malloc((size_t)(xl > 0 ? xl : 1));
        size_t xn = xml ? fread(xml, 1, (size_t)(xl > 0 ? xl : 0), fx) : 0;
        fclose(fx);
        long ml = 0;
        FILE *fm = fopen(mf, "rb");
        if (fm) { fseek(fm, 0, SEEK_END); ml = ftell(fm); fseek(fm, 0, SEEK_SET); }
        long plen = (long)xn + ml;
        char tr[512];
        snprintf(tr, sizeof(tr), "TR %s %ld %zu %ld False", ids[i], plen, xn, ml);
        send_line(fd, tr);
        if (rb_line(&r, line, sizeof(line)) < 0) { free(xml); break; }
        if (strncasecmp(line, "OK", 2)) {
            /* NO = schon verarbeitet -> als gesendet markieren */
            if (!strncasecmp(line, "NO", 2)) tx_mark_sent(p->call, ids[i]);
            free(xml);
            continue;
        }
        if (xn) send_all(fd, xml, xn);
        if (fm) {
            unsigned char blk[2048];
            fseek(fm, 0, SEEK_SET);
            size_t k;
            while ((k = fread(blk, 1, sizeof(blk), fm)) > 0)
                send_all(fd, blk, k);
            fclose(fm);
        }
        free(xml);
        if (rb_line(&r, line, sizeof(line)) < 0) break;
        if (!strncasecmp(line, "OK", 2)) {
            tx_mark_sent(p->call, ids[i]);
            logmsg("TX %s an %s gesendet", ids[i], p->call);
        } else {
            logmsg("TX %s an %s: Antwort %s", ids[i], p->call, line);
            break;
        }
    }
    send_line(fd, "BYE");
    close(fd);
}

static void *peer_sender_thread(void *arg)
{
    (void)arg;
    while (keep_running) {
        for (int i = 0; i < peer_count; i++)
            send_pending_to_peer(&peers[i]);
        for (int t = 0; t < send_interval && keep_running; t++) sleep(1);
    }
    return NULL;
}

/* ---------------------------------------------------------------- Router-Thread */

static void handle_router_packet(const uint8_t *p, size_t len)
{
    if (len > 5 && !memcmp(p, "CALL ", 5)) {
        char buf[64];
        size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, p, n); buf[n] = 0;
        char call[24];
        if (sscanf(buf + 5, "%23s", call) == 1) {
            presence_add(call);
            flush_inbox(call);
        }
        return;
    }
    if (len > 7 && !memcmp(p, "PICKED ", 7)) {
        char buf[64];
        size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, p, n); buf[n] = 0;
        char mid[64] = "";
        if (sscanf(buf + 7, "%63s", mid) == 1) {
            queue_remove_tx(mid);
            inbox_remove(mid);
        }
        return;
    }
    if (len > 4 && !memcmp(p, "DEL ", 4)) {
        char buf[64];
        size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, p, n); buf[n] = 0;
        char mid[64] = "";
        if (sscanf(buf + 4, "%63s", mid) == 1) { queue_remove_tx(mid); inbox_remove(mid); }
        return;
    }
    if (len > 4 && !memcmp(p, "MSG ", 4)) {
        const uint8_t *nl = memchr(p, '\n', len);
        if (!nl) return;
        size_t hl = (size_t)(nl - p);
        char hdr[160];
        if (hl >= sizeof(hdr)) return;
        memcpy(hdr, p, hl); hdr[hl] = 0;
        char mid[64] = "";
        int part = 0, totals = 0;
        size_t plen = 0;
        if (sscanf(hdr + 4, "%63s %d %d %zu", mid, &part, &totals, &plen) != 4) return;
        const uint8_t *body = nl + 1;
        size_t avail = len - hl - 1;
        if (plen > avail) plen = avail;
        pthread_mutex_lock(&rx_lock);
        struct rx_chunk *c = rx_find_locked(mid);
        if (!c) {
            for (int i = 0; i < 64; i++) if (!rx[i].used) { c = &rx[i]; break; }
            if (c) {
                memset(c, 0, sizeof(*c));
                c->used = 1;
                snprintf(c->mid, sizeof(c->mid), "%s", mid);
                c->parts = totals;
            }
        }
        if (c) {
            rx_append(c, body, plen);
            c->got++;
            if (c->got >= c->parts && c->parts == totals) {
                char from[24] = "", to[24] = "", subj[200] = "", mmid[96] = "";
                parse_header((const char *)c->data, c->len, "From", from, sizeof(from));
                parse_header((const char *)c->data, c->len, "To", to, sizeof(to));
                parse_header((const char *)c->data, c->len, "Subject", subj, sizeof(subj));
                parse_header((const char *)c->data, c->len, "Mid", mmid, sizeof(mmid));
                if (!mmid[0]) snprintf(mmid, sizeof(mmid), "%s", mid);
                queue_add_tx(mmid, from, to, subj, c->data, c->len);
                free(c->data);
                memset(c, 0, sizeof(*c));
            }
        }
        pthread_mutex_unlock(&rx_lock);
        return;
    }
}

static void *router_thread(void *arg)
{
    (void)arg;
    time_t last_hb = 0, last_ann = 0, last_try = 0;
    while (keep_running) {
        time_t now = time(NULL);
        if (router_socket < 0 && now - last_try >= 3) {
            last_try = now;
            router_connect();
            if (router_socket >= 0) { last_hb = 0; last_ann = 0; }
        }
        if (router_socket >= 0 && now - last_hb >= 10) {
            last_hb = now;
            send_heartbeat();
        }
        if (router_socket >= 0 && (want_announce || now - last_ann >= 30)) {
            last_ann = now;
            announce_calls();
        }
        if (router_socket >= 0) {
            uint8_t buf[DR_HEADER_LEN + MAX_PACKET];
            struct timeval tv = { 0, 200000 };
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(router_socket, &rf);
            int rc = select(router_socket + 1, &rf, NULL, NULL, &tv);
            if (rc < 0) { close(router_socket); router_socket = -1; continue; }
            if (rc == 0) continue;
            ssize_t n = recv(router_socket, buf, sizeof(buf), 0);
            if (n <= 0) { close(router_socket); router_socket = -1; continue; }
            if (n >= DR_HEADER_LEN && !memcmp(buf, "DRTR", 4)) {
                uint32_t plen = read_be32(buf + 48);
                if (buf[5] == DR_TYPE_WINLINK && plen <= (uint32_t)(n - DR_HEADER_LEN))
                    handle_router_packet(buf + DR_HEADER_LEN, plen);
            }
        } else {
            struct timespec ts = { 0, 200 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- main */

static void stop_handler(int sig)
{
    (void)sig;
    keep_running = 0;
}

static void load_peers_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l-1]=='\n' || line[l-1]=='\r' || line[l-1]==' ' || line[l-1]=='\t')) line[--l] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (peer_count >= MAX_PEERS) break;
        struct peer *pe = &peers[peer_count];
        memset(pe, 0, sizeof(*pe));
        if (sscanf(p, "%23s %63s %d %63s", pe->call, pe->host, &pe->port, pe->password) < 3)
            continue;
        if (pe->port <= 0) pe->port = 8780;
        if (!strcasecmp(pe->call, my_call)) continue;
        peer_count++;
    }
    fclose(f);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --call <ruf>          eigener PoSync-Call (Default OE3XKV)\n"
        "  --password <pw>       eigenes PoSync-Passwort\n"
        "  --port <n>            PoSync-Listen-Port (Default 8780)\n"
        "  --data <verz>         eigener Datenordner (Default posync-data)\n"
        "  --conf <datei>        Peer-Datei (Default <programmordner>/posync.conf)\n"
        "  --router <host:port>  Datarouter (Default 127.0.0.1:4500)\n"
        "  --call-ttl <tage>     TTL gelernter Calls (Default 30)\n"
        "  --poll <sek>          Sende-Intervall fuer Peers (Default 5)\n"
        "  --verbose             Meldungen mitschreiben\n", prog);
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();
    const char *conf = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--call") && i + 1 < argc) snprintf(my_call, sizeof(my_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--password") && i + 1 < argc) snprintf(my_password, sizeof(my_password), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) my_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) snprintf(data_dir, sizeof(data_dir), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--conf") && i + 1 < argc) conf = argv[++i];
        else if (!strcmp(argv[i], "--router") && i + 1 < argc) snprintf(router_spec, sizeof(router_spec), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--call-ttl") && i + 1 < argc) call_ttl_days = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--poll") && i + 1 < argc) send_interval = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "posyncd: unbekannte Option %s\n", argv[i]); usage(argv[0]); return 2; }
    }
    if (!conf) {
        static char def[420];
        char exe[400] = "";
        ssize_t en = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (en > 0) {
            exe[en] = 0;
            char *slash = strrchr(exe, '/');
            if (slash) *slash = 0;
            else exe[0] = 0;
        }
        if (!exe[0]) snprintf(exe, sizeof(exe), ".");
        snprintf(def, sizeof(def), "%s/posync.conf", exe);
        conf = def;
    }
    mkdir(data_dir, 0777);
    chmod(data_dir, 0777);
    load_peers_file(conf);
    calls_load();
    processed_load();
    posync_callsign(self_pc, sizeof(self_pc), my_call);

    srandom((unsigned)time(NULL) ^ (unsigned)getpid());
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = stop_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pthread_t th;
    if (pthread_create(&th, NULL, server_thread, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, router_thread, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, peer_sender_thread, NULL) == 0) pthread_detach(th);

    fprintf(stderr, "posyncd: %s, Port %d, Daten %s, Peers %d, Call-TTL %dd\n",
            my_call, my_port, data_dir, peer_count, call_ttl_days);
    while (keep_running) sleep(1);
    return 0;
}
