/* winlinkgw - eingehendes VARA-HF-Gateway (XARA -> winlinkserver)
 *
 * Nimmt eingehende VARA-HF-Verbindungen ueber die VARA-kompatible
 * Host-Schnittstelle von XARA an (Command-Port, Data-Port = Command+1)
 * und reicht den B2F-Datenstrom an winlinkserver (Telnet-Port) durch.
 *
 * Ausgehende Verbindungen sind nicht Teil dieses Programms.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define RING_SIZE   65536
#define LINE_MAX_LEN 2048
#define RECONNECT_DELAY_S 3

/* ------------------------------------------------------------------ */
/* Konfiguration                                                       */
/* ------------------------------------------------------------------ */

struct cfg {
    char callsign[32];
    int  bandwidth;

    char xara_host[128];
    int  xara_port;

    char winlink_host[128];
    int  winlink_port;
    char client_password[64];

    int  connect_timeout_s;
    int  idle_timeout_s;
    int  max_duration_s;
};

static void cfg_defaults(struct cfg *c) {
    memset(c, 0, sizeof(*c));
    c->bandwidth        = 2300;
    snprintf(c->xara_host, sizeof(c->xara_host), "127.0.0.1");
    c->xara_port        = 8300;
    snprintf(c->winlink_host, sizeof(c->winlink_host), "127.0.0.1");
    c->winlink_port     = 8772;
    snprintf(c->client_password, sizeof(c->client_password), "CMSTelnet");
    c->connect_timeout_s = 10;
    c->idle_timeout_s    = 300;
    c->max_duration_s    = 1800;
}

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

static int log_level = 1; /* 0 = err, 1 = info, 2 = debug */

