/*
 * web.c - HTTP/JSON interface for the datarouter
 *
 * Read-only view of the router state for a web frontend. Configured in
 * Cisco style:
 *
 *   interface http
 *    port 8090
 *   !
 *
 * Endpoints
 *   /                  small built-in dashboard (HTML)
 *   /api               index of the endpoints
 *   /api/status        hostname, router-id, uptime, ports
 *   /api/interfaces    data interfaces and their endpoints
 *   /api/peers         peer links
 *   /api/routes        destination routes
 *   /api/statistics    counters
 *   /api/clock         router time and uptime
 *
 * Die Topologie liefert der Dienst "map" (Typ-4-Abonnent), nicht der Router.
 *
 * Everything is served read-only; there is no write path.
 */
#include "datarouter.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define WEB_MAX_REQUEST   8192
#define WEB_MAX_RESPONSE  (1024 * 1024)

/* ---------- growing buffer ---------- */

struct jbuf {
    char  *p;
    size_t len;
    size_t cap;
    int    overflow;
};

static void jb_init(struct jbuf *b)
{
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->overflow = 0;
}

static void jb_need(struct jbuf *b, size_t extra)
{
    if (b->overflow)
        return;
    if (b->len + extra + 1 > WEB_MAX_RESPONSE) {
        b->overflow = 1;
        return;
    }
    if (b->len + extra + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + extra + 1)
        cap *= 2;
    char *np = realloc(b->p, cap);
    if (!np) {
        b->overflow = 1;
        return;
    }
    b->p = np;
    b->cap = cap;
}

static void jb_addn(struct jbuf *b, const char *s, size_t n)
{
    jb_need(b, n);
    if (b->overflow)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void jb_add(struct jbuf *b, const char *s)
{
    jb_addn(b, s, strlen(s));
}

static void jb_addf(struct jbuf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(tmp)) {
        b->overflow = 1;
        return;
    }
    jb_addn(b, tmp, (size_t)n);
}

/* JSON string with escaping */
static void jb_str(struct jbuf *b, const char *s)
{
    jb_add(b, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
            case '"':  jb_add(b, "\\\""); break;
            case '\\': jb_add(b, "\\\\"); break;
            case '\n': jb_add(b, "\\n"); break;
            case '\r': jb_add(b, "\\r"); break;
            case '\t': jb_add(b, "\\t"); break;
            default:
                if (*p < 0x20)
                    jb_addf(b, "\\u%04x", *p);
                else
                    jb_addn(b, (const char *)p, 1);
            }
        }
    }
    jb_add(b, "\"");
}

/* ---------- endpoint builders ---------- */

static void json_status(struct jbuf *b)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&g.cfg_lock);
    char host[sizeof(g.cfg.hostname)];
    snprintf(host, sizeof(host), "%s", g.cfg.hostname);
    uint32_t rid = g.cfg.router_id;
    uint16_t web = g.cfg.web_port;
    pthread_mutex_unlock(&g.cfg_lock);

    int ifs = 0, peers = 0, routes = 0;
    for (int i = 0; i < DR_MAX_DATA; i++)
        if (g.data[i].used) ifs++;
    for (int i = 0; i < DR_MAX_PEERS; i++)
        if (g.peers[i].used) peers++;
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++)
        if (g.dst_routes[i].used) routes++;

    jb_add(b, "{");
    jb_add(b, "\"hostname\":"); jb_str(b, host);
    jb_addf(b, ",\"router_id\":%u", rid);
    jb_addf(b, ",\"router_id_hex\":\"%08X\"", rid);
    jb_addf(b, ",\"uptime\":%lld", (long long)(now - g.stats.started));
    jb_addf(b, ",\"web_port\":%u", web);
    jb_addf(b, ",\"interfaces\":%d", ifs);
    jb_addf(b, ",\"peers\":%d", peers);
    jb_addf(b, ",\"routes\":%d", routes);
    jb_addf(b, ",\"version\":\"%s\"", DR_SOFTWARE_VERSION);
    jb_add(b, ",\"build\":");
    jb_addf(b, "\"%s %s\"", __DATE__, __TIME__);
    jb_add(b, "}");
}

