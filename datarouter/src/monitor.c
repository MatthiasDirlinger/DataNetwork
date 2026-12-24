/*
 * monitor.c - live packet monitoring with filters for CLI sessions
 */
#include "datarouter.h"

#include <errno.h>
#include <sys/socket.h>

static int filter_match(const struct dr_monitor_filter *f,
                        const struct dr_packet *pkt, const char *peer)
{
    if (f->have_type && pkt->type != f->type)
        return 0;
    if (f->have_src && pkt->src_id != f->src)
        return 0;
    if (f->have_dst && pkt->dst_id != f->dst)
        return 0;
    if (f->peer[0] && (!peer || strcmp(f->peer, peer)))
        return 0;
    if (f->text[0]) {
        if (!pkt->payload || pkt->payload_len < strlen(f->text))
            return 0;
        if (!memmem(pkt->payload, pkt->payload_len,
                    f->text, strlen(f->text)))
            return 0;
    }
    return 1;
}

int monitor_update(int fd, const struct dr_monitor_filter *f)
{
    int rc = -1;
    pthread_mutex_lock(&g.monitor_lock);
    int slot = -1;
    for (int i = 0; i < DR_MAX_MONITORS; i++) {
        if (g.monitors[i].used && g.monitors[i].fd == fd) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < DR_MAX_MONITORS; i++) {
            if (!g.monitors[i].used) {
                slot = i;
                break;
            }
        }
    }
    if (slot >= 0) {
        g.monitors[slot].used = 1;
        g.monitors[slot].fd = fd;
        g.monitors[slot].f = *f;
        rc = 0;
    }
    pthread_mutex_unlock(&g.monitor_lock);
    return rc;
}

void monitor_remove(int fd)
{
    pthread_mutex_lock(&g.monitor_lock);
    for (int i = 0; i < DR_MAX_MONITORS; i++)
        if (g.monitors[i].used && g.monitors[i].fd == fd)
            g.monitors[i].used = 0;
    pthread_mutex_unlock(&g.monitor_lock);
}

void monitor_packet(const struct dr_packet *pkt, const char *dir,
                    const char *peer)
{
    char line[640];
    char hex[3 * 16 + 1];
    char asc[17];
    size_t n = pkt->payload_len < 16 ? pkt->payload_len : 16;

    hex[0] = 0;
    for (size_t i = 0; i < n; i++)
        sprintf(hex + i * 3, "%02x ", pkt->payload[i]);
    for (size_t i = 0; i < n; i++) {
        uint8_t b = pkt->payload[i];
        asc[i] = (b >= 32 && b < 127) ? (char)b : '.';
    }
    asc[n] = 0;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    char clock[32];
    snprintf(clock, sizeof(clock), "%02d:%02d:%02d.%03ld",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000);

    pthread_mutex_lock(&g.monitor_lock);
    for (int i = 0; i < DR_MAX_MONITORS; i++) {
        if (!g.monitors[i].used)
            continue;
        if (!filter_match(&g.monitors[i].f, pkt, peer))
            continue;

        int len = snprintf(line, sizeof(line),
                 "\r\n[MON] %s %-3s peer=%-10s type=%-3u src=0x%016llx "
                 "dst=0x%016llx hops=%-2u len=%-4u %s|%s|\r\n",
                 clock, dir, peer ? peer : "-", pkt->type,
                 (unsigned long long)pkt->src_id,
                 (unsigned long long)pkt->dst_id,
                 pkt->hops, pkt->payload_len, hex, asc);
        if (len > 0) {
            ssize_t sent = send(g.monitors[i].fd, line, (size_t)len,
                                MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                g.monitors[i].used = 0;
        }
    }
    pthread_mutex_unlock(&g.monitor_lock);
}
