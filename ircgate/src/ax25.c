/*
 * ax25.c - minimaler AX.25-Connected-Mode-Server ueber AXUDP
 *
 * AXUDP-Datagramm = rohes AX.25-Frame inkl. 2 Byte FCS (CCITT, low byte zuerst),
 * wie beim dxlAPRS-udphub.  Wir nehmen SABM an, antworten mit UA und stellen
 * jedem Link ein socketpair bereit, dessen anderes Ende der B2F-Code als
 * normalen Client-Stream benutzt (I-Frames mit PID 0xF0).  Modulo 8, Fenster 4,
 * N1 = 256 Byte, T1 = 5 s, N2 = 10.
 */
#include "ax25.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define AXUDP_MAX_FRAME   400
#define AX25_INFO_MAX     256
#define AX25_WINDOW       4
#define AX25_T1_MS        5000
#define AX25_N2           10
#define AX25_IDLE_MS      600000
#define MAX_SESSIONS      16
#define TXBUF_SIZE        16384
#define RXBUF_SIZE        16384

struct txframe {
    int used;
    uint8_t data[AX25_INFO_MAX + 1];   /* PID + Info */
    size_t len;
};

struct session {
    int used;
    uint8_t peer[7];
    char peer_call[20];
    uint8_t digis[8][7];               /* Rueckweg-Digis (umgekehrt, H=0) */
    int ndigis;
    int sock;                          /* Ende zum Client-Thread */
    struct sockaddr_in addr;
    uint64_t last_rx_ms;
    uint8_t tx_ring[TXBUF_SIZE];
    size_t tx_head, tx_len;
    uint8_t rx_ring[RXBUF_SIZE];
    size_t rx_head, rx_len;
    struct txframe unacked[8];
    uint8_t vs, va, vr;
    uint64_t t1_deadline;
    int retries;
    int paused;
    int closing;
    uint64_t close_deadline;
};

static int ax_verbose;
static uint16_t ax_port;
static uint8_t own_addr[7];
static char own_text[20];
static int udp_fd = -1;
static ax25_session_cb session_cb;
static void *session_user;
static volatile int active_count;

static struct session sessions[MAX_SESSIONS];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static uint16_t ax25_fcs(const uint8_t *d, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++)
            crc = (uint16_t)((crc >> 1) ^ (0x8408u & (uint16_t)-(int16_t)(crc & 1u)));
    }
    return (uint16_t)~crc;
}

static int parse_call(const char *text, uint8_t addr[7], char *norm, size_t cap)
{
    memset(addr, 0x40, 6);            /* verschobene Leerzeichen */
    addr[6] = 0x61;
    size_t n = strlen(text);
    const char *dash = strchr(text, '-');
    if (dash) n = (size_t)(dash - text);
    if (n == 0 || n > 6) return -1;
    for (size_t i = 0; i < n; i++)
        addr[i] = (uint8_t)(toupper((unsigned char)text[i]) << 1);
    int ssid = 0;
    if (dash) {
        ssid = atoi(dash + 1);
        if (ssid < 0 || ssid > 15) return -1;
    }
    addr[6] = (uint8_t)(0x60 | (ssid << 1) | 0x01);
    if (norm && cap) {
        int o = 0;
        for (size_t i = 0; i < 6 && i < n && o + 1 < (int)cap; i++) norm[o++] = toupper((unsigned char)text[i]);
        if (ssid > 0 && o + 4 < (int)cap) o += snprintf(norm + o, cap - (size_t)o, "-%d", ssid);
        norm[o] = 0;
    }
    return 0;
}

static int addr_eq(const uint8_t a[7], const uint8_t b[7])
{
    if (memcmp(a, b, 6) != 0) return 0;
    return ((a[6] >> 1) & 15) == ((b[6] >> 1) & 15);
}

static void format_call(const uint8_t a[7], char *out, size_t cap)
{
    size_t o = 0;
    for (int i = 0; i < 6 && o + 1 < cap; i++) {
        uint8_t c = (uint8_t)(a[i] >> 1);
        if (c <= ' ') break;
        out[o++] = (char)c;
    }
    int ssid = (a[6] >> 1) & 15;
    if (ssid > 0 && o + 4 < cap) o += (size_t)snprintf(out + o, cap - o, "-%d", ssid);
    out[o] = 0;
}

static void put_addr(uint8_t *o, const uint8_t a[7], int last, int cr)
{
    memcpy(o, a, 6);
    o[6] = (uint8_t)(0x60 | (a[6] & 0x1E) | (last ? 0x01 : 0) | (cr ? 0x80 : 0));
}

