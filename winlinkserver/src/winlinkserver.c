/*
 * winlinkserver.c - Winlink-B2F-Gateway mit Store-and-Forward ueber den Router
 *
 * Clients (Pat, Winlink Express) verbinden sich per Telnet (B2F).  Nachrichten
 * werden im Spool (--spool) im B2F-Format abgelegt und ueber DRTR Typ 11 an
 * andere Winlinkserver verteilt.  Gebiete sind die ersten drei Zeichen des
 * Rufzeichens (OE3, OE1, ...); sie werden als Ziele im Router angekuendigt.
 * Nach Abholung wird die Nachricht geloescht und per DEL an die Gruppe gemeldet.
 */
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "lzhuf.h"
#include "webapi.h"
#include "ax25.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_WINLINK      11
#define MAX_PACKET           8192
#define CHUNK                6000        /* Nutzdaten je Typ-11-Paket */

#define MAX_MSG              512
#define MAX_AREAS            32
#define MAX_NAME             32

static char router_host[64] = "127.0.0.1";
static struct sockaddr_in router_addr;
static int router_socket = -1;
static pthread_mutex_t router_lock = PTHREAD_MUTEX_INITIALIZER;

static uint16_t listen_port = 8772;
static uint16_t api_port = 8011;
static char spool_dir[256] = "/var/spool/winlinkserver";
static char my_call[16] = "OE3MUC";
static char my_locator[16] = "JN78RK";
static char client_password[32] = "CMSTelnet";
#define MAX_PRESENCE 512
static int presence_ttl = 3600;
struct presence_entry {
    char call[24];
    uint64_t id;
    time_t seen;    /* letzter Login / CALL-Refresh */
    time_t first;   /* seit wann durchgehend online (Presence-Fenster) */
    int own;
};
static struct presence_entry presence[MAX_PRESENCE];
static pthread_mutex_t presence_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t want_announce;
static int verbose;
static uint16_t axudp_port;
static char ax_call[16];
#define MAX_PEERS 8
static char peer_specs[MAX_PEERS][128];
static char peer_calls[MAX_PEERS][24];
static int peer_count;
static int poll_interval = 300;
static char relay_prefix[8] = "OE";
static int sync_interval = 60;            /* ID-Abgleich-Intervall in Sekunden, 0 = aus */
static time_t max_message_age = 30 * 24 * 3600;  /* Cleanup-TTL, 0 = aus */
static int cleanup_interval = 60;                /* Cleanup jede N Sekunden */
static time_t tombstone_age = 30 * 24 * 3600;    /* geloeschte MIDs nicht neu anfordern, 0 = unbegrenzt */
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
static time_t started_at;
static volatile sig_atomic_t keep_running = 1;

struct message {
    int used;
    char mid[16];
    char from[24];
    char to[24];
    char subject[128];
    long size;
    time_t when;
    time_t last_sent;
};
static struct message messages[MAX_MSG];
static pthread_mutex_t msg_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
    unsigned long clients, sessions, stored, forwarded, received, deleted;
    unsigned long announces, heartbeat, bad, chunks;
    unsigned long ids_sent, ids_received, requested, served, expired;
} stats;

/* Tombstones: MIDs, die lokal geloescht/abgelaufen sind. Sie verhindern,
 * dass der ID-Abgleich sie von anderen Servern erneut anfordert. */
#define MAX_TOMBSTONES 4096
struct tombstone { char mid[16]; time_t when; };
static struct tombstone tombstones[MAX_TOMBSTONES];
static pthread_mutex_t tomb_lock = PTHREAD_MUTEX_INITIALIZER;

static void tombstones_save_locked(void)
{
    char path[340];
    snprintf(path, sizeof(path), "%s/tombstones", spool_dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < MAX_TOMBSTONES; i++)
        if (tombstones[i].mid[0])
            fprintf(f, "%s %ld\n", tombstones[i].mid, (long)tombstones[i].when);
    fclose(f);
    chmod(path, 0666);
}

static void tombstones_load(void)
{
    mkdir(spool_dir, 0777);
    char path[340];
    snprintf(path, sizeof(path), "%s/tombstones", spool_dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char mid[16]; long when;
    pthread_mutex_lock(&tomb_lock);
    while (fscanf(f, "%15s %ld", mid, &when) == 2) {
        int placed = 0;
        for (int i = 0; i < MAX_TOMBSTONES; i++) {
            if (tombstones[i].mid[0] && !strcmp(tombstones[i].mid, mid)) {
                tombstones[i].when = (time_t)when; placed = 1; break;
            }
        }
        if (!placed) {
            for (int i = 0; i < MAX_TOMBSTONES; i++) {
                if (!tombstones[i].mid[0]) {
                    snprintf(tombstones[i].mid, sizeof(tombstones[i].mid), "%s", mid);
                    tombstones[i].when = (time_t)when; placed = 1; break;
                }
            }
        }
        if (!placed) break;
    }
    pthread_mutex_unlock(&tomb_lock);
    fclose(f);
}

static void tombstone_add(const char *mid)
{
    if (!mid || !*mid) return;
    time_t now = time(NULL);
    pthread_mutex_lock(&tomb_lock);
    int slot = -1, oldest = 0;
    for (int i = 0; i < MAX_TOMBSTONES; i++) {
        if (tombstones[i].mid[0] && !strcmp(tombstones[i].mid, mid)) {
            tombstones[i].when = now; slot = -2; break;
        }
        if (!tombstones[i].mid[0] && slot < 0) slot = i;
        if (tombstones[i].mid[0] &&
            (oldest == 0 || tombstones[i].when < tombstones[oldest].when))
            oldest = i;
    }
    if (slot == -1 && !tombstones[oldest].mid[0]) slot = oldest;
    if (slot == -1) slot = oldest;
    if (slot >= 0 && slot != -2) {
        snprintf(tombstones[slot].mid, sizeof(tombstones[slot].mid), "%s", mid);
        tombstones[slot].when = now;
    }
    tombstones_save_locked();
    pthread_mutex_unlock(&tomb_lock);
}

static int tombstone_contains(const char *mid)
{
    if (!mid || !*mid) return 0;
    time_t now = time(NULL);
    int found = 0;
    pthread_mutex_lock(&tomb_lock);
    for (int i = 0; i < MAX_TOMBSTONES; i++) {
        if (tombstones[i].mid[0] && !strcmp(tombstones[i].mid, mid)) {
            if (tombstone_age == 0 || now - tombstones[i].when <= tombstone_age)
                found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&tomb_lock);
    return found;
}

static void tombstones_prune(void)
{
    if (tombstone_age <= 0) return;
    time_t now = time(NULL);
    int changed = 0;
    pthread_mutex_lock(&tomb_lock);
    for (int i = 0; i < MAX_TOMBSTONES; i++) {
        if (tombstones[i].mid[0] && now - tombstones[i].when > tombstone_age) {
            tombstones[i].mid[0] = 0;
            tombstones[i].when = 0;
            changed = 1;
        }
    }
    if (changed) tombstones_save_locked();
    pthread_mutex_unlock(&tomb_lock);
}

static int sig_pipe[2] = { -1, -1 };
static void stop_handler(int s)
{
    (void)s;
    keep_running = 0;
    if (sig_pipe[1] >= 0) {
        char c = 1;
        ssize_t w = write(sig_pipe[1], &c, 1);
        (void)w;
    }
}

static void write_be32(uint8_t *p, uint32_t v)
{ p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }
static uint32_t read_be32(const uint8_t *p)
{ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static void write_be64(uint8_t *p, uint64_t v)
{ for (int i=0;i<8;i++) p[i]=(uint8_t)(v>>(56-8*i)); }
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
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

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

static void presence_add(const char *call, int own)
{
    char norm[24];
    normalize_call(norm, sizeof(norm), call);
    if (!norm[0]) return;
    time_t now = time(NULL);
    pthread_mutex_lock(&presence_lock);
    int slot = -1, oldest = -1;
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (presence[i].call[0]) {
            if (!strcasecmp(presence[i].call, norm)) {
                if (now - presence[i].seen <= presence_ttl) { slot = i; break; }
                presence[i].call[0] = 0;   /* abgelaufen: neu anlegen */
            }
        }
        if (!presence[i].call[0] && slot < 0) slot = i;
        if (presence[i].call[0] &&
            (oldest < 0 || presence[i].seen < presence[oldest].seen))
            oldest = i;
    }
    if (slot < 0) slot = oldest;
    if (slot >= 0) {
        if (!presence[slot].call[0] || strcasecmp(presence[slot].call, norm)) {
            memset(&presence[slot], 0, sizeof(presence[slot]));
            presence[slot].first = now;
            snprintf(presence[slot].call, sizeof(presence[slot].call), "%s", norm);
            presence[slot].id = call_id(norm);
        }
        if (!presence[slot].first)
            presence[slot].first = now;
        presence[slot].seen = now;
        if (own) presence[slot].own = 1;
    }
    pthread_mutex_unlock(&presence_lock);
    if (own) want_announce = 1;
}

static int presence_contains(const char *call)
{
    char norm[24];
    normalize_call(norm, sizeof(norm), call);
    if (!norm[0]) return 0;
    time_t now = time(NULL);
    int found = 0;
    pthread_mutex_lock(&presence_lock);
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (!presence[i].call[0]) continue;
        if (now - presence[i].seen > presence_ttl) { presence[i].call[0] = 0; continue; }
        if (!strcasecmp(presence[i].call, norm)) { found = 1; break; }
    }
    pthread_mutex_unlock(&presence_lock);
    return found;
}

static int presence_count(void)
{
    time_t now = time(NULL);
    int n = 0;
    pthread_mutex_lock(&presence_lock);
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (!presence[i].call[0]) continue;
        if (now - presence[i].seen > presence_ttl) { presence[i].call[0] = 0; continue; }
        n++;
    }
    pthread_mutex_unlock(&presence_lock);
    return n;
}

