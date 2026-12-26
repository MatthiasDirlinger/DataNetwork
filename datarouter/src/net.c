/*
 * net.c - UDP/TCP peer links and local data interfaces
 *
 * All socket code uses plain POSIX sockets.  No external libraries.
 */
#include "datarouter.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static const char *router_label(void)
{
    static char label[64];
    if (!label[0]) {
        static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
        const char *d = __DATE__;
        int month = 1;
        for (int i = 0; i < 12; i++) {
            if (!strncmp(d, months + i * 3, 3)) {
                month = i + 1;
                break;
            }
        }
        snprintf(label, sizeof(label), "datarouter %s %04d-%02d-%02d %s",
                 DR_SOFTWARE_VERSION,
                 atoi(d + 7), month, atoi(d + 4), __TIME__);
    }
    return label;
}

/* Nutzteil der eigenen Heartbeats: Label, Nullbyte, Typmaske.
 * Die Maske ist die Summe aller Typen, die Endpunkte dieses Routers
 * gemeldet haben.  Meldet niemand etwas, bleibt sie weg - dann gilt
 * beim Gegenueber weiter "alles". */
static const uint8_t *router_heartbeat(uint32_t *len)
{
    static uint8_t buf[192];
    const char *label = router_label();
    size_t n = strlen(label);
    if (n > sizeof(buf) - 6)
        n = sizeof(buf) - 6;
    memcpy(buf, label, n);
    buf[n] = 0;

    /* Nur g.data_lock: der Aufrufer haelt unter Umstaenden schon das Lock
     * der Schnittstelle, ein zweites Mal nehmen waere ein Deadlock.  Die
     * vier Byte werden ohne d->lock gelesen - ein kurzzeitig halb
     * geschriebener Wert ist hier unkritisch. */
    uint8_t mask[32] = {0};
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        for (struct data_endpoint *e = d->endpoints; e; e = e->next)
            if (e->types_known)
                for (int k = 0; k < 32; k++)
                    mask[k] |= e->types[k];
    }
    pthread_mutex_unlock(&g.data_lock);

    /* Alle Typen, fuer die es Routen gibt, ebenfalls melden: ein Router
     * ohne lokalen Dienst dieses Typs (z. B. FreeDMR ohne APRS) kann die
     * Pakete trotzdem durchleiten - der Peer darf sie ihm dann senden. */
    {
        static struct dr_route routes[256];
        int rc = route_list(routes, 256);
        for (int i = 0; i < rc; i++) {
            int t = routes[i].type;
            if (!routes[i].is_default && t > DR_TYPE_ROUTING && t < 256)
                mask[t >> 3] |= (uint8_t)(1u << (t & 7));
        }
    }

    /* Auch die Typen melden, die unsere Peers im Heartbeat anmelden:
     * dadurch kann ein Router ohne eigenen Dienst eines Typs (z. B. FreeDMR
     * fuer APRS/Typ 10) als Transit aushelfen, und die Peers duerfen ihm
     * Pakete dieses Typs schicken. */
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        pthread_mutex_lock(&p->lock);
        if (p->types_known)
            for (int k = 0; k < 32; k++)
                mask[k] |= p->types[k];
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&g.peer_lock);

    /* Typ 4 anmelden: "ich will Routing-Ankuendigungen". Nur wer das
     * meldet, bekommt Typ-4-Pakete - alle anderen Programme (APRS, DMR,
     * DAPNET, ...) sehen davon nichts mehr. */
    mask[DR_TYPE_ROUTING >> 3] |= (uint8_t)(1u << (DR_TYPE_ROUTING & 7));

    int any = 0;
    for (int type = 0; type < 256; type++)
        if (mask[type >> 3] & (1u << (type & 7))) {
            int w = snprintf((char *)buf + n, sizeof(buf) - n, "%s%d",
                             any ? "," : "|", type);
            if (w < 0 || n + (size_t)w >= sizeof(buf))
                break;
            n += (size_t)w;
            any = 1;
        }

    /* Standort hinter einem weiteren "|": "<label>|<typen>|<lat>,<lon>".
     * Aeltere Programme schneiden beim ersten "|" ab und merken davon
     * nichts; der Typfilter bleibt unberuehrt. */
    if (g.cfg.has_pos) {
        /* Ohne gemeldete Typen trotzdem das Trennzeichen setzen, damit der
         * Standort im dritten Feld steht und nicht als Typ gelesen wird. */
        if (!any && n + 1 < sizeof(buf))
            buf[n++] = '|';
        int w = snprintf((char *)buf + n, sizeof(buf) - n, "|%.5f,%.5f",
                         g.cfg.pos_lat, g.cfg.pos_lon);
        if (w > 0 && n + (size_t)w < sizeof(buf))
            n += (size_t)w;
    }

    *len = (uint32_t)n;
    return buf;
}

static void peer_note_heartbeat(struct dr_peer *peer,
                                const struct dr_packet *pkt)
{
    if (!peer || pkt->type != DR_TYPE_HEARTBEAT || pkt->payload_len < 2)
        return;

    /* "<Label>|<typen>": hinter dem Peer erreichbare Typen, z.B. "|32,33".
     * Fehlt der Zusatz, gilt weiter "alles". */
    const uint8_t *hp = pkt->payload;
    size_t text_len = pkt->payload_len;
    for (size_t i = 0; i < pkt->payload_len; i++)
        if (hp[i] == 0 || hp[i] == '|') { text_len = i; break; }

    uint8_t hb_mask[32] = {0};
    int hb_any = 0;
    for (size_t i = text_len + 1; i < pkt->payload_len; i++) {
        int val = 0, digits = 0;
        while (i < pkt->payload_len && hp[i] >= '0' && hp[i] <= '9') {
            val = val * 10 + (hp[i] - '0');
            i++; digits++;
        }
        if (digits && val < 256) {
            hb_mask[val >> 3] |= (uint8_t)(1u << (val & 7));
            hb_any = 1;
        }
        if (i < pkt->payload_len && (hp[i] == ',' || hp[i] == ' '))
            continue;
        if (i < pkt->payload_len && !(hp[i] >= '0' && hp[i] <= '9'))
            break;
    }

    size_t n = text_len;
    if (n > sizeof(peer->client) - 1)
        n = sizeof(peer->client) - 1;
    memcpy(peer->client, pkt->payload, n);
    peer->client[n] = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)peer->client[i];
        if (c < 32 || c > 126) {
            peer->client[i] = 0;
            break;
        }
    }

    if (hb_any) {
        memcpy(peer->types, hb_mask, 32);
        peer->types_known = 1;
    }

    /* Standort: "<label>|<typen>|<lat>,<lon>" - das zweite "|" suchen. */
    const uint8_t *bar = NULL;
    for (size_t i = text_len + 1; i < pkt->payload_len; i++)
        if (hp[i] == '|') { bar = hp + i; break; }
    if (bar) {
        char tmp[64];
        size_t tl = (size_t)(hp + pkt->payload_len - (bar + 1));
        if (tl >= sizeof(tmp)) tl = sizeof(tmp) - 1;
        memcpy(tmp, bar + 1, tl);
        tmp[tl] = 0;
        double la = 0.0, lo = 0.0;
        if (sscanf(tmp, "%lf,%lf", &la, &lo) == 2 &&
            la >= -90.0 && la <= 90.0 && lo >= -180.0 && lo <= 180.0) {
            pthread_mutex_lock(&peer->lock);
            peer->has_pos = 1;
            peer->pos_lat = la;
            peer->pos_lon = lo;
            peer->pos_seen = time(NULL);
            pthread_mutex_unlock(&peer->lock);
        }
    }
}

static int bind_listen(uint16_t port, int socktype);
static void endpoint_note_heartbeat(struct data_endpoint *endpoint,
                                    const struct dr_packet *pkt);
static void data_send_heartbeats(void);
static void peer_send_heartbeats(void);
static void *udp_thread(void *arg) __attribute__((unused));
static void *inject_thread(void *arg) __attribute__((unused));
static void *peer_tcp_accept_thread(void *arg) __attribute__((unused));

/* Ein Endpunkt, der nicht mehr liest, darf den Router nicht blockieren.
 * Blockierendes send() haengt sonst im Hauptpfad und haelt dabei die Sperre
 * der Schnittstelle - danach steht der ganze Router.  Deshalb nicht
 * blockierend senden und hoechstens kurz auf Schreibfaehigkeit warten. */
/* Kein Warten: kann ein Endpunkt nicht sofort schreiben, wird das Paket fuer
 * ihn verworfen. Warten (auch nur 100 ms) haelt die Sperre der Schnittstelle
 * und kostet bei dauerhaftem Verkehr die ganze Zeit - genau so ist der
 * Router am 14.12.2026 um 04:00 stehen geblieben, weil dapnetconnector
 * seinen Eingang nie gelesen hat. */
