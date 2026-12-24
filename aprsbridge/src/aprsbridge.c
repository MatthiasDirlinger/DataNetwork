/*
 * aprsbridge - APRS-IS TCP-Bridge mit Filter/Replace-Regeln
 *
 * Verbindet eine APRS-IS-Gegenseite (--upstream) mit einem lokalen
 * Listen-Port (--listen) oder einem lokalen Ziel (--target). Die
 * Richtung bestimmt --direction:
 *
 *   in  : Daten von --upstream (Client-Login) werden gefiltert und an
 *         --listen-Clients bzw. --target weitergegeben.
 *   out : Daten von --listen-Clients bzw. --source (Client-Login) werden
 *         gefiltert und an --upstream gesendet.
 *
 * Die Regeln stehen in der Datei --config (Format: siehe aprsbridge.conf.example).
 *
 * Eigenstaendig, keine externen Bibliotheken.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define LINE_MAX_LEN 1024
#define MAX_RULES 128
#define MAX_PATS 4
#define MAX_ACTS 8
#define MAX_CLIENTS 32
#define RBUF_SIZE 4096
#define TOK_MAX 48
#define TOK_LEN 256
#define ARG_LEN 160
#define CONFIG_LINE 2048

typedef enum { A_REPLACE, A_SETSRC, A_SETDST, A_ADDPATH, A_DELPATH } act_kind_t;

typedef struct {
    act_kind_t kind;
    char a[ARG_LEN];
    char b[ARG_LEN];
} action_t;

typedef struct {
    char src[MAX_PATS][64];  int nsrc;
    char dst[MAX_PATS][64];  int ndst;
    char path[MAX_PATS][64]; int npath;
    char ptype[8];           int nptype;
    int  has_sym;            char sg, sym;
    int  posvalid;
    char has[MAX_PATS][ARG_LEN]; int nhas;
    action_t acts[MAX_ACTS]; int nacts;
    int  verdict; /* 1 = accept, 0 = reject */
} rule_t;

typedef struct {
    rule_t rules[MAX_RULES];
    int nrules;
    int default_accept;
} filter_t;

typedef struct {
    char src[32];
    char dst[32];
    char path[256];
    char payload[768];
    char obj[16];
    int  have_pos;
    char sg, sym;
} pkt_t;

/* ------------------------------------------------------------ Konfiguration */

static char *find_unquoted(char *s, char c)
{
    int inq = 0;
    for (char *p = s; *p; p++) {
        if (*p == '"') inq = !inq;
        else if (*p == c && !inq) return p;
    }
    return NULL;
}

static int tokenize(char *s, char toks[][TOK_LEN], int max)
{
    int n = 0;
    while (*s) {
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) break;
        if (n >= max) return -1;
        size_t o = 0;
        int inq = 0;
        while (*s && (inq || !isspace((unsigned char)*s))) {
            if (*s == '"') { inq = !inq; s++; continue; }
            if (*s == '\\' && inq && s[1]) s++;
            if (o + 1 >= TOK_LEN) return -1;
            toks[n][o++] = *s++;
        }
        if (inq) return -1;
        toks[n][o] = 0;
        n++;
    }
    return n;
}

static int copy_arg(char *dst, size_t cap, const char *src)
{
    size_t l = strlen(src);
    if (l >= cap) return -1;
    memcpy(dst, src, l + 1);
    return 0;
}

static int split_patterns(char *value, char out[][64], int max, int *count)
{
    char *save = NULL;
    for (char *t = strtok_r(value, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        if (*count >= max) return -1;
        if (copy_arg(out[*count], 64, t) < 0) return -1;
        (*count)++;
    }
    return 0;
}

static int parse_config(const char *path, filter_t *f, char *err, size_t errcap)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        return -1;
    }
    char line[CONFIG_LINE];
    int lineno = 0;
    memset(f, 0, sizeof(*f));
    f->default_accept = 0;

