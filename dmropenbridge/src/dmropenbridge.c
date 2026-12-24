/*
 * dmropenbridge - OpenBridge (BrandMeister) Peer fuer den datarouter
 *
 * OpenBridge-Paket (73 Byte, UDP, Standardport 62035):
 *
 *     [0..3]   "DMRD"
 *     [4]      Sequenz
 *     [5..7]   Quelle  (24 Bit)
 *     [8..10]  Ziel    (24 Bit, Talkgroup)
 *     [11..14] Peer-Kennung (32 Bit) - beim Senden unsere
 *     [15]     Flags: 0x80 Slot 2, 0x40 Einzelruf
 *     [16..19] Stream
 *     [20..52] Nutzdaten (33 Byte, DMR-Standard)
 *     [53..72] HMAC-SHA1 des Schluessels ueber die Bytes 0..52
 *
 * Der Router bekommt DRTR Typ 32 mit 55 Byte DMRD, also ohne Signatur.
 * Umgekehrt wird aus einem DRTR-Paket das OpenBridge-Paket gebaut.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "sha1.h"
#include "webapi.h"

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_DMR          32
#define DR_ORIGIN            0x4f424452u      /* "OBDR" */

#define OBP_HEADER_LEN       53
#define OBP_PACKET_LEN       73
#define OBP_DEFAULT_PORT     62035
#define DMRD_LENGTH          55

#define HB_INTERVAL_MS       4000
#define ANNOUNCE_MS          10000
#define MAX_TGS              32

#define CALL_SLOTS           8

static uint32_t peer_id = 2323045;
static char obp_key[64] = "";
static int verbose;
static uint16_t api_port = 8033;
static uint16_t local_port;          /* --local-port, sonst frei gewaehlt */
static int router_use_tcp = 1;
static int master_socket = -1, router_socket = -1;
static struct sockaddr_in master_addr, router_addr;
static char master_text[64], router_text[64];
static time_t started_at;

static uint32_t tg_list[MAX_TGS];
static int tg_count;
static uint64_t packet_id = 1;
static uint32_t announce_seq;
static uint8_t obp_seq;

struct {
    uint64_t rx_frames, tx_frames, rx_bad, rx_hmac_fail, tx_fail;
    uint64_t announces, router_hb;
} stats;

struct call_slot {
    uint32_t src, dst;
    uint64_t frames;
    uint64_t first_ms, last_ms;
    int individual;
};
static struct call_slot calls[CALL_SLOTS];

/* ---------- kleine Helfer ---------- */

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
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t crc32_calc(const uint8_t *data, size_t length)
{
    static uint32_t table[256];
    static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < length; i++)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

static uint64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
}

static void encode_header(uint8_t *pkt, uint8_t type, uint8_t flags,
                          uint64_t src_id, uint64_t dst_id, uint32_t len)
{
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0] = 'D'; pkt[1] = 'R'; pkt[2] = 'T'; pkt[3] = 'R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = type;
    pkt[6] = flags;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, DR_ORIGIN);
    write_be64(pkt + 32, src_id);
/* Ziel ist die DMR-TG bzw. Teilnehmer-ID; der Router stellt nur an
     * Standorte zu, die dieses Ziel angekuendigt haben. */
    write_be64(pkt + 40, dst_id);
    write_be32(pkt + 48, len);
    write_be32(pkt + 52, crc32_calc(pkt, 52));
}

static int parse_addr(const char *text, struct sockaddr_in *out, int default_port)
{
    char host[128];
    const char *colon = strrchr(text, ':');
    size_t len;
    int port = default_port;
    if (!colon)
        return -1;
    len = (size_t)(colon - text);
    if (!len || len >= sizeof(host))
        return -1;
    memcpy(host, text, len);
    host[len] = 0;
    port = atoi(colon + 1);
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &out->sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);
        if (!he)
            return -1;
        memcpy(&out->sin_addr, he->h_addr, 4);
    }
    return 0;
}

/* ---------- Rufe merken ---------- */

static void call_note(uint32_t src, uint32_t dst, int individual)
{
    uint64_t now = now_ms();
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < CALL_SLOTS; i++) {
        if (calls[i].frames && calls[i].src == src && calls[i].dst == dst) {
            calls[i].frames++;
            calls[i].last_ms = now;
            calls[i].individual = individual;
            return;
        }
        if (!calls[i].frames && free_slot < 0)
            free_slot = i;
        if (calls[i].last_ms < calls[oldest].last_ms)
            oldest = i;
    }
    int i = free_slot >= 0 ? free_slot : oldest;
    calls[i].src = src;
    calls[i].dst = dst;
    calls[i].frames = 1;
    calls[i].first_ms = now;
    calls[i].last_ms = now;
    calls[i].individual = individual;
}

