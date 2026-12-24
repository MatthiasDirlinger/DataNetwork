/*
 * ax25conn.c - minimal AX.25 connected-mode client over the datarouter
 *
 * Speaks DRTR type 8 straight to a datarouter data interface, so no kernel
 * AX.25 stack is needed.  Connects (SABM/UA), sends I frames, prints what
 * comes back and disconnects.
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
#include <time.h>
#include <unistd.h>

#define DR_HEADER_LEN        56
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_AX25         8
#define AX25_MAX             400

static int sock = -1;
static struct sockaddr_in router;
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
static int verbose = 1;
static int raw_mode;      /* raw AX.25 over UDP (udphub) instead of DRTR */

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

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int send_frame(const uint8_t *frame, size_t len)
{
    uint8_t pkt[DR_HEADER_LEN + AX25_MAX];
    if (len > AX25_MAX) return -1;
    if (raw_mode) {
        ssize_t n = sendto(sock, frame, len, 0,
                           (struct sockaddr *)&router, sizeof(router));
        return (n == (ssize_t)len) ? 0 : -1;
    }
    memset(pkt, 0, DR_HEADER_LEN);
    pkt[0] = 'D'; pkt[1] = 'R'; pkt[2] = 'T'; pkt[3] = 'R';
    pkt[4] = DR_PROTOCOL_VERSION;
    pkt[5] = DR_TYPE_AX25;
    pkt[8] = 32;
    write_be64(pkt + 12, packet_id++);
    write_be64(pkt + 20, now_ms());
    write_be32(pkt + 28, 0x4158434Eu);            /* "AXCN" */
    write_be32(pkt + 48, (uint32_t)len);
    write_be32(pkt + 52, crc32_dr(pkt, 52));
    memcpy(pkt + DR_HEADER_LEN, frame, len);
    ssize_t n = sendto(sock, pkt, DR_HEADER_LEN + len, 0,
                       (struct sockaddr *)&router, sizeof(router));
    return (n == (ssize_t)(DR_HEADER_LEN + len)) ? 0 : -1;
}

static size_t put_call(uint8_t *p, const char *call, int ssid, int last, int cmd)
{
    for (int i = 0; i < 6; i++) {
        char c = call[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        p[i] = (uint8_t)((c ? c : ' ') << 1);
    }
    p[6] = (uint8_t)(0x60 | ((ssid & 0x0F) << 1) | (last ? 0x01 : 0x00) |
                     (cmd ? 0x80 : 0x00));
    return 7;
}

static void split_call(const char *spec, char *out, int *ssid)
{
    const char *dash = strchr(spec, '-');
    size_t n = dash ? (size_t)(dash - spec) : strlen(spec);
    if (n > 6) n = 6;
    memset(out, 0, 7);
    memcpy(out, spec, n);
    *ssid = dash ? atoi(dash + 1) : 0;
}

static uint16_t fcs16(const uint8_t *data, size_t len)
{
    uint16_t fcs = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        fcs ^= data[i];
        for (int k = 0; k < 8; k++)
            fcs = (uint16_t)((fcs & 1) ? (fcs >> 1) ^ 0x8408 : fcs >> 1);
    }
    return (uint16_t)~fcs;
}

static size_t build(uint8_t *f, const char *dst, int dssid,
                    const char *src, int sssid,
                    int command, uint8_t control, int pid, uint8_t pf,
                    const uint8_t *data, size_t dlen)
{
    size_t o = 0;
    o += put_call(f + o, dst, dssid, 0, command);
    o += put_call(f + o, src, sssid, 1, 0);
    f[o++] = (uint8_t)(control | pf);
    if ((control & 0x01) == 0) f[o++] = (uint8_t)(pid & 0xFF);
    if (dlen) { memcpy(f + o, data, dlen); o += dlen; }
    uint16_t fcs = fcs16(f, o);
    f[o++] = (uint8_t)(fcs & 0xFF);
    f[o++] = (uint8_t)(fcs >> 8);
    return o;
}

static size_t ax_addr_len(const uint8_t *f, size_t len)
{
    size_t o = 0;
    while (o + 7 <= len) {
        int last = f[o + 6] & 0x01;
        o += 7;
        if (last) break;
    }
    return o;
}

static size_t ax_payload_off(const uint8_t *f, size_t len)
{
    size_t o = ax_addr_len(f, len);
    if (o + 1 > len) return len;
    uint8_t ctl = f[o];
    int is_i = (ctl & 0x01) == 0;
    int has_pid = is_i || (ctl & 0x03) == 0x03;
    return o + 1 + (has_pid ? 1 : 0);
}