#define DR_SEND_WAIT_MS 0

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                int rc = poll(&pfd, 1, DR_SEND_WAIT_MS);
                if (rc > 0 && (pfd.revents & POLLOUT))
                    continue;
            }
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static int set_nodelay(int fd)
{
    int one = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

static int resolve_ipv4(const char *addr, uint16_t port, struct sockaddr_in *sa)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    if (inet_pton(AF_INET, addr, &sa->sin_addr) == 1)
        return 0;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(addr, NULL, &hints, &res) != 0 || !res)
        return -1;
    sa->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static int tcp_connect(const char *addr, uint16_t port, int timeout_ms)
{
    struct sockaddr_in sa;
    if (resolve_ipv4(addr, port, &sa) != 0)
        return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        rc = poll(&pfd, 1, timeout_ms);
        if (rc <= 0) {
            close(fd);
            return -1;
        }
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    set_nodelay(fd);
    return fd;
}

/* returns bytes read, -1 on EOF/error ; loops on idle timeout */
static int recv_exact(int fd, uint8_t *buf, size_t len, volatile int *stop)
{
    size_t off = 0;
    while (off < len) {
        if (!g.running || (stop && *stop))
            return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 1000);
        if (pr == 0)
            continue;
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!(pfd.revents & POLLIN))
                return -1;
        }
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return (int)off;
}

static int recv_line(int fd, char *out, size_t cap, int timeout_ms)
{
    size_t off = 0;
    uint64_t deadline = dr_now_ms() + (uint64_t)timeout_ms;
    while (off + 1 < cap) {
        if (!g.running)
            return -1;
        uint64_t now = dr_now_ms();
        if (now >= deadline)
            return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR)
                continue;
            return -1;
        }
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0)
            return -1;
        if (c == '\n')
            break;
        if (c != '\r')
            out[off++] = c;
    }
    out[off] = '\0';
    return 0;
}

static void send_hello(int fd)
{
    char hello[160];
    int n = snprintf(hello, sizeof(hello), "DRHELLO %d %u %s\n",
                     DR_VERSION, g.cfg.router_id, g.cfg.hostname);
    send_all(fd, hello, (size_t)n);
}

static int parse_hello(char *line, uint32_t *id, char *host, size_t hostlen)
{
    int ver = 0;
    unsigned int rid = 0;
    char h[64] = {0};
    if (sscanf(line, "DRHELLO %d %u %63s", &ver, &rid, h) != 3)
        return -1;
    if (ver != DR_VERSION)
        return -1;
    *id = rid;
    snprintf(host, hostlen, "%s", h);
    return 0;
}

static void tcp_read_frames(int fd, struct dr_peer *peer)
{
    uint8_t *buf = malloc(DR_MAX_PACKET);
    if (!buf) {
        close(fd);
        return;
    }

    while (g.running && !peer->stop) {
        uint8_t hdr[DR_HEADER_LEN];
        if (recv_exact(fd, hdr, sizeof(hdr), &peer->stop) != (int)sizeof(hdr))
            break;
        if (dr_get32(hdr) != DR_MAGIC || hdr[4] != DR_VERSION)
            break;
        uint32_t plen = dr_get32(hdr + 48);
        if (plen > DR_MAX_PAYLOAD)
            break;
        memcpy(buf, hdr, sizeof(hdr));
        if (plen && recv_exact(fd, buf + sizeof(hdr), plen, &peer->stop) != (int)plen)
            break;

        pthread_mutex_lock(&peer->lock);
        peer->rx_packets++;
        peer->last_rx = time(NULL);
        pthread_mutex_unlock(&peer->lock);

        struct dr_packet hp;
        if (packet_decode(buf, sizeof(hdr) + plen, &hp))
            peer_note_heartbeat(peer, &hp);
        router_handle_packet(buf, sizeof(hdr) + plen, peer->name);
    }

    free(buf);
    pthread_mutex_lock(&peer->lock);
    if (peer->tcp_fd == fd) {
        peer->tcp_fd = -1;
        peer->connected = 0;
    }
    pthread_mutex_unlock(&peer->lock);
    close(fd);
}

static void *tcp_client_thread(void *arg)
{
    struct dr_peer *p = arg;

    while (g.running && !p->stop) {
        if (p->connected) {
            usleep(200000);
            continue;
        }
        int fd = tcp_connect(p->addr, p->port, 3000);
        if (fd < 0) {
            for (int i = 0; i < 20 && !p->stop && g.running; i++)
                usleep(100000);
            continue;
        }

        send_hello(fd);
        char line[160];
        if (recv_line(fd, line, sizeof(line), 5000) == 0) {
            uint32_t rid = 0;
            char host[64] = {0};
            if (parse_hello(line, &rid, host, sizeof(host)) == 0) {
                pthread_mutex_lock(&p->lock);
                if (p->connected && p->tcp_fd >= 0) {
                    pthread_mutex_unlock(&p->lock);
                    close(fd);
                    continue;
                }
                p->remote_id = rid;
                snprintf(p->remote_host, sizeof(p->remote_host), "%s", host);
                int old = p->tcp_fd;
                p->tcp_fd = fd;
                p->connected = 1;
                p->last_rx = time(NULL);
                pthread_mutex_unlock(&p->lock);
                if (old >= 0 && old != fd)
                    shutdown(old, SHUT_RDWR);
                dr_log("peer %s connected (remote id %u, %s)",
                       p->name, rid, host);
                tcp_read_frames(fd, p);
            } else {
                close(fd);
            }
        } else {
            close(fd);
        }

        if (!p->stop)
            for (int i = 0; i < 20 && !p->stop && g.running; i++)
                usleep(100000);
    }
    return NULL;
}

static void *tcp_connector_thread(void *arg)
{
    struct dr_peer *p = arg;
    while (g.running && !p->stop) {
        if (p->connected) {
            usleep(200000);
            continue;
        }
        int fd = tcp_connect(p->addr, p->port, 3000);
        if (fd < 0) {
            for (int i = 0; i < 20 && !p->stop && g.running; i++)
                usleep(100000);
            continue;
        }
        set_nodelay(fd);
        pthread_mutex_lock(&p->lock);
        if (p->connected && p->tcp_fd >= 0) {
            pthread_mutex_unlock(&p->lock);
            close(fd);
            continue;
        }
        int old = p->tcp_fd;
        p->tcp_fd = fd;
        p->connected = 1;
        p->last_rx = time(NULL);
        pthread_mutex_unlock(&p->lock);
        if (old >= 0 && old != fd)
            shutdown(old, SHUT_RDWR);
        dr_log("peer %s connector connected to %s:%u",
               p->name, p->addr, p->port);
        tcp_read_frames(fd, p);
        if (!p->stop)
            for (int i = 0; i < 20 && !p->stop && g.running; i++)
                usleep(100000);
    }
    return NULL;
}

static void *incoming_conn_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    set_nodelay(fd);

    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    getpeername(fd, (struct sockaddr *)&src, &slen);
    char ip[64];
    inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));

    send_hello(fd);
    char line[160];
    if (recv_line(fd, line, sizeof(line), 5000) != 0) {
        close(fd);
        return NULL;
    }
    uint32_t rid = 0;
    char host[64] = {0};
    if (parse_hello(line, &rid, host, sizeof(host)) != 0) {
        close(fd);
        return NULL;
    }

    int idx = -1;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        if (p->remote_id && p->remote_id == rid) {
            idx = i;
            break;
        }
        if (!p->remote_id && p->sa_valid &&
            p->sa.sin_addr.s_addr == src.sin_addr.s_addr) {
            idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&g.peer_lock);

    if (idx < 0) {
        char name[32];
        snprintf(name, sizeof(name), "dyn-%u", rid);
        idx = peer_upsert(name, ip, 0, DR_TCP, 1);
    }
    if (idx < 0) {
        close(fd);
        return NULL;
    }

    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    if (p->connected && p->tcp_fd >= 0) {
        pthread_mutex_unlock(&p->lock);
        close(fd);
        return NULL;
    }
    p->remote_id = rid;
    snprintf(p->remote_host, sizeof(p->remote_host), "%s", host);
    snprintf(p->remote_ip, sizeof(p->remote_ip), "%s", ip);
    p->remote_port = ntohs(src.sin_port);
    int old = p->tcp_fd;
    p->tcp_fd = fd;
    p->connected = 1;
    p->last_rx = time(NULL);
    pthread_mutex_unlock(&p->lock);
    if (old >= 0 && old != fd)
        shutdown(old, SHUT_RDWR);

    dr_log("incoming peer %s from %s (remote id %u, %s)",
           p->name, ip, rid, host);
    tcp_read_frames(fd, p);
    return NULL;
}

struct peer_conn_arg {
    struct dr_peer *p;
    int fd;
};