/* ---------------- Spool ---------------- */

static void spool_path(char *out, size_t cap, const char *call, const char *mid,
                       const char *suffix)
{
    char dir[24];
    size_t o = 0;
    for (const char *p = call; *p && o + 1 < sizeof(dir); p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_') dir[o++] = (char)toupper(c);
        else dir[o++] = '_';
    }
    dir[o] = 0;
    if (!dir[0]) snprintf(dir, sizeof(dir), "_");
    snprintf(out, cap, "%s/%s/%s%s", spool_dir, dir, mid, suffix);
}

static int parse_header(const char *data, size_t len, const char *name,
                        char *out, size_t cap)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\r\n%s:", name);
    const char *p = memmem(data, len, pat, strlen(pat));
    if (!p) {
        snprintf(pat, sizeof(pat), "%s:", name);
        if (!strncasecmp(data, pat, strlen(pat)))
            p = data;
        else
            return -1;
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

static void msg_store(const char *mid, const char *from, const char *to,
                      const char *subject, const char *data, size_t len)
{
    char nto[24], nfrom[24];
    normalize_call(nto, sizeof(nto), to);
    normalize_call(nfrom, sizeof(nfrom), from);
    if (!nto[0]) return;
    pthread_mutex_lock(&msg_lock);
    struct message *m = NULL;
    for (int i = 0; i < MAX_MSG; i++)
        if (messages[i].used && !strcmp(messages[i].mid, mid)) { m = &messages[i]; break; }
    if (m) { pthread_mutex_unlock(&msg_lock); return; }
    for (int i = 0; i < MAX_MSG; i++)
        if (!messages[i].used) { m = &messages[i]; break; }
    if (!m) { pthread_mutex_unlock(&msg_lock); return; }
    char file[400];
    mkdir(spool_dir, 0777);
    spool_path(file, sizeof(file), nto, mid, ".msg");
    char *slash = strrchr(file, '/');
    if (slash) { *slash = 0; mkdir(file, 0777); *slash = '/'; }
    FILE *f = fopen(file, "wb");
    if (f) { fwrite(data, 1, len, f); fclose(f); }
    chmod(file, 0666);
    memset(m, 0, sizeof(*m));
    m->used = 1;
    snprintf(m->mid, sizeof(m->mid), "%s", mid);
    snprintf(m->from, sizeof(m->from), "%s", nfrom);
    snprintf(m->to, sizeof(m->to), "%s", nto);
    snprintf(m->subject, sizeof(m->subject), "%s", subject);
    m->size = (long)len;
    m->when = time(NULL);
    m->last_sent = time(NULL);
    pthread_mutex_unlock(&msg_lock);
    stats.stored++;
}

static void msg_delete(const char *mid)
{
    char call[24] = "", file[400];
    pthread_mutex_lock(&msg_lock);
    for (int i = 0; i < MAX_MSG; i++) {
        if (messages[i].used && !strcmp(messages[i].mid, mid)) {
            snprintf(call, sizeof(call), "%s", messages[i].to);
            messages[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&msg_lock);
    if (call[0]) {
        spool_path(file, sizeof(file), call, mid, ".msg");
        unlink(file);
    }
    tombstone_add(mid);
}

/* Cleanup: lokal abgelaufene Nachrichten entfernen. Kein DEL-Rundruf,
 * damit jeder Server seine eigene TTL behalten kann; der Tombstone
 * verhindert, dass die MID per IDS/REQ wieder angefordert wird. */
static void cleanup_messages(void)
{
    if (max_message_age <= 0)
        return;
    time_t now = time(NULL);
    char del_mid[MAX_MSG][16];
    int n = 0;
    pthread_mutex_lock(&msg_lock);
    for (int i = 0; i < MAX_MSG; i++) {
        struct message *m = &messages[i];
        if (!m->used || !m->when) continue;
        if ((time_t)(now - m->when) <= max_message_age) continue;
        snprintf(del_mid[n], sizeof(del_mid[n]), "%s", m->mid);
        n++;
    }
    pthread_mutex_unlock(&msg_lock);
    for (int i = 0; i < n; i++) {
        msg_delete(del_mid[i]);
        stats.expired++;
    }
    tombstones_prune();
}

/* Spool beim Start einlesen */
static void spool_load(void)
{
    mkdir(spool_dir, 0777);
    DIR *sd = opendir(spool_dir);
    if (!sd) return;
    struct dirent *de;
    while ((de = readdir(sd))) {
        if (de->d_name[0] == '.') continue;
        char dir[400];
        snprintf(dir, sizeof(dir), "%s/%s", spool_dir, de->d_name);
        struct stat dst;
        if (stat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode)) continue;
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l < 5 || strcmp(e->d_name + l - 4, ".msg")) continue;
            char mid[16];
            snprintf(mid, sizeof(mid), "%.*s", (int)(l - 4), e->d_name);
            char file[400];
            snprintf(file, sizeof(file), "%s/%s", dir, e->d_name);
            FILE *f = fopen(file, "rb");
            if (!f) continue;
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            char *buf = malloc((size_t)sz + 1);
            if (!buf) { fclose(f); continue; }
            size_t rn = fread(buf, 1, (size_t)sz, f);
            fclose(f);
            buf[rn] = 0;
            char from[24] = "", to[24] = "", subj[128] = "";
            parse_header(buf, rn, "From", from, sizeof(from));
            parse_header(buf, rn, "To", to, sizeof(to));
            parse_header(buf, rn, "Subject", subj, sizeof(subj));
            free(buf);
            char nto[24], nfrom[24];
            normalize_call(nto, sizeof(nto), to);
            normalize_call(nfrom, sizeof(nfrom), from);
            if (!nto[0])
                snprintf(nto, sizeof(nto), "%s", de->d_name);
            pthread_mutex_lock(&msg_lock);
            struct message *m = NULL;
            for (int i = 0; i < MAX_MSG; i++)
                if (!messages[i].used) { m = &messages[i]; break; }
            if (m) {
                memset(m, 0, sizeof(*m));
                m->used = 1;
                snprintf(m->mid, sizeof(m->mid), "%s", mid);
                snprintf(m->from, sizeof(m->from), "%s", nfrom);
                snprintf(m->to, sizeof(m->to), "%s", nto);
                snprintf(m->subject, sizeof(m->subject), "%s", subj);
                m->size = sz;
                struct stat st;
                m->when = (stat(file, &st) == 0) ? st.st_mtime : time(NULL);
                m->last_sent = time(NULL);
            }
            pthread_mutex_unlock(&msg_lock);
        }
        closedir(d);
    }
    closedir(sd);
}