#define FAIL(...) do { \
        snprintf(err, errcap, "%s:%d: ", path, lineno); \
        size_t _el = strlen(err); \
        if (errcap > _el) snprintf(err + _el, errcap - _el, __VA_ARGS__); \
        fclose(fp); \
        return -1; \
    } while (0)

    while (fgets(line, sizeof(line), fp)) {
        lineno++;
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;

        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        char *end = p + strlen(p);
        while (end > p && isspace((unsigned char)end[-1])) *--end = 0;
        if (!*p || *p == '#') continue;

        if (!strcmp(p, "accept")) { f->default_accept = 1; continue; }
        if (!strcmp(p, "reject")) { f->default_accept = 0; continue; }

        int verdict = 1;
        char *semi = find_unquoted(p, ';');
        if (semi) {
            *semi = 0;
            char *v = semi + 1;
            while (*v && isspace((unsigned char)*v)) v++;
            char *ve = v + strlen(v);
            while (ve > v && isspace((unsigned char)ve[-1])) *--ve = 0;
            if (!strcmp(v, "accept")) verdict = 1;
            else if (!strcmp(v, "reject")) verdict = 0;
            else FAIL("unbekanntes Urteil '%s' (erwartet accept/reject)", v);
        }

        char toks[TOK_MAX][TOK_LEN];
        int nt = tokenize(p, toks, TOK_MAX);
        if (nt < 0) FAIL("Zeile zu lang oder Anfuehrungszeichen nicht geschlossen");
        if (nt <= 0) FAIL("leere Regel");
        if (strcmp(toks[0], "if")) FAIL("erwartet 'if' am Zeilenanfang");
        if (f->nrules >= MAX_RULES) FAIL("zu viele Regeln (max %d)", MAX_RULES);

        rule_t *r = &f->rules[f->nrules];
        memset(r, 0, sizeof(*r));
        r->verdict = verdict;

        int in_actions = 0;
        int i = 1;
        while (i < nt) {
            char *t = toks[i];
            if (!in_actions && !strcmp(t, "then")) { in_actions = 1; i++; continue; }

            if (!in_actions) {
                char *eq = strchr(t, '=');
                if (!eq) {
                    if (!strcmp(t, "posvalid")) { r->posvalid = 1; i++; continue; }
                    FAIL("unbekannte Bedingung '%s'", t);
                }
                *eq = 0;
                char *val = eq + 1;
                if (!strcmp(t, "src")) {
                    if (split_patterns(val, r->src, MAX_PATS, &r->nsrc) < 0) FAIL("zu viele src-Muster");
                } else if (!strcmp(t, "dst")) {
                    if (split_patterns(val, r->dst, MAX_PATS, &r->ndst) < 0) FAIL("zu viele dst-Muster");
                } else if (!strcmp(t, "path")) {
                    if (split_patterns(val, r->path, MAX_PATS, &r->npath) < 0) FAIL("zu viele path-Muster");
                } else if (!strcmp(t, "symbol")) {
                    if (strlen(val) != 2) FAIL("symbol braucht genau 2 Zeichen, z.B. symbol=/O");
                    r->has_sym = 1;
                    r->sg = val[0];
                    r->sym = val[1];
                } else if (!strcmp(t, "ptype")) {
                    char *save = NULL;
                    for (char *v = strtok_r(val, ",", &save); v; v = strtok_r(NULL, ",", &save)) {
                        if (strlen(v) != 1) FAIL("ptype erwartet einzelne Zeichen, z.B. ptype=!,=");
                        if (r->nptype >= (int)sizeof(r->ptype)) FAIL("zu viele ptype-Werte");
                        r->ptype[r->nptype++] = v[0];
                    }
                } else if (!strcmp(t, "has")) {
                    if (r->nhas >= MAX_PATS) FAIL("zu viele has-Muster");
                    if (copy_arg(r->has[r->nhas], ARG_LEN, val) < 0) FAIL("has-Text zu lang");
                    r->nhas++;
                } else {
                    FAIL("unbekannte Bedingung '%s'", t);
                }
                i++;
                continue;
            }

            /* Aktionen nach 'then' */
            if (r->nacts >= MAX_ACTS) FAIL("zu viele Aktionen (max %d)", MAX_ACTS);
            action_t *a = &r->acts[r->nacts];
            memset(a, 0, sizeof(*a));
            if (!strcmp(t, "replace")) {
                if (i + 2 >= nt) FAIL("replace braucht zwei Argumente");
                a->kind = A_REPLACE;
                if (copy_arg(a->a, ARG_LEN, toks[i + 1]) < 0 ||
                    copy_arg(a->b, ARG_LEN, toks[i + 2]) < 0) FAIL("replace-Argument zu lang");
                i += 3;
            } else if (!strcmp(t, "setsrc") || !strcmp(t, "setdst") ||
                       !strcmp(t, "addpath") || !strcmp(t, "delpath")) {
                if (i + 1 >= nt) FAIL("%s braucht ein Argument", t);
                if (!strcmp(t, "setsrc")) a->kind = A_SETSRC;
                else if (!strcmp(t, "setdst")) a->kind = A_SETDST;
                else if (!strcmp(t, "addpath")) a->kind = A_ADDPATH;
                else a->kind = A_DELPATH;
                if (copy_arg(a->a, ARG_LEN, toks[i + 1]) < 0) FAIL("%s-Argument zu lang", t);
                i += 2;
            } else {
                FAIL("unbekannte Aktion '%s'", t);
            }
            r->nacts++;
        }
        f->nrules++;
    }
    fclose(fp);