static void *peer_conn_thread(void *arg)
{
    struct peer_conn_arg *a = arg;
    struct dr_peer *p = a->p;
    int fd = a->fd;
    free(a);

    set_nodelay(fd);
    send_hello(fd);
    char line[160];
    if (recv_line(fd, line, sizeof(line), 5000) != 0) {
        close(fd);
        return NULL;
    }
    uint32_t rid = 0;
    char host[64] = {0};
    if (parse_hello(line, &rid, host, sizeof(host)) != 0) {
        close(fd);
        return NULL;
    }

    pthread_mutex_lock(&p->lock);
    if (p->remote_id && p->remote_id != rid) {
        pthread_mutex_unlock(&p->lock);
        close(fd);
        return NULL;
    }
    if (p->connected && p->tcp_fd >= 0) {
        pthread_mutex_unlock(&p->lock);
        close(fd);
        return NULL;
    }
    p->remote_id = rid;
    snprintf(p->remote_host, sizeof(p->remote_host), "%s", host);
    {
        struct sockaddr_in rsa;
        socklen_t rsl = sizeof(rsa);
        if (getpeername(fd, (struct sockaddr *)&rsa, &rsl) == 0) {
            inet_ntop(AF_INET, &rsa.sin_addr, p->remote_ip, sizeof(p->remote_ip));
            p->remote_port = ntohs(rsa.sin_port);
        }
    }
    int old = p->tcp_fd;
    p->tcp_fd = fd;
    p->connected = 1;
    p->last_rx = time(NULL);
    pthread_mutex_unlock(&p->lock);
    if (old >= 0 && old != fd)
        shutdown(old, SHUT_RDWR);

    dr_log("peer %s connected on local port %u (remote id %u, %s)",
           p->name, p->local_port, rid, host);
    tcp_read_frames(fd, p);
    return NULL;
}

static void *peer_tcp_listener_thread(void *arg)
{
    struct dr_peer *p = arg;
    while (g.running && !p->stop) {
        int lfd = p->listen_fd;
        if (lfd < 0) {
            usleep(200000);
            continue;
        }
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0)
            continue;
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int fd = accept(lfd, (struct sockaddr *)&src, &slen);
        if (fd < 0)
            continue;
        struct peer_conn_arg *a = malloc(sizeof(*a));
        if (!a) {
            close(fd);
            continue;
        }
        a->p = p;
        a->fd = fd;
        pthread_t t;
        if (pthread_create(&t, NULL, peer_conn_thread, a) == 0)
            pthread_detach(t);
        else {
            free(a);
            close(fd);
        }
    }
    return NULL;
}

static void *peer_udp_listener_thread(void *arg)
{
    struct dr_peer *p = arg;
    uint8_t buf[DR_MAX_PACKET];
    while (g.running && !p->stop) {
        int lfd = p->listen_fd;
        if (lfd < 0) {
            usleep(200000);
            continue;
        }
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0)
            continue;
        ssize_t n = recv(lfd, buf, sizeof(buf), 0);
        if (n <= 0)
            continue;
        pthread_mutex_lock(&p->lock);
        p->rx_packets++;
        p->last_rx = time(NULL);
        pthread_mutex_unlock(&p->lock);
        struct dr_packet hp;
        if (packet_decode(buf, (size_t)n, &hp))
            peer_note_heartbeat(p, &hp);
        router_handle_packet(buf, (size_t)n, p->name);
    }
    return NULL;
}

static void *peer_tcp_accept_thread(void *arg)
{
    (void)arg;
    while (g.running) {
        if (g.tcp_fd < 0) {
            usleep(200000);
            continue;
        }
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int fd = accept(g.tcp_fd, (struct sockaddr *)&src, &slen);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (!g.running)
                break;
            usleep(100000);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, incoming_conn_thread,
                           (void *)(intptr_t)fd) == 0)
            pthread_detach(t);
        else
            close(fd);
    }
    return NULL;
}

static void *cli_thread(void *arg)
{
    cli_serve((int)(intptr_t)arg);
    return NULL;
}

static void *telnet_accept_thread(void *arg)
{
    (void)arg;
    while (g.running) {
        if (g.telnet_fd < 0) {
            usleep(200000);
            continue;
        }
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int fd = accept(g.telnet_fd, (struct sockaddr *)&src, &slen);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (!g.running)
                break;
            usleep(100000);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, cli_thread, (void *)(intptr_t)fd) == 0)
            pthread_detach(t);
        else
            close(fd);
    }
    return NULL;
}

static void *udp_thread(void *arg)
{
    (void)arg;
    uint8_t buf[DR_MAX_PACKET];
    while (g.running) {
        struct pollfd pfd = { .fd = g.udp_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0)
            continue;
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(g.udp_fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0)
            continue;

        char name[32] = "udp";
        struct dr_peer *matched = NULL;
        pthread_mutex_lock(&g.peer_lock);
        for (int i = 0; i < DR_MAX_PEERS; i++) {
            struct dr_peer *p = &g.peers[i];
            if (!p->used || !p->sa_valid || p->transport != DR_UDP)
                continue;
            if (p->sa.sin_addr.s_addr == src.sin_addr.s_addr &&
                p->sa.sin_port == src.sin_port) {
                p->rx_packets++;
                p->last_rx = time(NULL);
                snprintf(name, sizeof(name), "%s", p->name);
                matched = p;
                break;
            }
        }
        pthread_mutex_unlock(&g.peer_lock);

        if (matched) {
            struct dr_packet hp;
            if (packet_decode(buf, (size_t)n, &hp))
                peer_note_heartbeat(matched, &hp);
        }
        router_handle_packet(buf, (size_t)n, name);
    }
    return NULL;
}

static void *inject_thread(void *arg)
{
    (void)arg;
    uint8_t buf[DR_MAX_PAYLOAD + 1];
    while (g.running) {
        struct pollfd pfd = { .fd = g.inject_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0)
            continue;
        ssize_t n = recv(g.inject_fd, buf, sizeof(buf), 0);
        if (n < 1)
            continue;
        if (n >= 21 && buf[0] == 'D' && buf[1] == 'R' &&
            buf[2] == 'L' && buf[3] == '1') {
            uint8_t type = buf[4];
            uint64_t src = dr_get64(buf + 5);
            uint64_t dst = dr_get64(buf + 13);
            router_inject_ids(type, src, dst, buf + 21, (size_t)n - 21);
        } else {
            router_inject(buf[0], buf + 1, (size_t)n - 1);
        }
    }
    return NULL;
}

/* Peers, die seit buffer_age keine Daten mehr annehmen, werden getrennt.
 * Ein Router, der nicht liest, ist entweder weg oder haengt - beides darf
 * hier keine Pufferfuellung verursachen. */
static void peer_expire_stuck(void)
{
    if (g.cfg.buffer_age <= 0)
        return;
    time_t now = time(NULL);
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        pthread_mutex_lock(&p->lock);
        if (p->tcp_fd >= 0 && p->send_stuck &&
            now - p->send_stuck > g.cfg.buffer_age) {
            dr_log("peer %s nimmt seit %lds keine Daten mehr - Verbindung wird getrennt",
                   p->name, (long)(now - p->send_stuck));
            shutdown(p->tcp_fd, SHUT_RDWR);
            p->send_stuck = 0;
        }
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&g.peer_lock);
}


/* Ankuendigungen an Daten-Endpunkte weiterreichen, die Typ 4 abonniert
 * haben (Karten-Dienst).  except_fd ist der Absender, er bekommt nichts
 * zurueck. */
int net_send_routing_subscribers(const uint8_t *wire, size_t len, int except_fd)
{
    int sent = 0;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        for (struct data_endpoint *e = d->endpoints; e; e = e->next) {
            if (e->tcp_fd >= 0 && e->tcp_fd == except_fd)
                continue;
            if (!e->types_known)
                continue;
            if (!(e->types[DR_TYPE_ROUTING >> 3] & (1u << (DR_TYPE_ROUTING & 7))))
                continue;
            int rc = -1;
            if (e->tcp_fd >= 0) {
                rc = send_all(e->tcp_fd, wire, len);
                if (rc) { if (!e->send_stuck) e->send_stuck = time(NULL); }
                else e->send_stuck = 0;
            } else if (d->listen_fd >= 0) {
                ssize_t n = sendto(d->listen_fd, wire, len, MSG_NOSIGNAL,
                                   (struct sockaddr *)&e->udp_address,
                                   sizeof(e->udp_address));
                rc = (n == (ssize_t)len) ? 0 : -1;
            }
            if (rc == 0)
                sent++;
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);
    return sent;
}

static void data_expire_endpoints(void)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        if (d->timeout > 0 && !d->remote_addr[0]) {
            struct data_endpoint **link = &d->endpoints;
            while (*link) {
                struct data_endpoint *endpoint = *link;
                if (now - endpoint->last_seen > d->timeout) {
                    if (endpoint->tcp_fd >= 0) {
                        shutdown(endpoint->tcp_fd, SHUT_RDWR);
                        link = &endpoint->next;
                    } else {
                        *link = endpoint->next;
                        d->endpoint_count--;
                        free(endpoint);
                    }
                } else {
                    link = &endpoint->next;
                }
            }
        }
        if (g.cfg.buffer_age > 0) {
            for (struct data_endpoint *ep = d->endpoints; ep; ep = ep->next) {
                if (ep->tcp_fd >= 0 && ep->send_stuck &&
                    now - ep->send_stuck > g.cfg.buffer_age) {
                    dr_log("endpoint %s:%d nimmt seit %lds keine Daten mehr - "
                           "Puffer verworfen, Verbindung wird geschlossen",
                           d->name, ep->id, (long)(now - ep->send_stuck));
                    shutdown(ep->tcp_fd, SHUT_RDWR);
                    ep->send_stuck = 0;
                }
            }
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);
}