/* ---------------- Router ---------------- */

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
    write_be32(pkt + 28, 0x57494e4cu);   /* "WINL" */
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
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&router_addr, sizeof(router_addr)) != 0) {
        close(fd);
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    router_socket = fd;
}

static void send_heartbeat(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *bd = __DATE__;
    int bmonth = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(bd, months + i * 3, 3)) { bmonth = i + 1; break; }
    char info[96];
    snprintf(info, sizeof(info), "winlinkserver 1.0 %04d-%02d-%02d %s|11",
             atoi(bd + 7), bmonth, atoi(bd + 4), __TIME__);
    if (router_send(DR_TYPE_HEARTBEAT, 0, (const uint8_t *)info, strlen(info)) == 0)
        stats.heartbeat++;
}

/* Nur Calls, die bei diesem Server angemeldet sind (own) ankuendigen;
 * per CALL-Broadcast gelernte fremde Calls (own=0) dienen nur dazu, dass
 * Halter ihre Kopien an den richtigen Login-Server schicken. */
static int presence_own_contains(const char *call)
{
    char n[24];
    int found = 0;
    time_t now = time(NULL);
    normalize_call(n, sizeof(n), call);
    if (!n[0]) return 0;
    pthread_mutex_lock(&presence_lock);
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (!presence[i].call[0] || !presence[i].own) continue;
        if (now - presence[i].seen > presence_ttl) continue;
        if (!strcasecmp(presence[i].call, n)) { found = 1; break; }
    }
    pthread_mutex_unlock(&presence_lock);
    return found;
}

static void announce_presence(void)
{
    uint64_t ids[MAX_PRESENCE];
    int n = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&presence_lock);
    for (int i = 0; i < MAX_PRESENCE; i++) {
        if (!presence[i].call[0]) continue;
        if (now - presence[i].seen > presence_ttl) { presence[i].call[0] = 0; continue; }
        if (!presence[i].own) continue;
        if (n < MAX_PRESENCE) ids[n++] = presence[i].id;
    }
    pthread_mutex_unlock(&presence_lock);
    for (int base = 0; base < n; base += 500) {
        int cnt = n - base;
        if (cnt > 500) cnt = 500;
        uint8_t payload[9 + 1 + 10 * 500];
        memset(payload, 0, sizeof(payload));
        memcpy(payload, "WINL", 4);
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
        if (router_send(DR_TYPE_ROUTING, 0, payload, off) == 0)
            stats.announces++;
    }
    want_announce = 0;
}

/* ---------------- Nachrichten ueber den Router (Typ 11, mit Aufteilung) --- */

struct rx_chunk {
    int used;
    char mid[16];
    int parts, got;
    unsigned char *data;
    size_t len, cap;
    time_t when;
};
static struct rx_chunk rx[MAX_MSG];

static struct rx_chunk *rx_find(const char *mid)
{
    for (int i = 0; i < MAX_MSG; i++)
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

/* Zerlegt eine Nachricht in Chunks und schickt sie an das Gebiet. */
static void send_message_router(uint64_t dst, const char *mid,
                                const unsigned char *data, size_t len)
{
    size_t off = 0;
    int totals = (int)((len + CHUNK - 1) / CHUNK);
    if (totals == 0) totals = 1;
    for (int n = 1; n <= totals; n++) {
        size_t take = len - off;
        if (take > CHUNK) take = CHUNK;
        uint8_t payload[DR_HEADER_LEN + 64 + CHUNK];
        int hl = snprintf((char *)payload, sizeof(payload), "MSG %s %d %d %zu\r\n",
                          mid, n, totals, take);
        memcpy(payload + hl, data + off, take);
        if (router_send(DR_TYPE_WINLINK, dst, payload, (size_t)hl + take) != 0) {
            stats.bad++;
            return;
        }
        off += take;
        stats.chunks++;
    }
    stats.forwarded++;
}

static struct message *find_message_locked(const char *mid)
{
    for (int i = 0; i < MAX_MSG; i++)
        if (messages[i].used && !strcmp(messages[i].mid, mid))
            return &messages[i];
    return NULL;
}

static int message_exists(const char *mid)
{
    pthread_mutex_lock(&msg_lock);
    int ok = find_message_locked(mid) != NULL;
    pthread_mutex_unlock(&msg_lock);
    return ok;
}

static void send_picked(const char *mid)
{
    char payload[64];
    int n = snprintf(payload, sizeof(payload), "PICKED %s\r\n", mid);
    if (n > 0)
        router_send(DR_TYPE_WINLINK, 0, (const uint8_t *)payload, (size_t)n);
}

static void send_presence_call(const char *call)
{
    char payload[64];
    int n = snprintf(payload, sizeof(payload), "CALL %s\r\n", call);
    if (n > 0)
        router_send(DR_TYPE_WINLINK, 0, (const uint8_t *)payload, (size_t)n);
}

/* Nachricht an das Router-Ziel (Rufzeichen-Route) schicken (chunked). */
static void send_message_to_call(const char *call, const char *mid,
                                 const unsigned char *data, size_t len)
{
    char norm[24];
    normalize_call(norm, sizeof(norm), call);
    if (!norm[0]) return;
    send_message_router(call_id(norm), mid, data, len);
}

/* Alle lokal gespeicherten Nachrichten fuer dieses Call an die Route schicken. */
static void push_messages_for_call(const char *call)
{
    char norm[24];
    normalize_call(norm, sizeof(norm), call);
    if (!norm[0]) return;
    for (int i = 0; i < MAX_MSG; i++) {
        char mid[24] = "", to[24] = "";
        int used = 0;
        pthread_mutex_lock(&msg_lock);
        if (messages[i].used && !strcasecmp(messages[i].to, norm)) {
            snprintf(mid, sizeof(mid), "%s", messages[i].mid);
            snprintf(to, sizeof(to), "%s", messages[i].to);
            used = 1;
        }
        pthread_mutex_unlock(&msg_lock);
        if (!used) continue;
        char file[400];
        spool_path(file, sizeof(file), to, mid, ".msg");
        FILE *f = fopen(file, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        unsigned char *data = malloc((size_t)(sz > 0 ? sz : 1));
        if (!data) { fclose(f); continue; }
        size_t rn = fread(data, 1, (size_t)(sz > 0 ? sz : 0), f);
        fclose(f);
        send_message_to_call(norm, mid, data, rn);
        free(data);
    }
}

/* Neue Nachricht speichern; wenn das Ziel gerade Presence hat, Kopie schicken. */
static void store_and_maybe_push(const char *mid, const char *from, const char *to,
                                 const char *subject, const unsigned char *data, size_t len)
{
    char nto[24];
    normalize_call(nto, sizeof(nto), to);
    if (!nto[0]) return;
    int existed = message_exists(mid);
    msg_store(mid, from, nto, subject, (const char *)data, len);
    if (!existed && presence_contains(nto))
        send_message_to_call(nto, mid, data, len);
}

static void handle_winlink(const uint8_t *p, size_t len)
{
    if (len > 5 && !memcmp(p, "CALL ", 5)) {
        char buf[64];
        size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, p, n); buf[n] = 0;
        char call[24] = "";
        if (sscanf(buf + 5, "%23s", call) == 1) {
            presence_add(call, 0);
            push_messages_for_call(call);
        }
        return;
    }
    if (len > 7 && !memcmp(p, "PICKED ", 7)) {
        char buf[64];
        size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, p, n); buf[n] = 0;
        char mid[24] = "";
        if (sscanf(buf + 7, "%23s", mid) == 1) {
            if (message_exists(mid)) {
                msg_delete(mid);
                stats.deleted++;
            }
        }
        return;
    }
    if (len > 4 && !memcmp(p, "MSG ", 4)) {
        char hdr[128];
        const uint8_t *nl = memchr(p, '\n', len);
        if (!nl) return;
        size_t hl = (size_t)(nl - p);
        if (hl >= sizeof(hdr)) return;
        memcpy(hdr, p, hl); hdr[hl] = 0;
        char mid[24] = "";
        int part = 0, totals = 0;
        size_t plen = 0;
        if (sscanf(hdr + 4, "%23s %d %d %zu", mid, &part, &totals, &plen) != 4)
            return;
        if (tombstone_contains(mid)) {
            /* Schon abgeholt/geloescht: den Haltern per PICKED sagen, dass
             * sie ihre Kopie ebenfalls entfernen sollen; sonst push-n sie
             * die Nachricht bei jedem CALL erneut an. */
            send_picked(mid);
            return;
        }
        const uint8_t *body = nl + 1;
        size_t avail = len - hl - 1;
        if (plen > avail) plen = avail;

        struct rx_chunk *c = rx_find(mid);
        if (!c) {
            for (int i = 0; i < MAX_MSG; i++)
                if (!rx[i].used) { c = &rx[i]; break; }
            if (!c) return;
            memset(c, 0, sizeof(*c));
            c->used = 1;
            snprintf(c->mid, sizeof(c->mid), "%s", mid);
            c->parts = totals;
        }
        rx_append(c, body, plen);
        c->got++;
        if (c->got >= c->parts && c->parts == totals) {
            char from[24] = "", to[24] = "", subj[128] = "";
            parse_header((const char *)c->data, c->len, "From", from, sizeof(from));
            parse_header((const char *)c->data, c->len, "To", to, sizeof(to));
            parse_header((const char *)c->data, c->len, "Subject", subj, sizeof(subj));
            /* Kopie nur annehmen, wenn das Ziel hier angemeldet ist (Login-Server) */
            if (presence_own_contains(to) && !message_exists(mid)) {
                msg_store(mid, from, to, subj, (const char *)c->data, c->len);
                stats.received++;
            } else {
                stats.bad++;
            }
            free(c->data);
            memset(c, 0, sizeof(*c));
        }
        return;
    }
}

