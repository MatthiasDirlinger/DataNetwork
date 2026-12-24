/*
 * webapi.c - shared read-only HTTP/JSON endpoint (see webapi.h)
 */
#include "webapi.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define WEBAPI_MAX_RESPONSE (1024 * 1024)

static webapi_handler api_handler;
static webapi_post_handler api_post;

/* case-insensitive substring search, avoids _GNU_SOURCE for strcasestr */
static const char *ci_find(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) ==
                            tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return p;
    }
    return NULL;
}
static const char *api_service = "router-tool";
static int api_fd = -1;

static const char *api_page;
static size_t api_page_len;

void webapi_set_page(const char *html, size_t len)
{
    api_page = html;
    api_page_len = len;
}

void webapi_init(webapi_buf *b)
{
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->overflow = 0;
}

void webapi_free(webapi_buf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

static void buf_need(webapi_buf *b, size_t extra)
{
    if (b->overflow)
        return;
    if (b->len + extra + 1 > WEBAPI_MAX_RESPONSE) {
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

void webapi_add(webapi_buf *b, const char *s)
{
    size_t n = strlen(s);
    buf_need(b, n);
    if (b->overflow)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

void webapi_addf(webapi_buf *b, const char *fmt, ...)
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
    buf_need(b, (size_t)n);
    if (b->overflow)
        return;
    memcpy(b->p + b->len, tmp, (size_t)n);
    b->len += (size_t)n;
    b->p[b->len] = 0;
}

void webapi_str(webapi_buf *b, const char *s)
{
    webapi_add(b, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
            case '"':  webapi_add(b, "\\\""); break;
            case '\\': webapi_add(b, "\\\\"); break;
            case '\n': webapi_add(b, "\\n"); break;
            case '\r': webapi_add(b, "\\r"); break;
            case '\t': webapi_add(b, "\\t"); break;
            default:
                if (*p < 0x20) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", *p);
                    webapi_add(b, esc);
                } else {
                    char one[2] = { (char)*p, 0 };
                    webapi_add(b, one);
                }
            }
        }
    }
    webapi_add(b, "\"");
}

static void send_all_fd(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(fd, buf, len, 0);
        if (n <= 0)
            return;
        buf += n;
        len -= (size_t)n;
    }
}

static void respond(int fd, int code, const char *ctype, const char *body, size_t len)
{
    char head[512];
    const char *reason = code == 200 ? "OK" : (code == 404 ? "Not Found" : "Error");
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Content-Type\r\n"
                     "Connection: close\r\n\r\n",
                     code, reason, ctype, len);
    if (n > 0)
        send_all_fd(fd, head, (size_t)n);
    if (len)
        send_all_fd(fd, body, len);
}

static void handle_client(int fd)
{
    char req[4096];
    size_t used = 0;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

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
    if (!strcmp(method, "OPTIONS")) {
        respond(fd, 204, "text/plain; charset=utf-8", "", 0);
        return;
    }
    if (!strcmp(method, "POST")) {
        char *hdr_end = strstr(req, "\r\n\r\n");
        size_t body_off = 0;
        if (hdr_end)
            body_off = (size_t)(hdr_end - req) + 4;
        size_t content_len = 0;
        const char *cl = ci_find(req, "content-length:");
        if (cl)
            content_len = strtoul(cl + 15, NULL, 10);
        size_t have = used > body_off ? used - body_off : 0;
        while (have < content_len && used < sizeof(req) - 1) {
            ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
            if (n <= 0)
                break;
            used += (size_t)n;
            req[used] = 0;
            have = used > body_off ? used - body_off : 0;
        }
        const char *body = req + body_off;
        size_t body_len = have < content_len ? have : content_len;
        webapi_buf bb;
        webapi_init(&bb);
        if (!api_post || api_post(&bb, path, body, body_len) != 0 || !bb.p) {
            webapi_free(&bb);
            respond(fd, 404, "application/json; charset=utf-8",
                    "{\"error\":\"not found\"}", 22);
            return;
        }
        respond(fd, 200, "application/json; charset=utf-8", bb.p, bb.len);
        webapi_free(&bb);
        return;
    }
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
        respond(fd, 405, "text/plain; charset=utf-8", "method not allowed\n", 19);
        return;
    }
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        if (!api_page) {
            /* Keine eigene Seite: dieselbe Uebersicht wie /api, nur JSON. */
            webapi_buf b;
            webapi_init(&b);
            webapi_add(&b, "{\"service\":");
            webapi_str(&b, api_service);
            webapi_add(&b, ",\"endpoints\":[\"/api/status\"]}");
            respond(fd, 200, "application/json; charset=utf-8", b.p, b.len);
            webapi_free(&b);
            return;
        }
        respond(fd, 200, "text/html; charset=utf-8", api_page, api_page_len);
        return;
    }

    webapi_buf b;
    webapi_init(&b);
    if (!strcmp(path, "/api") || !strcmp(path, "/api/")) {
        webapi_add(&b, "{\"service\":");
        webapi_str(&b, api_service);
        webapi_add(&b, ",\"endpoints\":[\"/api/status\"]}");
    } else if (!api_handler || api_handler(&b, path) != 0 || !b.p) {
        webapi_free(&b);
        respond(fd, 404, "application/json; charset=utf-8",
                "{\"error\":\"not found\"}", 22);
        return;
    }
    if (b.overflow) {
        webapi_free(&b);
        respond(fd, 500, "application/json; charset=utf-8",
                "{\"error\":\"response too large\"}", 30);
        return;
    }
    respond(fd, 200, "application/json; charset=utf-8", b.p, b.len);
    webapi_free(&b);
}

static void *api_thread(void *arg)
{
    (void)arg;
    for (;;) {
        int fd = api_fd;
        if (fd < 0) {
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        struct sockaddr_in sa;
        socklen_t sl = sizeof(sa);
        int c = accept(fd, (struct sockaddr *)&sa, &sl);
        if (c < 0) {
            if (errno == EINTR)
                continue;
            struct timespec ts = { 0, 50 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        handle_client(c);
        close(c);
    }
    return NULL;
}

int webapi_start_post(const char *service, uint16_t port,
                      webapi_handler handler, webapi_post_handler post)
{
    api_post = post;
    return webapi_start(service, port, handler);
}

int webapi_start(const char *service, uint16_t port, webapi_handler handler)
{
    api_service = service;
    api_handler = handler;
    if (!port)
        return 0;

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
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    api_fd = fd;
    pthread_t t;
    if (pthread_create(&t, NULL, api_thread, NULL) == 0) {
        pthread_detach(t);
        return 0;
    }
    close(fd);
    api_fd = -1;
    return -1;
}