static void *adv_thread(void *arg)
{
    (void)arg;
    int tick = 0;
    while (g.running) {
        for (int i = 0; i < 10 && g.running; i++)
            usleep(100000);
        tick++;
        route_expire();
        data_expire_endpoints();
        peer_expire_stuck();
        data_send_heartbeats();
        peer_send_heartbeats();
        if (g.cfg.adv_interval > 0 && tick % g.cfg.adv_interval == 0)
            router_advertise();
    }
    return NULL;
}

int peer_upsert(const char *name, const char *addr, uint16_t port,
                int transport, int dynamic)
{
    if (!name || !*name)
        return -1;

    int idx = -1;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        if (g.peers[i].used && !strcmp(g.peers[i].name, name)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_PEERS; i++) {
            if (!g.peers[i].used) {
                idx = i;
                memset(&g.peers[i], 0, sizeof(g.peers[i]));
                pthread_mutex_init(&g.peers[i].lock, NULL);
                g.peers[i].used = 1;
                g.peers[i].tcp_fd = -1;
                g.peers[i].listen_fd = -1;
                snprintf(g.peers[i].name, sizeof(g.peers[i].name), "%s", name);
                break;
            }
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g.peer_lock);
        return -1;
    }

    struct dr_peer *p = &g.peers[idx];
    if (addr && *addr)
        snprintf(p->addr, sizeof(p->addr), "%s", addr);
    if (port)
        p->port = port;
    if (transport)
        p->transport = transport;
    p->dynamic = dynamic ? 1 : 0;

    if (p->addr[0] && p->port) {
        struct sockaddr_in sa;
        if (resolve_ipv4(p->addr, p->port, &sa) == 0) {
            p->sa = sa;
            p->sa_valid = 1;
        }
    }
    pthread_mutex_unlock(&g.peer_lock);
    return idx;
}