/* ---------------- B2F-Sitzung (Telnet) ---------------- */

struct sockio {
    int fd;
    unsigned char buf[2048];
    size_t len, pos;
};

static int sio_byte(struct sockio *s)
{
    if (s->pos >= s->len) {
        ssize_t n = recv(s->fd, s->buf, sizeof(s->buf), 0);
        if (n <= 0) return -1;
        s->len = (size_t)n;
        s->pos = 0;
    }
    return s->buf[s->pos++];
}

static int sio_peek(struct sockio *s)
{
    if (s->pos >= s->len) {
        ssize_t n = recv(s->fd, s->buf, sizeof(s->buf), 0);
        if (n <= 0) return -1;
        s->len = (size_t)n;
        s->pos = 0;
    }
    return s->buf[s->pos];
}

static int sio_line(struct sockio *s, char *out, size_t cap)
{
    /* B2F begrenzt Zeilen mit CR (\r), manche Clients senden CRLF.
     * Beides akzeptieren: bei CR abbrechen, ein folgendes LF schlucken. */
    size_t i = 0;
    int seen_cr = 0;
    for (;;) {
        int c = sio_byte(s);
        if (c < 0) return -1;
        if (c == '\r') { seen_cr = 1; break; }
        if (c == '\n') {
            if (i == 0 && !seen_cr) continue;   /* fuehrendes LF */
            break;
        }
        if (i + 1 < cap) out[i++] = (char)c;
    }
    if (seen_cr) {
        /* schlucken eines unmittelbar folgenden LF */
        if (s->pos < s->len) {
            if (s->buf[s->pos] == '\n') s->pos++;
        }
    }
    out[i] = 0;
    return 0;
}

static int sio_write(int fd, const char *str)
{
    size_t len = strlen(str);
    return send(fd, str, len, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

/* Liest einen komprimierten Block (SOH ... EOT) und liefert die Rohdaten. */
static int b2f_read_block(struct sockio *s, const char *expect_title,
                          unsigned char **out, size_t *outlen)
{
    int c = sio_byte(s);
    if (c != 0x01) return -1;              /* SOH */
    int hl = sio_byte(s);
    if (hl < 0) return -1;
    char title[256] = "";
    int tl = 0;
    for (;;) {
        c = sio_byte(s);
        if (c < 0) return -1;
        if (c == 0) break;
        if (tl + 1 < (int)sizeof(title)) title[tl++] = (char)c;
    }
    title[tl] = 0;
    char offset[16] = "";
    int ol = 0;
    for (;;) {
        c = sio_byte(s);
        if (c < 0) return -1;
        if (c == 0) break;
        if (ol + 1 < (int)sizeof(offset)) offset[ol++] = (char)c;
    }
    offset[ol] = 0;
    (void)hl;
    (void)expect_title;

    unsigned char *data = NULL;
    size_t cap = 0, len = 0;
    unsigned sum = 0;
    for (;;) {
        c = sio_byte(s);
        if (c < 0) { free(data); return -1; }
        if (c == 0x02) {                    /* STX: Block */
            int bl = sio_byte(s);
            if (bl < 0) { free(data); return -1; }
            if (bl == 0) bl = 256;
            for (int i = 0; i < bl; i++) {
                int b = sio_byte(s);
                if (b < 0) { free(data); return -1; }
                if (len + 1 > cap) {
                    size_t nc = cap ? cap * 2 : 4096;
                    unsigned char *nb = realloc(data, nc);
                    if (!nb) { free(data); return -1; }
                    data = nb; cap = nc;
                }
                data[len++] = (unsigned char)b;
                sum = (sum + (unsigned)b) % 256;
            }
        } else if (c == 0x04) {             /* EOT: Ende + Pruefsumme */
            int cs = sio_byte(s);
            if (cs < 0) { free(data); return -1; }
            sum = (sum + (unsigned)cs) % 256;
            if (sum != 0) { free(data); return -1; }
            break;
        } else {
            free(data);
            return -1;
        }
    }
    *out = data;
    *outlen = len;
    return 0;
}

static int b2f_write_block(int fd, const char *title, const unsigned char *data,
                           size_t len)
{
    char hdr[300];
    int hl = snprintf(hdr, sizeof(hdr), "%c%c%s%c" "0" "%c",
                      0x01, (int)(strlen(title) + 3), title, 0, 0);
    if (sio_write(fd, "") != 0) {}
    if (send(fd, hdr, (size_t)hl, MSG_NOSIGNAL) != hl) return -1;

    unsigned sum = 0;
    size_t off = 0;
    while (off < len) {
        size_t take = len - off;
        if (take > 255) take = 255;
        unsigned char blk[257];
        blk[0] = 0x02;
        blk[1] = (unsigned char)(take == 256 ? 0 : take);
        memcpy(blk + 2, data + off, take);
        for (size_t i = 0; i < take; i++) sum = (sum + data[off + i]) % 256;
        if (send(fd, blk, take + 2, MSG_NOSIGNAL) != (ssize_t)(take + 2)) return -1;
        off += take;
    }
    unsigned char end[2] = { 0x04, (unsigned char)((256 - sum) % 256) };
    return send(fd, end, 2, MSG_NOSIGNAL) == 2 ? 0 : -1;
}

/* Vorschlaege lesen, bis F> (Liste) oder FF/FQ; liefert Anzahl. */
struct proposal {
    char mid[96];
    long size, comp;
};

static int b2f_read_proposals(struct sockio *s, struct proposal *props, int max,
                              int *quit, int *no_msgs)
{
    int n = 0;
    *quit = 0; *no_msgs = 0;
    for (;;) {
        char line[512];
        if (sio_line(s, line, sizeof(line)) != 0) return -1;
        if (!strncmp(line, "F>", 2)) return n;
        if (!strcmp(line, "FF")) { *no_msgs = 1; return n; }
        if (!strcmp(line, "FQ")) { *quit = 1; return n; }
        if (line[0] != 'F') continue;
        if (line[1] != 'C' && line[1] != 'D' && line[1] != 'A' && line[1] != 'B')
            continue;
        char typ[4] = "";
        struct proposal p;
        memset(&p, 0, sizeof(p));
        if (sscanf(line + 3, "%3s %95s %ld %ld", typ, p.mid, &p.size, &p.comp) >= 3) {
            if (n < max) props[n++] = p;
        }
    }
}

static void msg_base_mid(const char *mid, char *out, size_t cap)
{
    size_t i = 0;
    while (mid[i] && mid[i] != '@' && i + 1 < cap) { out[i] = mid[i]; i++; }
    out[i] = 0;
}

/* Bereits vom Relay-Peer geholte MIDs (verhindert erneutes Einspeisen). */
#define MAX_RELAY_SEEN 8192
static char relay_seen[MAX_RELAY_SEEN][24];
static int relay_seen_count;

static int relay_seen_contains(const char *mid)
{
    for (int i = 0; i < relay_seen_count; i++)
        if (!strcmp(relay_seen[i], mid)) return 1;
    return 0;
}

static void relay_seen_add(const char *mid)
{
    if (relay_seen_contains(mid)) return;
    if (relay_seen_count >= MAX_RELAY_SEEN) {
        memmove(relay_seen[0], relay_seen[MAX_RELAY_SEEN / 2],
                sizeof(relay_seen[0]) * (size_t)(MAX_RELAY_SEEN / 2));
        relay_seen_count = MAX_RELAY_SEEN / 2;
    }
    snprintf(relay_seen[relay_seen_count++], 24, "%s", mid);
    char path[340];
    snprintf(path, sizeof(path), "%s/relay_seen", spool_dir);
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%s\n", mid); fclose(f); }
}

static void relay_seen_load(void)
{
    char path[340];
    snprintf(path, sizeof(path), "%s/relay_seen", spool_dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f) && relay_seen_count < MAX_RELAY_SEEN) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (l) snprintf(relay_seen[relay_seen_count++], 24, "%s", line);
    }
    fclose(f);
}

