/*
 * cache.c - loop detection cache
 *
 * Every packet id seen within CACHE_TTL seconds is remembered.  A packet that
 * arrives twice is a loop (or a duplicate) and is dropped.
 */
#include "datarouter.h"

int cache_seen(uint64_t id, uint32_t origin, int ttl)
{
    if (ttl <= 0)
        ttl = 60;
    time_t now = time(NULL);
    int duplicate = 0;

    pthread_mutex_lock(&g.cache_lock);

    size_t start = (size_t)(id % DR_CACHE_SIZE);
    for (size_t i = 0; i < DR_CACHE_SIZE; i++) {
        size_t idx = (start + i) % DR_CACHE_SIZE;
        if (g.cache[idx].id == 0 || g.cache[idx].exp <= now) {
            if (g.cache[idx].id == 0)
                g.cache_used++;
            g.cache[idx].id = id;
            g.cache[idx].origin = origin;
            g.cache[idx].exp = now + ttl;
            goto out;
        }
        /* Same packet id from the same origin only.  Every injector numbers
         * its own packets from 1, so an id alone collides across clients. */
        if (g.cache[idx].id == id && g.cache[idx].origin == origin) {
            duplicate = 1;
            goto out;
        }
    }

    /* table completely full: replace the start slot */
    g.cache[start].id = id;
    g.cache[start].origin = origin;
    g.cache[start].exp = now + ttl;

out:
    pthread_mutex_unlock(&g.cache_lock);
    return duplicate;
}

void cache_clear(void)
{
    pthread_mutex_lock(&g.cache_lock);
    memset(g.cache, 0, sizeof(g.cache));
    g.cache_used = 0;
    pthread_mutex_unlock(&g.cache_lock);
}

int cache_count(void)
{
    time_t now = time(NULL);
    int n = 0;
    pthread_mutex_lock(&g.cache_lock);
    for (int i = 0; i < DR_CACHE_SIZE; i++)
        if (g.cache[i].id && g.cache[i].exp > now)
            n++;
    pthread_mutex_unlock(&g.cache_lock);
    return n;
}