int peer_filter_add(const char *name, uint8_t type)
{
    int idx = peer_find(name);
    if (idx < 0)
        return -1;
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    p->filter[type >> 3] |= (uint8_t)(1u << (type & 7));
    p->filter_active = 1;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

int peer_filter_del(const char *name, uint8_t type)
{
    int idx = peer_find(name);
    if (idx < 0)
        return -1;
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    p->filter[type >> 3] &= (uint8_t)~(1u << (type & 7));
    int any = 0;
    for (int i = 0; i < 32; i++)
        if (p->filter[i]) { any = 1; break; }
    if (!any)
        p->filter_active = 0;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

int peer_filter_clear(const char *name)
{
    int idx = peer_find(name);
    if (idx < 0)
        return -1;
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    memset(p->filter, 0, sizeof(p->filter));
    p->filter_active = 0;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

int peer_find(const char *name)
{
    int idx = -1;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        if (g.peers[i].used && !strcmp(g.peers[i].name, name)) {
            idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&g.peer_lock);
    return idx;
}

void peer_set_addr(int idx, const char *addr)
{
    if (idx < 0 || idx >= DR_MAX_PEERS)
        return;
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    if (addr != p->addr)
        snprintf(p->addr, sizeof(p->addr), "%s", addr);
    p->sa_valid = 0;
    pthread_mutex_unlock(&p->lock);
    if (p->addr[0] && p->port) {
        struct sockaddr_in sa;
        if (resolve_ipv4(p->addr, p->port, &sa) == 0) {
            p->sa = sa;
            p->sa_valid = 1;
        }
    }
}

static void peer_stop_thread(struct dr_peer *p)
{
    pthread_mutex_lock(&p->lock);
    p->stop = 1;
    int fd = p->tcp_fd;
    p->tcp_fd = -1;
    p->connected = 0;
    int lfd = p->listen_fd;
    p->listen_fd = -1;
    pthread_mutex_unlock(&p->lock);
    if (fd >= 0)
        shutdown(fd, SHUT_RDWR);
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
    if (p->has_thread && !pthread_equal(pthread_self(), p->thread))
        pthread_join(p->thread, NULL);
    if (p->has_listen_thread &&
        !pthread_equal(pthread_self(), p->listen_thread))
        pthread_join(p->listen_thread, NULL);
    p->has_thread = 0;
    p->has_listen_thread = 0;
    p->stop = 0;
}

void peer_apply(int idx)
{
    if (idx < 0 || idx >= DR_MAX_PEERS)
        return;
    struct dr_peer *p = &g.peers[idx];
    if (!p->used)
        return;

    peer_stop_thread(p);

    if (!p->transport)
        return;

    if (p->transport == DR_TCP) {
        if (p->passive) {
            if (!p->local_port) {
                dr_log("peer %s: passive tcp needs local-port", p->name);
                return;
            }
        } else if (!p->addr[0] || !p->port) {
            dr_log("peer %s: active tcp needs address and remote-port", p->name);
            return;
        }
    } else if (!p->addr[0] || !p->port) {
        dr_log("peer %s: udp needs address and remote-port", p->name);
        return;
    }

    if (p->transport == DR_TCP && !p->passive) {
        void *(*client_fn)(void *) = p->connector
            ? tcp_connector_thread : tcp_client_thread;
        if (pthread_create(&p->thread, NULL, client_fn, p) == 0)
            p->has_thread = 1;
    }

    if (p->local_port && !(p->connector && p->transport == DR_TCP)) {
        for (int i = 0; i < DR_MAX_PEERS; i++) {
            if (i != idx && g.peers[i].used &&
                g.peers[i].local_port == p->local_port) {
                dr_log("peer %s: local port %u already used by %s",
                       p->name, p->local_port, g.peers[i].name);
                return;
            }
        }
        for (int i = 0; i < DR_MAX_DATA; i++) {
            if (g.data[i].used && g.data[i].port == p->local_port) {
                dr_log("peer %s: local port %u already used by %s",
                       p->name, p->local_port, g.data[i].name);
                return;
            }
        }
        int fd;
        if (p->transport == DR_TCP)
            fd = bind_listen(p->local_port, SOCK_STREAM);
        else
            fd = bind_listen(p->local_port, SOCK_DGRAM);
        if (fd < 0) {
            dr_log("peer %s: cannot bind local port %u",
                   p->name, p->local_port);
            return;
        }
        pthread_mutex_lock(&p->lock);
        p->listen_fd = fd;
        pthread_mutex_unlock(&p->lock);
        void *(*fn)(void *) = p->transport == DR_TCP
            ? peer_tcp_listener_thread : peer_udp_listener_thread;
        if (pthread_create(&p->listen_thread, NULL, fn, p) == 0) {
            p->has_listen_thread = 1;
            dr_log("peer %s listening on %s port %u",
                   p->name, p->transport == DR_TCP ? "tcp" : "udp",
                   p->local_port);
        }
    }
}

void peer_remove(const char *name)
{
    int idx = peer_find(name);
    if (idx < 0)
        return;
    struct dr_peer *p = &g.peers[idx];
    peer_stop_thread(p);
    pthread_mutex_lock(&g.peer_lock);
    p->used = 0;
    pthread_mutex_unlock(&g.peer_lock);
}

int net_data_send_spec(const char *spec, const uint8_t *buf, size_t len)
{
    char iface[32];
    const char *colon = strchr(spec, ':');
    if (!colon || (size_t)(colon - spec) >= sizeof(iface))
        return -1;
    memcpy(iface, spec, (size_t)(colon - spec));
    iface[colon - spec] = 0;
    int want = atoi(colon + 1);
    int idx = data_if_find(iface);
    if (idx < 0)
        return -1;
    struct dr_data_if *d = &g.data[idx];
    int rc = -1;
    pthread_mutex_lock(&d->lock);
    for (struct data_endpoint *e = d->endpoints; e; e = e->next) {
        if (e->id != want)
            continue;
        if (e->tcp_fd >= 0) {
            rc = send_all(e->tcp_fd, buf, len); if (rc) { if (!e->send_stuck) e->send_stuck = time(NULL); } else e->send_stuck = 0;
        } else if (d->listen_fd >= 0) {
            ssize_t n = sendto(d->listen_fd, buf, len, MSG_NOSIGNAL,
                               (struct sockaddr *)&e->udp_address,
                               sizeof(e->udp_address));
            rc = (n == (ssize_t)len) ? 0 : -1;
        }
        if (rc == 0) {
            e->tx_packets++;
            d->tx_packets++;
        }
        break;
    }
    pthread_mutex_unlock(&d->lock);
    return rc;
}

int peer_send_name(const char *name, const uint8_t *buf, size_t len)
{
    int idx = peer_find(name);
    if (idx < 0) {
        /* synthetic name of a data-interface endpoint: data0:2 */
        if (strchr(name, ':'))
            return net_data_send_spec(name, buf, len);
        return -1;
    }
    struct dr_peer *p = &g.peers[idx];
    int rc = -1;

    pthread_mutex_lock(&p->lock);
    if (!p->used || p->stop)
        goto out;

    if (p->transport == DR_TCP) {
        if (p->tcp_fd < 0)
            goto out;
        rc = send_all(p->tcp_fd, buf, len);
        if (rc) {
            if (!p->send_stuck)
                p->send_stuck = time(NULL);
        } else {
            p->send_stuck = 0;
        }
    } else {
        int sfd = p->listen_fd >= 0 ? p->listen_fd : g.udp_fd;
        if (!p->sa_valid || sfd < 0)
            goto out;
        ssize_t n = sendto(sfd, buf, len, MSG_NOSIGNAL,
                           (struct sockaddr *)&p->sa, sizeof(p->sa));
        rc = (n == (ssize_t)len) ? 0 : -1;
    }
    if (rc == 0) {
        p->tx_packets++;
        pthread_mutex_lock(&g.stats_lock);
        g.stats.tx_packets++;
        pthread_mutex_unlock(&g.stats_lock);
    }
out:
    pthread_mutex_unlock(&p->lock);
    return rc;
}

void net_flood(const uint8_t *buf, size_t len, const char *except)
{
    char names[DR_MAX_PEERS][32];
    int n = 0;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        if (!g.peers[i].used)
            continue;
        if (except && !strcmp(g.peers[i].name, except))
            continue;
        snprintf(names[n++], sizeof(names[0]), "%s", g.peers[i].name);
    }
    pthread_mutex_unlock(&g.peer_lock);
    for (int i = 0; i < n; i++)
        peer_send_name(names[i], buf, len);
}

void net_deliver(const uint8_t *buf, size_t len)
{
    if (!g.deliver_sa_valid || g.deliver_fd < 0)
        return;
    sendto(g.deliver_fd, buf, len, MSG_NOSIGNAL,
           (struct sockaddr *)&g.deliver_sa, sizeof(g.deliver_sa));
}

static int bind_listen(uint16_t port, int socktype)
{
    int fd = socket(AF_INET, socktype, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        dr_log("bind port %u failed: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    if (socktype == SOCK_STREAM && listen(fd, 16) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* data interfaces                                                     */
/* ------------------------------------------------------------------ */

static void data_endpoint_remove_locked(struct dr_data_if *d,
                                        struct data_endpoint *endpoint);

struct data_conn_arg {
    struct dr_data_if *d;
    struct data_endpoint *endpoint;
};

static struct data_endpoint *data_endpoint_find_udp_locked(
    struct dr_data_if *d, const struct sockaddr_in *address)
{
    for (struct data_endpoint *endpoint = d->endpoints; endpoint;
         endpoint = endpoint->next) {
        if (endpoint->tcp_fd < 0 &&
            endpoint->udp_address.sin_addr.s_addr == address->sin_addr.s_addr &&
            endpoint->udp_address.sin_port == address->sin_port)
            return endpoint;
    }
    return NULL;
}

/* Reuse the lowest free endpoint id so "data0:3" does not creep upwards
 * over time; the id is part of the route peer name shown to the user. */
static int data_endpoint_alloc_id(struct dr_data_if *d)
{
    for (int candidate = 0; candidate < 10000; candidate++) {
        int used = 0;
        for (struct data_endpoint *e = d->endpoints; e; e = e->next)
            if (e->id == candidate) { used = 1; break; }
        if (!used)
            return candidate;
    }
    return -1;
}

static struct data_endpoint *data_endpoint_add_udp_locked(
    struct dr_data_if *d, const struct sockaddr_in *address)
{
    struct data_endpoint *endpoint = data_endpoint_find_udp_locked(d, address);
    if (endpoint) {
        endpoint->last_seen = time(NULL);
        return endpoint;
    }
    if (d->max_connect > 0 && d->endpoint_count >= d->max_connect)
        return NULL;
    endpoint = calloc(1, sizeof(*endpoint));
    if (!endpoint)
        return NULL;
    int id = data_endpoint_alloc_id(d);
    endpoint->id = id >= 0 ? id : d->next_endpoint_id++;
    endpoint->tcp_fd = -1;
    endpoint->udp_address = *address;
    endpoint->last_seen = time(NULL);
    endpoint->next = d->endpoints;
    d->endpoints = endpoint;
    d->endpoint_count++;
    return endpoint;
}

static struct data_endpoint *data_endpoint_add_tcp_locked(
    struct dr_data_if *d, int fd)
{
    /* Obergrenze: ohne Konfiguration 64 Endpunkte pro Schnittstelle.
     * Jeder Endpunkt bekommt einen Thread - ohne Grenze kann ein
     * Verbindungssturm den Router in die Knie zwingen. */
    int limit = d->max_connect > 0 ? d->max_connect : 64;
    if (d->endpoint_count >= limit)
        return NULL;
    struct data_endpoint *endpoint = calloc(1, sizeof(*endpoint));
    if (!endpoint)
        return NULL;
    int id = data_endpoint_alloc_id(d);
    endpoint->id = id >= 0 ? id : d->next_endpoint_id++;
    endpoint->tcp_fd = fd;
    endpoint->last_seen = time(NULL);
    endpoint->next = d->endpoints;
    d->endpoints = endpoint;
    d->endpoint_count++;
    return endpoint;
}

static void data_endpoint_remove_locked(struct dr_data_if *d,
                                        struct data_endpoint *endpoint)
{
    struct data_endpoint **link = &d->endpoints;
    while (*link) {
        if (*link == endpoint) {
            char peer[64];
            snprintf(peer, sizeof(peer), "%s:%d", d->name, endpoint->id);
            *link = endpoint->next;
            d->endpoint_count--;
            free(endpoint);
            dst_route_purge_peer(peer);
            return;
        }
        link = &(*link)->next;
    }
}

static int data_allows(struct dr_data_if *d, uint8_t type)
{
    pthread_mutex_lock(&d->lock);
    int ok = !d->filter_active ||
             (d->filter[type >> 3] & (1u << (type & 7)));
    pthread_mutex_unlock(&d->lock);
    return ok;
}

static void data_if_stop(struct dr_data_if *d)
{
    pthread_mutex_lock(&d->lock);
    d->stop = 1;
    int lfd = d->listen_fd;
    d->listen_fd = -1;
    for (struct data_endpoint *endpoint = d->endpoints; endpoint;
         endpoint = endpoint->next) {
        if (endpoint->tcp_fd >= 0)
            shutdown(endpoint->tcp_fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&d->lock);

    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
    if (d->has_thread && !pthread_equal(pthread_self(), d->thread))
        pthread_join(d->thread, NULL);
    d->has_thread = 0;

    for (int i = 0; i < 20; i++) {
        pthread_mutex_lock(&d->lock);
        int tcp_count = 0;
        for (struct data_endpoint *endpoint = d->endpoints; endpoint;
             endpoint = endpoint->next)
            if (endpoint->tcp_fd >= 0)
                tcp_count++;
        pthread_mutex_unlock(&d->lock);
        if (tcp_count == 0)
            break;
        usleep(100000);
    }

    pthread_mutex_lock(&d->lock);
    while (d->endpoints) {
        struct data_endpoint *endpoint = d->endpoints;
        d->endpoints = endpoint->next;
        if (endpoint->tcp_fd >= 0)
            close(endpoint->tcp_fd);
        free(endpoint);
        d->endpoint_count--;
    }
    d->endpoint_count = 0;
    d->next_endpoint_id = 0;
    pthread_mutex_unlock(&d->lock);
    d->stop = 0;
}

static void *data_tcp_conn_thread(void *arg)
{
    struct data_conn_arg *a = arg;
    struct dr_data_if *d = a->d;
    struct data_endpoint *endpoint = a->endpoint;
    int fd = endpoint->tcp_fd;
    free(a);

    uint8_t *buf = malloc(DR_MAX_PACKET);
    if (!buf) {
        pthread_mutex_lock(&d->lock);
        data_endpoint_remove_locked(d, endpoint);
        pthread_mutex_unlock(&d->lock);
        close(fd);
        return NULL;
    }

    while (g.running && !d->stop) {
        uint8_t hdr[DR_HEADER_LEN];
        if (recv_exact(fd, hdr, sizeof(hdr), &d->stop) != (int)sizeof(hdr))
            break;
        if (dr_get32(hdr) != DR_MAGIC || hdr[4] != DR_VERSION)
            break;
        uint32_t plen = dr_get32(hdr + 48);
        if (plen > DR_MAX_PAYLOAD)
            break;
        memcpy(buf, hdr, sizeof(hdr));
        if (plen && recv_exact(fd, buf + sizeof(hdr), plen, &d->stop) != (int)plen)
            break;

        struct dr_packet pkt;
        int ok = packet_decode(buf, sizeof(hdr) + plen, &pkt);
        if (ok)
            endpoint_note_heartbeat(endpoint, &pkt);
        if (!ok || pkt.type == DR_TYPE_HEARTBEAT ||
            pkt.type == DR_TYPE_ROUTING || data_allows(d, pkt.type)) {
            pthread_mutex_lock(&d->lock);
            endpoint->last_seen = time(NULL);
            endpoint->rx_packets++;
            d->rx_packets++;
            pthread_mutex_unlock(&d->lock);
            char from[64];
            snprintf(from, sizeof(from), "%s:%d", d->name, endpoint->id);
            router_handle_packet_src(buf, sizeof(hdr) + plen, from,
                                     NULL, endpoint->tcp_fd);
        }
    }

    free(buf);
    pthread_mutex_lock(&d->lock);
    data_endpoint_remove_locked(d, endpoint);
    pthread_mutex_unlock(&d->lock);
    close(fd);
    return NULL;
}

static void *data_tcp_listener_thread(void *arg)
{
    struct dr_data_if *d = arg;
    while (g.running && !d->stop) {
        int lfd = d->listen_fd;
        if (lfd < 0) {
            usleep(200000);
            continue;
        }
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0)
            continue;
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0)
            continue;
        set_nodelay(fd);
        pthread_mutex_lock(&d->lock);
        struct data_endpoint *endpoint = data_endpoint_add_tcp_locked(d, fd);
        pthread_mutex_unlock(&d->lock);
        if (!endpoint) {
            close(fd);
            continue;
        }

        struct data_conn_arg *a = malloc(sizeof(*a));
        if (!a) {
            pthread_mutex_lock(&d->lock);
            data_endpoint_remove_locked(d, endpoint);
            pthread_mutex_unlock(&d->lock);
            close(fd);
            continue;
        }
        a->d = d;
        a->endpoint = endpoint;
        pthread_t t;
        if (pthread_create(&t, NULL, data_tcp_conn_thread, a) == 0)
            pthread_detach(t);
        else {
            free(a);
            pthread_mutex_lock(&d->lock);
            data_endpoint_remove_locked(d, endpoint);
            pthread_mutex_unlock(&d->lock);
            close(fd);
        }
    }
    return NULL;
}

static void *data_udp_thread(void *arg)
{
    struct dr_data_if *d = arg;
    uint8_t buf[DR_MAX_PACKET];
    while (g.running && !d->stop) {
        int lfd = d->listen_fd;
        if (lfd < 0) {
            usleep(200000);
            continue;
        }
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0)
            continue;
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(lfd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0)
            continue;

        pthread_mutex_lock(&d->lock);
        struct data_endpoint *endpoint = data_endpoint_add_udp_locked(d, &src);
        if (endpoint) {
            endpoint->rx_packets++;
            d->rx_packets++;
        }
        pthread_mutex_unlock(&d->lock);
        if (!endpoint)
            continue;

        struct dr_packet pkt;
        int ok = packet_decode(buf, (size_t)n, &pkt);
        if (ok)
            endpoint_note_heartbeat(endpoint, &pkt);
        if (!ok || pkt.type == DR_TYPE_HEARTBEAT ||
            pkt.type == DR_TYPE_ROUTING || data_allows(d, pkt.type)) {
            char from[64];
            snprintf(from, sizeof(from), "%s:%d", d->name, endpoint->id);
            router_handle_packet_src(buf, (size_t)n, from, &src, -1);
        }
    }
    return NULL;
}

static void endpoint_note_heartbeat(struct data_endpoint *endpoint,
                                    const struct dr_packet *pkt)
{
    if (!endpoint || pkt->type != DR_TYPE_HEARTBEAT || pkt->payload_len < 2)
        return;

    /* Aufbau des Heartbeats: "<Programm Version Datum>" und optional
     * dahinter "|9" bzw. "|32,33" - die Typen, die dieses Programm
     * verarbeitet.  Ohne den Zusatz bekommt der Endpunkt weiter alles,
     * damit alte Programme unveraendert laufen. */
    const uint8_t *p = pkt->payload;
    size_t text_len = pkt->payload_len;
    for (size_t i = 0; i < pkt->payload_len; i++)
        if (p[i] == 0) { text_len = i; break; }
    /* Typenliste abschneiden und merken */
    uint8_t mask[32] = {0};
    int has_types = 0;
    for (size_t i = 0; i < text_len; i++)
        if (p[i] == '|') { text_len = i; break; }
    if (text_len < pkt->payload_len) {
        size_t i = text_len + 1;
        while (i < pkt->payload_len) {
            int val = 0, digits = 0;
            while (i < pkt->payload_len && p[i] >= '0' && p[i] <= '9') {
                val = val * 10 + (p[i] - '0');
                i++; digits++;
            }
            if (digits && val < 256) {
                mask[val >> 3] |= (uint8_t)(1u << (val & 7));
                has_types = 1;
            }
            if (i < pkt->payload_len && (p[i] == ',' || p[i] == ' '))
                i++;
            else if (i < pkt->payload_len && p[i] != ',')
                break;
        }
    }

    size_t n = text_len;
    if (n > sizeof(endpoint->client) - 1)
        n = sizeof(endpoint->client) - 1;
    memcpy(endpoint->client, p, n);
    endpoint->client[n] = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)endpoint->client[i];
        if (c < 32 || c > 126) {
            endpoint->client[i] = 0;
            break;
        }
    }

    if (has_types) {
        memcpy(endpoint->types, mask, 32);
        endpoint->types_known = 1;
    }
}

static void *data_remote_tcp_thread(void *arg)
{
    struct dr_data_if *d = arg;
    while (g.running && !d->stop) {
        int fd = tcp_connect(d->remote_addr, d->remote_port, 3000);
        if (fd < 0) {
            for (int i = 0; i < 20 && !d->stop; i++)
                usleep(100000);
            continue;
        }
        set_nodelay(fd);
        pthread_mutex_lock(&d->lock);
        struct data_endpoint *endpoint = data_endpoint_add_tcp_locked(d, fd);
        pthread_mutex_unlock(&d->lock);
        if (!endpoint) {
            close(fd);
            for (int i = 0; i < 20 && !d->stop; i++)
                usleep(100000);
            continue;
        }
        struct data_conn_arg *a = malloc(sizeof(*a));
        if (!a) {
            pthread_mutex_lock(&d->lock);
            data_endpoint_remove_locked(d, endpoint);
            pthread_mutex_unlock(&d->lock);
            close(fd);
            continue;
        }
        a->d = d;
        a->endpoint = endpoint;
        data_tcp_conn_thread(a);
        if (!d->stop)
            for (int i = 0; i < 20 && !d->stop; i++)
                usleep(100000);
    }
    return NULL;
}

static void *data_remote_udp_thread(void *arg)
{
    struct dr_data_if *d = arg;
    struct sockaddr_in remote_address;
    if (resolve_ipv4(d->remote_addr, d->remote_port, &remote_address) != 0)
        return NULL;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return NULL;
    struct sockaddr_in local = { .sin_family = AF_INET,
                                 .sin_addr.s_addr = htonl(INADDR_ANY),
                                 .sin_port = 0 };
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        close(fd);
        return NULL;
    }

    pthread_mutex_lock(&d->lock);
    d->listen_fd = fd;
    struct data_endpoint *endpoint =
        data_endpoint_add_udp_locked(d, &remote_address);
    pthread_mutex_unlock(&d->lock);
    if (!endpoint) {
        close(fd);
        return NULL;
    }

    uint8_t buffer[DR_MAX_PACKET];
    while (g.running && !d->stop) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int ready = poll(&pfd, 1, 500);
        if (ready <= 0)
            continue;
        ssize_t received = recv(fd, buffer, sizeof(buffer), 0);
        if (received <= 0)
            continue;
        pthread_mutex_lock(&d->lock);
        endpoint->last_seen = time(NULL);
        endpoint->rx_packets++;
        d->rx_packets++;
        pthread_mutex_unlock(&d->lock);

        struct dr_packet pkt;
        int ok = packet_decode(buffer, (size_t)received, &pkt);
        if (ok)
            endpoint_note_heartbeat(endpoint, &pkt);
        if (!ok || pkt.type == DR_TYPE_HEARTBEAT ||
            pkt.type == DR_TYPE_ROUTING || data_allows(d, pkt.type)) {
            char from[64];
            snprintf(from, sizeof(from), "%s:%d", d->name, endpoint->id);
            router_handle_packet_src(buffer, (size_t)received, from,
                                     &remote_address, -1);
        }
    }
    close(fd);
    return NULL;
}