static void logmsg(int lvl, const char *fmt, ...) {
    if (lvl > log_level) return;
    char tbuf[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm);
    const char *tag = (lvl == 0) ? "ERR" : (lvl == 1) ? "INFO" : "DEBUG";
    fprintf(stderr, "%s %s: ", tbuf, tag);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ------------------------------------------------------------------ */
/* Ringpuffer fuer die Datenrichtung                                   */
/* ------------------------------------------------------------------ */

struct ring {
    unsigned char data[RING_SIZE];
    size_t start;
    size_t count;
};

static void ring_reset(struct ring *r) {
    r->start = 0;
    r->count = 0;
}

static size_t ring_free(const struct ring *r) {
    return RING_SIZE - r->count;
}

static int ring_empty(const struct ring *r) {
    return r->count == 0;
}

static size_t ring_put(struct ring *r, const unsigned char *p, size_t n) {
    if (n > ring_free(r)) n = ring_free(r);
    size_t pos   = (r->start + r->count) % RING_SIZE;
    size_t first = RING_SIZE - pos;
    if (first > n) first = n;
    memcpy(r->data + pos, p, first);
    if (n > first) memcpy(r->data, p + first, n - first);
    r->count += n;
    return n;
}

static void ring_take(struct ring *r, size_t n) {
    if (n > r->count) n = r->count;
    r->start = (r->start + n) % RING_SIZE;
    r->count -= n;
}

static ssize_t ring_flush(struct ring *r, int fd) {
    if (r->count == 0) return 0;
    size_t first = RING_SIZE - r->start;
    if (first > r->count) first = r->count;
    ssize_t n = send(fd, r->data + r->start, first, MSG_NOSIGNAL);
    if (n > 0) ring_take(r, (size_t)n);
    return n;
}

/* ------------------------------------------------------------------ */
/* Sockets                                                             */
/* ------------------------------------------------------------------ */

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int connect_tcp(const char *host, int port, int timeout_ms, int nonblock) {
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (set_nonblock(fd) < 0) { close(fd); fd = -1; continue; }
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r < 0 && errno != EINPROGRESS) { close(fd); fd = -1; continue; }
        if (r < 0) {
            struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&p, 1, timeout_ms);
            if (pr <= 0) { close(fd); fd = -1; continue; }
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
                close(fd); fd = -1; continue;
            }
        }
        if (!nonblock) {
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        }
        break;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_cmd(int fd, const char *line) {
    if (fd < 0) return -1;
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%s\r", line);
    if (n <= 0 || n >= (int)sizeof(buf)) return -1;
    size_t off = 0;
    while (off < (size_t)n) {
        ssize_t w = send(fd, buf + off, (size_t)n - off, MSG_NOSIGNAL);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
            if (poll(&p, 1, 1000) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Gateway-Zustand                                                     */
/* ------------------------------------------------------------------ */

enum gw_state {
    ST_DOWN,       /* keine XARA-Verbindung, Wiederverbindung geplant */
    ST_LISTENING,  /* mit XARA verbunden, LISTEN ON gesendet */
    ST_CONNECTED,  /* Link aktiv, Daten werden weitergeleitet */
    ST_CLOSING,    /* DISCONNECT gesendet, warte auf DISCONNECTED */
};

struct gw {
    struct cfg cfg;

    int cmd_fd;
    int data_fd;
    int wl_fd;

    enum gw_state state;
    time_t retry_at;

    time_t session_start;
    time_t last_activity;
    uint64_t bytes_air_to_wl;
    uint64_t bytes_wl_to_air;

    int disconnect_sent;
    int flush_to_air;

    char peer[64];

    struct ring to_wl;    /* Luft -> winlinkserver */
    struct ring to_xara;  /* winlinkserver -> Luft */

    char linebuf[LINE_MAX_LEN];
    size_t linelen;
};

static volatile sig_atomic_t stop_flag = 0;

static void on_signal(int sig) {
    (void)sig;
    stop_flag = 1;
}

static void gw_close_wl(struct gw *g) {
    if (g->wl_fd >= 0) close(g->wl_fd);
    g->wl_fd = -1;
}

static void gw_lost_xara(struct gw *g, const char *why) {
    logmsg(1, "XARA-Verbindung verloren (%s), neuer Versuch in %d s",
           why, RECONNECT_DELAY_S);
    gw_close_wl(g);
    if (g->cmd_fd >= 0) close(g->cmd_fd);
    if (g->data_fd >= 0) close(g->data_fd);
    g->cmd_fd  = -1;
    g->data_fd = -1;
    g->linelen = 0;
    g->state   = ST_DOWN;
    g->retry_at = time(NULL) + RECONNECT_DELAY_S;
    ring_reset(&g->to_wl);
    ring_reset(&g->to_xara);
    g->peer[0] = '\0';
}

static const char *bw_cmd(int bw) {
    switch (bw) {
    case 500:  return "BW500";
    case 2750: return "BW2750";
    default:   return "BW2300";
    }
}

static void gw_connect_xara(struct gw *g) {
    int cmd = connect_tcp(g->cfg.xara_host, g->cfg.xara_port,
                          g->cfg.connect_timeout_s * 1000, 1);
    if (cmd < 0) {
        logmsg(1, "XARA Command-Port %s:%d nicht erreichbar",
               g->cfg.xara_host, g->cfg.xara_port);
        g->retry_at = time(NULL) + RECONNECT_DELAY_S;
        return;
    }
    int data = connect_tcp(g->cfg.xara_host, g->cfg.xara_port + 1,
                           g->cfg.connect_timeout_s * 1000, 1);
    if (data < 0) {
        close(cmd);
        logmsg(1, "XARA Data-Port %s:%d nicht erreichbar",
               g->cfg.xara_host, g->cfg.xara_port + 1);
        g->retry_at = time(NULL) + RECONNECT_DELAY_S;
        return;
    }

    g->cmd_fd   = cmd;
    g->data_fd  = data;
    g->linelen  = 0;
    g->state    = ST_LISTENING;

    char mycall[64];
    snprintf(mycall, sizeof(mycall), "MYCALL %s", g->cfg.callsign);

    if (send_cmd(g->cmd_fd, mycall) < 0
        || send_cmd(g->cmd_fd, bw_cmd(g->cfg.bandwidth)) < 0
        || send_cmd(g->cmd_fd, "WINLINK SESSION") < 0
        || send_cmd(g->cmd_fd, "LISTEN ON") < 0) {
        gw_lost_xara(g, "Initialisierung");
        return;
    }

    logmsg(1, "Mit XARA verbunden (%s:%d/%d), Rufzeichen %s, %s, LISTEN ON",
           g->cfg.xara_host, g->cfg.xara_port, g->cfg.xara_port + 1,
           g->cfg.callsign, bw_cmd(g->cfg.bandwidth));
}

static void begin_close(struct gw *g, int flush_to_air, const char *why) {
    if (g->state != ST_CONNECTED) return;
    logmsg(1, "Trenne Session %s (%s)", g->peer[0] ? g->peer : "?", why);
    gw_close_wl(g);
    ring_reset(&g->to_wl);
    g->state           = ST_CLOSING;
    g->flush_to_air    = flush_to_air;
    g->disconnect_sent = 0;
    if (!flush_to_air) {
        ring_reset(&g->to_xara);
    }
}

static void end_session(struct gw *g) {
    long dur = (long)(time(NULL) - g->session_start);
    logmsg(1, "Session %s beendet nach %ld s (Luft->Winlink %llu B, Winlink->Luft %llu B)",
           g->peer[0] ? g->peer : "?", dur,
           (unsigned long long)g->bytes_air_to_wl,
           (unsigned long long)g->bytes_wl_to_air);
    gw_close_wl(g);
    ring_reset(&g->to_wl);
    ring_reset(&g->to_xara);
    g->peer[0] = '\0';
    g->state   = ST_LISTENING;
    if (send_cmd(g->cmd_fd, "LISTEN ON") < 0) {
        gw_lost_xara(g, "LISTEN ON");
    } else {
        logmsg(1, "Warte auf eingehende Verbindung (LISTEN ON)");
    }
}

static int send_all_fd(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            if (poll(&p, 1, 1000) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

/* Login-Dialog des winlinkserver (Callsign/Password) automatisch beantworten.
 * Der Funk-Client erwartet danach direkt den B2F-Handshake (SID/Greeting);
 * diese Zeilen werden in to_xara gelegt und normal zur Luft gesendet.
 * Mit leerem client_password wird der Login uebersprungen (Rohdurchleitung). */
static int wl_login(struct gw *g, int fd) {
    char buf[4096];
    size_t len = 0;
    time_t deadline = time(NULL) + g->cfg.connect_timeout_s;
    int sent_call = 0, sent_pass = 0;

    while (time(NULL) < deadline) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int pr = poll(&p, 1, 500);
        if (pr <= 0) continue;
        ssize_t n = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);
        if (n <= 0) return -1;
        len += (size_t)n;
        buf[len] = '\0';

        size_t pos = 0;
        int forwarded = 0;
        while (pos < len && !forwarded) {
            char *eol = NULL;
            for (size_t i = pos; i < len; i++) {
                if (buf[i] == '\r' || buf[i] == '\n') { eol = buf + i; break; }
            }
            if (!eol) break;
            size_t linelen = (size_t)(eol - (buf + pos));
            const char *line = buf + pos;

            if (linelen >= 10 && !strncasecmp(line, "Callsign :", 10) && !sent_call) {
                char out[80];
                int m = snprintf(out, sizeof(out), "%s\r", g->peer);
                if (m <= 0 || send_all_fd(fd, out, (size_t)m) < 0) return -1;
                sent_call = 1;
                logmsg(2, "winlinkserver-Login: Callsign %s gesendet", g->peer);
                pos = (size_t)(eol - buf) + 1;
                continue;
            }
            if (linelen >= 10 && !strncasecmp(line, "Password :", 10) && !sent_pass) {
                char out[96];
                int m = snprintf(out, sizeof(out), "%s\r", g->cfg.client_password);
                if (m <= 0 || send_all_fd(fd, out, (size_t)m) < 0) return -1;
                sent_pass = 1;
                logmsg(2, "winlinkserver-Login: Passwort gesendet");
                pos = (size_t)(eol - buf) + 1;
                continue;
            }
            if (linelen >= 13 && !strncasecmp(line, "*** Login fail", 14)) return -1;

            /* SID, ;FW:, Greeting ... -> unveraendert zur Luft */
            ring_put(&g->to_xara, (const unsigned char *)buf + pos, len - pos);
            forwarded = 1;
            pos = len;
        }
        if (forwarded) return 0;
        if (pos > 0) {
            memmove(buf, buf + pos, len - pos);
            len -= pos;
        }
    }
    logmsg(0, "winlinkserver-Login: Timeout");
    return -1;
}

static void start_session(struct gw *g, const char *rest) {
    char peer[64] = "";
    sscanf(rest, "%63s", peer);

    time_t now = time(NULL);
    g->session_start  = now;
    g->last_activity  = now;
    g->bytes_air_to_wl = 0;
    g->bytes_wl_to_air = 0;
    ring_reset(&g->to_wl);
    ring_reset(&g->to_xara);

    int wl = connect_tcp(g->cfg.winlink_host, g->cfg.winlink_port,
                         g->cfg.connect_timeout_s * 1000, 1);
    if (wl >= 0 && g->cfg.client_password[0]) {
        snprintf(g->peer, sizeof(g->peer), "%s", peer);
        if (wl_login(g, wl) < 0) {
            logmsg(0, "Session von %s: winlinkserver-Login fehlgeschlagen, trenne", peer);
            close(wl);
            wl = -1;
            g->peer[0] = '\0';
        }
    }
    if (wl < 0) {
        logmsg(0, "Session von %s: winlinkserver %s:%d nicht erreichbar, trenne",
               peer, g->cfg.winlink_host, g->cfg.winlink_port);
        g->state = ST_CLOSING;
        g->flush_to_air = 0;
        g->disconnect_sent = 0;
        ring_reset(&g->to_xara);
        if (send_cmd(g->cmd_fd, "DISCONNECT") < 0) {
            gw_lost_xara(g, "DISCONNECT");
        } else {
            g->disconnect_sent = 1;
        }
        return;
    }

    g->wl_fd = wl;
    snprintf(g->peer, sizeof(g->peer), "%s", peer);
    g->state = ST_CONNECTED;
    logmsg(1, "Session von %s gestartet (winlinkserver %s:%d)",
           peer, g->cfg.winlink_host, g->cfg.winlink_port);
}

static void handle_line(struct gw *g, char *line) {
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = '\0';
    if (n == 0) return;

    if (strncmp(line, "CONNECTED ", 10) == 0) {
        if (g->state == ST_LISTENING) {
            start_session(g, line + 10);
        } else {
            logmsg(2, "CONNECTED in Zustand %d ignoriert", (int)g->state);
        }
        return;
    }
    if (strcmp(line, "DISCONNECTED") == 0) {
        if (g->state == ST_CONNECTED || g->state == ST_CLOSING) {
            end_session(g);
        } else {
            logmsg(2, "DISCONNECTED ohne Session ignoriert");
        }
        return;
    }
    if (strcmp(line, "WRONG") == 0) {
        logmsg(0, "XARA: WRONG (Kommando abgelehnt)");
        return;
    }
    if (strcmp(line, "OK") == 0) {
        logmsg(2, "XARA: OK");
        return;
    }
    logmsg(2, "XARA: %s", line);
}

static int gw_read_cmd(struct gw *g) {
    char tmp[4096];
    ssize_t n = recv(g->cmd_fd, tmp, sizeof(tmp), 0);
    if (n == 0) return -1;
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        return -1;
    }
    for (ssize_t i = 0; i < n; i++) {
        char c = tmp[i];
        if (c == '\r' || c == '\n') {
            if (g->linelen > 0) {
                g->linebuf[g->linelen] = '\0';
                g->linelen = 0;
                handle_line(g, g->linebuf);
                if (g->state == ST_DOWN) return 0;
            }
            continue;
        }
        if (g->linelen + 1 < sizeof(g->linebuf)) {
            g->linebuf[g->linelen++] = c;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Konfigurationsdatei lesen                                           */
/* ------------------------------------------------------------------ */

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static int load_config(const char *path, struct cfg *c, int *verbose) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "winlinkgw: %s: %s\n", path, strerror(errno));
        return -1;
    }

    char line[512];
    char section[32] = "";
    int lineno = 0;

    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *s = trim(line);
        char *semi = strchr(s, ';');
        if (semi) *semi = '\0';
        char *hash = strstr(s, " #");
        if (hash) *hash = '\0';
        s = trim(s);
        if (*s == '\0' || *s == '#' || *s == '!' || *s == ';') continue;

        if (*s == '[') {
            char *end = strchr(s, ']');
            if (!end) {
                fprintf(stderr, "winlinkgw: %s:%d: ungueltige Sektion\n", path, lineno);
                fclose(f);
                return -1;
            }
            *end = '\0';
            snprintf(section, sizeof(section), "%s", trim(s + 1));
            continue;
        }

        char *eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "winlinkgw: %s:%d: erwartet 'key = value'\n", path, lineno);
            fclose(f);
            return -1;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (!strcasecmp(section, "station")) {
            if (!strcasecmp(key, "callsign")) {
                snprintf(c->callsign, sizeof(c->callsign), "%s", val);
                for (char *p = c->callsign; *p; p++) *p = (char)toupper((unsigned char)*p);
            } else if (!strcasecmp(key, "bandwidth")) {
                const char *v = val;
                if (!strncasecmp(v, "BW", 2)) v += 2;
                c->bandwidth = atoi(v);
            } else {
                goto unknown;
            }
        } else if (!strcasecmp(section, "xara")) {
            if (!strcasecmp(key, "host")) {
                snprintf(c->xara_host, sizeof(c->xara_host), "%s", val);
            } else if (!strcasecmp(key, "port") || !strcasecmp(key, "command_port")) {
                c->xara_port = atoi(val);
            } else {
                goto unknown;
            }
        } else if (!strcasecmp(section, "winlink")) {
            if (!strcasecmp(key, "host")) {
                snprintf(c->winlink_host, sizeof(c->winlink_host), "%s", val);
            } else if (!strcasecmp(key, "port")) {
                c->winlink_port = atoi(val);
            } else if (!strcasecmp(key, "client_password")) {
                snprintf(c->client_password, sizeof(c->client_password), "%s", val);
            } else {
                goto unknown;
            }
        } else if (!strcasecmp(section, "session")) {
            if (!strcasecmp(key, "connect_timeout")) {
                c->connect_timeout_s = atoi(val);
            } else if (!strcasecmp(key, "idle_timeout")) {
                c->idle_timeout_s = atoi(val);
            } else if (!strcasecmp(key, "max_duration")) {
                c->max_duration_s = atoi(val);
            } else {
                goto unknown;
            }
        } else if (!strcasecmp(section, "log")) {
            if (!strcasecmp(key, "level")) {
                if (!strcasecmp(val, "debug")) log_level = 2;
                else if (!strcasecmp(val, "info")) log_level = 1;
                else if (!strcasecmp(val, "error")) log_level = 0;
                else {
                    fprintf(stderr, "winlinkgw: %s:%d: unbekannter Log-Level '%s'\n",
                            path, lineno, val);
                    fclose(f);
                    return -1;
                }
            } else {
                goto unknown;
            }
        } else {
unknown:
            fprintf(stderr, "winlinkgw: %s:%d: unbekannter Schluessel [%s] %s\n",
                    path, lineno, section, key);
            fclose(f);
            return -1;
        }
    }
    fclose(f);

    if (*verbose) log_level = 2;
    return 0;
}