static void json_interfaces(struct jbuf *b)
{
    jb_add(b, "[");
    int first = 1;
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        if (!first) jb_add(b, ",");
        first = 0;
        jb_add(b, "{");
        jb_add(b, "\"name\":"); jb_str(b, d->name);
        jb_add(b, ",\"label\":"); jb_str(b, d->label);
        jb_addf(b, ",\"port\":%u", d->port);
        jb_addf(b, ",\"protocol\":\"%s\"", d->protocol == DR_TCP ? "tcp" : "udp");
        jb_addf(b, ",\"timeout\":%d", d->timeout);
        jb_addf(b, ",\"max_connect\":%d", d->max_connect);
        jb_addf(b, ",\"endpoints\":%d", d->endpoint_count);
        jb_addf(b, ",\"rx_packets\":%llu", (unsigned long long)d->rx_packets);
        jb_addf(b, ",\"tx_packets\":%llu", (unsigned long long)d->tx_packets);
        jb_add(b, ",\"list\":[");
        int f2 = 1;
        for (struct data_endpoint *e = d->endpoints; e; e = e->next) {
            char ip[INET_ADDRSTRLEN] = "-";
            uint16_t eport = ntohs(e->udp_address.sin_port);

            /* TCP endpoints carry no udp_address - ask the socket */
            if (e->tcp_fd >= 0) {
                struct sockaddr_in peer;
                socklen_t plen = sizeof(peer);
                if (getpeername(e->tcp_fd, (struct sockaddr *)&peer, &plen) == 0) {
                    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
                    eport = ntohs(peer.sin_port);
                }
            } else {
                inet_ntop(AF_INET, &e->udp_address.sin_addr, ip, sizeof(ip));
            }
            if (!f2) jb_add(b, ",");
            f2 = 0;
            jb_add(b, "{");
            jb_addf(b, "\"id\":%d", e->id);
            jb_add(b, ",\"address\":"); jb_str(b, ip);
            jb_addf(b, ",\"port\":%u", eport);
            jb_add(b, ",\"client\":"); jb_str(b, e->client);
            jb_addf(b, ",\"last_seen\":%lld", (long long)e->last_seen);
            jb_addf(b, ",\"rx\":%llu", (unsigned long long)e->rx_packets);
            jb_addf(b, ",\"tx\":%llu", (unsigned long long)e->tx_packets);
            /* Gemeldete Typen als Liste, z.B. "32,33"; leer = keine Meldung */
            jb_add(b, ",\"types\":");
            if (e->types_known) {
                int first = 1;
                char buf[1024]; size_t used = 0;
                buf[0] = 0;
                for (int t = 0; t < 256; t++)
                    if (e->types[t >> 3] & (uint8_t)(1u << (t & 7))) {
                        int w = snprintf(buf + used, sizeof(buf) - used, "%s%d",
                                         first ? "" : ",", t);
                        if (w > 0) used += (size_t)w;
                        first = 0;
                    }
                jb_str(b, buf);
            } else
                jb_str(b, "");
            jb_add(b, "}");
        }
        jb_add(b, "]}");
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);
    jb_add(b, "]");
}