/* ---------- Router ---------- */

static int router_connect(void)
{
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    router_socket = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (router_socket < 0)
        return -1;
    if (router_use_tcp &&
        connect(router_socket, (struct sockaddr *)&router_addr,
                sizeof(router_addr)) < 0) {
        close(router_socket);
        router_socket = -1;
        return -1;
    }
    return 0;
}

static int router_send(uint8_t type, uint64_t src, uint64_t dst,
                       const uint8_t *payload, size_t len)
{
    uint8_t packet[DR_HEADER_LEN + 128];
    if (len > sizeof(packet) - DR_HEADER_LEN)
        return -1;
    encode_header(packet, type, 0, src, dst, (uint32_t)len);
    if (len)
        memcpy(packet + DR_HEADER_LEN, payload, len);
    ssize_t n = sendto(router_socket, packet, DR_HEADER_LEN + len, 0,
                       (struct sockaddr *)&router_addr, sizeof(router_addr));
    return n < 0 ? -1 : 0;
}

static void announce_tgs(void)
{
    if (!tg_count || router_socket < 0)
        return;
    uint8_t payload[9 + 1 + 10 * MAX_TGS];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;                       /* keine Typ-Tabelle */
    size_t offset = 9;
    payload[offset++] = (uint8_t)tg_count;
    for (int i = 0; i < tg_count; i++) {
        write_be64(payload + offset, tg_list[i]);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;
        offset += 10;
    }
    write_be32(payload, 0x4f424447u);      /* "OBDG" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    encode_header(packet, DR_TYPE_ROUTING, 0, 0, 0, (uint32_t)offset);
    write_be32(packet + 28, 0x4f424447u);
    write_be32(packet + 52, crc32_calc(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    if (sendto(router_socket, packet, DR_HEADER_LEN + offset, 0,
               (struct sockaddr *)&router_addr, sizeof(router_addr)) > 0)
        stats.announces++;
}

/* Heartbeat an den Router - mit den Typen, die diese Bruecke verarbeitet
 * (hinter "|").  Ohne Meldung bekommt ein Endpunkt keine Daten mehr. */

/* Monatsnummer aus __DATE__ ("Mmm dd yyyy"). */
static int month_from_date(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    for (int i = 0; i < 12; i++)
        if (!strncmp(__DATE__, months + i * 3, 3))
            return i + 1;
    return 1;
}

static void send_heartbeat(void)
{
    if (router_socket < 0)
        return;
    char info[64];
    snprintf(info, sizeof(info), "dmropenbridge 1.0 %04d-%02d-%02d %s|32", atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
    router_send(DR_TYPE_HEARTBEAT, 0, 0, (const uint8_t *)info, strlen(info));
}

/* ---------- OpenBridge ---------- */

/* 55 Byte DMRD -> OpenBridge-Paket mit Signatur */
static int obp_send(const uint8_t *dmrd, size_t len)
{
    if (len < DMRD_LENGTH || master_socket < 0)
        return -1;

    uint8_t packet[OBP_PACKET_LEN];
    memcpy(packet, dmrd, OBP_HEADER_LEN);
    packet[4] = obp_seq++;
    write_be32(packet + 11, peer_id);

    hmac_sha1(obp_key, strlen(obp_key), packet, OBP_HEADER_LEN, packet + OBP_HEADER_LEN);

    ssize_t n = sendto(master_socket, packet, OBP_PACKET_LEN, 0,
                       (struct sockaddr *)&master_addr, sizeof(master_addr));
    if (n != OBP_PACKET_LEN) {
        stats.tx_fail++;
        return -1;
    }
    stats.tx_frames++;
    return 0;
}

static void obp_handle(const uint8_t *packet, size_t len)
{
    if (len != OBP_PACKET_LEN || memcmp(packet, "DMRD", 4) != 0) {
        stats.rx_bad++;
        return;
    }

    if (obp_key[0]) {
        uint8_t mac[20];
        hmac_sha1(obp_key, strlen(obp_key), packet, OBP_HEADER_LEN, mac);
        if (memcmp(mac, packet + OBP_HEADER_LEN, 20) != 0) {
            stats.rx_hmac_fail++;
            if (verbose)
                fprintf(stderr, "dmropenbridge: HMAC falsch, Paket verworfen\n");
            return;
        }
    }

    uint32_t src = ((uint32_t)packet[5] << 16) | ((uint32_t)packet[6] << 8) | packet[7];
    uint32_t dst = ((uint32_t)packet[8] << 16) | ((uint32_t)packet[9] << 8) | packet[10];
    int individual = (packet[15] & 0x40) != 0;

    uint8_t dmrd[DMRD_LENGTH];
    memset(dmrd, 0, sizeof(dmrd));
    memcpy(dmrd, packet, OBP_HEADER_LEN);

    call_note(src, dst, individual);
    stats.rx_frames++;

    if (router_socket < 0)
        return;
    if (router_send(DR_TYPE_DMR, src, dst, dmrd, sizeof(dmrd)) < 0)
        stats.tx_fail++;

    if (verbose)
        fprintf(stderr, "dmropenbridge: rx src=%u dst=%u %s slot=%u\n",
                src, dst, individual ? "Einzel" : "Gruppe",
                (packet[15] & 0x80) ? 2u : 1u);
}

/* ---------- Web-API ---------- */

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/status")) {
        webapi_add(b, "{\"program\":\"dmropenbridge\",\"version\":\"1.0\",");
        webapi_addf(b, "\"build\":\"%04d-%02d-%02d %s\",",
                    atoi(__DATE__ + 7), month_from_date(), atoi(__DATE__ + 4), __TIME__);
        webapi_addf(b, "\"uptime\":%ld,", (long)(time(NULL) - started_at));
        webapi_addf(b, "\"master\":\"%s\",\"router\":\"%s\",",
                    master_text, router_text);
        webapi_addf(b, "\"peer_id\":%u,", peer_id);
        webapi_addf(b, "\"rx_frames\":%llu,\"tx_frames\":%llu,",
                    (unsigned long long)stats.rx_frames,
                    (unsigned long long)stats.tx_frames);
        webapi_addf(b, "\"rx_bad\":%llu,\"rx_hmac_fail\":%llu,\"tx_fail\":%llu,",
                    (unsigned long long)stats.rx_bad,
                    (unsigned long long)stats.rx_hmac_fail,
                    (unsigned long long)stats.tx_fail);
        webapi_addf(b, "\"talkgroups\":%d,", tg_count);
        webapi_add(b, "\"calls\":[");
        int written = 0;
        for (int i = 0; i < CALL_SLOTS; i++) {
            if (!calls[i].frames)
                continue;
            uint64_t span = calls[i].last_ms - calls[i].first_ms;
            uint64_t expect = span / 60 + 1;
            int loss = 0;
            if (expect > calls[i].frames && expect > 0)
                loss = (int)((expect - calls[i].frames) * 100 / expect);
            webapi_addf(b, "%s{\"src\":%u,\"dst\":%u,\"frames\":%llu,"
                        "\"expected\":%llu,\"loss\":%d,\"individual\":%d,"
                        "\"span\":%.1f,\"age\":%ld}",
                        written ? "," : "", calls[i].src, calls[i].dst,
                        (unsigned long long)calls[i].frames,
                        (unsigned long long)expect, loss, calls[i].individual,
                        (double)span / 1000.0,
                        (long)((now_ms() - calls[i].last_ms) / 1000));
            written++;
        }
        webapi_add(b, "]}");
        return 0;
    }
    return -1;
}