static void *client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    stats.clients++;
    struct sockio s;
    memset(&s, 0, sizeof(s));
    s.fd = fd;

    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    char call[24] = "", pass[64] = "", line[512];

    sio_write(fd, "Callsign :\r");
    if (sio_line(&s, call, sizeof(call)) != 0) goto done;
    sio_write(fd, "Password :\r");
    if (sio_line(&s, pass, sizeof(pass)) != 0) goto done;
    if (strcmp(pass, client_password) != 0) {
        sio_write(fd, "*** Login failed\r");
        goto done;
    }
    stats.sessions++;

    /* RMS-Relay-Peer erkennen: Callsign endet auf -R (oder 8-stellig ...R/T/L) */
    int relay_peer = 0;
    char login_call[24];
    normalize_call(login_call, sizeof(login_call), call);
    size_t cl = strlen(login_call);
    while (cl && (login_call[cl - 1] == '\r' || login_call[cl - 1] == '\n' ||
                  login_call[cl - 1] == ' ')) login_call[--cl] = 0;
    if (cl > 2 && !strcasecmp(login_call + cl - 2, "-R")) {
        relay_peer = 1;
        login_call[cl - 2] = 0;
    } else if (cl == 8 && !strchr(login_call, '-')) {
        char last = (char)toupper((unsigned char)login_call[7]);
        if (last == 'R' || last == 'T' || last == 'L') {
            relay_peer = 1;
            login_call[7] = 0;
        }
    }
    if (verbose) fprintf(stderr, "winlinkserver: client %s connected%s\n", call,
                         relay_peer ? " (Relay-Peer)" : "");
    if (!relay_peer) {
        presence_add(login_call, 1);
        /* Erst die Route ankuendigen, dann den CALL-Broadcast schicken:
         * sonst antworten andere Server mit MSG, bevor der Router das Ziel
         * kennt, und die Kopie geht als "kein Weg" verloren. */
        announce_presence();
        send_presence_call(login_call);
    }

    /* Handshake als Server (master) */
    if (relay_peer) {
        sio_write(fd, ";WL2K-Radio_Network\r");
        sio_write(fd, "[WL2K-1.0-B2FWIHM$]\r");
    } else {
        /* Kein ;FW: - sonst gilt der Server beim Client als P2P-Knoten
         * und dieser bietet nur Mails an genau dieses Rufzeichen an. */
        sio_write(fd, "[WL2K-1.0-B2FWIHJM$]\r");
    }
    char greet[160];
    snprintf(greet, sizeof(greet), "; %s DE %s (%s)>\r", call, my_call, my_locator);
    sio_write(fd, greet);

    /* Client-Handshake lesen, bis eine Zeile mit '>' endet oder der
     * naechste Buchstabe ein 'F' ist (Beginn der Vorschlaege, wie in
     * wl2k-go: dort wird das erste Zeichen nur angeschaut). */
    for (;;) {
        int c = sio_peek(&s);
        if (c < 0) goto done;
        if (c == 'F') break;
        if (sio_line(&s, line, sizeof(line)) != 0) goto done;
        size_t l = strlen(line);
        if (l && line[l - 1] == '>') break;
    }

    for (;;) {
        struct proposal props[64];
        int quit = 0, no_msgs = 0;
        int n = b2f_read_proposals(&s, props, 64, &quit, &no_msgs);
        if (n < 0 || quit) break;
        if (n > 0) {
            /* alle annehmen */
            char ans[80];
            ans[0] = 0;
            strcat(ans, "FS ");
            for (int i = 0; i < n; i++) strcat(ans, "+");
            strcat(ans, "\r");
            sio_write(fd, ans);
            for (int i = 0; i < n; i++) {
                unsigned char *comp = NULL;
                size_t clen = 0;
                if (b2f_read_block(&s, "", &comp, &clen) != 0) break;
                unsigned char *msg = NULL;
                size_t mlen = 0;
                if (lzhuf_decompress(comp, clen, 1, &msg, &mlen) == 0) {
                    char from[24] = "", to[24] = "", subj[128] = "";
                    parse_header((const char *)msg, mlen, "From", from, sizeof(from));
                    parse_header((const char *)msg, mlen, "To", to, sizeof(to));
                    parse_header((const char *)msg, mlen, "Subject", subj, sizeof(subj));
                    if (verbose)
                        fprintf(stderr, "winlinkserver: %s -> %s (%s)\n",
                                from, to, subj);
                    char bmid[24];
                    msg_base_mid(props[i].mid, bmid, sizeof(bmid));
                    store_and_maybe_push(bmid, from, to, subj, msg, mlen);
                    free(msg);
                }
                free(comp);
            }
        }
        if (quit) break;

        /* eigene Vorschlaege: gespeicherte Nachrichten an diesen Client */
        int offered = 0, idx[16];
        char offers[2048];
        size_t ol = 0;
        for (int i = 0; i < MAX_MSG && offered < 16; i++) {
            if (!messages[i].used) continue;
            if (relay_peer) continue;
            if (strcasecmp(messages[i].to, login_call)) continue;
            char file[320];
            spool_path(file, sizeof(file), messages[i].to, messages[i].mid, ".msg");
            FILE *f = fopen(file, "rb");
            if (!f) continue;
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            unsigned char *data = malloc((size_t)sz);
            size_t rn = fread(data, 1, (size_t)sz, f);
            fclose(f);
            uint8_t *comp = NULL; size_t cn = 0;
            if (lzhuf_compress(data, rn, 1, &comp, &cn) != 0) { free(data); continue; }
            ol += (size_t)snprintf(offers + ol, sizeof(offers) - ol,
                                   "FC EM %s %zu %zu 0\r",
                                   messages[i].mid, rn, cn);
            free(data);
            free(comp);
            idx[offered++] = i;
            if (ol > sizeof(offers) - 200) break;
        }
        if (offered > 0) {
            if (send(fd, offers, ol, MSG_NOSIGNAL) != (ssize_t)ol) break;
            unsigned psum = 0;
            for (size_t i = 0; i < ol; i++)
                psum = (psum + (unsigned char)offers[i]) & 0xffu;
            char fend[16];
            snprintf(fend, sizeof(fend), "F> %02X\r", (256u - psum) & 0xffu);
            sio_write(fd, fend);
            if (sio_line(&s, line, sizeof(line)) != 0) break;
            if (strncmp(line, "FS ", 3)) break;
            for (int k = 0; k < offered; k++) {
                if (line[3 + k] != '+') continue;
                struct message *m = &messages[idx[k]];
                char file[320];
                spool_path(file, sizeof(file), m->to, m->mid, ".msg");
                FILE *f = fopen(file, "rb");
                if (!f) continue;
                fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
                unsigned char *data = malloc((size_t)sz);
                size_t rn = fread(data, 1, (size_t)sz, f);
                fclose(f);
                uint8_t *comp = NULL; size_t cn = 0;
                if (lzhuf_compress(data, rn, 1, &comp, &cn) == 0) {
                    if (b2f_write_block(fd, m->subject, comp, cn) != 0) {
                        free(comp); free(data);
                        break;
                    }
                    char smid[24];
                    snprintf(smid, sizeof(smid), "%s", m->mid);
                    msg_delete(smid);
                    send_picked(smid);
                }
                free(comp);
                free(data);
            }
        } else {
            sio_write(fd, no_msgs ? "FQ\r" : "FF\r");
            if (no_msgs) break;
        }
    }