static void peer_send_heartbeats(void)
{
    time_t now = time(NULL);
    uint8_t wire[DR_HEADER_LEN + 256];
    size_t wire_length = 0;
    int have_packet = 0;

    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        /* UDP peers never go through a handshake, so "connected" is only
         * meaningful for TCP; for UDP a known peer address is enough. */
        if (p->transport == DR_UDP ? !p->sa_valid
                                   : (!p->connected || p->tcp_fd < 0))
            continue;
        pthread_mutex_lock(&p->lock);
        if (now - p->last_heartbeat < 10) {
            pthread_mutex_unlock(&p->lock);
            continue;
        }
        p->last_heartbeat = now;
        char name[32];
        snprintf(name, sizeof(name), "%s", p->name);
        pthread_mutex_unlock(&p->lock);

        if (!have_packet) {
            uint32_t hb_len = 0;
            const uint8_t *hb = router_heartbeat(&hb_len);
            struct dr_packet pkt;
            memset(&pkt, 0, sizeof(pkt));
            pkt.type = DR_TYPE_HEARTBEAT;
            pkt.hops = 0;
            pkt.max_hops = 1;
            pkt.id = packet_new_id();
            pkt.timestamp = dr_now_ms();
            pkt.origin = g.cfg.router_id;
            pkt.payload = hb;
            pkt.payload_len = hb_len;
            wire_length = packet_encode(&pkt, wire, sizeof(wire));
            if (!wire_length)
                continue;
            have_packet = 1;
        }
        peer_send_name(name, wire, wire_length);
    }
}