static int validate_config(const struct cfg *c) {
    if (c->callsign[0] == '\0') {
        fprintf(stderr, "winlinkgw: callsign fehlt in der Konfiguration\n");
        return -1;
    }
    if (c->bandwidth != 500 && c->bandwidth != 2300 && c->bandwidth != 2750) {
        fprintf(stderr, "winlinkgw: bandwidth muss 500, 2300 oder 2750 sein\n");
        return -1;
    }
    if (c->xara_port < 1 || c->xara_port > 65534) {
        fprintf(stderr, "winlinkgw: xara command_port muss 1..65534 sein (Data-Port = Port+1)\n");
        return -1;
    }
    if (c->winlink_port < 1 || c->winlink_port > 65535) {
        fprintf(stderr, "winlinkgw: winlink port muss 1..65535 sein\n");
        return -1;
    }
    if (c->connect_timeout_s < 1) {
        fprintf(stderr, "winlinkgw: connect_timeout muss >= 1 sein\n");
        return -1;
    }
    if (c->idle_timeout_s < 0 || c->max_duration_s < 0) {
        fprintf(stderr, "winlinkgw: Timeouts duerfen nicht negativ sein\n");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void usage(const char *prog) {
    fprintf(stderr,
            "Verwendung: %s [-c FILE] [-v] [-h] [-V]\n"
            "  -c, --config FILE   Konfigurationsdatei (Vorgabe: /data/winlinkgw.conf)\n"
            "  -v, --verbose       Debug-Ausgaben\n"
            "  -h, --help          diese Hilfe\n"
            "  -V, --version       Version\n",
            prog);
}

int main(int argc, char **argv) {
    const char *conf_path = "/data/winlinkgw.conf";
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--config")) {
            if (i + 1 >= argc) { usage(argv[0]); return 2; }
            conf_path = argv[++i];
        } else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) {
            printf("winlinkgw 1.0\n");
            return 0;
        } else {
            fprintf(stderr, "winlinkgw: unbekannte Option %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    struct gw g;
    memset(&g, 0, sizeof(g));
    cfg_defaults(&g.cfg);
    g.cmd_fd  = -1;
    g.data_fd = -1;
    g.wl_fd   = -1;
    g.state   = ST_DOWN;

    if (load_config(conf_path, &g.cfg, &verbose) < 0) return 1;
    if (validate_config(&g.cfg) < 0) return 1;

    ring_reset(&g.to_wl);
    ring_reset(&g.to_xara);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal; /* ohne SA_RESTART, damit poll() unterbrochen wird */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    logmsg(1, "winlinkgw startet: Rufzeichen %s, %s, XARA %s:%d, winlinkserver %s:%d",
           g.cfg.callsign, bw_cmd(g.cfg.bandwidth),
           g.cfg.xara_host, g.cfg.xara_port,
           g.cfg.winlink_host, g.cfg.winlink_port);

    g.retry_at = time(NULL);

    while (!stop_flag) {
        time_t now = time(NULL);

        if (g.state == ST_DOWN && now >= g.retry_at) {
            gw_connect_xara(&g);
        }

        if (g.state == ST_CLOSING && !g.disconnect_sent) {
            if (!g.flush_to_air || ring_empty(&g.to_xara)) {
                if (send_cmd(g.cmd_fd, "DISCONNECT") < 0) {
                    gw_lost_xara(&g, "DISCONNECT");
                    continue;
                }
                g.disconnect_sent = 1;
            }
        }

        if (g.state == ST_CONNECTED) {
            if (g.cfg.idle_timeout_s > 0 && now - g.last_activity >= g.cfg.idle_timeout_s) {
                begin_close(&g, 0, "Idle-Timeout");
            } else if (g.cfg.max_duration_s > 0 && now - g.session_start >= g.cfg.max_duration_s) {
                begin_close(&g, 0, "maximale Dauer");
            }
        }

        struct pollfd pfd[3];
        pfd[0].fd = g.cmd_fd;  pfd[0].events = POLLIN; pfd[0].revents = 0;
        pfd[1].fd = g.data_fd; pfd[1].events = 0;      pfd[1].revents = 0;
        pfd[2].fd = g.wl_fd;   pfd[2].events = 0;      pfd[2].revents = 0;

        if (g.data_fd >= 0) {
            if (g.state == ST_CONNECTED && g.wl_fd >= 0) {
                if (ring_free(&g.to_wl) > 0)  pfd[1].events |= POLLIN;
                if (!ring_empty(&g.to_xara))  pfd[1].events |= POLLOUT;
            } else if (g.state == ST_CLOSING && g.flush_to_air && !ring_empty(&g.to_xara)) {
                pfd[1].events |= POLLOUT;
            }
        }
        if (g.wl_fd >= 0 && g.state == ST_CONNECTED) {
            if (ring_free(&g.to_xara) > 0)  pfd[2].events |= POLLIN;
            if (!ring_empty(&g.to_wl))      pfd[2].events |= POLLOUT;
        }

        int pr = poll(pfd, 3, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            logmsg(0, "poll: %s", strerror(errno));
            break;
        }
        if (pr == 0) continue;

        /* Command-Port: Antworten und Ereignisse von XARA */
        if (pfd[0].fd >= 0 && (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (gw_read_cmd(&g) < 0) {
                gw_lost_xara(&g, "Command-Port");
                continue;
            }
            if (g.state == ST_DOWN) continue;
        }

        /* Data-Port: Luft -> winlinkserver (lesen) und winlinkserver -> Luft (schreiben) */
        if (pfd[1].fd >= 0) {
            int lost = 0;

            if ((pfd[1].revents & POLLIN) && g.state == ST_CONNECTED && g.wl_fd >= 0) {
                size_t want = ring_free(&g.to_wl);
                if (want > 16384) want = 16384;
                if (want > 0) {
                    unsigned char tmp[16384];
                    ssize_t n = recv(g.data_fd, tmp, want, 0);
                    if (n > 0) {
                        ring_put(&g.to_wl, tmp, (size_t)n);
                        g.last_activity = time(NULL);
                        g.bytes_air_to_wl += (uint64_t)n;
                    } else if (n == 0) {
                        gw_lost_xara(&g, "Data-Port EOF");
                        lost = 1;
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        gw_lost_xara(&g, "Data-Port Lesefehler");
                        lost = 1;
                    }
                }
            }
            if (!lost && (pfd[1].revents & POLLOUT) && g.data_fd >= 0
                && !ring_empty(&g.to_xara)) {
                ssize_t w = ring_flush(&g.to_xara, g.data_fd);
                if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    gw_lost_xara(&g, "Data-Port Schreibfehler");
                    lost = 1;
                } else if (w > 0) {
                    logmsg(2, "Luft: %zd B geschrieben", w);
                }
            }
            if (!lost && (pfd[1].revents & (POLLERR | POLLHUP))) {
                gw_lost_xara(&g, "Data-Port getrennt");
                lost = 1;
            }
            if (lost) continue;
        }

        /* winlinkserver-Verbindung */
        if (pfd[2].fd >= 0 && g.state == ST_CONNECTED) {
            if (pfd[2].revents & POLLIN) {
                size_t want = ring_free(&g.to_xara);
                if (want > 16384) want = 16384;
                if (want > 0) {
                    unsigned char tmp[16384];
                    ssize_t n = recv(g.wl_fd, tmp, want, 0);
                    if (n > 0) {
                        ring_put(&g.to_xara, tmp, (size_t)n);
                        g.last_activity = time(NULL);
                        g.bytes_wl_to_air += (uint64_t)n;
                        logmsg(2, "winlink->Luft: %zd B", n);
                    } else if (n == 0) {
                        begin_close(&g, 1, "winlinkserver hat geschlossen");
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        begin_close(&g, 1, "winlinkserver Lesefehler");
                    }
                }
            }
            if (g.state == ST_CONNECTED && (pfd[2].revents & POLLOUT)
                && !ring_empty(&g.to_wl)) {
                ssize_t w = ring_flush(&g.to_wl, g.wl_fd);
                if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    begin_close(&g, 1, "winlinkserver Schreibfehler");
                }
            }
            if (g.state == ST_CONNECTED
                && (pfd[2].revents & (POLLHUP | POLLERR))
                && !(pfd[2].revents & POLLIN)) {
                begin_close(&g, 1, "winlinkserver getrennt");
            }
        }
    }

    logmsg(1, "winlinkgw beendet");
    if (g.cmd_fd >= 0) {
        if (g.state == ST_CONNECTED || g.state == ST_CLOSING) {
            send_cmd(g.cmd_fd, "DISCONNECT");
        }
        send_cmd(g.cmd_fd, "LISTEN OFF");
    }
    gw_close_wl(&g);
    if (g.cmd_fd >= 0) close(g.cmd_fd);
    if (g.data_fd >= 0) close(g.data_fd);
    return 0;
}
