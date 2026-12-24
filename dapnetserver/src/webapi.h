/*
 * webapi.h - minimal read-only HTTP/JSON endpoint for the datarouter tools
 *
 * A program supplies a handler that fills a JSON document per path:
 *
 *   static int api_handler(webapi_buf *b, const char *path)
 *   {
 *       if (!strcmp(path, "/api/status")) { webapi_add(b, "{\"uptime\":1}"); return 0; }
 *       return -1;
 *   }
 *
 *   webapi_start("udphub", 8008, api_handler);
 *
 * Ports follow the fixed scheme 8000 + DRTR protocol type, so every server
 * of the family answers on its own port without configuration:
 *   router 8001, udphub 8008, dapnetserver 8009, aprsserver 8010,
 *   mmdvmserver 8032
 */
#ifndef WEBAPI_H
#define WEBAPI_H

#include <stddef.h>
#include <stdint.h>

struct webapi_buf {
    char  *p;
    size_t len;
    size_t cap;
    int    overflow;
};
typedef struct webapi_buf webapi_buf;

/* 0 = handled, -1 = unknown path */
typedef int (*webapi_handler)(webapi_buf *b, const char *path);
/* Optional write path: return 0 when handled, -1 for unknown POST path. */
typedef int (*webapi_post_handler)(webapi_buf *b, const char *path,
                                   const char *body, size_t body_len);

void webapi_init(webapi_buf *b);
void webapi_free(webapi_buf *b);
void webapi_add(webapi_buf *b, const char *s);
void webapi_addf(webapi_buf *b, const char *fmt, ...);
void webapi_str(webapi_buf *b, const char *s);   /* quoted + escaped */

int webapi_start(const char *service, uint16_t port, webapi_handler handler);
int webapi_start_post(const char *service, uint16_t port,
                      webapi_handler handler, webapi_post_handler post);

#endif
