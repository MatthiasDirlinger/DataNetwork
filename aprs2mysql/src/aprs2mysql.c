/*
 * aprs2mysql - liest ein APRS-IS-Fenster und schreibt Positionen direkt
 * in eine MariaDB/MySQL-Datenbank (eigenes kleines MySQL-Protokoll,
 * keine externen Bibliotheken).
 *
 * Beispiel:
 *   aprs2mysql --aprs-host 127.0.0.1 --aprs-port 14580 \
 *              --login APRSAT-1 --passcode 8629 \
 *              --db-host 127.0.0.1 --db-user aprs --db-pass aprsgate \
 *              --db-name aprs_new --dataset station --verbose
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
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

/* ------------------------------------------------------------------ SHA1 */

typedef struct {
    uint32_t h[5];
    uint64_t bits;
    unsigned char buf[64];
    size_t len;
} sha1_ctx;

static uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1_block(sha1_ctx *c, const unsigned char *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = c->h[0], b = c->h[1], d = c->h[2], e = c->h[3], f = c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t k, t;
        if (i < 20)      { t = (b & d) | ((~b) & e);      k = 0x5A827999u; }
        else if (i < 40) { t = b ^ d ^ e;                 k = 0x6ED9EBA1u; }
        else if (i < 60) { t = (b & d) | (b & e) | (d & e); k = 0x8F1BBCDCu; }
        else             { t = b ^ d ^ e;                 k = 0xCA62C1D6u; }
        uint32_t temp = rol32(a, 5) + t + f + k + w[i];
        f = e; e = d; d = rol32(b, 30); b = a; a = temp;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += d; c->h[3] += e; c->h[4] += f;
}

static void sha1_init(sha1_ctx *c)
{
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->bits = 0; c->len = 0;
}

static void sha1_update(sha1_ctx *c, const void *data, size_t n)
{
    const unsigned char *p = data;
    c->bits += (uint64_t)n * 8;
    while (n > 0) {
        size_t take = 64 - c->len;
        if (take > n) take = n;
        memcpy(c->buf + c->len, p, take);
        c->len += take; p += take; n -= take;
        if (c->len == 64) { sha1_block(c, c->buf); c->len = 0; }
    }
}

static void sha1_final(sha1_ctx *c, unsigned char out[20])
{
    unsigned char pad[64];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    size_t padlen = (c->len < 56) ? (56 - c->len) : (120 - c->len);
    uint64_t bits = c->bits;
    sha1_update(c, pad, padlen);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (unsigned char)(bits >> (56 - i * 8));
    sha1_update(c, lenbuf, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)c->h[i];
    }
}

static void sha1_buf(const void *data, size_t n, unsigned char out[20])
{
    sha1_ctx c; sha1_init(&c); sha1_update(&c, data, n); sha1_final(&c, out);
}

/* ---------------------------------------------------------------- MySQL */

struct dbcfg {
    const char *host;
    int port;
    const char *user;
    const char *pass;
    const char *name;
    const char *pos_table;
    const char *hist_table;
};

struct dbconn {
    int fd;
    struct dbcfg cfg;
    int verbose;
};

static uint32_t rd_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

static int tcp_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL;
    char portstr[16];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int read_full(int fd, void *buf, size_t n)
{
    unsigned char *p = buf;
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

static int mysql_recv_packet(int fd, unsigned char **out, size_t *outlen, unsigned char *seq)
{
    unsigned char h[4];
    if (read_full(fd, h, 4) < 0) return -1;
    uint32_t len = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16);
    *seq = h[3];
    unsigned char *p = malloc(len + 1);
    if (!p) return -1;
    if (len && read_full(fd, p, len) < 0) { free(p); return -1; }
    p[len] = 0;
    *out = p; *outlen = len;
    return 0;
}

static int mysql_send_packet(int fd, const unsigned char *payload, size_t len, unsigned char seq)
{
    unsigned char h[4];
    h[0] = (unsigned char)len; h[1] = (unsigned char)(len >> 8);
    h[2] = (unsigned char)(len >> 16); h[3] = seq;
    if (write_full(fd, h, 4) < 0) return -1;
    if (len && write_full(fd, payload, len) < 0) return -1;
    return 0;
}

