/*
 * ircgate.c - AX.25-zu-IRC-Gateway ueber AXUDP (udphub)
 *
 * Ein AX.25-Teilnehmer verbindet sich (Connected Mode, SABM) zu unserem Ruf,
 * gibt einen Raum (= IRC-Kanal) ein und landet danach direkt im IRC-Kanal.
 * Jede AX-Session bekommt eine eigene IRC-Verbindung, Nick = AX-Rufzeichen.
 *
 * Alles wird per Kommandozeile konfiguriert:
 *   ircgate --axudp <port> --axcall <CALL-SSID> --irc <host[:port]>
 */
#include "ax25.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define AX_LINE_MAX         512
#define AX_OUTBUF           32768
#define AX_WRAP             58
#define IRC_LINE_MAX        4096
#define IRC_OUTBUF          8192
#define ROOM_MAX            96
#define NICK_MAX            60
#define NICK_LIST           64
#define IRC_CONNECT_TIMEOUT 12
#define IRC_PING_INTERVAL   90
#define IRC_MAX_SILENCE     300

enum {
    ST_NICK = 0,
    ST_ROOM,
    ST_CONNECTING,
    ST_WAIT_WELCOME,
    ST_JOINED,
    ST_DONE
};

struct session {
    int used;
    int ax_fd;
    char call[24];
    int state;

    char room[ROOM_MAX];
    char nick[NICK_MAX];       /* vom Server bestaetigter Nick */
    char req_nick[NICK_MAX];   /* gerade angeforderter Nick */
    char nick_input[NICK_MAX]; /* vom Teilnehmer gewaehlter Nick (leer = Ruf) */
    int nick_tries;

    int irc_fd;
    char ax_in[AX_LINE_MAX];
    size_t ax_in_len;
    char irc_in[IRC_LINE_MAX];
    size_t irc_in_len;
    char ax_out[AX_OUTBUF];
    size_t ax_out_len;
    char irc_out[IRC_OUTBUF];
    size_t irc_out_len;

    time_t connect_deadline;
    time_t irc_last_rx;
    time_t last_ping;

    char users[NICK_LIST][NICK_MAX];
    int n_users;
};

static char cfg_ax_call[24] = "OE3XVR-10";
static uint16_t cfg_axudp = 50093;
static char cfg_irc_host[160] = "irc.dirlinger.at";
static uint16_t cfg_irc_port = 6667;
static int cfg_beacon_interval = 1800;      /* Sekunden, 0 = aus */
static char cfg_beacon_host[160] = "127.0.0.1";
static uint16_t cfg_beacon_port = 93;
static char cfg_beacon_dst[24] = "BEACON";
static char cfg_beacon_text[256] = "ircgate";
static char cfg_default_channel[ROOM_MAX] = "#matthias";   /* Raum bei leerer Eingabe */
static int verbose;
static volatile sig_atomic_t keep_running = 1;

/* ------------------------------------------------------------------ */
/* Hilfsfunktionen                                                     */
/* ------------------------------------------------------------------ */