static void data_send_heartbeats(void)
{
    time_t now = time(NULL);

    /* Heartbeat ZUERST bauen: router_heartbeat() nimmt g.data_lock.  Wird
     * es spaeter unter d->lock gerufen, entsteht eine Sperrumkehr
     * (d->lock -> g.data_lock) gegen den Verteiler (g.data_lock -> d->lock)
     * - genau daran ist der Router am 14.12. um 09:44 stehen geblieben. */
    uint32_t hb_len = 0;
    const uint8_t *hb = router_heartbeat(&hb_len);
    struct dr_packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = DR_TYPE_HEARTBEAT;
    pkt.hops = 0;
    pkt.max_hops = 1;
    pkt.id = packet_new_id();
    pkt.timestamp = dr_now_ms();
    pkt.origin = g.cfg.router_id;
    pkt.payload = hb;
    pkt.payload_len = hb_len;
    uint8_t wire[DR_HEADER_LEN + 256];
    size_t wire_length = packet_encode(&pkt, wire, sizeof(wire));
    if (!wire_length)
        return;

    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        if (now - d->last_heartbeat < 10) {
            pthread_mutex_unlock(&d->lock);
            continue;
        }
        d->last_heartbeat = now;
        for (struct data_endpoint *endpoint = d->endpoints; endpoint;
             endpoint = endpoint->next) {
            if (endpoint->tcp_fd >= 0) {
                send_all(endpoint->tcp_fd, wire, wire_length);
            } else if (d->listen_fd >= 0) {
                sendto(d->listen_fd, wire, wire_length, MSG_NOSIGNAL,
                       (struct sockaddr *)&endpoint->udp_address,
                       sizeof(endpoint->udp_address));
            }
        }
        pthread_mutex_unlock(&d->lock);
    }
}

int data_if_upsert(const char *name, const char *label, uint16_t port,
                   int protocol)
{
    if (!name || !*name)
        return -1;
    int idx = -1;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        if (g.data[i].used && !strcmp(g.data[i].name, name)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_DATA; i++) {
            if (!g.data[i].used) {
                idx = i;
                memset(&g.data[i], 0, sizeof(g.data[i]));
                pthread_mutex_init(&g.data[i].lock, NULL);
                g.data[i].used = 1;
                g.data[i].listen_fd = -1;
                g.data[i].timeout = 30;
                snprintf(g.data[i].name, sizeof(g.data[i].name), "%s", name);
                break;
            }
        }
    }
    if (idx >= 0) {
        struct dr_data_if *d = &g.data[idx];
        if (label)
            snprintf(d->label, sizeof(d->label), "%s", label);
        if (port)
            d->port = port;
        if (protocol)
            d->protocol = protocol;
    }
    pthread_mutex_unlock(&g.data_lock);
    return idx;
}

int data_if_find(const char *name)
{
    int idx = -1;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        if (g.data[i].used && !strcmp(g.data[i].name, name)) {
            idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&g.data_lock);
    return idx;
}

void data_if_remove(const char *name)
{
    int idx = data_if_find(name);
    if (idx < 0)
        return;
    struct dr_data_if *d = &g.data[idx];
    data_if_stop(d);
    pthread_mutex_lock(&g.data_lock);
    d->used = 0;
    pthread_mutex_unlock(&g.data_lock);
}

void data_if_apply(int idx)
{
    if (idx < 0 || idx >= DR_MAX_DATA)
        return;
    struct dr_data_if *d = &g.data[idx];
    if (!d->used)
        return;

    data_if_stop(d);
    if (d->protocol != DR_TCP && d->protocol != DR_UDP)
        return;

    if (d->remote_addr[0] && d->remote_port) {
        void *(*remote_fn)(void *) = d->protocol == DR_TCP
            ? data_remote_tcp_thread : data_remote_udp_thread;
        if (pthread_create(&d->thread, NULL, remote_fn, d) == 0) {
            d->has_thread = 1;
            dr_log("data %s connecting to %s:%u (%s)", d->name,
                   d->remote_addr, d->remote_port,
                   d->protocol == DR_TCP ? "tcp" : "udp");
        }
        return;
    }

    if (!d->port)
        return;

    int fd = bind_listen(d->port, d->protocol == DR_TCP ? SOCK_STREAM : SOCK_DGRAM);
    if (fd < 0) {
        dr_log("data %s: cannot bind %s port %u", d->name,
               d->protocol == DR_TCP ? "tcp" : "udp", d->port);
        return;
    }

    pthread_mutex_lock(&d->lock);
    d->listen_fd = fd;
    pthread_mutex_unlock(&d->lock);

    void *(*fn)(void *) = d->protocol == DR_TCP
        ? data_tcp_listener_thread : data_udp_thread;
    if (pthread_create(&d->thread, NULL, fn, d) == 0) {
        d->has_thread = 1;
        dr_log("data %s listening on %s port %u", d->name,
               d->protocol == DR_TCP ? "tcp" : "udp", d->port);
    }
}

int data_if_permit_add(const char *name, uint8_t type)
{
    int idx = data_if_find(name);
    if (idx < 0)
        return -1;
    struct dr_data_if *d = &g.data[idx];
    pthread_mutex_lock(&d->lock);
    d->filter[type >> 3] |= (uint8_t)(1u << (type & 7));
    d->filter_active = 1;
    pthread_mutex_unlock(&d->lock);
    return 0;
}

int data_if_permit_del(const char *name, uint8_t type)
{
    int idx = data_if_find(name);
    if (idx < 0)
        return -1;
    struct dr_data_if *d = &g.data[idx];
    pthread_mutex_lock(&d->lock);
    d->filter[type >> 3] &= (uint8_t)~(1u << (type & 7));
    int any = 0;
    for (int i = 0; i < 32; i++)
        if (d->filter[i]) { any = 1; break; }
    if (!any)
        d->filter_active = 0;
    pthread_mutex_unlock(&d->lock);
    return 0;
}

int data_if_permit_clear(const char *name)
{
    int idx = data_if_find(name);
    if (idx < 0)
        return -1;
    struct dr_data_if *d = &g.data[idx];
    pthread_mutex_lock(&d->lock);
    memset(d->filter, 0, sizeof(d->filter));
    d->filter_active = 0;
    pthread_mutex_unlock(&d->lock);
    return 0;
}