static void mysql_error_packet(const unsigned char *p, size_t len)
{
    /* Fehler nur einmal pro Minute ausgeben - bei Dauerfehlern (z.B. ein
     * kaputter Datensatz) soll der Dienst ruhig weiterlaufen. */
    static time_t last_print;
    static unsigned long suppressed;
    time_t now = time(NULL);
    if (last_print && now - last_print < 60) { suppressed++; return; }
    if (suppressed)
        fprintf(stderr, "aprs2mysql: %lu weitere DB-Fehler ignoriert\n", suppressed);
    suppressed = 0;
    last_print = now;
    if (len >= 3) {
        unsigned int code = (unsigned int)p[1] | ((unsigned int)p[2] << 8);
        fprintf(stderr, "mysql: Fehler %u: %.*s\n", code,
                (int)(len > 3 ? len - 3 : 0), (const char *)(p + 3));
    } else {
        fprintf(stderr, "mysql: Fehlerpaket\n");
    }
}

static void native_password(const char *pass, const unsigned char scramble[20],
                            unsigned char out[20])
{
    if (!pass || !*pass) { memset(out, 0, 20); return; }
    unsigned char s1[20], s2[20], s3[20];
    sha1_buf(pass, strlen(pass), s1);
    sha1_buf(s1, 20, s2);
    sha1_ctx c; sha1_init(&c);
    sha1_update(&c, scramble, 20);
    sha1_update(&c, s2, 20);
    sha1_final(&c, s3);
    for (int i = 0; i < 20; i++) out[i] = s1[i] ^ s3[i];
}

static int db_connect(struct dbconn *db)
{
    if (db->fd >= 0) return 0;
    int fd = tcp_connect(db->cfg.host, db->cfg.port);
    if (fd < 0) {
        if (db->verbose) fprintf(stderr, "aprs2mysql: DB %s:%d nicht erreichbar\n",
                                 db->cfg.host, db->cfg.port);
        return -1;
    }
    unsigned char *p = NULL; size_t len = 0; unsigned char seq = 0;
    if (mysql_recv_packet(fd, &p, &len, &seq) < 0) { close(fd); return -1; }
    if (len < 1 || p[0] != 10) {
        fprintf(stderr, "aprs2mysql: unerwartetes DB-Handshake\n");
        free(p); close(fd); return -1;
    }
    size_t off = 1;
    if (off >= len) { free(p); close(fd); return -1; }
    off += strlen((char *)p + off) + 1;          /* Serverversion */
    if (off + 4 + 8 + 1 > len) { free(p); close(fd); return -1; }
    off += 4;                                    /* Connection-ID */
    unsigned char scramble[20];
    memset(scramble, 0, sizeof(scramble));
    memcpy(scramble, p + off, 8);
    off += 8;
    off += 1;                                    /* Filler */
    uint32_t caps = 0;
    if (off + 2 <= len) { caps = (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8); off += 2; }
    char plugin[64] = "mysql_native_password";
    if (off + 1 + 2 + 2 + 1 + 10 <= len) {
        off += 1;                                /* Charset */
        off += 2;                                /* Status */
        uint32_t up = (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8); off += 2;
        caps |= (up << 16);
        int auth_len = p[off]; off += 1;
        off += 10;                               /* Reserved */
        int part2 = (auth_len > 8 ? auth_len - 8 : 13);
        if (part2 < 13) part2 = 13;
        if (off + (size_t)part2 <= len) {
            size_t copy = (size_t)part2 < 12 ? (size_t)part2 : 12;
            memcpy(scramble + 8, p + off, copy);
            off += (size_t)part2;
        }
        if (off < len) {
            size_t pl = strlen((char *)p + off);
            if (pl < sizeof(plugin)) memcpy(plugin, p + off, pl + 1);
        }
    }
    free(p);

    const uint32_t client_caps = 0x0008A20Fu;   /* long pw, 4.1, transactions, secure, plugin auth */
    unsigned char resp[512];
    memset(resp, 0, sizeof(resp));
    wr_le32(resp, client_caps);
    wr_le32(resp + 4, 0x01000000u);
    resp[8] = 45;                                /* utf8mb4_general_ci */
    size_t o = 32;
    size_t ul = strlen(db->cfg.user);
    if (ul > 128) ul = 128;
    memcpy(resp + o, db->cfg.user, ul); o += ul;
    resp[o++] = 0;
    unsigned char auth[20];
    native_password(db->cfg.pass, scramble, auth);
    resp[o++] = 20;
    memcpy(resp + o, auth, 20); o += 20;
    size_t dl = strlen(db->cfg.name);
    if (dl > 128) dl = 128;
    memcpy(resp + o, db->cfg.name, dl); o += dl;
    resp[o++] = 0;
    size_t pn = strlen(plugin);
    memcpy(resp + o, plugin, pn); o += pn;
    resp[o++] = 0;
    if (mysql_send_packet(fd, resp, o, (unsigned char)(seq + 1)) < 0) {
        close(fd); return -1;
    }

    for (int tries = 0; tries < 3; tries++) {
        p = NULL; len = 0;
        if (mysql_recv_packet(fd, &p, &len, &seq) < 0) { close(fd); return -1; }
        if (len == 0) { free(p); continue; }
        if (p[0] == 0x00) { free(p); db->fd = fd; return 0; }
        if (p[0] == 0xFF) { mysql_error_packet(p, len); free(p); close(fd); return -1; }
        if (p[0] == 0xFE) {                     /* AuthSwitchRequest */
            /* Plugin-Name NUL-terminiert, danach Scramble */
            char newplugin[64] = "";
            size_t q = 1;
            if (q < len) {
                size_t n = strlen((char *)p + q);
                if (n < sizeof(newplugin)) memcpy(newplugin, p + q, n + 1);
                q += n + 1;
            }
            unsigned char newscramble[20];
            memset(newscramble, 0, sizeof(newscramble));
            size_t sl = len > q ? len - q : 0;
            if (sl > 20) sl = 20;
            if (sl > 0) memcpy(newscramble, p + q, sl);
            free(p);
            if (!strcmp(newplugin, "mysql_native_password")) {
                unsigned char nauth[20];
                native_password(db->cfg.pass, newscramble, nauth);
                if (mysql_send_packet(fd, nauth, 20, (unsigned char)(seq + 1)) < 0) {
                    close(fd); return -1;
                }
                continue;
            }
            fprintf(stderr, "aprs2mysql: DB-Auth-Plugin %s nicht unterstuetzt\n", newplugin);
            close(fd); return -1;
        }
        if (p[0] == 0x01) {                     /* AuthMoreData (z.B. caching_sha2) */
            fprintf(stderr, "aprs2mysql: DB-Auth verlangt weiteres Verfahren\n");
            free(p); close(fd); return -1;
        }
        fprintf(stderr, "aprs2mysql: unerwartete DB-Antwort 0x%02x\n", p[0]);
        free(p); close(fd); return -1;
    }
    close(fd);
    return -1;
}