/* Rueckweg-Digis: Reihenfolge umkehren, H-Bit loeschen, Last-Bit aus. */
static int build_reply_digis(uint8_t out[][7], int max,
                             const uint8_t in[][7], int nin)
{
    int n = 0;
    for (int i = nin - 1; i >= 0 && n < max; i--) {
        memcpy(out[n], in[i], 7);
        out[n][6] = (uint8_t)((out[n][6] & 0x1E) | 0x60);
        n++;
    }
    return n;
}

static void send_frame(struct session *s, int is_command, const uint8_t *body, size_t body_len)
{
    uint8_t f[AXUDP_MAX_FRAME];
    if (14 + 7 * s->ndigis + body_len + 2 > sizeof(f)) return;
    size_t pos = 0;
    put_addr(f + pos, s->peer, 0, is_command); pos += 7;
    put_addr(f + pos, own_addr, s->ndigis ? 0 : 1, !is_command); pos += 7;
    for (int i = 0; i < s->ndigis; i++) {
        int last = (i == s->ndigis - 1);
        put_addr(f + pos, s->digis[i], last, 0);
        pos += 7;
    }
    memcpy(f + pos, body, body_len);
    pos += body_len;
    uint16_t fcs = ax25_fcs(f, pos);
    f[pos++] = (uint8_t)(fcs & 0xFF);
    f[pos++] = (uint8_t)(fcs >> 8);
    sendto(udp_fd, f, pos, 0, (struct sockaddr *)&s->addr, sizeof(s->addr));
}

static void send_i(struct session *s, uint8_t ns, const uint8_t *payload, size_t len)
{
    uint8_t body[1 + AX25_INFO_MAX + 1];
    if (len > sizeof(body) - 1) return;
    body[0] = (uint8_t)((ns << 1) | (s->vr << 5));
    memcpy(body + 1, payload, len);
    send_frame(s, 1, body, 1 + len);      /* I-Frame als Kommando (C=1 im Ziel) */
}

static void send_super(struct session *s, uint8_t kind, uint8_t pf, uint8_t nr)
{
    uint8_t body[1];
    body[0] = (uint8_t)(kind | ((pf & 1) << 4) | (nr << 5));
    send_frame(s, 1, body, 1);            /* S-Frame als Kommando */
}

static void send_u(struct session *s, uint8_t type, uint8_t pf)
{
    uint8_t body[1];
    body[0] = (uint8_t)(type | ((pf & 1) << 4));
    send_frame(s, type == 0x43 ? 1 : 0, body, 1);  /* DISC = Kommando, UA/DM = Response */
}

static void close_session(struct session *s)
{
    if (!s->used) return;
    if (s->sock >= 0) close(s->sock);
    s->sock = -1;
    if (ax_verbose) fprintf(stderr, "ax25: Link %s geschlossen\n", s->peer_call);
    memset(s, 0, sizeof(*s));
    s->sock = -1;
    __atomic_store_n(&active_count, 0, __ATOMIC_RELAXED);
    int n = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) if (sessions[i].used) n++;
    __atomic_store_n(&active_count, n, __ATOMIC_RELAXED);
}

static struct session *find_session(const uint8_t peer[7])
{
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].used && addr_eq(sessions[i].peer, peer)) return &sessions[i];
    return NULL;
}

static void pump_tx(struct session *s)
{
    if (s->closing || s->paused) return;
    while (((s->vs - s->va) & 7) < AX25_WINDOW && s->tx_len > 0) {
        size_t take = s->tx_len < AX25_INFO_MAX ? s->tx_len : AX25_INFO_MAX;
        struct txframe *q = &s->unacked[s->vs];
        q->data[0] = 0xF0;
        memcpy(q->data + 1, s->tx_ring + s->tx_head, take);
        q->len = take + 1;
        q->used = 1;
        s->tx_head = (s->tx_head + take) % TXBUF_SIZE;
        s->tx_len -= take;
        send_i(s, s->vs, q->data, q->len);
        s->vs = (uint8_t)((s->vs + 1) & 7);
        if (s->t1_deadline == 0) s->t1_deadline = now_ms() + AX25_T1_MS;
    }
}

static void retransmit(struct session *s)
{
    uint8_t count = (uint8_t)((s->vs - s->va) & 7);
    for (uint8_t i = 0; i < count; i++) {
        uint8_t idx = (uint8_t)((s->va + i) & 7);
        if (s->unacked[idx].used) send_i(s, idx, s->unacked[idx].data, s->unacked[idx].len);
    }
    s->retries++;
    s->t1_deadline = now_ms() + AX25_T1_MS;
}