done:
    stats.clients--;
    close(fd);
    if (verbose) fprintf(stderr, "winlinkserver: client weg\n");
    return NULL;
}

/* ---------------- RMS-Relay-Peer Poller ---------------- */

static int relay_dial(const char *host, int port, int timeout_s)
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
    int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (r < 0 && errno == EINPROGRESS) {
        struct pollfd pfd = { fd, POLLOUT, 0 };
        r = poll(&pfd, 1, timeout_s * 1000);
        if (r > 0) {
            int soerr = 0;
            socklen_t sl = sizeof(soerr);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
            r = soerr ? -1 : 0;
        } else {
            r = -1;
        }
    }
    if (r != 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static void relay_poll_peer(const char *spec)
{
    char host[128];
    const char *colon = strrchr(spec, ':');
    if (!colon || (size_t)(colon - spec) >= sizeof(host)) return;
    memcpy(host, spec, (size_t)(colon - spec));
    host[colon - spec] = 0;
    int port = atoi(colon + 1);
    if (port <= 0) return;

    int fd = relay_dial(host, port, 10);
    if (fd < 0) {
        if (verbose) fprintf(stderr, "winlinkserver: peer %s nicht erreichbar\n", spec);
        return;
    }
    struct sockio s;
    memset(&s, 0, sizeof(s));
    s.fd = fd;
    char line[512];
    char relay_call[24];
    if (strlen(my_call) < 7) snprintf(relay_call, sizeof(relay_call), "%s-R", my_call);
    else snprintf(relay_call, sizeof(relay_call), "%sR", my_call);

    int got_call = 0, got_pass = 0, ok = 0;
    char peer_call[32] = "";
    for (;;) {
        if (sio_line(&s, line, sizeof(line)) != 0) goto out;
        if (verbose) fprintf(stderr, "winlinkserver: %s < %s\n", spec, line);
        if (!strncasecmp(line, "Callsign :", 10)) {
            sio_write(fd, relay_call);
            sio_write(fd, "\r");
            got_call = 1;
            continue;
        }
        if (!strncasecmp(line, "Password :", 10)) {
            sio_write(fd, client_password);
            sio_write(fd, "\r");
            got_pass = 1;
            continue;
        }
        if (!strncasecmp(line, ";PQ:", 4)) {
            if (verbose) fprintf(stderr, "winlinkserver: peer %s verlangt Secure Login, uebersprungen\n", spec);
            goto out;
        }
        if (got_call && got_pass) {
            char *de = strstr(line, " DE ");
            if (de) {
                de += 4;
                size_t i = 0;
                while (de[i] && de[i] != ' ' && de[i] != '(' && de[i] != '>' && i + 1 < sizeof(peer_call)) {
                    peer_call[i] = de[i];
                    i++;
                }
                peer_call[i] = 0;
            }
            size_t ll = strlen(line);
            if (ll && line[ll - 1] == '>') { ok = 1; break; }
        }
    }
    if (!ok) goto out;
    if (!peer_call[0]) snprintf(peer_call, sizeof(peer_call), "RMS");

    sio_write(fd, ";FR:\r");
    sio_write(fd, ";WL2K-Radio_Network\r");
    sio_write(fd, "[RMS Relay-1.0-B2FWIHM$]\r");
    snprintf(line, sizeof(line), "; %s DE %s (%s)\r", peer_call, my_call, my_locator);
    sio_write(fd, line);
    if (verbose) fprintf(stderr, "winlinkserver: %s Relay-Session als %s gestartet\n", spec, relay_call);

    /* Wir haben keine ausgehenden Vorschlaege */
    sio_write(fd, "FF\r");

    for (;;) {
        struct proposal props[64];
        int quit = 0, no_msgs = 0;
        int n = b2f_read_proposals(&s, props, 64, &quit, &no_msgs);
        if (n < 0) break;
        if (quit) { sio_write(fd, "FQ\r"); break; }
        if (n > 0) {
            char ans[96];
            int o = snprintf(ans, sizeof(ans), "FS ");
            int accept[64];
            for (int i = 0; i < n; i++) {
                accept[i] = 1;
                char bm[24];
                msg_base_mid(props[i].mid, bm, sizeof(bm));
                if (relay_seen_contains(bm)) accept[i] = 0;
                ans[o++] = accept[i] ? '+' : '-';
                if (o >= (int)sizeof(ans) - 2) break;
            }
            ans[o++] = '\r';
            ans[o] = 0;
            sio_write(fd, ans);
            for (int i = 0; i < n; i++) {
                if (!accept[i]) continue;
                unsigned char *comp = NULL;
                size_t clen = 0;
                if (b2f_read_block(&s, "", &comp, &clen) != 0) { free(comp); break; }
                unsigned char *msg = NULL;
                size_t mlen = 0;
                if (lzhuf_decompress(comp, clen, 1, &msg, &mlen) == 0) {
                    char from[24] = "", to[24] = "", subj[128] = "";
                    parse_header((const char *)msg, mlen, "From", from, sizeof(from));
                    parse_header((const char *)msg, mlen, "To", to, sizeof(to));
                    parse_header((const char *)msg, mlen, "Subject", subj, sizeof(subj));
                    char bm[24];
                    msg_base_mid(props[i].mid, bm, sizeof(bm));
                    if (verbose)
                        fprintf(stderr, "winlinkserver: %s -> %s (mid %s, %s)\n", from, to, bm, subj);
                    int for_oe = !relay_prefix[0] ||
                        !strncasecmp(to, relay_prefix, strlen(relay_prefix));
                    if (for_oe) {
                        store_and_maybe_push(bm, from, to, subj, msg, mlen);
                        stats.received++;
                        relay_seen_add(bm);
                    } else if (verbose) {
                        fprintf(stderr, "winlinkserver: %s nicht fuer Gebiet %s, verworfen\n", to, relay_prefix);
                    }
                    free(msg);
                }
                free(comp);
            }
            sio_write(fd, "FF\r");
            continue;
        }
        if (no_msgs) {
            sio_write(fd, "FQ\r");
            break;
        }
    }
    if (verbose) fprintf(stderr, "winlinkserver: %s Session beendet\n", spec);
out:
    close(fd);
}

static int peer_is_self(const char *call, const char *spec)
{
    if (call && call[0] && !strcasecmp(call, my_call)) return 1;
    const char *colon = strrchr(spec, ':');
    if (!colon) return 0;
    int port = atoi(colon + 1);
    char host[128];
    size_t hl = (size_t)(colon - spec);
    if (hl >= sizeof(host)) return 0;
    memcpy(host, spec, hl);
    host[hl] = 0;
    if (port == (int)listen_port &&
        (!strcasecmp(host, "127.0.0.1") || !strcasecmp(host, "localhost") ||
         !strcmp(host, "::1")))
        return 1;
    return 0;
}

static void load_peers_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' ||
                     line[l - 1] == ' ' || line[l - 1] == '\t')) line[--l] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        /* Format: host:port   oder   CALLSIGN host:port  */
        char call[24] = "";
        char *spec = p;
        char *sp = strpbrk(p, " \t");
        if (sp) {
            *sp = 0;
            snprintf(call, sizeof(call), "%s", p);
            spec = sp + 1;
            while (*spec == ' ' || *spec == '\t') spec++;
            char *sp2 = strpbrk(spec, " \t");
            if (sp2) *sp2 = 0;
        }
        if (!strchr(spec, ':') || peer_count >= MAX_PEERS) continue;
        if (peer_is_self(call, spec)) {
            if (verbose) fprintf(stderr, "winlinkserver: Peer %s (%s) ist eigener Standort, uebersprungen\n", spec, call);
            continue;
        }
        snprintf(peer_specs[peer_count], sizeof(peer_specs[0]), "%s", spec);
        snprintf(peer_calls[peer_count], sizeof(peer_calls[0]), "%s", call);
        peer_count++;
    }
    fclose(f);
}