int net_data_endpoint_id(const char *iface, int tcp_fd,
                          const struct sockaddr_in *src)
{
    int idx = data_if_find(iface);
    if (idx < 0)
        return -1;
    struct dr_data_if *d = &g.data[idx];
    int id = -1;
    pthread_mutex_lock(&d->lock);
    for (struct data_endpoint *e = d->endpoints; e; e = e->next) {
        if (tcp_fd >= 0 && e->tcp_fd == tcp_fd) {
            id = e->id;
            break;
        }
        if (src && e->tcp_fd < 0 &&
            e->udp_address.sin_addr.s_addr == src->sin_addr.s_addr &&
            e->udp_address.sin_port == src->sin_port) {
            id = e->id;
            break;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return id;
}

int net_data_announce(const uint8_t *wire, size_t len)
{
    int sent = 0;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used || d->no_announce)
            continue;
        pthread_mutex_lock(&d->lock);
        for (struct data_endpoint *endpoint = d->endpoints; endpoint;
             endpoint = endpoint->next) {
            /* Nur Endpunkte, die im Heartbeat Typ 4 angemeldet haben,
             * bekommen Routing-Ankuendigungen. Solange noch kein
             * Heartbeat da ist (erste Sekunden), wird weiter gesendet. */
            if (endpoint->types_known &&
                !(endpoint->types[DR_TYPE_ROUTING >> 3] &
                  (1u << (DR_TYPE_ROUTING & 7))))
                continue;
            int rc = -1;
            if (endpoint->tcp_fd >= 0) {
                rc = send_all(endpoint->tcp_fd, wire, len); if (rc) { if (!endpoint->send_stuck) endpoint->send_stuck = time(NULL); } else endpoint->send_stuck = 0;
            } else if (d->listen_fd >= 0) {
                ssize_t n = sendto(d->listen_fd, wire, len, MSG_NOSIGNAL,
                                   (struct sockaddr *)&endpoint->udp_address,
                                   sizeof(endpoint->udp_address));
                rc = (n == (ssize_t)len) ? 0 : -1;
            }
            if (rc == 0) {
                endpoint->tx_packets++;
                d->tx_packets++;
                sent++;
            }
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);
    return sent;
}

/* Deliver a packet to exactly one local endpoint, addressed by its route
 * name "dataN:id".  Returns 0 when it was sent, -1 otherwise. */
int net_deliver_endpoint(const char *name, const uint8_t *wire, size_t len)
{
    if (!name)
        return -1;
    const char *colon = strchr(name, ':');
    if (!colon)
        return -1;
    char ifname[32];
    size_t n = (size_t)(colon - name);
    if (n == 0 || n >= sizeof(ifname))
        return -1;
    memcpy(ifname, name, n);
    ifname[n] = 0;
    int id = atoi(colon + 1);

    int rc = -1;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used || strcmp(d->name, ifname))
            continue;
        pthread_mutex_lock(&d->lock);
        for (struct data_endpoint *e = d->endpoints; e; e = e->next) {
            if (e->id != id)
                continue;
            if (e->tcp_fd >= 0) {
                rc = send_all(e->tcp_fd, wire, len); if (rc) { if (!e->send_stuck) e->send_stuck = time(NULL); } else e->send_stuck = 0;
            } else if (d->listen_fd >= 0) {
                ssize_t s = sendto(d->listen_fd, wire, len, MSG_NOSIGNAL,
                                   (struct sockaddr *)&e->udp_address,
                                   sizeof(e->udp_address));
                rc = (s == (ssize_t)len) ? 0 : -1;
            }
            if (rc == 0) {
                e->tx_packets++;
                d->tx_packets++;
            }
            break;
        }
        pthread_mutex_unlock(&d->lock);
        break;
    }
    pthread_mutex_unlock(&g.data_lock);
    return rc;
}

int net_deliver_data(const struct dr_packet *pkt, const uint8_t *wire,
                      size_t len, const char *except,
                      const struct sockaddr_in *src, int src_fd)
{
    int delivered = 0;
    (void)except;
    if (pkt->type <= DR_TYPE_ROUTING)
        return 0;

    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;

        pthread_mutex_lock(&d->lock);
        int allowed = !d->filter_active ||
            (d->filter[pkt->type >> 3] & (1u << (pkt->type & 7)));
        if (allowed) {
            for (struct data_endpoint *endpoint = d->endpoints; endpoint;
                 endpoint = endpoint->next) {
                /* Never send a packet back to the endpoint it came from,
                 * but do deliver it to the other endpoints of the same
                 * interface (a hub or bridge may share it with others). */
                if (src_fd >= 0 && endpoint->tcp_fd == src_fd)
                    continue;
                if (src && endpoint->tcp_fd < 0 &&
                    endpoint->udp_address.sin_addr.s_addr ==
                        src->sin_addr.s_addr &&
                    endpoint->udp_address.sin_port == src->sin_port)
                    continue;

                /* Nur wer im Heartbeat meldet, was er verarbeitet, bekommt
                 * Daten.  Wer nichts meldet, bekommt nichts - so faellt ein
                 * nicht angepasstes Programm sofort auf, statt still jeden
                 * fremden Typ mitzulesen.  Steuerpakete (bis Typ 4) gehen
                 * immer durch. */
                if (pkt->type > DR_TYPE_ROUTING &&
                    (!endpoint->types_known ||
                     !(endpoint->types[pkt->type >> 3] &
                       (uint8_t)(1u << (pkt->type & 7)))))
                    continue;

                int rc = -1;
                if (endpoint->tcp_fd >= 0) {
                    rc = send_all(endpoint->tcp_fd, wire, len); if (rc) { if (!endpoint->send_stuck) endpoint->send_stuck = time(NULL); } else endpoint->send_stuck = 0;
                } else if (d->listen_fd >= 0) {
                    ssize_t n = sendto(d->listen_fd, wire, len, MSG_NOSIGNAL,
                                       (struct sockaddr *)&endpoint->udp_address,
                                       sizeof(endpoint->udp_address));
                    rc = (n == (ssize_t)len) ? 0 : -1;
                }
                if (rc == 0) {
                    endpoint->tx_packets++;
                    d->tx_packets++;
                    delivered++;
                }
            }
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);
    return delivered;
}

int net_start(void)
{
    pthread_t t;

    g.telnet_fd = bind_listen(g.cfg.telnet_port, SOCK_STREAM);
    if (g.telnet_fd >= 0) {
        if (pthread_create(&t, NULL, telnet_accept_thread, NULL) == 0)
            pthread_detach(t);
        else
            close(g.telnet_fd), g.telnet_fd = -1;
        dr_log("telnet listening on port %u", g.cfg.telnet_port);
    } else {
        dr_log("telnet: cannot bind port %u", g.cfg.telnet_port);
    }

    web_start();

    /* outbound UDP socket (ephemeral source port) */
    g.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    g.tcp_fd = -1;

    for (int i = 0; i < DR_MAX_DATA; i++) {
        if (g.data[i].used)
            data_if_apply(i);
    }

    for (int i = 0; i < DR_MAX_PEERS; i++) {
        if (g.peers[i].used)
            peer_apply(i);
    }

    pthread_create(&t, NULL, adv_thread, NULL);
    pthread_detach(t);
    return 0;
}





int net_set_deliver(const char *addr, uint16_t port)
{
    struct sockaddr_in sa;
    if (resolve_ipv4(addr, port, &sa) != 0)
        return -1;
    if (g.deliver_fd < 0) {
        g.deliver_fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (g.deliver_fd < 0)
            return -1;
    }
    g.deliver_sa = sa;
    g.deliver_sa_valid = 1;
    return 0;
}


/* ---------------- Ports zur Laufzeit umstellen (CLI) ---------------- */

static int telnet_thread_started;

static void telnet_ensure_thread(void)
{
    if (telnet_thread_started)
        return;
    pthread_t t;
    if (pthread_create(&t, NULL, telnet_accept_thread, NULL) == 0) {
        pthread_detach(t);
        telnet_thread_started = 1;
    }
}

int net_rebind_telnet(uint16_t port)
{
    int fd = bind_listen(port, SOCK_STREAM);
    if (fd < 0)
        return -1;
    int old = g.telnet_fd;
    g.telnet_fd = fd;
    pthread_mutex_lock(&g.cfg_lock);
    g.cfg.telnet_port = port;
    pthread_mutex_unlock(&g.cfg_lock);
    if (old >= 0) {
        shutdown(old, SHUT_RDWR);
        close(old);
    }
    telnet_ensure_thread();
    dr_log("telnet port changed to %u", port);
    return 0;
}

int net_rebind_peer(uint16_t port)
{
    int t = bind_listen(port, SOCK_STREAM);
    int u = bind_listen(port, SOCK_DGRAM);
    if (t < 0 || u < 0) {
        if (t >= 0) close(t);
        if (u >= 0) close(u);
        return -1;
    }
    int oldt = g.tcp_fd;
    int oldu = g.udp_fd;
    g.tcp_fd = t;
    g.udp_fd = u;
    g.cfg.peer_tcp_port = port;
    g.cfg.peer_udp_port = port;
    if (oldt >= 0) { shutdown(oldt, SHUT_RDWR); close(oldt); }
    if (oldu >= 0) close(oldu);
    dr_log("peer link ports changed to tcp=%u udp=%u", port, port);
    return 0;
}

int net_rebind_peer_tcp(uint16_t port)
{
    int t = bind_listen(port, SOCK_STREAM);
    if (t < 0)
        return -1;
    int old = g.tcp_fd;
    g.tcp_fd = t;
    g.cfg.peer_tcp_port = port;
    if (old >= 0) { shutdown(old, SHUT_RDWR); close(old); }
    dr_log("peer tcp port changed to %u", port);
    return 0;
}

int net_rebind_peer_udp(uint16_t port)
{
    int u = bind_listen(port, SOCK_DGRAM);
    if (u < 0)
        return -1;
    int old = g.udp_fd;
    g.udp_fd = u;
    g.cfg.peer_udp_port = port;
    if (old >= 0) close(old);
    dr_log("peer udp port changed to %u", port);
    return 0;
}

void net_shutdown(void)
{
    if (g.telnet_fd >= 0) { close(g.telnet_fd); g.telnet_fd = -1; }
    if (g.tcp_fd >= 0) { close(g.tcp_fd); g.tcp_fd = -1; }
    if (g.udp_fd >= 0) { close(g.udp_fd); g.udp_fd = -1; }
    if (g.inject_fd >= 0) { close(g.inject_fd); g.inject_fd = -1; }
    if (g.deliver_fd >= 0) { close(g.deliver_fd); g.deliver_fd = -1; }
}