static void process_ack(struct session *s, uint8_t nr)
{
    uint8_t outstanding = (uint8_t)((s->vs - s->va) & 7);
    uint8_t acked = (uint8_t)((nr - s->va) & 7);
    if (acked > outstanding) return;
    for (uint8_t i = 0; i < acked; i++) {
        s->unacked[s->va].used = 0;
        s->va = (uint8_t)((s->va + 1) & 7);
    }
    if (acked) s->retries = 0;
    if (s->va == s->vs) s->t1_deadline = 0;
}

static void create_session(const uint8_t peer[7], struct sockaddr_in *from, uint8_t pf,
                           const uint8_t (*digis)[7], int ndigis)
{
    struct session *s = find_session(peer);
    if (s) close_session(s);
    for (int i = 0; i < MAX_SESSIONS && !s; i++)
        if (!sessions[i].used) s = &sessions[i];
    if (!s) return;
    memset(s, 0, sizeof(*s));
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        if (ax_verbose) fprintf(stderr, "ax25: socketpair: %s\n", strerror(errno));
        return;
    }
    /* Session-Ende nonblocking, Client-Ende bleibt blockierend */
    int fl = fcntl(fds[0], F_GETFL, 0);
    fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
    s->used = 1;
    s->sock = fds[0];
    memcpy(s->peer, peer, 7);
    format_call(peer, s->peer_call, sizeof(s->peer_call));
    s->ndigis = build_reply_digis(s->digis, 8, digis, ndigis);
    s->addr = *from;
    s->last_rx_ms = now_ms();
    send_u(s, 0x63, pf);   /* UA */
    int n = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) if (sessions[i].used) n++;
    __atomic_store_n(&active_count, n, __ATOMIC_RELAXED);
    if (ax_verbose) fprintf(stderr, "ax25: Link von %s angenommen\n", s->peer_call);
    if (session_cb) session_cb(fds[1], s->peer_call, session_user);
    else close(fds[1]);
}

static void handle_frame(uint8_t *f, size_t len, struct sockaddr_in *from)
{
    if (len < 17 || len > AXUDP_MAX_FRAME) return;
    uint16_t fcs = ax25_fcs(f, len - 2);
    if (f[len - 2] != (uint8_t)(fcs & 0xFF) || f[len - 1] != (uint8_t)(fcs >> 8)) return;
    len -= 2;

    /* Adressen: [Ziel][Quelle][Digis...] */
    size_t pos = 0;
    uint8_t addrs[8][7];
    int ac = 0;
    while (pos + 7 <= len && ac < 8) {
        memcpy(addrs[ac], f + pos, 7);
        int last = f[pos + 6] & 1;
        pos += 7;
        ac++;
        if (last) break;
    }
    if (ac < 2 || pos >= len) return;
    if (!addr_eq(addrs[0], own_addr)) return;
    const uint8_t *peer = addrs[1];
    uint8_t ctrl = f[pos++];

    struct session *s = find_session(peer);

    if ((ctrl & 0x01) == 0) {
        /* I-Frame */
        if (pos >= len) return;
        uint8_t pid = f[pos++];
        uint8_t ns = (uint8_t)((ctrl >> 1) & 7);
        uint8_t pf = (uint8_t)((ctrl >> 4) & 1);
        uint8_t nr = (uint8_t)((ctrl >> 5) & 7);
        if (!s) { /* kein Link: DM */
            struct session tmp; memset(&tmp, 0, sizeof(tmp));
            memcpy(tmp.peer, peer, 7); tmp.addr = *from; tmp.sock = -1;
            tmp.ndigis = build_reply_digis(tmp.digis, 8, addrs + 2, ac - 2);
            send_frame(&tmp, 0, (uint8_t[]){ (uint8_t)(0x0F | (pf << 4)) }, 1);
            return;
        }
        s->last_rx_ms = now_ms();
        process_ack(s, nr);
        if (ns == s->vr) {
            size_t dlen = len - pos;
            if (pid == 0xF0 || pid == 0xCF || dlen == 0) {
                if (dlen > 0) {
                    if (s->rx_len + dlen > RXBUF_SIZE) { /* Ueberlauf: Link beenden */
                        send_u(s, 0x0F, 1);
                        close_session(s);
                        return;
                    }
                    size_t tail = (s->rx_head + s->rx_len) % RXBUF_SIZE;
                    size_t first = RXBUF_SIZE - tail;
                    if (first > dlen) first = dlen;
                    memcpy(s->rx_ring + tail, f + pos, first);
                    if (dlen > first) memcpy(s->rx_ring, f + pos + first, dlen - first);
                    s->rx_len += dlen;
                }
                s->vr = (uint8_t)((s->vr + 1) & 7);
            }
        }
        send_super(s, 0x01, pf, s->vr);
        pump_tx(s);
        return;
    }

    if ((ctrl & 0x03) == 0x01) {
        /* S-Frame: RR/RNR/REJ */
        uint8_t kind = ctrl & 0x0F;
        uint8_t pf = (uint8_t)((ctrl >> 4) & 1);
        uint8_t nr = (uint8_t)((ctrl >> 5) & 7);
        if (!s) return;
        s->last_rx_ms = now_ms();
        process_ack(s, nr);
        if (kind == 0x01) {
            s->paused = 0;
            if (pf) send_super(s, 0x01, 1, s->vr);
            pump_tx(s);
        } else if (kind == 0x05) {
            s->paused = 1;
            if (pf) send_super(s, 0x01, 1, s->vr);
        } else if (kind == 0x09) {
            s->paused = 0;
            if (s->va != s->vs) {
                for (uint8_t i = 0; i < (uint8_t)((s->vs - s->va) & 7); i++) {
                    uint8_t idx = (uint8_t)((s->va + i) & 7);
                    if (s->unacked[idx].used) send_i(s, idx, s->unacked[idx].data, s->unacked[idx].len);
                }
                s->t1_deadline = now_ms() + AX25_T1_MS;
            }
            if (pf) send_super(s, 0x01, 1, s->vr);
            pump_tx(s);
        }
        return;
    }

    /* U-Frame */
    uint8_t type = (uint8_t)(ctrl & 0xEF);
    uint8_t pf = (uint8_t)((ctrl >> 4) & 1);
    switch (type) {
    case 0x2F:  /* SABM */
        create_session(peer, from, pf, addrs + 2, ac - 2);
        break;
    case 0x43:  /* DISC */
        if (s) {
            send_u(s, 0x63, pf);
            close_session(s);
        }
        break;
    case 0x63:  /* UA */
    case 0x0F:  /* DM */
        if (s) close_session(s);
        break;
    default:
        break;
    }
}