static void db_close(struct dbconn *db)
{
    if (db->fd >= 0) close(db->fd);
    db->fd = -1;
}

static int db_query(struct dbconn *db, const char *sql)
{
    if (db_connect(db) < 0) return -1;
    size_t n = strlen(sql);
    unsigned char *pkt = malloc(n + 1);
    if (!pkt) return -1;
    pkt[0] = 0x03;                               /* COM_QUERY */
    memcpy(pkt + 1, sql, n);
    if (mysql_send_packet(db->fd, pkt, n + 1, 0) < 0) {
        free(pkt); db_close(db); return -1;
    }
    free(pkt);
    unsigned char *p = NULL; size_t len = 0; unsigned char seq = 0;
    if (mysql_recv_packet(db->fd, &p, &len, &seq) < 0) {
        db_close(db); return -1;
    }
    if (len > 0 && p[0] == 0xFF) {
        mysql_error_packet(p, len);
        free(p);
        return -2;      /* SQL-Fehler: Verbindung bleibt benutzbar */
    }
    free(p);
    return 0;
}

/* --------------------------------------------------------------- APRS */

static void sql_escape(char *out, size_t outcap, const char *in, size_t inlen)
{
    size_t o = 0;
    for (size_t i = 0; i < inlen && o + 2 < outcap; ) {
        unsigned char c = (unsigned char)in[i];
        /* Ungueltige UTF-8-Sequenzen durch '?' ersetzen: MySQL (utf8mb4)
         * lehnt sonst den ganzen INSERT mit Fehler 1366 ab. */
        if (c >= 0x80) {
            size_t need = 0;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            int valid = need > 0 && i + need <= inlen;
            if (valid)
                for (size_t k = 1; k < need; k++)
                    if (((unsigned char)in[i + k] & 0xC0) != 0x80) { valid = 0; break; }
            if (valid && o + need + 1 < outcap) {
                memcpy(out + o, in + i, need);
                o += need;
                i += need;
            } else {
                out[o++] = '?';
                i++;
            }
            continue;
        }
        i++;
        switch (c) {
        case 0:  if (o + 3 >= outcap) break; out[o++] = '\\'; out[o++] = '0'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\'': out[o++] = '\\'; out[o++] = '\''; break;
        case '"':  out[o++] = '\\'; out[o++] = '"'; break;
        case 0x1A: out[o++] = '\\'; out[o++] = 'Z'; break;
        default: out[o++] = (char)c; break;
        }
    }
    out[o] = 0;
}