static void json_peers(struct jbuf *b)
{
    jb_add(b, "[");
    int first = 1;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        if (!first) jb_add(b, ",");
        first = 0;
        jb_add(b, "{");
        jb_add(b, "\"name\":"); jb_str(b, p->name);
        jb_add(b, ",\"label\":"); jb_str(b, p->label);
        jb_add(b, ",\"addr\":"); jb_str(b, p->addr);
        jb_addf(b, ",\"port\":%u", p->port);
        jb_add(b, ",\"remote_ip\":"); jb_str(b, p->remote_ip);
        jb_addf(b, ",\"remote_port\":%u", p->remote_port);
        jb_addf(b, ",\"transport\":\"%s\"", p->transport == DR_TCP ? "tcp" : "udp");
        jb_addf(b, ",\"connected\":%s", p->connected ? "true" : "false");
        jb_addf(b, ",\"dynamic\":%s", p->dynamic ? "true" : "false");
        jb_addf(b, ",\"announce\":%s", p->no_announce ? "false" : "true");
        jb_addf(b, ",\"accept\":%s", p->no_accept ? "false" : "true");
        jb_addf(b, ",\"remote_id\":%u", p->remote_id);
        jb_add(b, ",\"remote_host\":"); jb_str(b, p->remote_host);
        jb_add(b, ",\"client\":"); jb_str(b, p->client);
        /* Welche Typen hat der Peer im Heartbeat gemeldet? */
        jb_add(b, ",\"types\":");
        if (p->types_known) {
            char tb[1024]; size_t tu = 0; int tf = 1;
            tb[0] = 0;
            for (int t = 0; t < 256; t++)
                if (p->types[t >> 3] & (uint8_t)(1u << (t & 7))) {
                    int w = snprintf(tb + tu, sizeof(tb) - tu, "%s%d",
                                     tf ? "" : ",", t);
                    if (w > 0) tu += (size_t)w;
                    tf = 0;
                }
            jb_str(b, tb);
        } else
            jb_str(b, "");
        /* Welche Protokolltypen darf dieser Peer? */
        {
            char permits[64] = "alle";
            if (p->filter_active) {
                size_t po = 0;
                permits[0] = 0;
                for (int t = 0; t < 256; t++) {
                    if (!(p->filter[t >> 3] & (1u << (t & 7))))
                        continue;
                    int n = snprintf(permits + po, sizeof(permits) - po,
                                     "%s%d", po ? "," : "", t);
                    if (n < 0 || (size_t)n >= sizeof(permits) - po)
                        break;
                    po += (size_t)n;
                }
                if (!permits[0])
                    snprintf(permits, sizeof(permits), "keine");
            }
            jb_add(b, ",\"permits\":"); jb_str(b, permits);
        }
        jb_addf(b, ",\"last_rx\":%lld", (long long)p->last_rx);
        jb_addf(b, ",\"rx\":%llu", (unsigned long long)p->rx_packets);
        jb_addf(b, ",\"tx\":%llu", (unsigned long long)p->tx_packets);
        jb_add(b, "}");
    }
    pthread_mutex_unlock(&g.peer_lock);
    jb_add(b, "]");
}

static void json_routes(struct jbuf *b)
{
    time_t now = time(NULL);
    jb_add(b, "[");
    int first = 1;
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (!r->used)
            continue;
        if (!first) jb_add(b, ",");
        first = 0;
        jb_add(b, "{");
        jb_addf(b, "\"dst_id\":%llu", (unsigned long long)r->dst_id);
        jb_addf(b, ",\"type\":%u", r->type);
        jb_add(b, ",\"peer\":"); jb_str(b, r->peer);
        jb_add(b, ",\"via\":"); jb_str(b, r->via);
        jb_addf(b, ",\"metric\":%u", r->metric);
        jb_addf(b, ",\"local\":%s", r->local ? "true" : "false");
        jb_addf(b, ",\"age\":%lld", (long long)(now - r->updated));
        jb_add(b, "}");
    }
    pthread_mutex_unlock(&g.route_lock);
    jb_add(b, "]");
}