static void *ax25_thread(void *arg)
{
    (void)arg;
    while (1) {
        struct pollfd pfds[1 + MAX_SESSIONS];
        int map[1 + MAX_SESSIONS];
        int n = 0;
        pfds[n].fd = udp_fd;
        pfds[n].events = POLLIN;
        pfds[n].revents = 0;
        map[n] = -1;
        n++;
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (!sessions[i].used || sessions[i].sock < 0) continue;
            short ev = 0;
            if (sessions[i].tx_len < TXBUF_SIZE - 2048) ev |= POLLIN;
            if (sessions[i].rx_len > 0) ev |= POLLOUT;
            pfds[n].fd = sessions[i].sock;
            pfds[n].events = ev;
            pfds[n].revents = 0;
            map[n] = i;
            n++;
        }
        int timeout = 200;
        uint64_t now = now_ms();
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (!sessions[i].used) continue;
            if (sessions[i].closing) {
                if (sessions[i].close_deadline > now) {
                    int d = (int)(sessions[i].close_deadline - now);
                    if (d < timeout) timeout = d;
                }
            } else if (sessions[i].t1_deadline) {
                long d = (long)(sessions[i].t1_deadline - now);
                if (d < 0) d = 0;
                if (d < timeout) timeout = (int)d;
            }
        }
        int r = poll(pfds, (nfds_t)n, timeout);
        now = now_ms();
        if (r > 0 && (pfds[0].revents & POLLIN)) {
            for (;;) {
                uint8_t buf[2048];
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                ssize_t got = recvfrom(udp_fd, buf, sizeof(buf), 0,
                                       (struct sockaddr *)&from, &fl);
                if (got <= 0) break;
                if ((size_t)got <= AXUDP_MAX_FRAME) handle_frame(buf, (size_t)got, &from);
                if (got < (ssize_t)sizeof(buf)) break;
            }
        }
        for (int pi = 1; pi < n; pi++) {
            int si = map[pi];
            if (si < 0 || !sessions[si].used) continue;
            struct session *s = &sessions[si];
            if (pfds[pi].revents & POLLIN) {
                size_t room = TXBUF_SIZE - s->tx_len;
                if (room > 0) {
                    uint8_t tmp[2048];
                    if (room > sizeof(tmp)) room = sizeof(tmp);
                    ssize_t got = recv(s->sock, tmp, room, 0);
                    if (got == 0) {
                        if (!s->closing) {
                            send_u(s, 0x43, 1);   /* DISC mit P */
                            s->closing = 1;
                            s->close_deadline = now + 3000;
                        }
                    } else if (got > 0) {
                        size_t tail = (s->tx_head + s->tx_len) % TXBUF_SIZE;
                        size_t first = TXBUF_SIZE - tail;
                        if (first > (size_t)got) first = (size_t)got;
                        memcpy(s->tx_ring + tail, tmp, first);
                        if ((size_t)got > first) memcpy(s->tx_ring, tmp + first, (size_t)got - first);
                        s->tx_len += (size_t)got;
                        pump_tx(s);
                    }
                }
            }
            if ((pfds[pi].revents & POLLOUT) && s->rx_len > 0 && s->used) {
                size_t first = RXBUF_SIZE - s->rx_head;
                if (first > s->rx_len) first = s->rx_len;
                ssize_t wr = send(s->sock, s->rx_ring + s->rx_head, first, MSG_NOSIGNAL);
                if (wr > 0) {
                    s->rx_head = (s->rx_head + (size_t)wr) % RXBUF_SIZE;
                    s->rx_len -= (size_t)wr;
                } else if (wr < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    close_session(s);
                }
            }
        }
        now = now_ms();
        for (int i = 0; i < MAX_SESSIONS; i++) {
            struct session *s = &sessions[i];
            if (!s->used) continue;
            if (s->closing) {
                if (now >= s->close_deadline) { close_session(s); continue; }
                continue;
            }
            if (s->t1_deadline && now >= s->t1_deadline) {
                if (s->retries >= AX25_N2) {
                    close_session(s);
                    continue;
                }
                retransmit(s);
            }
            if (s->retries == 0 && s->tx_len == 0 && s->va == s->vs &&
                now - s->last_rx_ms > AX25_IDLE_MS) {
                close_session(s);
            }
        }
    }
    return NULL;
}