static int str_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void log_msg(const char *fmt, ...)
{
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ------------------------------------------------------------------ */
/* Ausgabepuffer zur AX-Seite                                          */
/* ------------------------------------------------------------------ */

static void ax_raw(struct session *s, const char *data)
{
    size_t len = strlen(data);
    if (len > AX_OUTBUF - s->ax_out_len) len = AX_OUTBUF - s->ax_out_len;
    if (len == 0) return;
    memcpy(s->ax_out + s->ax_out_len, data, len);
    s->ax_out_len += len;
}

/* Eine Textzeile fuer den AX-Teilnehmer, auf ~58 Zeichen umbrochen. */
static void ax_text(struct session *s, const char *text)
{
    char line[AX_WRAP + 8];
    size_t ll = 0;
    const char *p = text;

    for (;;) {
        char c = *p;
        if (c == '\n' || c == '\0') {
            line[ll] = 0;
            ax_raw(s, line);
            ax_raw(s, "\r\n");
            ll = 0;
            if (c == '\0') break;
            p++;
            continue;
        }
        p++;
        if (c == '\r') continue;
        if (ll >= AX_WRAP) {
            size_t brk = ll;
            while (brk > 0 && line[brk - 1] != ' ') brk--;
            if (brk > 0) {
                line[brk - 1] = 0;
                ax_raw(s, line);
                ax_raw(s, "\r\n");
                size_t rem = ll - brk;
                memmove(line, line + brk, rem);
                ll = rem;
            } else {
                line[ll] = 0;
                ax_raw(s, line);
                ax_raw(s, "\r\n");
                ll = 0;
            }
        }
        if (ll < sizeof(line) - 1) line[ll++] = c;
    }
}

static void ax_msg(struct session *s, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ax_text(s, buf);
}

static void ax_prompt(struct session *s)
{
    char buf[240];
    if (cfg_default_channel[0])
        snprintf(buf, sizeof(buf), "\r\nRaum (Kanalname inkl. #, z.B. #test, leer = %s)> ",
                 cfg_default_channel);
    else
        snprintf(buf, sizeof(buf), "\r\nRaum (Kanalname inkl. #, z.B. #test)> ");
    ax_raw(s, buf);
}

static void ax_nick_prompt(struct session *s)
{
    char buf[160];
    snprintf(buf, sizeof(buf), "\r\nNickname fuer IRC (leer = %s)> ", s->call);
    ax_raw(s, buf);
}

static void ax_flush(struct session *s)
{
    while (s->ax_out_len > 0) {
        ssize_t w = send(s->ax_fd, s->ax_out, s->ax_out_len, MSG_NOSIGNAL);
        if (w > 0) {
            memmove(s->ax_out, s->ax_out + w, s->ax_out_len - (size_t)w);
            s->ax_out_len -= (size_t)w;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            s->state = ST_DONE;
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Ausgabepuffer zur IRC-Seite                                         */
/* ------------------------------------------------------------------ */

static void irc_raw(struct session *s, const char *data)
{
    if (s->irc_fd < 0) return;
    size_t len = strlen(data);
    if (len > IRC_OUTBUF - s->irc_out_len) len = IRC_OUTBUF - s->irc_out_len;
    if (len == 0) return;
    memcpy(s->irc_out + s->irc_out_len, data, len);
    s->irc_out_len += len;
}

static void irc_line(struct session *s, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf) - 2) n = (int)sizeof(buf) - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n] = 0;
    irc_raw(s, buf);
}

static void irc_flush(struct session *s)
{
    while (s->irc_fd >= 0 && s->irc_out_len > 0) {
        ssize_t w = send(s->irc_fd, s->irc_out, s->irc_out_len, MSG_NOSIGNAL);
        if (w > 0) {
            memmove(s->irc_out, s->irc_out + w, s->irc_out_len - (size_t)w);
            s->irc_out_len -= (size_t)w;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            s->state = ST_DONE;
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Nick-/Namenslisten                                                  */
/* ------------------------------------------------------------------ */

static void user_add(struct session *s, const char *nick)
{
    if (!nick || !*nick) return;
    for (int i = 0; i < s->n_users; i++)
        if (str_ieq(s->users[i], nick)) return;
    if (s->n_users >= NICK_LIST) return;
    snprintf(s->users[s->n_users], NICK_MAX, "%s", nick);
    s->n_users++;
}

static void user_remove(struct session *s, const char *nick)
{
    for (int i = 0; i < s->n_users; i++) {
        if (str_ieq(s->users[i], nick)) {
            memmove(s->users[i], s->users[s->n_users - 1], NICK_MAX);
            s->n_users--;
            return;
        }
    }
}

static int user_present(struct session *s, const char *nick)
{
    for (int i = 0; i < s->n_users; i++)
        if (str_ieq(s->users[i], nick)) return 1;
    return 0;
}

static void user_rename(struct session *s, const char *oldn, const char *newn)
{
    for (int i = 0; i < s->n_users; i++) {
        if (str_ieq(s->users[i], oldn)) {
            snprintf(s->users[i], NICK_MAX, "%s", newn);
            return;
        }
    }
}

static int nick_char_ok(unsigned char c)
{
    if (isalnum(c)) return 1;
    switch (c) {
    case '-': case '_': case '[': case ']': case 0x5c:
    case 0x60: case '^': case '{': case '}':
        return 1;
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* IRC-Verbindung                                                      */
/* ------------------------------------------------------------------ */

static void irc_drop(struct session *s)
{
    if (s->irc_fd >= 0) {
        close(s->irc_fd);
        s->irc_fd = -1;
    }
    s->irc_out_len = 0;
    s->irc_in_len = 0;
    s->n_users = 0;
}

static void irc_back_to_room(struct session *s, const char *reason)
{
    irc_drop(s);
    if (reason && *reason) ax_msg(s, "%s", reason);
    s->state = ST_ROOM;
    ax_prompt(s);
}

static void nick_from_call(const char *call, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = call; *p && o + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (nick_char_ok(c))
            out[o++] = (char)tolower(c);
    }
    if (o == 0 && cap > 2) {
        out[o++] = 'a';
        out[o++] = 'x';
    }
    out[o] = 0;
}

static void irc_send_login(struct session *s)
{
    char user[24];
    size_t o = 0;
    for (const char *p = s->call; *p && o + 1 < sizeof(user); p++)
        if (isalnum((unsigned char)*p)) user[o++] = (char)tolower((unsigned char)*p);
    if (o == 0) { user[0] = 'a'; user[1] = 'x'; o = 2; }
    user[o] = 0;

    irc_line(s, "NICK %s", s->req_nick);
    irc_line(s, "USER %s 0 * :%s", user, s->call);
    s->state = ST_WAIT_WELCOME;
    s->connect_deadline = time(NULL) + 30;
    s->irc_last_rx = time(NULL);
    s->last_ping = time(NULL);
}

static void irc_try_new_nick(struct session *s)
{
    size_t len = strlen(s->req_nick);
    if (len + 1 < NICK_MAX) {
        s->req_nick[len] = '_';
        s->req_nick[len + 1] = 0;
    }
}

static void irc_start(struct session *s)
{
    struct addrinfo hints, *res = NULL;
    char port[16];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof(port), "%u", (unsigned)cfg_irc_port);

    int rc = getaddrinfo(cfg_irc_host, port, &hints, &res);
    if (rc != 0 || !res) {
        irc_back_to_room(s, "IRC-Server nicht aufloesbar.");
        return;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        irc_back_to_room(s, "IRC-Socket-Fehler.");
        return;
    }
    set_nonblock(fd);
    int cr = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    s->irc_fd = fd;
    s->irc_out_len = 0;
    s->irc_in_len = 0;
    s->n_users = 0;
    s->nick_tries = 0;
    if (s->nick_input[0])
        snprintf(s->req_nick, sizeof(s->req_nick), "%s", s->nick_input);
    else
        nick_from_call(s->call, s->req_nick, sizeof(s->req_nick));
    snprintf(s->nick, sizeof(s->nick), "%s", s->req_nick);
    s->state = ST_CONNECTING;
    s->connect_deadline = time(NULL) + IRC_CONNECT_TIMEOUT;

    if (cr == 0) {
        irc_send_login(s);
    } else if (errno != EINPROGRESS) {
        irc_back_to_room(s, "IRC-Verbindung fehlgeschlagen.");
    }
}

/* ------------------------------------------------------------------ */
/* IRC-Zeile parsen und verarbeiten                                    */
/* ------------------------------------------------------------------ */

static int split_prefix(const char *prefix, char *nick, size_t cap)
{
    size_t o = 0;
    if (!prefix) { if (cap) nick[0] = 0; return 0; }
    for (const char *p = prefix; *p && *p != '!' && *p != '@' && o + 1 < cap; p++)
        nick[o++] = *p;
    nick[o] = 0;
    return 1;
}

static void on_irc_line(struct session *s, char *line)
{
    char *p = line;
    char *prefix = NULL;
    char *cmd;
    char *params[16];
    int np = 0;

    while (*p == ' ') p++;
    if (*p == ':') {
        prefix = ++p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
    while (*p == ' ') p++;
    if (!*p) return;
    cmd = p;
    while (*p && *p != ' ') p++;
    if (*p) *p++ = 0;

    while (*p && np < 16) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (*p == ':') {
            params[np++] = ++p;
            break;
        }
        params[np++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }

    char nick[64];
    nick[0] = 0;
    split_prefix(prefix, nick, sizeof(nick));

    if (isdigit((unsigned char)cmd[0])) {
        int num = atoi(cmd);
        switch (num) {
        case 1: /* 001 Willkommen */
            if (s->state == ST_WAIT_WELCOME || s->state == ST_CONNECTING) {
                snprintf(s->nick, sizeof(s->nick), "%s", s->req_nick);
                s->state = ST_JOINED;
                ax_msg(s, "Verbunden als %s. Betrete Raum %s ...", s->nick, s->room);
                irc_line(s, "JOIN %s", s->room);
            }
            break;
        case 331:
            ax_msg(s, "Kein Topic gesetzt.");
            break;
        case 332:
            if (np >= 3 && str_ieq(params[1], s->room))
                ax_msg(s, "Topic %s: %s", params[1], params[2]);
            break;
        case 353:
            if (np >= 4 && str_ieq(params[2], s->room)) {
                ax_msg(s, "Im Raum: %s", params[3]);
                char tmp[1024];
                snprintf(tmp, sizeof(tmp), "%s", params[3]);
                char *save = NULL;
                for (char *t = strtok_r(tmp, " ", &save); t;
                     t = strtok_r(NULL, " ", &save)) {
                    while (*t == '@' || *t == '+' || *t == '%' || *t == '&' || *t == '~') t++;
                    user_add(s, t);
                }
            }
            break;
        case 403: /* no such channel */
        case 404: /* cannot send */
        case 405:
        case 471:
        case 473:
        case 474:
        case 475:
        case 464:
            if (np >= 2)
                ax_msg(s, "IRC-Fehler: %s", params[np - 1]);
            if (s->state == ST_JOINED && (num == 403 || num == 405 || num == 471 ||
                                          num == 473 || num == 474 || num == 475)) {
                irc_back_to_room(s, "Raum konnte nicht betreten werden.");
            }
            break;
        case 401:
            if (np >= 2) ax_msg(s, "Unbekannter Nick: %s", params[1]);
            break;
        case 431:
        case 432:
            ax_msg(s, "IRC meldet: Nickname ungueltig.");
            irc_back_to_room(s, "Bitte mit anderem Nickname neu verbinden.");
            break;
        case 433: /* nick in use */
            if (s->state == ST_WAIT_WELCOME && s->nick_tries < 3) {
                s->nick_tries++;
                irc_try_new_nick(s);
                snprintf(s->nick, sizeof(s->nick), "%s", s->req_nick);
                irc_line(s, "NICK %s", s->req_nick);
            } else if (s->state == ST_JOINED) {
                ax_msg(s, "Nick %s ist belegt, bleibe %s.", s->req_nick, s->nick);
                snprintf(s->req_nick, sizeof(s->req_nick), "%s", s->nick);
            } else {
                irc_back_to_room(s, "Nick ist belegt.");
            }
            break;
        case 451:
        case 465:
            if (np >= 2) ax_msg(s, "IRC-Fehler: %s", params[np - 1]);
            irc_back_to_room(s, "IRC-Verbindung abgelehnt.");
            break;
        default:
            break;
        }
        return;
    }

    if (str_ieq(cmd, "PING")) {
        if (np >= 1) irc_line(s, "PONG :%s", params[np - 1]);
        return;
    }
    if (str_ieq(cmd, "PONG")) return;
    if (str_ieq(cmd, "ERROR")) {
        irc_back_to_room(s, np >= 1 ? params[0] : "IRC-Fehler.");
        return;
    }
    if (str_ieq(cmd, "JOIN")) {
        if (np >= 1 && str_ieq(params[0], s->room)) {
            if (nick[0] && str_ieq(nick, s->nick)) {
                ax_msg(s, "Raum %s betreten.", s->room);
                user_add(s, s->nick);
            } else {
                ax_msg(s, "* %s hat den Raum betreten", nick);
                user_add(s, nick);
            }
        }
        return;
    }
    if (str_ieq(cmd, "PART")) {
        if (np >= 1 && str_ieq(params[0], s->room)) {
            ax_msg(s, "* %s hat den Raum verlassen%s%s", nick,
                   np >= 2 ? " (" : "", np >= 2 ? params[1] : "");
            user_remove(s, nick);
        }
        return;
    }
    if (str_ieq(cmd, "KICK")) {
        if (np >= 2 && str_ieq(params[0], s->room)) {
            if (str_ieq(params[1], s->nick)) {
                irc_back_to_room(s, "Du wurdest aus dem Raum entfernt.");
            } else {
                ax_msg(s, "* %s wurde aus dem Raum entfernt", params[1]);
                user_remove(s, params[1]);
            }
        }
        return;
    }
    if (str_ieq(cmd, "QUIT")) {
        if (user_present(s, nick) || str_ieq(nick, s->nick)) {
            ax_msg(s, "* %s hat IRC verlassen%s%s", nick,
                   np >= 1 ? " (" : "", np >= 1 ? params[0] : "");
            user_remove(s, nick);
        }
        return;
    }
    if (str_ieq(cmd, "NICK")) {
        if (np >= 1) {
            if (str_ieq(nick, s->nick)) {
                snprintf(s->nick, sizeof(s->nick), "%s", params[0]);
                snprintf(s->req_nick, sizeof(s->req_nick), "%s", params[0]);
                user_rename(s, nick, params[0]);
            } else {
                ax_msg(s, "* %s heisst jetzt %s", nick, params[0]);
                user_rename(s, nick, params[0]);
            }
        }
        return;
    }
    if (str_ieq(cmd, "TOPIC")) {
        if (np >= 2 && str_ieq(params[0], s->room))
            ax_msg(s, "* Topic: %s", params[1]);
        return;
    }
    if (str_ieq(cmd, "PRIVMSG")) {
        if (np >= 2) {
            const char *text = params[1];
            char act[900];
            int is_action = (text[0] == 0x01 && !strncmp(text + 1, "ACTION ", 7));
            if (text[0] == 0x01) {
                if (!is_action) return;
                size_t l = strlen(text + 8);
                if (l > sizeof(act) - 1) l = sizeof(act) - 1;
                memcpy(act, text + 8, l);
                act[l] = 0;
                if (l > 0 && act[l - 1] == 0x01) act[l - 1] = 0;
                text = act;
            }
            if (str_ieq(params[0], s->room)) {
                if (is_action) ax_msg(s, "* %s %s", nick, text);
                else ax_msg(s, "%s: %s", nick, text);
            } else if (str_ieq(params[0], s->nick)) {
                if (is_action) ax_msg(s, "* %s %s", nick, text);
                else ax_msg(s, "PM %s: %s", nick, text);
            }
        }
        return;
    }
    if (str_ieq(cmd, "NOTICE")) {
        if (np >= 2) {
            if (str_ieq(params[0], s->room) || str_ieq(params[0], s->nick))
                ax_msg(s, "-notice- %s: %s", nick, params[1]);
        }
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Eingabe vom AX-Teilnehmer                                           */
/* ------------------------------------------------------------------ */

static void handle_command(struct session *s, char *line)
{
    char *cmd = line + 1;
    char *arg = cmd;
    while (*arg && !isspace((unsigned char)*arg)) arg++;
    char *rest = arg;
    while (*rest && isspace((unsigned char)*rest)) rest++;
    if (*arg) *arg = 0;

    if (!*cmd) {
        ax_msg(s, "Unbekannter Befehl. /help zeigt die Befehle.");
        return;
    }
    if (str_ieq(cmd, "quit") || str_ieq(cmd, "exit") || str_ieq(cmd, "part")) {
        irc_line(s, "PART %s :Tschuess", s->room);
        irc_flush(s);
        irc_back_to_room(s, "Raum verlassen.");
        return;
    }
    if (str_ieq(cmd, "help")) {
        ax_msg(s, "Befehle: /quit /part /nick <n> /names /topic [text] /me <text> /msg <ziel> <text>");
        return;
    }
    if (s->state != ST_JOINED) {
        ax_msg(s, "Noch nicht im Raum, bitte warten ...");
        return;
    }
    if (str_ieq(cmd, "names")) {
        irc_line(s, "NAMES %s", s->room);
        return;
    }
    if (str_ieq(cmd, "me")) {
        if (!*rest) { ax_msg(s, "Verwendung: /me <text>"); return; }
        irc_line(s, "PRIVMSG %s :\x01" "ACTION %s\x01", s->room, rest);
        return;
    }
    if (str_ieq(cmd, "msg")) {
        char *target = rest, *text = rest;
        while (*text && !isspace((unsigned char)*text)) text++;
        if (*text) *text++ = 0;
        while (*text && isspace((unsigned char)*text)) text++;
        if (!*target || !*text) { ax_msg(s, "Verwendung: /msg <ziel> <text>"); return; }
        irc_line(s, "PRIVMSG %s :%s", target, text);
        return;
    }
    if (str_ieq(cmd, "nick")) {
        char *n = rest;
        while (*n && !isspace((unsigned char)*n)) n++;
        if (*n) *n = 0;
        if (!*rest) { ax_msg(s, "Verwendung: /nick <name>"); return; }
        int ok = 1;
        for (char *q = rest; *q; q++) {
            if (!nick_char_ok((unsigned char)*q)) { ok = 0; break; }
        }
        if (!ok) { ax_msg(s, "Ungueltiger Nick (nur Buchstaben, Ziffern, - _ [ ] ^ { })."); return; }
        snprintf(s->req_nick, sizeof(s->req_nick), "%s", rest);
        irc_line(s, "NICK %s", s->req_nick);
        ax_msg(s, "Nick-Wechsel zu %s angefordert.", s->req_nick);
        return;
    }
    if (str_ieq(cmd, "topic")) {
        if (*rest) irc_line(s, "TOPIC %s :%s", s->room, rest);
        else irc_line(s, "TOPIC %s", s->room);
        return;
    }
    ax_msg(s, "Unbekannter Befehl. /help zeigt die Befehle.");
}

static void handle_ax_line(struct session *s, char *line)
{
    size_t l = strlen(line);
    while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) line[--l] = 0;
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;

    if (s->state == ST_NICK) {
        if (*p == 0) {
            s->nick_input[0] = 0;
        } else {
            size_t nl = strlen(p);
            int ok = (nl < 31);
            for (size_t i = 0; ok && i < nl; i++) {
                unsigned char c = (unsigned char)p[i];
                if (!nick_char_ok(c)) ok = 0;
                else if (i == 0 && !isalpha(c) && c != '[' && c != ']' &&
                         c != 0x5c && c != 0x60 && c != '^' && c != '{' &&
                         c != '}' && c != '_' && c != '-') ok = 0;
            }
            if (!ok) {
                ax_msg(s, "Ungueltiger Nickname (1..30 Zeichen, Buchstabe am Anfang).");
                ax_nick_prompt(s);
                return;
            }
            snprintf(s->nick_input, sizeof(s->nick_input), "%s", p);
        }
        char chosen[NICK_MAX];
        if (s->nick_input[0])
            snprintf(chosen, sizeof(chosen), "%s", s->nick_input);
        else
            nick_from_call(s->call, chosen, sizeof(chosen));
        ax_msg(s, "Nickname: %s", chosen);
        s->state = ST_ROOM;
        ax_prompt(s);
        return;
    }

    if (*p == 0 && s->state != ST_ROOM) return;

    if (s->state == ST_ROOM) {
        if (*p == 0) {
            if (!cfg_default_channel[0]) {
                ax_prompt(s);
                return;
            }
            snprintf(s->room, sizeof(s->room), "%s", cfg_default_channel);
        } else {
            if (strlen(p) >= ROOM_MAX) { ax_msg(s, "Raumname zu lang."); ax_prompt(s); return; }
            int ok = 1;
            for (const char *q = p; *q; q++) {
                unsigned char c = (unsigned char)*q;
                if (c <= 0x20 || c == 0x7F || c == ',' || c == 7) { ok = 0; break; }
            }
            if (!ok) {
                ax_msg(s, "Ungueltiger Raumname (keine Leerzeichen/Kommas/Steuerzeichen).");
                ax_prompt(s);
                return;
            }
            snprintf(s->room, sizeof(s->room), "%s", p);
        }
        char announced[NICK_MAX];
        if (s->nick_input[0])
            snprintf(announced, sizeof(announced), "%s", s->nick_input);
        else
            nick_from_call(s->call, announced, sizeof(announced));
        ax_msg(s, "Verbinde mit IRC %s:%u als %s ...", cfg_irc_host,
               (unsigned)cfg_irc_port, announced);
        irc_start(s);
        return;
    }

    if (s->state == ST_CONNECTING || s->state == ST_WAIT_WELCOME) {
        if (str_ieq(p, "/quit") || str_ieq(p, "/exit")) {
            irc_back_to_room(s, "Abgebrochen.");
        } else {
            ax_msg(s, "Bitte warten, IRC-Verbindung wird aufgebaut ...");
        }
        return;
    }

    if (s->state == ST_JOINED) {
        if (p[0] == '/') {
            char tmp[AX_LINE_MAX];
            snprintf(tmp, sizeof(tmp), "%s", p);
            handle_command(s, tmp);
            return;
        }
        if (strlen(p) > 400) p[400] = 0;
        irc_line(s, "PRIVMSG %s :%s", s->room, p);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Session-Thread                                                      */
/* ------------------------------------------------------------------ */

static void ax_take_input(struct session *s, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c == '\r' || c == '\n') {
            if (s->ax_in_len == 0 && c == '\n') continue;
            s->ax_in[s->ax_in_len] = 0;
            s->ax_in_len = 0;
            handle_ax_line(s, s->ax_in);
        } else if (c == 0x7F || c == 0x08) {
            if (s->ax_in_len > 0) s->ax_in_len--;
        } else if (c == 0) {
            /* ignorieren */
        } else if (s->ax_in_len + 1 < sizeof(s->ax_in)) {
            s->ax_in[s->ax_in_len++] = (char)c;
        }
    }
}

static void irc_take_input(struct session *s, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\n') {
            if (s->irc_in_len > 0 && s->irc_in[s->irc_in_len - 1] == '\r')
                s->irc_in_len--;
            s->irc_in[s->irc_in_len] = 0;
            char line[IRC_LINE_MAX];
            snprintf(line, sizeof(line), "%s", s->irc_in);
            s->irc_in_len = 0;
            on_irc_line(s, line);
        } else if (c != '\r') {
            if (s->irc_in_len + 1 < sizeof(s->irc_in))
                s->irc_in[s->irc_in_len++] = c;
        }
    }
}

static void *session_thread(void *arg)
{
    struct session *s = (struct session *)arg;
    set_nonblock(s->ax_fd);
    s->state = ST_NICK;
    s->nick_input[0] = 0;

    ax_msg(s, "ircgate: Willkommen! Waehle Nickname und Raum (IRC-Kanal).");
    ax_nick_prompt(s);

    while (s->state != ST_DONE && keep_running) {
        struct pollfd pfd[2];
        int n = 0;
        int ax_idx, irc_idx = -1;
        pfd[n].fd = s->ax_fd;
        pfd[n].events = POLLIN | (s->ax_out_len > 0 ? POLLOUT : 0);
        pfd[n].revents = 0;
        ax_idx = n++;
        if (s->irc_fd >= 0) {
            pfd[n].fd = s->irc_fd;
            pfd[n].events = POLLIN |
                ((s->irc_out_len > 0 || s->state == ST_CONNECTING) ? POLLOUT : 0);
            pfd[n].revents = 0;
            irc_idx = n++;
        }

        int pr = poll(pfd, (nfds_t)n, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (ax_idx >= 0 && pfd[ax_idx].revents) {
            if (pfd[ax_idx].revents & POLLIN) {
                char buf[1024];
                ssize_t r = recv(s->ax_fd, buf, sizeof(buf), 0);
                if (r <= 0) {
                    if (r == 0) break;
                    if (errno != EAGAIN && errno != EWOULDBLOCK) break;
                } else {
                    ax_take_input(s, buf, (size_t)r);
                }
            }
            if (pfd[ax_idx].revents & POLLOUT) ax_flush(s);
            if (pfd[ax_idx].revents & (POLLHUP | POLLERR | POLLNVAL)) break;
        }

        if (irc_idx >= 0 && s->irc_fd >= 0 && pfd[irc_idx].revents) {
            if (pfd[irc_idx].revents & POLLIN) {
                char buf[2048];
                ssize_t r = recv(s->irc_fd, buf, sizeof(buf), 0);
                if (r <= 0) {
                    if (r == 0) {
                        irc_back_to_room(s, "IRC-Server hat die Verbindung getrennt.");
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        irc_back_to_room(s, "IRC-Verbindung abgebrochen.");
                    }
                } else {
                    s->irc_last_rx = time(NULL);
                    irc_take_input(s, buf, (size_t)r);
                }
            }
            if (s->irc_fd >= 0 && (pfd[irc_idx].revents & POLLOUT)) {
                if (s->state == ST_CONNECTING) {
                    int err = 0;
                    socklen_t el = sizeof(err);
                    getsockopt(s->irc_fd, SOL_SOCKET, SO_ERROR, &err, &el);
                    if (err != 0) {
                        irc_back_to_room(s, "IRC-Verbindung fehlgeschlagen.");
                    } else {
                        irc_send_login(s);
                    }
                } else {
                    irc_flush(s);
                }
            }
            if (s->irc_fd >= 0 && (pfd[irc_idx].revents & (POLLERR | POLLNVAL))) {
                irc_back_to_room(s, "IRC-Verbindung fehlgeschlagen.");
            }
            if (s->irc_fd >= 0 && (pfd[irc_idx].revents & POLLHUP) &&
                !(pfd[irc_idx].revents & POLLIN)) {
                irc_back_to_room(s, "IRC-Server hat die Verbindung getrennt.");
            }
        }

        time_t now = time(NULL);
        if (s->state == ST_CONNECTING && now > s->connect_deadline) {
            irc_back_to_room(s, "Zeitueberschreitung beim Verbinden zum IRC-Server.");
        }
        if (s->state == ST_WAIT_WELCOME && now > s->connect_deadline) {
            irc_back_to_room(s, "IRC-Server meldet sich nicht.");
        }
        if (s->state == ST_JOINED) {
            if (now - s->irc_last_rx > IRC_MAX_SILENCE) {
                irc_back_to_room(s, "IRC-Verbindung zeitueberschreitung (keine Daten).");
            } else if (now - s->last_ping >= IRC_PING_INTERVAL) {
                irc_line(s, "PING :ircgate");
                s->last_ping = now;
            }
        }
        if (s->irc_fd >= 0) irc_flush(s);
        ax_flush(s);
        if (s->ax_out_len >= AX_OUTBUF - 512) break;
    }

    irc_drop(s);
    if (s->ax_fd >= 0) close(s->ax_fd);
    free(s);
    return NULL;
}

static void on_ax_session(int fd, const char *peer_call, void *user)
{
    (void)user;
    struct session *s = calloc(1, sizeof(*s));
    if (!s) { close(fd); return; }
    s->ax_fd = fd;
    s->irc_fd = -1;
    s->used = 1;
    snprintf(s->call, sizeof(s->call), "%s", peer_call);

    log_msg("ircgate: AX.25-Session von %s", peer_call);
    pthread_t t;
    if (pthread_create(&t, NULL, session_thread, s) == 0) {
        pthread_detach(t);
    } else {
        close(fd);
        free(s);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    keep_running = 0;
}

static void usage(const char *prog)
{
    printf("%s - AX.25-zu-IRC-Gateway ueber AXUDP (udphub)\n\n"
           "  --axudp <port>         lokaler UDP-Port fuer AXUDP (Vorgabe %u)\n"
           "  --axcall <CALL-SSID>   eigener AX.25-Ruf (Vorgabe %s)\n"
           "  --irc <host[:port]>    IRC-Server (Vorgabe %s:%u)\n"
           "  --beacon <sek>         Beacon-Intervall in Sekunden (Vorgabe 1800 = 30 min, 0 = aus)\n"
           "  --beacon-to <h[:p]>    Ziel fuer den UI-Beacon (Vorgabe 127.0.0.1:93, udphub)\n"
           "  --beacon-dst <call>    AX.25-Zielruf des Beacons (Vorgabe BEACON)\n"
           "  --beacon-text <text>   Beacon-Text (Vorgabe ircgate)\n"
           "  --default-channel <k>  Raum bei leerer Eingabe (Vorgabe #matthias, leer = keiner)\n"
           "  --verbose              Meldungen auf stderr\n"
           "  --help                 diese Hilfe\n\n"
           "Ablauf: AX.25-Connect zu --axcall, Raum/Kanalname eingeben (exakt, z.B. #test),\n"
           "danach bidirektional im Kanal. Befehle: /quit /part /nick /names /topic /me /msg\n",
           prog, (unsigned)cfg_axudp, cfg_ax_call, cfg_irc_host, (unsigned)cfg_irc_port);
}

int main(int argc, char **argv)
{
    const char *irc_spec = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--axudp") && i + 1 < argc) {
            cfg_axudp = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--axcall") && i + 1 < argc) {
            snprintf(cfg_ax_call, sizeof(cfg_ax_call), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--irc") && i + 1 < argc) {
            irc_spec = argv[++i];
        } else if (!strcmp(argv[i], "--beacon") && i + 1 < argc) {
            cfg_beacon_interval = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--beacon-to") && i + 1 < argc) {
            const char *to = argv[++i];
            const char *colon = strrchr(to, ':');
            if (colon && colon[1]) {
                snprintf(cfg_beacon_host, sizeof(cfg_beacon_host), "%.*s",
                         (int)(colon - to), to);
                cfg_beacon_port = (uint16_t)atoi(colon + 1);
            } else {
                snprintf(cfg_beacon_host, sizeof(cfg_beacon_host), "%s", to);
            }
        } else if (!strcmp(argv[i], "--beacon-dst") && i + 1 < argc) {
            snprintf(cfg_beacon_dst, sizeof(cfg_beacon_dst), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--beacon-text") && i + 1 < argc) {
            snprintf(cfg_beacon_text, sizeof(cfg_beacon_text), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--default-channel") && i + 1 < argc) {
            snprintf(cfg_default_channel, sizeof(cfg_default_channel), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--verbose")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "%s: unbekannte Option %s\n", argv[0], argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (irc_spec) {
        char tmp[160];
        snprintf(tmp, sizeof(tmp), "%s", irc_spec);
        char *colon = strrchr(tmp, ':');
        if (colon && colon[1] && strchr(colon + 1, '.') == NULL) {
            *colon = 0;
            cfg_irc_port = (uint16_t)atoi(colon + 1);
        }
        snprintf(cfg_irc_host, sizeof(cfg_irc_host), "%s", tmp);
    }
    if (cfg_axudp == 0) {
        fprintf(stderr, "%s: ungueltiger AXUDP-Port\n", argv[0]);
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (ax25_start(cfg_axudp, cfg_ax_call, on_ax_session, NULL) != 0) {
        fprintf(stderr, "%s: AXUDP-Port %u / AX.25-Ruf %s fehlgeschlagen\n",
                argv[0], (unsigned)cfg_axudp, cfg_ax_call);
        return 1;
    }
    ax25_set_verbose(verbose);
    fprintf(stderr, "ircgate: AXUDP Port %u, AX.25-Ruf %s, IRC %s:%u\n",
            (unsigned)cfg_axudp, cfg_ax_call, cfg_irc_host, (unsigned)cfg_irc_port);

    int beacon_on = cfg_beacon_interval > 0;
    if (beacon_on) {
        if (ax25_set_peer(cfg_beacon_host, cfg_beacon_port) != 0) {
            fprintf(stderr, "%s: Beacon-Ziel %s:%u nicht aufloesbar, Beacon aus\n",
                    argv[0], cfg_beacon_host, (unsigned)cfg_beacon_port);
            beacon_on = 0;
        } else {
            fprintf(stderr, "ircgate: Beacon alle %d s an %s:%u (Zielruf %s, Text '%s')\n",
                    cfg_beacon_interval, cfg_beacon_host, (unsigned)cfg_beacon_port,
                    cfg_beacon_dst, cfg_beacon_text);
        }
    }

    time_t next_beacon = time(NULL);
    while (keep_running) {
        if (beacon_on && time(NULL) >= next_beacon) {
            if (ax25_send_ui(cfg_beacon_dst, cfg_beacon_text) == 0) {
                log_msg("ircgate: Beacon gesendet (Ziel %s)", cfg_beacon_dst);
            } else {
                log_msg("ircgate: Beacon senden fehlgeschlagen (Zielruf %s)", cfg_beacon_dst);
            }
            next_beacon = time(NULL) + cfg_beacon_interval;
        }
        struct timespec ts = { 0, 500000000L };
        nanosleep(&ts, NULL);
    }
    return 0;
}