static void *relay_poll_thread(void *arg)
{
    (void)arg;
    while (keep_running) {
        for (int i = 0; i < peer_count && keep_running; i++)
            relay_poll_peer(peer_specs[i]);
        for (int t = 0; t < poll_interval && keep_running; t++)
            sleep(1);
    }
    return NULL;
}

/* ---------------- API ---------------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"winlinkserver\",\"version\":\"1.0\"");
        webapi_addf(b, ",\"uptime\":%ld,\"call\":", (long)(time(NULL) - started_at));
        webapi_str(b, my_call);
        webapi_add(b, ",\"router_connected\":");
        webapi_add(b, router_socket >= 0 ? "true" : "false");
        webapi_addf(b, ",\"presence\":%d,\"presence_ttl\":%d,\"stored\":",
                    presence_count(), presence_ttl);
        webapi_addf(b, "%lu,\"forwarded\":%lu,\"received\":%lu,\"deleted\":%lu",
                    stats.stored, stats.forwarded, stats.received, stats.deleted);
        webapi_addf(b, ",\"heartbeat\":%lu,\"announces\":%lu,\"chunks\":%lu,\"bad\":%lu",
                    stats.heartbeat, stats.announces, stats.chunks, stats.bad);
        webapi_addf(b, ",\"ids_sent\":%lu,\"ids_received\":%lu,\"requested\":%lu,"
                    "\"served\":%lu,\"sync\":%d",
                    stats.ids_sent, stats.ids_received, stats.requested,
                    stats.served, sync_interval);
        webapi_addf(b, ",\"expired\":%lu,\"max_age_hours\":%ld,\"cleanup\":%d,"
                    "\"tombstone_age_hours\":%ld",
                    stats.expired, (long)(max_message_age / 3600),
                    cleanup_interval, (long)(tombstone_age / 3600));
        webapi_addf(b, ",\"axudp\":%s,\"axport\":%u,\"axsessions\":%d}",
                    axudp_port ? "true" : "false", (unsigned)axudp_port,
                    axudp_port ? ax25_active_sessions() : 0);
        return 0;
    }
    if (!strcmp(path, "/api/messages")) {
        time_t now = time(NULL);
        webapi_add(b, "{\"messages\":[");
        int first = 1;
        for (int i = 0; i < MAX_MSG; i++) {
            if (!messages[i].used) continue;
            webapi_addf(b, "%s{\"mid\":", first ? "" : ",");
            webapi_str(b, messages[i].mid);
            webapi_add(b, ",\"from\":"); webapi_str(b, messages[i].from);
            webapi_add(b, ",\"to\":"); webapi_str(b, messages[i].to);
            webapi_add(b, ",\"subject\":"); webapi_str(b, messages[i].subject);
            webapi_addf(b, ",\"size\":%ld,\"ago\":%ld}", messages[i].size,
                        (long)(now - messages[i].when));
            first = 0;
        }
        webapi_add(b, "]}");
        return 0;
    }
    if (!strcmp(path, "/api/areas") || !strcmp(path, "/api/presence")) {
        webapi_add(b, "{\"presence\":[");
        int first = 1;
        time_t now = time(NULL);
        pthread_mutex_lock(&presence_lock);
        for (int i = 0; i < MAX_PRESENCE; i++) {
            if (!presence[i].call[0]) continue;
            if (now - presence[i].seen > presence_ttl) continue;
            int n = 0;
            for (int k = 0; k < MAX_MSG; k++)
                if (messages[k].used && !strcasecmp(messages[k].to, presence[i].call)) n++;
            webapi_addf(b, "%s{\"call\":", first ? "" : ",");
            webapi_str(b, presence[i].call);
            long since = presence[i].first ? (long)(now - presence[i].first)
                                            : (long)(now - presence[i].seen);
            webapi_addf(b, ",\"messages\":%d,\"age\":%ld,\"since\":%ld}",
                        n, (long)(now - presence[i].seen), since);
            first = 0;
        }
        pthread_mutex_unlock(&presence_lock);
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------------- Router-Thread ---------------- */