#undef FAIL
    return 0;
}

/* --------------------------------------------------------------- APRS-Paket */

static void parse_position_text(const char *info, size_t ilen, pkt_t *p)
{
    if (ilen > 19 && (info[0] == '!' || info[0] == '=') &&
        (info[8] == 'N' || info[8] == 'S') && (info[18] == 'W' || info[18] == 'E')) {
        p->sg = info[9];
        p->sym = info[19];
        p->have_pos = 1;
    } else if (ilen > 26 && (info[0] == '/' || info[0] == '@') &&
               (info[15] == 'N' || info[15] == 'S') && (info[25] == 'W' || info[25] == 'E')) {
        p->sg = info[16];
        p->sym = info[26];
        p->have_pos = 1;
    }
}

static int parse_packet(const char *line, pkt_t *p)
{
    memset(p, 0, sizeof(*p));
    const char *gt = strchr(line, '>');
    if (!gt) return 0;
    size_t sl = (size_t)(gt - line);
    if (sl == 0 || sl >= sizeof(p->src)) return 0;
    memcpy(p->src, line, sl);
    p->src[sl] = 0;

    const char *rest = gt + 1;
    const char *colon = strchr(rest, ':');
    if (!colon) return 0;
    char hdr[300];
    size_t hl = (size_t)(colon - rest);
    if (hl >= sizeof(hdr)) return 0;
    memcpy(hdr, rest, hl);
    hdr[hl] = 0;

    char *comma = strchr(hdr, ',');
    if (comma) {
        *comma = 0;
        if (copy_arg(p->dst, sizeof(p->dst), hdr) < 0) return 0;
        if (copy_arg(p->path, sizeof(p->path), comma + 1) < 0) return 0;
    } else {
        if (copy_arg(p->dst, sizeof(p->dst), hdr) < 0) return 0;
        p->path[0] = 0;
    }

    size_t pl = strlen(colon + 1);
    if (pl >= sizeof(p->payload)) pl = sizeof(p->payload) - 1;
    memcpy(p->payload, colon + 1, pl);
    p->payload[pl] = 0;

    size_t ilen = strlen(p->payload);
    if (ilen > 11 && p->payload[0] == ';' &&
        (p->payload[10] == '*' || p->payload[10] == '_')) {
        char obj[16];
        memcpy(obj, p->payload + 1, 9);
        obj[9] = 0;
        size_t on = strlen(obj);
        while (on && obj[on - 1] == ' ') obj[--on] = 0;
        snprintf(p->obj, sizeof(p->obj), "%s", obj);
        char inner[1024];
        snprintf(inner, sizeof(inner), "/%s", p->payload + 11);
        parse_position_text(inner, strlen(inner), p);
    } else {
        parse_position_text(p->payload, ilen, p);
    }
    return 1;
}

/* ------------------------------------------------------------------ Matching */

static int pat_match(const char *value, const char *pat)
{
    size_t pl = strlen(pat);
    if (pl && pat[pl - 1] == '*') return strncmp(value, pat, pl - 1) == 0;
    return strcmp(value, pat) == 0;
}