static void ax_call(const uint8_t *a, char *out, int *ssid)
{
    int n = 0;
    for (int i = 0; i < 6; i++) {
        char c = (char)(a[i] >> 1);
        if (c != ' ') out[n++] = c;
    }
    out[n] = 0;
    *ssid = (a[6] >> 1) & 0x0F;
}

static int dump_frame(const uint8_t *f, size_t len)
{
    if (len < 15) return 0;
    char dcall[8], scall[8];
    int dss = 0, sss = 0;
    ax_call(f, dcall, &dss);
    ax_call(f + 7, scall, &sss);
    if (strcmp(dcall, "OE3XVR") && strcmp(scall, "OE3XVR") &&
        strcmp(dcall, "OE3MUC") && strcmp(scall, "OE3MUC"))
        return 0;
    size_t off = 14;
    if (!(f[6] & 0x01)) {
        while (off + 7 <= len && !(f[off + 6] & 0x01)) off += 7;
        off += 7;
    }
    if (off >= len - 2) return 0;
    uint8_t ctl = f[off];
    int is_i = (ctl & 0x01) == 0;
    int has_pid = is_i || (ctl & 0x03) == 0x03;
    size_t p = off + 1 + (has_pid ? 1 : 0);
    if (p > len - 2) return 0;
    size_t n = len - 2 - p;
    uint16_t got = (uint16_t)(f[len - 2] | (f[len - 1] << 8));
    uint16_t want = fcs16(f, len - 2);
    printf("[fcs %s] %s-%d > %s-%d ctl=%02X%s",
           got == want ? "ok" : "FALSCH", scall, sss, dcall, dss, ctl,
           is_i ? " I" : "");
    if (n) {
        printf(": ");
        for (size_t i = 0; i < n; i++) {
            unsigned char c = f[p + i];
            putchar((c >= 32 && c < 127) ? c : '.');
        }
    }
    printf("\n");
    fflush(stdout);
    return is_i;
}