static struct sockaddr_in ui_peer;
static int ui_peer_set;

int ax25_set_peer(const char *host, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
        a.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    ui_peer = a;
    ui_peer_set = 1;
    return 0;
}

int ax25_send_ui(const char *dst_call, const char *payload)
{
    if (udp_fd < 0 || !ui_peer_set) return -1;
    uint8_t dst[7];
    if (parse_call(dst_call, dst, NULL, 0) != 0) return -1;
    uint8_t f[AXUDP_MAX_FRAME];
    put_addr(f, dst, 0, 1);
    put_addr(f + 7, own_addr, 1, 0);
    size_t pos = 14;
    f[pos++] = 0x03;            /* UI-Frame */
    f[pos++] = 0xF0;            /* PID */
    size_t plen = payload ? strlen(payload) : 0;
    if (plen > AX25_INFO_MAX) plen = AX25_INFO_MAX;
    if (plen) memcpy(f + pos, payload, plen);
    pos += plen;
    uint16_t fcs = ax25_fcs(f, pos);
    f[pos++] = (uint8_t)(fcs & 0xFF);
    f[pos++] = (uint8_t)(fcs >> 8);
    ssize_t n = sendto(udp_fd, f, pos, 0, (struct sockaddr *)&ui_peer, sizeof(ui_peer));
    return n == (ssize_t)pos ? 0 : -1;
}

int ax25_start(uint16_t port, const char *own_call, ax25_session_cb cb, void *user)
{
    if (udp_fd >= 0) return 0;
    if (parse_call(own_call, own_addr, own_text, sizeof(own_text)) != 0) return -1;
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) return -1;
    int one = 1;
    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons(port);
    if (bind(udp_fd, (struct sockaddr *)&la, sizeof(la)) != 0) {
        close(udp_fd);
        udp_fd = -1;
        return -1;
    }
    ax_port = port;
    session_cb = cb;
    session_user = user;
    for (int i = 0; i < MAX_SESSIONS; i++) sessions[i].sock = -1;
    pthread_t t;
    if (pthread_create(&t, NULL, ax25_thread, NULL) != 0) {
        close(udp_fd);
        udp_fd = -1;
        return -1;
    }
    pthread_detach(t);
    return 0;
}

int ax25_active_sessions(void)
{
    return __atomic_load_n(&active_count, __ATOMIC_RELAXED);
}

void ax25_set_verbose(int on)
{
    ax_verbose = on;
}