static int rule_match(const rule_t *r, const char *raw, const pkt_t *p, int pvalid)
{
    if (r->nsrc) {
        if (!pvalid) return 0;
        int ok = 0;
        for (int i = 0; i < r->nsrc && !ok; i++)
            if (pat_match(p->src, r->src[i])) ok = 1;
        if (!ok) return 0;
    }
    if (r->ndst) {
        if (!pvalid) return 0;
        int ok = 0;
        for (int i = 0; i < r->ndst && !ok; i++)
            if (pat_match(p->dst, r->dst[i])) ok = 1;
        if (!ok) return 0;
    }
    if (r->npath) {
        if (!pvalid) return 0;
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", p->path);
        int ok = 0;
        char *save = NULL;
        for (char *e = strtok_r(buf, ",", &save); e && !ok; e = strtok_r(NULL, ",", &save)) {
            for (int i = 0; i < r->npath; i++)
                if (pat_match(e, r->path[i])) { ok = 1; break; }
        }
        if (!ok) return 0;
    }
    if (r->has_sym) {
        if (!pvalid || !p->have_pos) return 0;
        if (p->sg != r->sg || p->sym != r->sym) return 0;
    }
    if (r->nptype) {
        if (!pvalid || !p->payload[0]) return 0;
        int ok = 0;
        for (int i = 0; i < r->nptype; i++)
            if (p->payload[0] == r->ptype[i]) { ok = 1; break; }
        if (!ok) return 0;
    }
    if (r->posvalid && (!pvalid || !p->have_pos)) return 0;
    for (int i = 0; i < r->nhas; i++)
        if (!strstr(raw, r->has[i])) return 0;
    return 1;
}

/* ----------------------------------------------------------------- Aktionen */

static void expand_placeholders(const char *in, const pkt_t *p, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < cap; ) {
        if (in[i] == '{') {
            const char *rep = NULL;
            size_t adv = 0;
            if (!strncmp(in + i, "{src}", 5)) { rep = p->src; adv = 5; }
            else if (!strncmp(in + i, "{dst}", 5)) { rep = p->dst; adv = 5; }
            else if (!strncmp(in + i, "{path}", 6)) { rep = p->path; adv = 6; }
            else if (!strncmp(in + i, "{obj}", 5)) { rep = p->obj; adv = 5; }
            if (rep) {
                size_t rl = strlen(rep);
                if (o + rl >= cap) rl = cap - 1 - o;
                memcpy(out + o, rep, rl);
                o += rl;
                i += adv;
                continue;
            }
        }
        out[o++] = in[i++];
    }
    out[o] = 0;
}

static int replace_all(char *buf, size_t cap, const char *from, const char *to)
{
    size_t fl = strlen(from);
    if (!fl) return 0;
    size_t tl = strlen(to);
    size_t len = strlen(buf);
    size_t pos = 0;
    while (pos < len) {
        char *hit = strstr(buf + pos, from);
        if (!hit) break;
        size_t off = (size_t)(hit - buf);
        size_t tail = len - off - fl;
        if (off + tl + tail + 1 > cap) break;
        memmove(buf + off + tl, buf + off + fl, tail + 1);
        memcpy(buf + off, to, tl);
        len = len - fl + tl;
        pos = off + tl;
    }
    return 0;
}

static int act_setsrc(char *buf, size_t cap, const char *src)
{
    char *gt = strchr(buf, '>');
    if (!gt) return 0;
    char tmp[LINE_MAX_LEN * 2];
    int n = snprintf(tmp, sizeof(tmp), "%s%s", src, gt);
    if (n < 0 || (size_t)n >= cap || (size_t)n >= sizeof(tmp)) return -1;
    memcpy(buf, tmp, (size_t)n + 1);
    return 0;
}

static int act_setdst(char *buf, size_t cap, const char *dst)
{
    char *gt = strchr(buf, '>');
    if (!gt) return 0;
    char *start = gt + 1;
    char *colon = strchr(start, ':');
    if (!colon) return 0;
    char *end = strchr(start, ',');
    if (!end || end > colon) end = colon;
    char tmp[LINE_MAX_LEN * 2];
    size_t pre = (size_t)(start - buf);
    int n = snprintf(tmp, sizeof(tmp), "%.*s%s%s", (int)pre, buf, dst, end);
    if (n < 0 || (size_t)n >= cap || (size_t)n >= sizeof(tmp)) return -1;
    memcpy(buf, tmp, (size_t)n + 1);
    return 0;
}