int main(int argc, char **argv)
{
    packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *rspec = "127.0.0.1:4770";
    const char *src_spec = "OE3MUC-10";
    const char *dst_spec = "OE3XVR";
    const char *say[16]; int nsay = 0;
    int wait_seconds = 20;
    int say_delay_ms = 2500;
    const char *wait_text = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--router") && i + 1 < argc) rspec = argv[++i];
        else if (!strcmp(argv[i], "--src") && i + 1 < argc) src_spec = argv[++i];
        else if (!strcmp(argv[i], "--dst") && i + 1 < argc) dst_spec = argv[++i];
        else if (!strcmp(argv[i], "--say") && i + 1 < argc && nsay < 16) say[nsay++] = argv[++i];
        else if (!strcmp(argv[i], "--wait") && i + 1 < argc) wait_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--axudp") && i + 1 < argc) { rspec = argv[++i]; raw_mode = 1; }
        else if (!strcmp(argv[i], "--delay") && i + 1 < argc) say_delay_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wait-text") && i + 1 < argc) wait_text = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) verbose = 0;
        else {
            fprintf(stderr, "usage: %s [--router h:p] [--src CALL-SSID] [--dst CALL] "
                            "[--say TEXT]... [--wait N]\n", argv[0]);
            return 1;
        }
    }

    char host[128]; uint16_t port = 4770;
    snprintf(host, sizeof(host), "%s", rspec);
    char *colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }

    memset(&router, 0, sizeof(router));
    router.sin_family = AF_INET;
    router.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &router.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
            fprintf(stderr, "ax25conn: bad router address %s\n", host);
            return 1;
        }
        router.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }

    char src[7], dst[7]; int sssid, dssid;
    split_call(src_spec, src, &sssid);
    split_call(dst_spec, dst, &dssid);

    uint8_t f[AX25_MAX];
    /* SABM with poll bit */
    size_t len = build(f, dst, dssid, src, sssid, 1, 0x2F, 0, 0x10, NULL, 0);
    if (verbose) printf("-> SABM %s-%d > %s-%d\n", src, sssid, dst, dssid);
    if (send_frame(f, len) != 0) { perror("send"); return 1; }

    int connected = 0, said = 0, ns_sent = 0, armed = 0;
    uint64_t next_say_at = 0;
    uint8_t vs = 0, vr = 0;   /* AX.25 send / receive sequence */
    uint64_t deadline = now_ms() + (uint64_t)wait_seconds * 1000u;
    uint64_t retry_at = now_ms() + 3000;
    int tries = 0;

    while (now_ms() < deadline) {
        struct pollfd pfd = { sock, POLLIN, 0 };
        int r = poll(&pfd, 1, 200);
        if (r > 0) {
            uint8_t buf[DR_HEADER_LEN + AX25_MAX];
            ssize_t n = recv(sock, buf, sizeof(buf), 0);
            const uint8_t *fr = NULL;
            size_t fl = 0;
            if (raw_mode) {
                fr = buf; fl = (size_t)n;
            } else if (n > DR_HEADER_LEN && !memcmp(buf, "DRTR", 4) &&
                       buf[5] == DR_TYPE_AX25) {
                fr = buf + DR_HEADER_LEN;
                fl = (size_t)n - DR_HEADER_LEN;
            }
            if (fr && fl >= 15) {
                uint8_t ctl = fr[ax_addr_len(fr, fl)];
                if (!(ctl & 0x01)) {                 /* I frame from the node */
                    uint8_t their_ns = (uint8_t)((ctl >> 1) & 0x07);
                    vr = (uint8_t)((their_ns + 1) & 0x07);
                    uint8_t rr = build(f, dst, dssid, src, sssid, 1,
                                       (uint8_t)(0x01 | (vr << 5)), 0, 0,
                                       NULL, 0);
                    send_frame(f, rr);
                }
                if (!connected) {
                    if ((ctl & 0xEF) == 0x63) {              /* UA */
                        printf("<- UA, verbunden\n");
                        connected = 1;
                    } else if ((ctl & 0xEF) == 0x0F) {       /* DM */
                        printf("<- DM (abgelehnt)\n");
                    }
                }
                dump_frame(fr, fl);
                if (connected && wait_text && !armed) {
                    size_t off2 = ax_payload_off(fr, fl);
                    char txt[AX25_MAX];
                    size_t tl = fl - 2 > off2 ? fl - 2 - off2 : 0;
                    if (tl > sizeof(txt) - 1) tl = sizeof(txt) - 1;
                    memcpy(txt, fr + off2, tl);
                    txt[tl] = 0;
                    if (strstr(txt, wait_text)) {
                        armed = 1;
                        printf("-- Prompt \"%s\" gesehen, sende jetzt\n", wait_text);
                        fflush(stdout);
                        next_say_at = now_ms() + 1200;
                    }
                } else if (connected && !wait_text && !next_say_at) {
                    armed = 1;
                    next_say_at = now_ms() + 3000;
                }
            }
        }
        if (connected && armed && next_say_at && now_ms() >= next_say_at && said < nsay) {
            next_say_at = now_ms() + (uint64_t)say_delay_ms;
            const char *t = say[said++];
            uint8_t inf[AX25_MAX];
            uint8_t icontrol = (uint8_t)((vr << 5) | (vs << 1));
            vs = (uint8_t)((vs + 1) & 0x07);
            size_t il = build(inf, dst, dssid, src, sssid, 1, icontrol, 0xF0,
                              0x00, (const uint8_t *)t, strlen(t));
            if (verbose) { printf("-> I \"%s\"\n", t); fflush(stdout); }
            send_frame(inf, il);
            ns_sent++;
        }
        if (!connected && now_ms() > retry_at && tries < 4) {
            tries++;
            retry_at = now_ms() + 3000;
            len = build(f, dst, dssid, src, sssid, 1, 0x2F, 0, 0x10, NULL, 0);
            if (verbose) printf("-> SABM (Versuch %d)\n", tries + 1);
            send_frame(f, len);
        }
    }

    if (connected) {
        len = build(f, dst, dssid, src, sssid, 1, 0x43, 0, 0x10, NULL, 0);
        if (verbose) printf("-> DISC\n");
        send_frame(f, len);
        struct pollfd pfd = { sock, POLLIN, 0 };
        if (poll(&pfd, 1, 2000) > 0) {
            uint8_t buf[DR_HEADER_LEN + AX25_MAX];
            ssize_t n = recv(sock, buf, sizeof(buf), 0);
            if (raw_mode)
                dump_frame(buf, (size_t)n);
            else if (n > DR_HEADER_LEN && buf[5] == DR_TYPE_AX25)
                dump_frame(buf + DR_HEADER_LEN, (size_t)n - DR_HEADER_LEN);
        }
    }
    close(sock);
    return connected ? 0 : 2;
}