static void *router_thread(void *arg)
{
    (void)arg;
    time_t last_hb = 0, last_ann = 0, last_try = 0, last_cleanup = 0;
    while (keep_running) {
        time_t now = time(NULL);
        if (cleanup_interval > 0 && now - last_cleanup >= cleanup_interval) {
            last_cleanup = now;
            cleanup_messages();
        }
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
            announce_presence();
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
            if (n >= DR_HEADER_LEN && memcmp(buf, "DRTR", 4) == 0) {
                uint32_t plen = read_be32(buf + 48);
                if (buf[5] == DR_TYPE_WINLINK && plen <= (uint32_t)(n - DR_HEADER_LEN))
                    handle_winlink(buf + DR_HEADER_LEN, plen);
            }
        } else {
            struct timespec ts = { 0, 200 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

/* ---------------- main ---------------- */

static void ax25_client_spawn(int fd, const char *peer_call, void *user)
{
    (void)user;
    if (verbose) fprintf(stderr, "winlinkserver: AX.25-Client %s verbunden\n", peer_call);
    pthread_t t;
    if (pthread_create(&t, NULL, client_thread, (void *)(intptr_t)fd) == 0)
        pthread_detach(t);
    else
        close(fd);
}

static void usage(const char *p)
{
    printf("%s - Winlink-Gateway mit Store-and-Forward (DRTR Typ %d)\n\n"
           "  --router <host:port>  Router (Vorgabe 127.0.0.1:4500)\n"
           "  --port <n>            Telnet-Port fuer Clients (Vorgabe 8772)\n"
           "  --api <port>          Web-API (Vorgabe 8011, 0 = aus)\n"
           "  --spool <verz>        Speicherordner (Vorgabe /var/spool/winlinkserver)\n"
           "  --call <ruf>          eigener Ruf (Vorgabe OE3MUC)\n"
           "  --locator <maiden>    Locator fuer die Begruessung (JN78RK)\n"
           "  --client-pass <pw>    Passwort fuer Clients (Vorgabe CMSTelnet)\n"
           "  --presence-ttl <min>  Online-Presence-TTL in Minuten (Default 60)\n"
           "  --axudp <port>        optionaler AX.25-Zugang ueber AXUDP (UDP-Port)\n"
           "  --axcall <ruf>        eigener AX.25-Ruf (Vorgabe = --call, z.B. OE3MUC-10)\n"
           "  --sync <sek>          ID-Abgleich mit anderen Servern per IDS/REQ\n"
           "                        (Default 60, 0 = aus)\n"
           "  --max-age <stunden>   Nachrichten nach Ablauf löschen (Default 720, 0 = aus)\n"
           "  --cleanup <sek>       Cleanup-Intervall in Sekunden (Default 60)\n"
           "  --tombstone-age <std> Geloeschte MIDs nicht neu anfordern (Default 720)\n"
           "  --peer <host:port>    externer RMS-Relay-Peer (mehrfach; eigene Server via Router)\n"
           "  --poll <sek>          Poll-Intervall fuer Peers (Default 300, 0 = aus)\n"
           "  --relay-prefix <p>    Gebiets-Praefix fuer Peer-Nachrichten (Default OE)\n"
           "  --peers-file <datei>  Datei mit externen Relay-Peers (Default <programmordner>/peers.conf)\n"
           "  --verbose             Meldungen mitschreiben\n", p, DR_TYPE_WINLINK);
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();
    const char *router_spec = "127.0.0.1:4500";
    const char *peers_file = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc) router_spec = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) listen_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--api") && i + 1 < argc) api_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--spool") && i + 1 < argc)
            snprintf(spool_dir, sizeof(spool_dir), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--call") && i + 1 < argc)
            snprintf(my_call, sizeof(my_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--locator") && i + 1 < argc)
            snprintf(my_locator, sizeof(my_locator), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--client-pass") && i + 1 < argc)
            snprintf(client_password, sizeof(client_password), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--presence-ttl") && i + 1 < argc)
            presence_ttl = atoi(argv[++i]) * 60;
        else if (!strcmp(argv[i], "--area") && i + 1 < argc)
            (void)argv[++i]; /* veraltet: Gebietsrouting entfernt */
        else if (!strcmp(argv[i], "--axudp") && i + 1 < argc) axudp_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--axcall") && i + 1 < argc)
            snprintf(ax_call, sizeof(ax_call), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--sync") && i + 1 < argc)
            sync_interval = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--peer") && i + 1 < argc) {
            const char *spec = argv[++i];
            if (peer_count < MAX_PEERS && !peer_is_self("", spec)) {
                snprintf(peer_specs[peer_count], sizeof(peer_specs[0]), "%s", spec);
                peer_calls[peer_count][0] = 0;
                peer_count++;
            }
        }
        else if (!strcmp(argv[i], "--poll") && i + 1 < argc) poll_interval = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--relay-prefix") && i + 1 < argc)
            snprintf(relay_prefix, sizeof(relay_prefix), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--peers-file") && i + 1 < argc)
            peers_file = argv[++i];
        else if (!strcmp(argv[i], "--max-age") && i + 1 < argc) {
            long h = atol(argv[++i]);
            max_message_age = h > 0 ? (time_t)h * 3600 : 0;
        }
        else if (!strcmp(argv[i], "--cleanup") && i + 1 < argc)
            cleanup_interval = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tombstone-age") && i + 1 < argc) {
            long h = atol(argv[++i]);
            tombstone_age = h > 0 ? (time_t)h * 3600 : 0;
        }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "winlinkserver: unbekannte Option %s\n", argv[i]); usage(argv[0]); return 1; }
    }

    if (!peers_file) {
        static char default_peers[512];
        char exe[400] = "";
        ssize_t en = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (en > 0) {
            exe[en] = 0;
            char *slash = strrchr(exe, '/');
            if (slash) *slash = 0;
            else exe[0] = 0;
        }
        if (!exe[0]) snprintf(exe, sizeof(exe), ".");
        snprintf(default_peers, sizeof(default_peers), "%s/peers.conf", exe);
        peers_file = default_peers;
    }
    load_peers_file(peers_file);
    if (verbose && peer_count > 0)
        fprintf(stderr, "winlinkserver: %d Relay-Peer(s) aus %s\n", peer_count, peers_file);

    char host[64] = "127.0.0.1";
    unsigned port = 4500;
    const char *colon = strrchr(router_spec, ':');
    if (colon) {
        snprintf(host, sizeof(host), "%.*s", (int)(colon - router_spec), router_spec);
        port = (unsigned)atoi(colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", router_spec);
    }
    memset(&router_addr, 0, sizeof(router_addr));
    router_addr.sin_family = AF_INET;
    router_addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &router_addr.sin_addr) != 1) {
        fprintf(stderr, "winlinkserver: Router-Adresse ungueltig (numerische IPv4 noetig)\n");
        return 1;
    }

    if (pipe(sig_pipe) == 0) {
        int fl0 = fcntl(sig_pipe[0], F_GETFL, 0);
        int fl1 = fcntl(sig_pipe[1], F_GETFL, 0);
        fcntl(sig_pipe[0], F_SETFL, fl0 | O_NONBLOCK);
        fcntl(sig_pipe[1], F_SETFL, fl1 | O_NONBLOCK);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = stop_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    started_at = time(NULL);

    tombstones_load();
    spool_load();
    relay_seen_load();

    if (api_port && webapi_start("winlinkserver", api_port, api_handler) == 0)
        fprintf(stderr, "winlinkserver: Web-API auf Port %u\n", (unsigned)api_port);

    pthread_t rt;
    if (pthread_create(&rt, NULL, router_thread, NULL) == 0)
        pthread_detach(rt);

    if (peer_count > 0 && poll_interval > 0) {
        pthread_t pt;
        if (pthread_create(&pt, NULL, relay_poll_thread, NULL) == 0)
            pthread_detach(pt);
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return 1;
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_port = htons(listen_port);
    la.sin_addr.s_addr = INADDR_ANY;
    if (bind(lfd, (struct sockaddr *)&la, sizeof(la)) != 0) {
        fprintf(stderr, "winlinkserver: bind %u: %s\n", (unsigned)listen_port, strerror(errno));
        return 1;
    }
    listen(lfd, 16);
    fprintf(stderr, "winlinkserver: %s, Telnet %u, Spool %s, Presence-TTL %ds\n",
            my_call, (unsigned)listen_port, spool_dir, presence_ttl);

    if (axudp_port) {
        if (!ax_call[0]) snprintf(ax_call, sizeof(ax_call), "%s", my_call);
        ax25_set_verbose(verbose);
        if (ax25_start(axudp_port, ax_call, ax25_client_spawn, NULL) == 0)
            fprintf(stderr, "winlinkserver: AXUDP auf Port %u, AX.25-Ruf %s\n",
                    (unsigned)axudp_port, ax_call);
        else
            fprintf(stderr, "winlinkserver: AXUDP Port %u/Ruf %s fehlgeschlagen\n",
                    (unsigned)axudp_port, ax_call);
    }

    while (keep_running) {
        struct pollfd pfds[2];
        pfds[0].fd = lfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = sig_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, sig_pipe[0] >= 0 ? 2 : 1, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!keep_running) break;
        if (sig_pipe[0] >= 0 && (pfds[1].revents & POLLIN)) break;
        if (!(pfds[0].revents & POLLIN)) continue;
        struct sockaddr_in ca;
        socklen_t cl = sizeof(ca);
        int fd = accept(lfd, (struct sockaddr *)&ca, &cl);
        if (fd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, client_thread, (void *)(intptr_t)fd) == 0)
            pthread_detach(t);
        else
            close(fd);
    }
    close(lfd);
    if (router_socket >= 0) close(router_socket);
    return 0;
}