static int act_addpath(char *buf, size_t cap, const char *entry)
{
    char *gt = strchr(buf, '>');
    if (!gt) return 0;
    char *colon = strchr(gt + 1, ':');
    if (!colon) return 0;
    char tmp[LINE_MAX_LEN * 2];
    int n = snprintf(tmp, sizeof(tmp), "%.*s,%s%s", (int)(colon - buf), buf, entry, colon);
    if (n < 0 || (size_t)n >= cap || (size_t)n >= sizeof(tmp)) return -1;
    memcpy(buf, tmp, (size_t)n + 1);
    return 0;
}

static int act_delpath(char *buf, size_t cap, const char *entry)
{
    char *gt = strchr(buf, '>');
    if (!gt) return 0;
    char *colon = strchr(gt + 1, ':');
    if (!colon) return 0;
    char *comma = memchr(gt + 1, ',', (size_t)(colon - (gt + 1)));
    if (!comma) return 0;

    char pathbuf[256];
    size_t pl = (size_t)(colon - (comma + 1));
    if (pl >= sizeof(pathbuf)) pl = sizeof(pathbuf) - 1;
    memcpy(pathbuf, comma + 1, pl);
    pathbuf[pl] = 0;

    char tmp[LINE_MAX_LEN * 2];
    size_t o = (size_t)(comma - buf);
    if (o >= sizeof(tmp)) return -1;
    memcpy(tmp, buf, o);

    char *save = NULL;
    for (char *e = strtok_r(pathbuf, ",", &save); e; e = strtok_r(NULL, ",", &save)) {
        if (!strcmp(e, entry)) continue;
        int n = snprintf(tmp + o, sizeof(tmp) - o, ",%s", e);
        if (n < 0 || o + (size_t)n >= sizeof(tmp)) return -1;
        o += (size_t)n;
    }
    int n = snprintf(tmp + o, sizeof(tmp) - o, "%s", colon);
    if (n < 0 || o + (size_t)n >= cap || o + (size_t)n >= sizeof(tmp)) return -1;
    memcpy(buf, tmp, o + (size_t)n + 1);
    return 0;
}

static void apply_actions(const rule_t *r, char *line, size_t cap)
{
    for (int i = 0; i < r->nacts; i++) {
        const action_t *a = &r->acts[i];
        pkt_t p;
        parse_packet(line, &p);
        char arg1[LINE_MAX_LEN], arg2[LINE_MAX_LEN];
        expand_placeholders(a->a, &p, arg1, sizeof(arg1));
        expand_placeholders(a->b, &p, arg2, sizeof(arg2));
        switch (a->kind) {
        case A_REPLACE:
            replace_all(line, cap, arg1, arg2);
            break;
        case A_SETSRC:
            act_setsrc(line, cap, arg1);
            break;
        case A_SETDST:
            act_setdst(line, cap, arg1);
            break;
        case A_ADDPATH:
            act_addpath(line, cap, arg1);
            break;
        case A_DELPATH:
            act_delpath(line, cap, arg1);
            break;
        }
    }
}

/*
 * filter_apply: Regeln auf 'in' anwenden.
 * Rueckgabe 1 wenn eine if-Regel gepasst hat, 0 wenn der Default greift.
 * *verdict ist 1 (accept) oder 0 (reject); out enthaelt die (ggf. ersetzte) Zeile.
 */
static int filter_apply(const filter_t *f, const char *in, char *out, size_t outcap, int *verdict)
{
    pkt_t p;
    int pvalid = parse_packet(in, &p);
    for (int i = 0; i < f->nrules; i++) {
        const rule_t *r = &f->rules[i];
        if (!rule_match(r, in, &p, pvalid)) continue;
        char line[LINE_MAX_LEN];
        size_t il = strlen(in);
        if (il >= sizeof(line)) il = sizeof(line) - 1;
        memcpy(line, in, il);
        line[il] = 0;
        apply_actions(r, line, sizeof(line));
        snprintf(out, outcap, "%s", line);
        *verdict = r->verdict;
        return 1;
    }
    snprintf(out, outcap, "%s", in);
    *verdict = f->default_accept;
    return 0;
}

/* ---------------------------------------------------------------- Transport */

typedef struct {
    int fd;
    char rbuf[RBUF_SIZE];
    size_t rlen;
} conn_t;