static int dms_to_decimal(const char *s, int is_lat, double *out)
{
    size_t n = strlen(s);
    if (is_lat) {
        if (n != 8 || s[7] != 'N' && s[7] != 'S' || s[4] != '.') return -1;
        for (int i = 0; i < 7; i++)
            if (i != 4 && !isdigit((unsigned char)s[i])) return -1;
        int deg = (s[0] - '0') * 10 + (s[1] - '0');
        int min = (s[2] - '0') * 10 + (s[3] - '0');
        int frac = (s[5] - '0') * 10 + (s[6] - '0');
        *out = deg + (min + frac / 100.0) / 60.0;
        if (s[7] == 'S') *out = -*out;
        return 0;
    }
    if (n != 9 || s[8] != 'E' && s[8] != 'W' || s[5] != '.') return -1;
    for (int i = 0; i < 8; i++)
        if (i != 5 && !isdigit((unsigned char)s[i])) return -1;
    int deg = (s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0');
    int min = (s[3] - '0') * 10 + (s[4] - '0');
    int frac = (s[6] - '0') * 10 + (s[7] - '0');
    *out = deg + (min + frac / 100.0) / 60.0;
    if (s[8] == 'W') *out = -*out;
    return 0;
}

static int parse_int_field(const char *s, int *out)
{
    if (!s || !*s) return -1;
    for (const char *p = s; *p; p++)
        if (!isdigit((unsigned char)*p)) return -1;
    int v = atoi(s);
    if (v > 32767) v = 32767;
    *out = v;
    return 0;
}

/* Anweisung ausfuehren: SQL-Fehler (z.B. ungueltige Daten) werden ignoriert,
 * der Datensatz wird uebersprungen; nur bei Verbindungsfehlern wird die
 * DB-Verbindung neu aufgebaut und die Anweisung einmal wiederholt. */
static int db_exec(struct dbconn *db, const char *sql)
{
    int r = db_query(db, sql);
    if (r == 0) return 0;
    if (r == -2) return -1;
    db_close(db);
    if (db_connect(db) < 0) return -1;
    r = db_query(db, sql);
    if (r == 0) return 0;
    if (r != -2) db_close(db);
    return -1;
}

static int store_position(struct dbconn *db, const char *name, double lat, double lon,
                          char sg, char sym, int course, int speed,
                          const char *comment, const char *raw)
{
    char ename[64], esg[8], esym[8], ecomment[1024], eraw[1024];
    size_t nl = strlen(name); if (nl > 16) nl = 16;
    char name16[17]; memcpy(name16, name, nl); name16[nl] = 0;
    sql_escape(ename, sizeof(ename), name16, nl);
    char sgstr[2] = { sg, 0 }, symstr[2] = { sym, 0 };
    sql_escape(esg, sizeof(esg), sgstr, sg ? 1 : 0);
    sql_escape(esym, sizeof(esym), symstr, sym ? 1 : 0);
    size_t cl = comment ? strlen(comment) : 0; if (cl > 255) cl = 255;
    sql_escape(ecomment, sizeof(ecomment), comment ? comment : "", cl);
    size_t rl = raw ? strlen(raw) : 0; if (rl > 255) rl = 255;
    sql_escape(eraw, sizeof(eraw), raw ? raw : "", rl);
    time_t ts = time(NULL);
    char q[4096];
    char course_s[16], speed_s[16];
    if (course >= 0) snprintf(course_s, sizeof(course_s), "%d", course);
    else strcpy(course_s, "NULL");
    if (speed >= 0) snprintf(speed_s, sizeof(speed_s), "%d", speed);
    else strcpy(speed_s, "NULL");
    snprintf(q, sizeof(q),
        "INSERT INTO %s (name,last_seen,lat,lon,symbolgroup,symbol,course,speed,comment) "
        "VALUES ('%s',%ld,%.6f,%.6f,%s%s%s,%s%s%s,%s,%s,'%s') "
        "ON DUPLICATE KEY UPDATE last_seen=VALUES(last_seen),lat=VALUES(lat),lon=VALUES(lon),"
        "symbolgroup=VALUES(symbolgroup),symbol=VALUES(symbol),course=VALUES(course),"
        "speed=VALUES(speed),comment=VALUES(comment)",
        db->cfg.pos_table, ename, (long)ts, lat, lon,
        sg ? "'" : "", sg ? esg : "NULL", sg ? "'" : "",
        sym ? "'" : "", sym ? esym : "NULL", sym ? "'" : "",
        course_s, speed_s, ecomment);
    (void)db_exec(db, q);
    snprintf(q, sizeof(q),
        "INSERT IGNORE INTO %s (name,ts,lat,lon,symbolgroup,symbol,course,speed,comment,raw_line) "
        "VALUES ('%s',%ld,%.6f,%.6f,%s%s%s,%s%s%s,%s,%s,'%s','%s')",
        db->cfg.hist_table, ename, (long)ts, lat, lon,
        sg ? "'" : "", sg ? esg : "NULL", sg ? "'" : "",
        sym ? "'" : "", sym ? esym : "NULL", sym ? "'" : "",
        course_s, speed_s, ecomment, eraw);
    (void)db_exec(db, q);
    return 0;
}

static int process_line(struct dbconn *db, const char *line, int sonde_mode, int verbose)
{
    char buf[1024];
    size_t len = strlen(line);
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, line, len); buf[len] = 0;
    while (len && (buf[len - 1] == '\r' || buf[len - 1] == '\n')) buf[--len] = 0;
    if (len == 0 || buf[0] == '#') return 0;

    char *gt = strchr(buf, '>');
    if (!gt) return 0;
    *gt = 0;
    char name0[64];
    snprintf(name0, sizeof(name0), "%s", buf);
    char *rest = gt + 1;
    char *colon = strchr(rest, ':');
    if (!colon) return 0;
    *colon = 0;
    char header[256];
    snprintf(header, sizeof(header), "%s", rest);
    char *comma = strchr(header, ',');
    char dest[32] = "";
    if (comma) {
        *comma = 0;
        snprintf(dest, sizeof(dest), "%s", header);
    } else {
        snprintf(dest, sizeof(dest), "%s", header);
    }
    const char *path = comma ? comma + 1 : "";
    (void)path;
    const char *info = colon + 1;
    size_t ilen = strlen(info);
    char infobuf[512];
    if (ilen >= sizeof(infobuf)) ilen = sizeof(infobuf) - 1;
    memcpy(infobuf, info, ilen); infobuf[ilen] = 0;
    info = infobuf;
    ilen = strlen(info);

    char name[64];
    snprintf(name, sizeof(name), "%s", name0);
    char objbuf[512];
    if (ilen > 11 && info[0] == ';' && (info[10] == '*' || info[10] == '_')) {
        char obj[16];
        size_t on = 9;
        if (on >= sizeof(obj)) on = sizeof(obj) - 1;
        memcpy(obj, info + 1, on); obj[on] = 0;
        snprintf(name, sizeof(name), "%s", obj);
        snprintf(objbuf, sizeof(objbuf), "/%s", info + 11);
        info = objbuf;
        ilen = strlen(info);
    }

    char lat[16] = "", lon[16] = "";
    char sg = 0, sym = 0;
    char course_s[8] = "", speed_s[8] = "", comment[300] = "";

    if (ilen > 19 && (info[0] == '!' || info[0] == '=') &&
        (info[8] == 'N' || info[8] == 'S') && (info[18] == 'W' || info[18] == 'E')) {
        snprintf(lat, sizeof(lat), "%.8s", info + 1);
        sg = info[9];
        snprintf(lon, sizeof(lon), "%.9s", info + 10);
        sym = info[19];
        const char *tail = info + 20;
        if (info[23] == '/') {
            snprintf(course_s, sizeof(course_s), "%.3s", info + 20);
            snprintf(speed_s, sizeof(speed_s), "%.3s", info + 24);
            snprintf(comment, sizeof(comment), "%s", info + 27);
        } else if (!strncmp(tail, "PHG", 3) || !strncmp(tail, "RNG", 3) || !strncmp(tail, "DFS", 3)) {
            snprintf(comment, sizeof(comment), "%s", info + 28);
        } else {
            snprintf(comment, sizeof(comment), "%s", tail);
        }
    } else if (ilen > 26 && (info[0] == '/' || info[0] == '@') &&
               (info[15] == 'N' || info[15] == 'S') && (info[25] == 'W' || info[25] == 'E')) {
        snprintf(lat, sizeof(lat), "%.8s", info + 8);
        sg = info[16];
        snprintf(lon, sizeof(lon), "%.9s", info + 17);
        sym = info[26];
        const char *tail = info + 27;
        if (info[30] == '/') {
            snprintf(course_s, sizeof(course_s), "%.3s", info + 27);
            snprintf(speed_s, sizeof(speed_s), "%.3s", info + 31);
            snprintf(comment, sizeof(comment), "%s", info + 34);
        } else if (!strncmp(info + 31, "PHG", 3) || !strncmp(info + 31, "RNG", 3) ||
                   !strncmp(info + 31, "DFS", 3)) {
            snprintf(comment, sizeof(comment), "%s", info + 35);
        } else {
            snprintf(comment, sizeof(comment), "%s", tail);
        }
    }
    if (!lat[0] || !lon[0] || name[0] == '#') return 0;
    if (sonde_mode) {
        int ok = (!strcmp(dest, "APLWS2") && sg == '/' && sym == 'O') ||
                 (!strcmp(dest, "APZM4A") && sg == '\\' && sym == 'o');
        if (!ok) return 0;
    }
    double dlat, dlon;
    if (dms_to_decimal(lat, 1, &dlat) < 0 || dms_to_decimal(lon, 0, &dlon) < 0)
        return 0;
    int course = -1, speed = -1;
    if (parse_int_field(course_s, &course) < 0) course = -1;
    if (parse_int_field(speed_s, &speed) < 0) speed = -1;
    if (store_position(db, name, dlat, dlon, sg, sym, course, speed, comment, line) < 0)
        return -1;
    if (verbose)
        fprintf(stderr, "aprs2mysql: %s %.6f/%.6f %c%c\n", name, dlat, dlon,
                sg ? sg : '-', sym ? sym : '-');
    return 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --aprs-host <host>      APRS-IS host (default 127.0.0.1)\n"
        "  --aprs-port <port>      APRS-IS port (default 14580)\n"
        "  --login <call>          APRS-IS login (default APRSAT-1)\n"
        "  --passcode <code>       APRS-IS passcode (default 8629)\n"
        "  --filter <text>         optional APRS-IS filter\n"
        "  --db-host <host>        MySQL host (default 127.0.0.1)\n"
        "  --db-port <port>        MySQL port (default 3306)\n"
        "  --db-user <user>        MySQL user (default aprs)\n"
        "  --db-pass <pass>        MySQL password (default aprsgate)\n"
        "  --db-name <name>        MySQL database (default aprs_new)\n"
        "  --dataset <station|sonde> dataset (default station)\n"
        "  --positions-table <t>   latest table (default stations/sondes)\n"
        "  --history-table <t>     history table (default station_history/sonde_history)\n"
        "  --limit <n>             exit after n stored positions (testing)\n"
        "  --verbose               log stored positions\n", prog);
}