/* ---------- Start ---------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --master <host:port> --id <peer-id> --key <key> "
        "--router <host:port> [options]\n"
        "  --master   OpenBridge master (default port %d)\n"
        "  --id       peer id sent in every packet\n"
        "  --key      OpenBridge key for the HMAC-SHA1 signature\n"
        "  --router   datarouter data endpoint (default tcp)\n"
        "  --udp      router transport is UDP\n"
        "  --tg <list> talkgroups to announce (comma separated)\n"
        "  --local-port <port> bind the OpenBridge socket (for NAT/firewall)\n"
        "  --api <port> web statistics (default %u, 0 off)\n"
        "  --verbose  per frame logging\n", prog, OBP_DEFAULT_PORT, api_port);
}

int main(int argc, char **argv)
{
    const char *master_arg = NULL, *router_arg = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--master") && i + 1 < argc)
            master_arg = argv[++i];
        else if (!strcmp(argv[i], "--router") && i + 1 < argc)
            router_arg = argv[++i];
        else if (!strcmp(argv[i], "--id") && i + 1 < argc)
            peer_id = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--key") && i + 1 < argc) {
            snprintf(obp_key, sizeof(obp_key), "%s", argv[++i]);
        }
        else if (!strcmp(argv[i], "--tg") && i + 1 < argc) {
            char *list = argv[++i];
            char *p = list;
            while (*p && tg_count < MAX_TGS) {
                tg_list[tg_count++] = (uint32_t)strtoul(p, &p, 10);
                if (*p == ',') p++;
                else break;
            }
        }
        else if (!strcmp(argv[i], "--local-port") && i + 1 < argc)
            local_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--udp"))
            router_use_tcp = 0;
        else if (!strcmp(argv[i], "--api") && i + 1 < argc)
            api_port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verbose"))
            verbose = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (!master_arg || !router_arg) {
        usage(argv[0]);
        return 1;
    }
    if (!obp_key[0])
        fprintf(stderr, "dmropenbridge: warning: no --key, packets are sent "
                        "unsigned and inbound signatures are not checked\n");

    snprintf(master_text, sizeof(master_text), "%s", master_arg);
    snprintf(router_text, sizeof(router_text), "%s", router_arg);
    started_at = time(NULL);

    if (parse_addr(master_arg, &master_addr, OBP_DEFAULT_PORT) < 0 ||
        parse_addr(router_arg, &router_addr, 4500) < 0) {
        fprintf(stderr, "dmropenbridge: bad address\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    master_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (master_socket < 0) {
        perror("socket");
        return 1;
    }
    if (local_port) {
        struct sockaddr_in local;
        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(local_port);
        if (bind(master_socket, (struct sockaddr *)&local, sizeof(local)) < 0) {
            perror("bind");
            return 1;
        }
    }

    router_connect();

    char m_ip[32], r_ip[32];
    inet_ntop(AF_INET, &master_addr.sin_addr, m_ip, sizeof(m_ip));
    inet_ntop(AF_INET, &router_addr.sin_addr, r_ip, sizeof(r_ip));
    fprintf(stderr, "dmropenbridge: id %u -> %s:%u, router %s:%u\n",
            peer_id, m_ip, ntohs(master_addr.sin_port),
            r_ip, ntohs(router_addr.sin_port));

    if (api_port) {
        webapi_set_endpoints("\"/api/status\"");
        webapi_start("dmropenbridge", api_port, api_handler);
    }

    uint64_t started = now_ms();
    uint64_t next_announce = started;
    uint64_t next_router_try = started;
    uint64_t next_hb = started;

    for (;;) {
        struct pollfd pfd[2];
        int nfd = 0;
        pfd[nfd].fd = master_socket;
        pfd[nfd].events = POLLIN;
        nfd++;
        if (router_socket >= 0) {
            pfd[nfd].fd = router_socket;
            pfd[nfd].events = POLLIN;
            nfd++;
        }

        int rc = poll(pfd, (nfds_t)nfd, 200);
        uint64_t now = now_ms();

        if (rc > 0) {
            if (pfd[0].revents & POLLIN) {
                uint8_t buf[512];
                ssize_t n = recv(master_socket, buf, sizeof(buf), 0);
                if (n > 0)
                    obp_handle(buf, (size_t)n);
            }
            for (int i = 1; i < nfd; i++) {
                if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    uint8_t pkt[2048];
                    ssize_t rn = recv(router_socket, pkt, sizeof(pkt), 0);
                    if (rn <= 0) {
                        close(router_socket);
                        router_socket = -1;
                        next_router_try = now + 5000;
                        break;
                    }
                    if (rn >= (ssize_t)(DR_HEADER_LEN + DMRD_LENGTH) &&
                        memcmp(pkt, "DRTR", 4) == 0 && pkt[5] == DR_TYPE_DMR) {
                        uint32_t plen = read_be32(pkt + 48);
                        if (plen >= DMRD_LENGTH)
                            obp_send(pkt + DR_HEADER_LEN, DMRD_LENGTH);
                    }
                }
            }
        }

        if (router_socket < 0 && now >= next_router_try) {
            if (router_connect() == 0) {
                if (verbose)
                    fprintf(stderr, "dmropenbridge: router connected\n");
                next_announce = now;
            } else {
                next_router_try = now + 10000;
            }
        }

        if (now >= next_announce) {
            announce_tgs();
            next_announce = now + ANNOUNCE_MS;
        }

        if (now >= next_hb) {
            send_heartbeat();
            next_hb = now + HB_INTERVAL_MS;
        }
    }
}