static int tcp_connect_timeout(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints, *res = NULL;
    char portstr[16];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            r = poll(&pfd, 1, timeout_ms);
            if (r > 0) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr == 0) r = 0;
                else { errno = soerr; r = -1; }
            } else {
                r = -1;
            }
        }
        if (r == 0) {
            fcntl(fd, F_SETFL, flags);
            struct timeval tv = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int write_full(int fd, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int dial_aprs(const char *host, int port, const char *login,
                     const char *passcode, const char *vers, const char *filter)
{
    int fd = tcp_connect_timeout(host, port, 5000);
    if (fd < 0) return -1;
    if (login && *login) {
        char line[512];
        snprintf(line, sizeof(line), "user %s pass %s vers %s\r\n",
                 login, (passcode && *passcode) ? passcode : "-",
                 (vers && *vers) ? vers : "APRSBRIDGE 1.0");
        if (write_full(fd, line, strlen(line)) < 0) { close(fd); return -1; }
    }
    if (filter && *filter) {
        char line[600];
        snprintf(line, sizeof(line), "filter %s\r\n", filter);
        if (write_full(fd, line, strlen(line)) < 0) { close(fd); return -1; }
    }
    return fd;
}

static int parse_port(const char *s, int *port)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != 0 || v < 1 || v > 65535) return -1;
    *port = (int)v;
    return 0;
}

/* ------------------------------------------------------------------ Bridge */

typedef struct {
    filter_t filter;
    char src_host[128]; int src_port;
    char src_login[32], src_passcode[16];
    char dst_host[128]; int dst_port;
    char dst_login[32], dst_passcode[16];
    char vers[64];
    char filter_text[512];
    conn_t src, dst;
    time_t nxt_src, nxt_dst;
    int verbose;
} bridge_t;

static void conn_init(conn_t *c)
{
    c->fd = -1;
    c->rlen = 0;
}

static void conn_close(conn_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->rlen = 0;
}

static int read_conn(conn_t *c, void (*on_line)(const char *, void *), void *ctx)
{
    if (c->rlen >= sizeof(c->rbuf) - 1) c->rlen = 0;
    ssize_t n = recv(c->fd, c->rbuf + c->rlen, sizeof(c->rbuf) - 1 - c->rlen, 0);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
    if (n == 0) return -1;
    c->rlen += (size_t)n;
    c->rbuf[c->rlen] = 0;

    char *start = c->rbuf;
    for (;;) {
        char *nl = memchr(start, '\n', c->rlen - (size_t)(start - c->rbuf));
        if (!nl) break;
        *nl = 0;
        size_t len = strlen(start);
        if (len && start[len - 1] == '\r') start[len - 1] = 0;
        if (on_line) on_line(start, ctx);
        start = nl + 1;
    }
    size_t used = (size_t)(start - c->rbuf);
    if (used) {
        memmove(c->rbuf, start, c->rlen - used);
        c->rlen -= used;
    }
    if (c->rlen >= sizeof(c->rbuf) - 1) c->rlen = 0;
    return 0;
}

static void emit_line(bridge_t *b, const char *line)
{
    char buf[LINE_MAX_LEN + 2];
    size_t l = strlen(line);
    if (l >= LINE_MAX_LEN) l = LINE_MAX_LEN - 1;
    memcpy(buf, line, l);
    buf[l] = '\r';
    buf[l + 1] = '\n';
    size_t total = l + 2;
    if (b->dst.fd >= 0 && write_full(b->dst.fd, buf, total) < 0) {
        if (b->verbose) fprintf(stderr, "aprsbridge: dst sendefehler, getrennt\n");
        conn_close(&b->dst);
        b->nxt_dst = time(NULL) + 5;
    }
}

static void handle_packet_line(bridge_t *b, const char *line)
{
    if (!line[0] || line[0] == '#') return;
    if (!strchr(line, '>')) return; /* Login-/Filter-Zeilen u.ae. verwerfen */
    char out[LINE_MAX_LEN];
    int verdict = 0;
    filter_apply(&b->filter, line, out, sizeof(out), &verdict);
    if (!verdict) {
        if (b->verbose) fprintf(stderr, "aprsbridge: reject %s\n", line);
        return;
    }
    if (b->verbose) fprintf(stderr, "aprsbridge: accept %s\n", out);
    emit_line(b, out);
}

static void cb_process(const char *line, void *ctx)
{
    handle_packet_line((bridge_t *)ctx, line);
}

static void cb_drain(const char *line, void *ctx)
{
    (void)line;
    (void)ctx;
}