int main(int argc, char **argv)
{
    const char *aprs_host = "127.0.0.1";
    int aprs_port = 27235;
    const char *login = "APRSAT-1";
    const char *passcode = "8629";
    const char *filter = NULL;
    const char *db_host = "127.0.0.1";
    int db_port = 3306;
    const char *db_user = "aprs";
    const char *db_pass = "aprsgate";
    const char *db_name = "aprs_new";
    const char *dataset = "station";
    const char *pos_table = NULL;
    const char *hist_table = NULL;
    int verbose = 0;
    long limit = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--aprs-host") && i + 1 < argc) aprs_host = argv[++i];
        else if (!strcmp(argv[i], "--aprs-port") && i + 1 < argc) aprs_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--login") && i + 1 < argc) login = argv[++i];
        else if (!strcmp(argv[i], "--passcode") && i + 1 < argc) passcode = argv[++i];
        else if (!strcmp(argv[i], "--filter") && i + 1 < argc) filter = argv[++i];
        else if (!strcmp(argv[i], "--db-host") && i + 1 < argc) db_host = argv[++i];
        else if (!strcmp(argv[i], "--db-port") && i + 1 < argc) db_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--db-user") && i + 1 < argc) db_user = argv[++i];
        else if (!strcmp(argv[i], "--db-pass") && i + 1 < argc) db_pass = argv[++i];
        else if (!strcmp(argv[i], "--db-name") && i + 1 < argc) db_name = argv[++i];
        else if (!strcmp(argv[i], "--dataset") && i + 1 < argc) dataset = argv[++i];
        else if (!strcmp(argv[i], "--positions-table") && i + 1 < argc) pos_table = argv[++i];
        else if (!strcmp(argv[i], "--history-table") && i + 1 < argc) hist_table = argv[++i];
        else if (!strcmp(argv[i], "--limit") && i + 1 < argc) limit = atol(argv[++i]);
        else { fprintf(stderr, "aprs2mysql: unbekannte Option %s\n", argv[i]); return 2; }
    }
    int sonde_mode = !strcmp(dataset, "sonde");
    if (!pos_table) pos_table = sonde_mode ? "sondes" : "stations";
    if (!hist_table) hist_table = sonde_mode ? "sonde_history" : "station_history";

    signal(SIGPIPE, SIG_IGN);
    struct dbconn db;
    memset(&db, 0, sizeof(db));
    db.fd = -1;
    db.cfg.host = db_host; db.cfg.port = db_port;
    db.cfg.user = db_user; db.cfg.pass = db_pass; db.cfg.name = db_name;
    db.cfg.pos_table = pos_table; db.cfg.hist_table = hist_table;
    db.verbose = verbose;
    if (db_connect(&db) < 0) {
        fprintf(stderr, "aprs2mysql: DB-Verbindung fehlgeschlagen\n");
        return 1;
    }
    if (verbose)
        fprintf(stderr, "aprs2mysql: DB %s@%s:%d/%s, Tabellen %s/%s\n",
                db_user, db_host, db_port, db_name, pos_table, hist_table);

    long stored = 0;
    for (;;) {
        int fd = tcp_connect(aprs_host, aprs_port);
        if (fd < 0) {
            if (verbose) fprintf(stderr, "aprs2mysql: APRS %s:%d nicht erreichbar\n",
                                 aprs_host, aprs_port);
            sleep(5);
            continue;
        }
        char login_line[512];
        snprintf(login_line, sizeof(login_line),
                 "user %s pass %s vers aprs2mysql 1.0\r\n", login, passcode);
        write_full(fd, login_line, strlen(login_line));
        if (filter && *filter) {
            char f[512];
            snprintf(f, sizeof(f), "filter %s\r\n", filter);
            write_full(fd, f, strlen(f));
        }
        if (verbose) fprintf(stderr, "aprs2mysql: APRS-IS verbunden %s:%d als %s\n",
                             aprs_host, aprs_port, login);
        char rbuf[4096];
        size_t rlen = 0;
        for (;;) {
            ssize_t n = recv(fd, rbuf + rlen, sizeof(rbuf) - 1 - rlen, 0);
            if (n <= 0) break;
            rlen += (size_t)n;
            rbuf[rlen] = 0;
            char *start = rbuf;
            for (;;) {
                char *nl = memchr(start, '\n', rlen - (size_t)(start - rbuf));
                if (!nl) break;
                *nl = 0;
                *nl++ = 0;
                size_t linelen = strlen(start);
                if (linelen && start[linelen - 1] == '\r') start[linelen - 1] = 0;
                int r = process_line(&db, start, sonde_mode, verbose);
                if (r > 0) stored++;
                if (r > 0 && limit > 0 && stored >= limit) {
                    close(fd); db_close(&db); return 0;
                }
                start = nl;
            }
            size_t used = (size_t)(start - rbuf);
            if (used > 0) {
                memmove(rbuf, start, rlen - used);
                rlen -= used;
            } else if (rlen == sizeof(rbuf) - 1) {
                rlen = 0;
            }
        }
        close(fd);
        if (verbose) fprintf(stderr, "aprs2mysql: APRS-Verbindung verloren, neuer Versuch\n");
        sleep(5);
    }
}