static void json_statistics(struct jbuf *b)
{
    pthread_mutex_lock(&g.stats_lock);
    struct dr_stats s = g.stats;
    pthread_mutex_unlock(&g.stats_lock);
    jb_add(b, "{");
    jb_addf(b, "\"rx_packets\":%llu", (unsigned long long)s.rx_packets);
    jb_addf(b, ",\"tx_packets\":%llu", (unsigned long long)s.tx_packets);
    jb_addf(b, ",\"forwarded\":%llu", (unsigned long long)s.forwarded);
    jb_addf(b, ",\"delivered\":%llu", (unsigned long long)s.delivered);
    jb_addf(b, ",\"injected\":%llu", (unsigned long long)s.injected);
    jb_addf(b, ",\"routing_rx\":%llu", (unsigned long long)s.routing_rx);
    jb_addf(b, ",\"routing_tx\":%llu", (unsigned long long)s.routing_tx);
    jb_addf(b, ",\"heartbeats\":%llu", (unsigned long long)s.heartbeats);
    jb_addf(b, ",\"dropped_loop\":%llu", (unsigned long long)s.dropped_loop);
    jb_addf(b, ",\"dropped_hop\":%llu", (unsigned long long)s.dropped_hop);
    jb_addf(b, ",\"dropped_old\":%llu", (unsigned long long)s.dropped_old);
    jb_addf(b, ",\"dropped_reserved\":%llu", (unsigned long long)s.dropped_reserved);
    jb_addf(b, ",\"dropped_malformed\":%llu", (unsigned long long)s.dropped_malformed);
    jb_addf(b, ",\"dropped_noroute\":%llu", (unsigned long long)s.dropped_noroute);
    jb_addf(b, ",\"dropped_filtered\":%llu", (unsigned long long)s.dropped_filtered);
    jb_addf(b, ",\"uptime\":%lld", (long long)(time(NULL) - s.started));
    jb_add(b, "}");
}

static void json_clock(struct jbuf *b)
{
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char iso[32];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    jb_add(b, "{");
    jb_addf(b, "\"unix\":%lld", (long long)now);
    jb_add(b, ",\"utc\":"); jb_str(b, iso);
    jb_addf(b, ",\"uptime\":%lld", (long long)(now - g.stats.started));
    jb_add(b, "}");
}


static void json_index(struct jbuf *b)
{
    jb_add(b, "{\"router\":\"datarouter\",\"endpoints\":[");
    jb_add(b, "\"/api/status\",\"/api/interfaces\",\"/api/peers\",");
    jb_add(b, "\"/api/routes\",\"/api/statistics\",\"/api/clock\"]}");
}

/* ---------- built-in dashboard ---------- */



/* ---------- HTTP plumbing ---------- */

/* Auch ein Browser, der die Antwort nicht abholt, darf den Webserver nicht
 * festhalten.  Nicht blockierend senden, hoechstens kurz warten, dann
 * aufgeben - der Client bekommt die Verbindung geschlossen. */
static void send_all_fd(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, 200) > 0 && (pfd.revents & POLLOUT))
                    continue;
            }
            return;
        }
        if (n == 0)
            return;
        buf += n;
        len -= (size_t)n;
    }
}

static void respond(int fd, int code, const char *ctype,
                    const char *body, size_t len)
{
    char head[320];
    const char *reason = code == 200 ? "OK" : (code == 404 ? "Not Found" : "Error");
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Connection: close\r\n\r\n",
                     code, reason, ctype, len);
    if (n > 0)
        send_all_fd(fd, head, (size_t)n);
    if (len)
        send_all_fd(fd, body, len);
}