static int run_bridge(bridge_t *b)
{
    signal(SIGPIPE, SIG_IGN);
    time_t now = time(NULL);
    b->nxt_src = now;
    b->nxt_dst = now;

    for (;;) {
        now = time(NULL);

        if (b->src.fd < 0 && now >= b->nxt_src) {
            b->src.rlen = 0;
            b->src.fd = dial_aprs(b->src_host, b->src_port, b->src_login,
                                  b->src_passcode, b->vers, b->filter_text);
            if (b->src.fd < 0) {
                b->nxt_src = now + 5;
                if (b->verbose)
                    fprintf(stderr, "aprsbridge: src %s:%d nicht erreichbar\n",
                            b->src_host, b->src_port);
            } else if (b->verbose) {
                fprintf(stderr, "aprsbridge: src %s:%d verbunden\n",
                        b->src_host, b->src_port);
            }
        }
        if (b->dst.fd < 0 && now >= b->nxt_dst) {
            b->dst.rlen = 0;
            b->dst.fd = dial_aprs(b->dst_host, b->dst_port, b->dst_login,
                                  b->dst_passcode, b->vers, NULL);
            if (b->dst.fd < 0) {
                b->nxt_dst = now + 5;
                if (b->verbose)
                    fprintf(stderr, "aprsbridge: dst %s:%d nicht erreichbar\n",
                            b->dst_host, b->dst_port);
            } else if (b->verbose) {
                fprintf(stderr, "aprsbridge: dst %s:%d verbunden\n",
                        b->dst_host, b->dst_port);
            }
        }

        struct pollfd pfds[2];
        int idx_src = -1, idx_dst = -1;
        int nfds = 0;
        memset(pfds, 0, sizeof(pfds));
        if (b->src.fd >= 0) {
            idx_src = nfds;
            pfds[nfds].fd = b->src.fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        if (b->dst.fd >= 0) {
            idx_dst = nfds;
            pfds[nfds].fd = b->dst.fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("aprsbridge: poll");
            return -1;
        }
        if (pr == 0) continue;

        if (idx_src >= 0 && pfds[idx_src].revents && b->src.fd >= 0) {
            if (read_conn(&b->src, cb_process, b) < 0) {
                conn_close(&b->src);
                b->nxt_src = time(NULL) + 5;
                if (b->verbose) fprintf(stderr, "aprsbridge: src verbindung verloren\n");
            }
        }
        if (idx_dst >= 0 && pfds[idx_dst].revents && b->dst.fd >= 0) {
            if (read_conn(&b->dst, cb_drain, b) < 0) {
                conn_close(&b->dst);
                b->nxt_dst = time(NULL) + 5;
                if (b->verbose) fprintf(stderr, "aprsbridge: dst verbindung verloren\n");
            }
        }
    }
}

/* ---------------------------------------------------------------- Testmodus */

static void run_test(const filter_t *f, int verbose)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n == 0) continue;
        char out[LINE_MAX_LEN];
        int verdict = 0;
        int matched = filter_apply(f, line, out, sizeof(out), &verdict);
        if (verbose)
            fprintf(stderr, "aprsbridge: %s%s: %s\n",
                    verdict ? "accept" : "reject", matched ? "" : " (default)", out);
        if (verdict) printf("%s\n", out);
    }
    free(line);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --config <file> --srchost <host> --dsthost <host> [options]\n"
        "  --config <file>         Regeldatei (if/then/accept/reject)\n"
        "  --srchost <host>        APRS-IS-Quelle (Client-Login)\n"
        "  --srcport <port>        Port der Quelle (default 14580)\n"
        "  --srclogin <call>       Login fuer die Quelle\n"
        "  --srcpasscode <code>    Passcode fuer die Quelle\n"
        "  --dsthost <host>        APRS-IS-Ziel (Client-Login)\n"
        "  --dstport <port>        Port des Ziels (default 14580)\n"
        "  --dstlogin <call>       Login fuer das Ziel\n"
        "  --dstpasscode <code>    Passcode fuer das Ziel\n"
        "  --vers <text>           Software-Kennung im Login (default APRSBRIDGE 1.0)\n"
        "  --filter <text>         optionaler APRS-IS-Filter fuer die Quelle\n"
        "  --test                  Regel-Testmodus: Zeilen von stdin, Ausgabe an stdout\n"
        "  --verbose               Logausgaben\n", prog);
}

static int set_opt(char *dst, size_t cap, const char *val, const char *name)
{
    if (copy_arg(dst, cap, val) < 0) {
        fprintf(stderr, "aprsbridge: %s zu lang\n", name);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    static bridge_t b;
    memset(&b, 0, sizeof(b));
    const char *config = NULL;
    int test_mode = 0;

    conn_init(&b.src);
    conn_init(&b.dst);
    b.src_port = 14580;
    b.dst_port = 14580;
    snprintf(b.vers, sizeof(b.vers), "%s", "APRSBRIDGE 1.0");

    for (int i = 1; i < argc; i++) {
        const char *opt = argv[i];
        if (!strcmp(opt, "--help") || !strcmp(opt, "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(opt, "--test")) { test_mode = 1; }
        else if (!strcmp(opt, "--verbose") || !strcmp(opt, "-v")) { b.verbose = 1; }
        else if (!strcmp(opt, "--config") && i + 1 < argc) { config = argv[++i]; }
        else if (!strcmp(opt, "--srchost") && i + 1 < argc) {
            if (set_opt(b.src_host, sizeof(b.src_host), argv[++i], "--srchost") < 0) return 2;
        }
        else if (!strcmp(opt, "--srcport") && i + 1 < argc) {
            if (parse_port(argv[++i], &b.src_port) < 0) {
                fprintf(stderr, "aprsbridge: ungueltiger --srcport Wert\n"); return 2;
            }
        }
        else if (!strcmp(opt, "--srclogin") && i + 1 < argc) {
            if (set_opt(b.src_login, sizeof(b.src_login), argv[++i], "--srclogin") < 0) return 2;
        }
        else if (!strcmp(opt, "--srcpasscode") && i + 1 < argc) {
            if (set_opt(b.src_passcode, sizeof(b.src_passcode), argv[++i], "--srcpasscode") < 0) return 2;
        }
        else if (!strcmp(opt, "--dsthost") && i + 1 < argc) {
            if (set_opt(b.dst_host, sizeof(b.dst_host), argv[++i], "--dsthost") < 0) return 2;
        }
        else if (!strcmp(opt, "--dstport") && i + 1 < argc) {
            if (parse_port(argv[++i], &b.dst_port) < 0) {
                fprintf(stderr, "aprsbridge: ungueltiger --dstport Wert\n"); return 2;
            }
        }
        else if (!strcmp(opt, "--dstlogin") && i + 1 < argc) {
            if (set_opt(b.dst_login, sizeof(b.dst_login), argv[++i], "--dstlogin") < 0) return 2;
        }
        else if (!strcmp(opt, "--dstpasscode") && i + 1 < argc) {
            if (set_opt(b.dst_passcode, sizeof(b.dst_passcode), argv[++i], "--dstpasscode") < 0) return 2;
        }
        else if (!strcmp(opt, "--vers") && i + 1 < argc) {
            if (set_opt(b.vers, sizeof(b.vers), argv[++i], "--vers") < 0) return 2;
        }
        else if (!strcmp(opt, "--filter") && i + 1 < argc) {
            if (set_opt(b.filter_text, sizeof(b.filter_text), argv[++i], "--filter") < 0) return 2;
        }
        else {
            fprintf(stderr, "aprsbridge: unbekannte Option %s\n", opt);
            usage(argv[0]);
            return 2;
        }
    }

    if (!config) {
        fprintf(stderr, "aprsbridge: --config fehlt\n");
        usage(argv[0]);
        return 2;
    }
    char err[512];
    if (parse_config(config, &b.filter, err, sizeof(err)) < 0) {
        fprintf(stderr, "aprsbridge: Konfigurationsfehler: %s\n", err);
        return 1;
    }
    if (b.verbose)
        fprintf(stderr, "aprsbridge: %d Regeln aus %s, Default %s\n",
                b.filter.nrules, config, b.filter.default_accept ? "accept" : "reject");

    if (test_mode) {
        run_test(&b.filter, b.verbose);
        return 0;
    }

    if (!b.src_host[0] || !b.dst_host[0]) {
        fprintf(stderr, "aprsbridge: --srchost und --dsthost sind erforderlich\n");
        usage(argv[0]);
        return 2;
    }

    return run_bridge(&b) < 0 ? 1 : 0;
}