static void handle_client(int fd)
{
    char req[WEB_MAX_REQUEST];
    size_t used = 0;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    /* Auch beim Schreiben begrenzen: ein Client, der die Antwort nicht
     * abholt, hat sonst den Annahme-Thread des Web-API fuer immer blockiert
     * (CLOSE-WAIT im 8001er-Port, 14.12.2026). */
    struct timeval stv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    while (used < sizeof(req) - 1) {
        ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
        if (n <= 0)
            break;
        used += (size_t)n;
        req[used] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
            break;
    }
    if (!used)
        return;

    char method[8] = {0}, path[256] = {0};
    if (sscanf(req, "%7s %255s", method, path) != 2)
        return;

    char *q = strchr(path, '?');
    if (q)
        *q = 0;

    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
        respond(fd, 405, "text/plain; charset=utf-8", "method not allowed\n", 19);
        return;
    }

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        respond(fd, 404, "text/plain; charset=utf-8",
                "datarouter: nur /api/status, /api/interfaces, /api/peers, "
                "/api/routes, /api/statistics, /api/clock, /api/topology\n", 0);
        return;
    }

    struct jbuf b;
    jb_init(&b);

    if (!strcmp(path, "/api") || !strcmp(path, "/api/")) {
        json_index(&b);
    } else if (!strcmp(path, "/api/status")) {
        json_status(&b);
    } else if (!strcmp(path, "/api/interfaces")) {
        json_interfaces(&b);
    } else if (!strcmp(path, "/api/peers")) {
        json_peers(&b);
    } else if (!strcmp(path, "/api/routes")) {
        json_routes(&b);
    } else if (!strcmp(path, "/api/statistics")) {
        json_statistics(&b);
    } else if (!strcmp(path, "/api/clock")) {
        json_clock(&b);

    }

    if (!b.p) {
        free(b.p);
        respond(fd, 404, "application/json; charset=utf-8",
                "{\"error\":\"not found\"}", 22);
        return;
    }
    if (b.overflow) {
        free(b.p);
        respond(fd, 500, "application/json; charset=utf-8",
                "{\"error\":\"response too large\"}", 30);
        return;
    }
    respond(fd, 200, "application/json; charset=utf-8", b.p, b.len);
    free(b.p);
}

static volatile int web_thread_running;

/* Jede Anfrage in einem eigenen Thread: ein Client, der nicht liest,
 * kann die API damit nicht mehr blockieren (genau das ist am 14.12.
 * zweimal passiert - Port nahm an, Antwort kam nie). */
struct web_conn { int fd; };

static void *web_conn_thread(void *arg)
{
    struct web_conn *wc = arg;
    handle_client(wc->fd);
    close(wc->fd);
    free(wc);
    return NULL;
}

static void *web_accept_thread(void *arg)
{
    (void)arg;
    web_thread_running = 1;
    for (;;) {
        int fd = g.web_fd;
        if (fd < 0) {
            struct timespec ts = { 0, 50 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        struct sockaddr_in sa;
        socklen_t sl = sizeof(sa);
        int c = accept(fd, (struct sockaddr *)&sa, &sl);
        if (c < 0) {
            if (fd != g.web_fd)
                continue;          /* rebound while we were waiting */
            if (errno == EINTR)
                continue;
            struct timespec ts = { 0, 50 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        struct web_conn *wc = malloc(sizeof(*wc));
        if (wc) {
            wc->fd = c;
            pthread_t ct;
            if (pthread_create(&ct, NULL, web_conn_thread, wc) == 0) {
                pthread_detach(ct);
                continue;
            }
            free(wc);
        }
        close(c);
    }
    return NULL;
}

static int web_bind(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int web_rebind(uint16_t port)
{
    int fd = web_bind(port);
    if (fd < 0)
        return -1;
    int old = g.web_fd;
    g.web_fd = fd;
    pthread_mutex_lock(&g.cfg_lock);
    g.cfg.web_port = port;
    pthread_mutex_unlock(&g.cfg_lock);
    if (old >= 0) {
        shutdown(old, SHUT_RDWR);
        close(old);
    }
    if (!web_thread_running) {
        pthread_t t;
        if (pthread_create(&t, NULL, web_accept_thread, NULL) == 0)
            pthread_detach(t);
    }
    dr_log("web port changed to %u", port);
    return 0;
}

int web_start(void)
{
    if (!g.cfg.web_port)
        return 0;
    g.web_fd = web_bind(g.cfg.web_port);
    if (g.web_fd < 0) {
        dr_log("web: cannot bind port %u: %s", g.cfg.web_port, strerror(errno));
        return -1;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, web_accept_thread, NULL) == 0)
        pthread_detach(t);
    dr_log("web api listening on port %u", g.cfg.web_port);
    return 0;
}
