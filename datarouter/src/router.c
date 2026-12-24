/*
 * router.c - forwarding, routing table and the type 4 routing protocol
 */
#include <math.h>

#include "datarouter.h"

#include <arpa/inet.h>

void router_init(void)
{
    memset(g.routes, 0, sizeof(g.routes));
}

static int route_find_locked(uint8_t type, int is_default, int dynamic)
{
    for (int i = 0; i < DR_MAX_ROUTES; i++) {
        struct dr_route *r = &g.routes[i];
        if (!r->used || r->dynamic != dynamic)
            continue;
        if (r->is_default != is_default)
            continue;
        if (!is_default && r->type != type)
            continue;
        if (dynamic && r->expires && r->expires <= time(NULL)) {
            r->used = 0;
            continue;
        }
        return i;
    }
    return -1;
}

int route_add_static(uint8_t type, int is_default, const char *peer)
{
    if (!peer || !*peer || strlen(peer) >= sizeof(g.routes[0].peer))
        return -1;
    int rc = 0;
    pthread_mutex_lock(&g.route_lock);
    int idx = route_find_locked(type, is_default, 0);
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_ROUTES; i++)
            if (!g.routes[i].used) { idx = i; break; }
    }
    if (idx < 0) {
        rc = -1;
    } else {
        struct dr_route *r = &g.routes[idx];
        memset(r, 0, sizeof(*r));
        r->used = 1;
        r->dynamic = 0;
        r->is_default = is_default;
        r->type = type;
        r->metric = 1;
        r->updated = time(NULL);
        snprintf(r->peer, sizeof(r->peer), "%s", peer);
    }
    pthread_mutex_unlock(&g.route_lock);
    return rc;
}

int route_del_static(uint8_t type, int is_default)
{
    int rc = -1;
    pthread_mutex_lock(&g.route_lock);
    int idx = route_find_locked(type, is_default, 0);
    if (idx >= 0) {
        g.routes[idx].used = 0;
        rc = 0;
    }
    pthread_mutex_unlock(&g.route_lock);
    return rc;
}

void route_set_dynamic(uint8_t type, const char *peer, uint8_t metric, int ttl)
{
    if (!peer || !*peer)
        return;
    if (ttl <= 0)
        ttl = 30;

    pthread_mutex_lock(&g.route_lock);

    int idx = -1;
    for (int i = 0; i < DR_MAX_ROUTES; i++) {
        struct dr_route *r = &g.routes[i];
        if (r->used && r->dynamic && !r->is_default &&
            r->type == type && !strcmp(r->peer, peer)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_ROUTES; i++)
            if (!g.routes[i].used) { idx = i; break; }
    }
    if (idx >= 0) {
        struct dr_route *r = &g.routes[idx];
        r->used = 1;
        r->dynamic = 1;
        r->is_default = 0;
        r->type = type;
        r->metric = metric;
        r->updated = time(NULL);
        r->expires = time(NULL) + ttl;
        snprintf(r->peer, sizeof(r->peer), "%s", peer);
    }
    pthread_mutex_unlock(&g.route_lock);
}

int route_lookup(uint8_t type, char *peer, size_t peer_len, uint8_t *metric)
{
    int found = 0;
    time_t now = time(NULL);

    pthread_mutex_lock(&g.route_lock);
    for (int k = 0; k < 4 && !found; k++) {
        int dynamic = (k >= 2);
        int is_default = (k & 1) ? 1 : 0;
        for (int i = 0; i < DR_MAX_ROUTES; i++) {
            struct dr_route *r = &g.routes[i];
            if (!r->used || r->dynamic != dynamic || r->is_default != is_default)
                continue;
            if (!is_default && r->type != type)
                continue;
            if (dynamic && r->expires && r->expires <= now) {
                r->used = 0;
                continue;
            }
            if (peer && peer_len)
                snprintf(peer, peer_len, "%s", r->peer);
            if (metric)
                *metric = r->metric;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g.route_lock);
    return found;
}

int route_lookup_all(uint8_t type, struct dr_route *out, int max)
{
    int count = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_ROUTES && count < max; i++) {
        struct dr_route *r = &g.routes[i];
        if (!r->used || r->is_default || r->type != type)
            continue;
        if (r->dynamic && r->expires && r->expires <= now) {
            r->used = 0;
            continue;
        }
        out[count++] = *r;
    }
    pthread_mutex_unlock(&g.route_lock);
    return count;
}

void dst_route_set_local(uint64_t dst_id, uint8_t type, const char *via, int ttl)
{
    if (ttl <= 0)
        ttl = 60;
    pthread_mutex_lock(&g.route_lock);
    int idx = -1;
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (r->used && r->local && r->dst_id == dst_id && r->type == type) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_DST_ROUTES; i++)
            if (!g.dst_routes[i].used) { idx = i; break; }
    }
    if (idx >= 0) {
        struct dr_dst_route *r = &g.dst_routes[idx];
        memset(r, 0, sizeof(*r));
        r->used = 1;
        r->dst_id = dst_id;
        r->type = type;
        r->metric = 0;
        r->local = 1;
        if (via)
            snprintf(r->via, sizeof(r->via), "%s", via);
        r->updated = time(NULL);
        r->expires = time(NULL) + ttl;
    }
    /* Bewusst KEIN Loeschen gleichnamiger Remote-Eintraege mehr: eine
     * Destination darf lokal und ueber Peers gleichzeitig stehen
     * (Owner-Entscheidung 2026-12-11). Vorher raeumte jeder udphub-Announce
     * die passenden Peer-Routen weg - das erzeugte das Flapping. */
    pthread_mutex_unlock(&g.route_lock);
}

void dst_route_set_remote(uint64_t dst_id, uint8_t type, const char *peer,
                          uint8_t metric, int ttl)
{
    if (!peer || !*peer)
        return;
    if (ttl <= 0)
        ttl = 60;
    pthread_mutex_lock(&g.route_lock);
    /* Bewusst KEINE Unterdrueckung: eine Destination darf gleichzeitig lokal
     * und ueber mehrere Peers bekannt sein (Owner-Entscheidung 2026-12-11).
     * Schleifen faengt weiterhin die Origin-/Cache-Pruefung ab. */
    int idx = -1;
    int existing = 0;
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (r->used && !r->local && r->dst_id == dst_id &&
            r->type == type && !strcmp(r->peer, peer)) {
            idx = i;
            existing = 1;
            break;
        }
    }
    if (idx < 0) {
        for (int i = 0; i < DR_MAX_DST_ROUTES; i++)
            if (!g.dst_routes[i].used) { idx = i; break; }
    }
    if (idx >= 0) {
        struct dr_dst_route *r = &g.dst_routes[idx];
        /* Bei gleichem Ziel/Peer nicht einen schlechteren Wert uebernehmen:
         * Mehrere Pfade innerhalb desselben Peers duerfen die Metrik nicht
         * hochschaukeln. */
        if (existing && r->metric < metric) {
            r->updated = time(NULL);
            r->expires = r->updated + ttl;
        } else {
            memset(r, 0, sizeof(*r));
            r->used = 1;
            r->dst_id = dst_id;
            r->type = type;
            snprintf(r->peer, sizeof(r->peer), "%s", peer);
            r->metric = metric;
            r->local = 0;
            r->updated = time(NULL);
            r->expires = r->updated + ttl;
        }
    }
    pthread_mutex_unlock(&g.route_lock);
}

int dst_route_lookup(uint64_t dst_id, uint8_t type, struct dr_dst_route *out,
                     int max)
{
    int count = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_DST_ROUTES && count < max; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (!r->used || r->dst_id != dst_id)
            continue;
        /* Exact protocol match, or an entry announced without a type. */
        if (type && r->type && r->type != type)
            continue;
        if (r->expires && r->expires <= now) {
            r->used = 0;
            continue;
        }
        out[count++] = *r;
    }
    pthread_mutex_unlock(&g.route_lock);
    return count;
}

/* Drop all routes learned from one endpoint, e.g. when it disconnects. */
void dst_route_purge_peer(const char *peer)
{
    if (!peer || !*peer)
        return;
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (r->used && !r->local && !strcmp(r->peer, peer))
            memset(r, 0, sizeof(*r));
    }
    pthread_mutex_unlock(&g.route_lock);
}

int dst_route_list(struct dr_dst_route *out, int max)
{
    int count = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_DST_ROUTES && count < max; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (!r->used)
            continue;
        if (r->expires && r->expires <= now) {
            r->used = 0;
            continue;
        }
        out[count++] = *r;
    }
    pthread_mutex_unlock(&g.route_lock);
    return count;
}

void dst_route_expire(void)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_DST_ROUTES; i++) {
        struct dr_dst_route *r = &g.dst_routes[i];
        if (r->used && r->expires && r->expires <= now)
            r->used = 0;
    }
    pthread_mutex_unlock(&g.route_lock);
}

int route_list(struct dr_route *out, int max)
{
    int n = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_ROUTES && n < max; i++) {
        struct dr_route *r = &g.routes[i];
        if (!r->used)
            continue;
        if (r->dynamic && r->expires && r->expires <= now) {
            r->used = 0;
            continue;
        }
        out[n++] = *r;
    }
    pthread_mutex_unlock(&g.route_lock);
    return n;
}

void route_expire(void)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&g.route_lock);
    for (int i = 0; i < DR_MAX_ROUTES; i++) {
        struct dr_route *r = &g.routes[i];
        if (r->used && r->dynamic && r->expires && r->expires <= now)
            r->used = 0;
    }
    pthread_mutex_unlock(&g.route_lock);
}

/* Zaehler ohne globale Sperre: bei hoher Paketrate war das ein
 * Flaschenhals (jedes Paket mehrere Mutex-Operationen). */
static void stats_inc(uint64_t *counter)
{
    __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
}

/*
 * Forward a decoded packet.  buf/len are the original wire bytes,
 * pkt is the decoded view.
 */
/* Hat der Peer die Typen gemeldet, die hinter ihm liegen? */

/* Will dieser Peer Routing-Ankuendigungen?  Ein Router meldet das im
 * Heartbeat mit Typ 4 ("...|4,8,10").  Solange noch kein Heartbeat da ist,
 * wird weiter gesendet, damit eine frische Verbindung nicht stumm bleibt. */
static int peer_wants_routing(const char *name)
{
    int idx = peer_find(name);
    if (idx < 0)
        return 1;
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    int want = !p->types_known ||
        (p->types[DR_TYPE_ROUTING >> 3] & (1u << (DR_TYPE_ROUTING & 7)));
    pthread_mutex_unlock(&p->lock);
    return want;
}

static int peer_announces_type(const char *peer_name, uint8_t type)
{
    int ok = 1;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used || strcmp(p->name, peer_name))
            continue;
        pthread_mutex_lock(&p->lock);
        if (type > DR_TYPE_ROUTING &&
            (!p->types_known || !(p->types[type >> 3] & (1u << (type & 7)))))
            ok = 0;
        pthread_mutex_unlock(&p->lock);
        break;
    }
    pthread_mutex_unlock(&g.peer_lock);
    return ok;
}

static int peer_permits_type(const char *peer_name, uint8_t type)
{
    int idx = peer_find(peer_name);
    if (idx < 0)
        return strchr(peer_name, ':') != NULL;   /* data endpoint */
    struct dr_peer *p = &g.peers[idx];
    pthread_mutex_lock(&p->lock);
    int allowed = !p->filter_active ||
        (p->filter[type >> 3] & (1u << (type & 7)));
    pthread_mutex_unlock(&p->lock);
    return allowed;
}

/* Doppelte Zustellung an denselben Endpunkt verhindern: derselbe Paket-
 * Inhalt (Origin + ID) darf pro Ziel nur einmal rausgehen, auch wenn mehrere
 * Routen auf dieses Ziel zeigen.  Protokollunabhaengig. */
#define SENT_TO_SLOTS 512
struct sent_to_entry { char target[64]; uint32_t origin; uint64_t id; time_t when; };
static struct sent_to_entry sent_to[SENT_TO_SLOTS];
static int sent_to_next;

static int sent_to_find(const char *target, uint32_t origin, uint64_t id)
{
    time_t now = time(NULL);
    for (int i = 0; i < SENT_TO_SLOTS; i++) {
        struct sent_to_entry *e = &sent_to[i];
        if (!e->when)
            continue;
        if (now - e->when > 5) {
            e->when = 0;
            continue;
        }
        if (e->origin == origin && e->id == id && !strcmp(e->target, target))
            return 1;
    }
    return 0;
}

static void sent_to_note(const char *target, uint32_t origin, uint64_t id)
{
    struct sent_to_entry *e = &sent_to[sent_to_next];
    snprintf(e->target, sizeof(e->target), "%s", target);
    e->origin = origin;
    e->id = id;
    e->when = time(NULL);
    sent_to_next = (sent_to_next + 1) % SENT_TO_SLOTS;
}

static int forward_by_destination(const uint8_t *buf, size_t len,
                                  const struct dr_packet *pkt,
                                  const char *from)
{
    (void)buf;
    (void)len;
    /* Ein Ziel hat selten mehr als eine Handvoll Wege - 32 reichen weit. */
    struct dr_dst_route routes[32];
    int route_count = dst_route_lookup(pkt->dst_id, pkt->type, routes, 32);
    if (!route_count)
        return 0;

    int max_hops = pkt->max_hops ? pkt->max_hops : g.cfg.max_hops;
    if (pkt->hops >= max_hops)
        return 1;

    uint8_t out[DR_MAX_PACKET];
    struct dr_packet fwd = *pkt;
    fwd.hops = (uint8_t)(pkt->hops + 1);
    fwd.flags |= 0x01;
    fwd.max_hops = (uint8_t)max_hops;
    size_t olen = packet_encode(&fwd, out, sizeof(out));
    if (!olen)
        return 1;

    /* An ALLE Peers, die dieses Ziel anbieten (Owner-Entscheidung): ein
     * Paket geht an jeden passenden Weg, auch wenn es dadurch mehrfach
     * zugestellt wird. Nur der Peer, von dem es kam, bekommt es nicht
     * zurueck. */
    int has_local = 0;
    int sent = 0;
    int blocked = 0;
    char blocked_peer[64] = "";
    for (int i = 0; i < route_count; i++) {
        if (routes[i].local) {
            has_local = 1;
            continue;
        }
        if (from && !strcmp(routes[i].peer, from))
            continue;
        /* Routen tragen "data0:3", die Herkunft ist "data0": dieselbe
         * Schnittstelle darf nichts zurueckbekommen, sonst echot der Router
         * jeden Frame an den Absender-Hub. */
        if (from) {
            size_t flen = strlen(from);
            if (!strncmp(routes[i].peer, from, flen) &&
                routes[i].peer[flen] == ':')
                continue;
        }
        if (!peer_permits_type(routes[i].peer, pkt->type) ||
            !peer_announces_type(routes[i].peer, pkt->type)) {
            if (!blocked_peer[0])
                snprintf(blocked_peer, sizeof(blocked_peer), "%s", routes[i].peer);
            blocked++;
            continue;
        }
        /* Kein zweites Mal an denselben Endpunkt. */
        if (sent_to_find(routes[i].peer, pkt->origin, pkt->id))
            continue;
        if (peer_send_name(routes[i].peer, out, olen) == 0) {
            sent = 1;
            sent_to_note(routes[i].peer, pkt->origin, pkt->id);
        } else if (net_deliver_endpoint(routes[i].peer, out, olen) == 0) {
            sent = 1;      /* route points to a local data endpoint */
            sent_to_note(routes[i].peer, pkt->origin, pkt->id);
        }
    }
    (void)has_local;
    if (sent) {
        stats_inc(&g.stats.forwarded);
        return 1;
    }

    if (blocked && !has_local) {
        stats_inc(&g.stats.dropped_filtered);
        {
            static time_t last_log;
            static unsigned long suppressed;
            time_t now = time(NULL);
            if (now != last_log) {
                dr_log("Typ %u an %s nicht erlaubt (%lu weitere)",
                       pkt->type, blocked_peer, suppressed);
                last_log = now;
                suppressed = 0;
            } else {
                suppressed++;
            }
        }
    }

    /* A destination entry existed but nothing could be sent (route points
     * back to the arrival interface, or it is a local-only entry).  Report
     * "not handled" so the caller can still flood the packet. */
    return 0;
}

static int forward_packet(const uint8_t *buf, size_t len,
                          const struct dr_packet *pkt, const char *from)
{
    (void)buf;
    (void)len;
    int max_hops = pkt->max_hops ? pkt->max_hops : g.cfg.max_hops;
    if (pkt->hops >= max_hops) {
        stats_inc(&g.stats.dropped_hop);
        return -1;
    }

    uint8_t out[DR_MAX_PACKET];
    struct dr_packet fwd = *pkt;
    fwd.hops = (uint8_t)(pkt->hops + 1);
    fwd.flags |= 0x01;
    fwd.max_hops = (uint8_t)max_hops;
    size_t olen = packet_encode(&fwd, out, sizeof(out));
    if (!olen)
        return -1;

    int sent = 0;

    struct dr_route routes[256];
    int route_count = route_lookup_all(pkt->type, routes, 256);
    for (int i = 0; i < route_count; i++) {
        if (from && !strcmp(routes[i].peer, from))
            continue;
        if (!peer_permits_type(routes[i].peer, pkt->type) ||
            !peer_announces_type(routes[i].peer, pkt->type))
            continue;
        if (peer_send_name(routes[i].peer, out, olen) == 0)
            sent = 1;
    }
    if (sent) {
        stats_inc(&g.stats.forwarded);
        return 0;
    }

    /* Namenspuffer statisch: 32 KB auf dem Stack pro Paket war unnoetig. */
    static char names[DR_MAX_PEERS][32];
    static pthread_mutex_t names_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&names_lock);
    pthread_mutex_lock(&g.peer_lock);
    int n = 0;
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        if (from && !strcmp(p->name, from))
            continue;
        pthread_mutex_lock(&p->lock);
        int allowed = !p->filter_active ||
            (p->filter[pkt->type >> 3] & (1u << (pkt->type & 7)));
        /* Der Peer hat im Heartbeat gemeldet, welche Typen hinter ihm
         * erreichbar sind.  Meldet er nichts, bekommt er nichts. */
        if (allowed && pkt->type > DR_TYPE_ROUTING &&
            (!p->types_known ||
             !(p->types[pkt->type >> 3] & (1u << (pkt->type & 7)))))
            allowed = 0;
        pthread_mutex_unlock(&p->lock);
        if (!allowed)
            continue;
        snprintf(names[n++], sizeof(names[0]), "%s", p->name);
    }
    pthread_mutex_unlock(&g.peer_lock);

    for (int i = 0; i < n; i++) {
        if (peer_send_name(names[i], out, olen) == 0)
            sent = 1;
    }
    pthread_mutex_unlock(&names_lock);
    if (sent) {
        stats_inc(&g.stats.forwarded);
        return 0;
    }

    stats_inc(&g.stats.dropped_noroute);
    return -1;
}


/* AX.25-Ziel fuer Logzeilen lesbar machen (6 Zeichen + SSID). */
static void ax25_label(uint64_t id, char *out, size_t size)
{
    char text[7];
    int n = 0;
    for (int i = 5; i >= 0; i--) {
        uint8_t c = (uint8_t)((id >> (8 * (i + 1))) & 0xFF);
        if (c)
            text[n++] = (char)c;
    }
    text[n] = 0;
    unsigned ssid = (unsigned)(id & 0x0F);
    if (ssid)
        snprintf(out, size, "%s-%u", text, ssid);
    else
        snprintf(out, size, "%s", text);
}


/* Log-Bremse: bei Loop- oder Fehlersturm hoechstens eine Zeile pro Sekunde,
 * sonst fuellt sich das Log und die Platte laeuft voll. */
static int log_throttle(void)
{
    static time_t last;
    static unsigned long suppressed;
    time_t now = time(NULL);
    if (now == last) {
        suppressed++;
        return 0;
    }
    last = now;
    if (suppressed) {
        dr_log("... %lu weitere Meldungen unterdrueckt", suppressed);
        suppressed = 0;
    }
    return 1;
}

static void process_routing_info(const struct dr_packet *pkt, const char *from,
                                 const struct sockaddr_in *src, int src_fd)
{
    if (!from)
        return;
    if (pkt->payload_len < 9)
        return;

    const uint8_t *p = pkt->payload;
    uint32_t origin = dr_get32(p);
    uint32_t seq = dr_get32(p + 4);
    uint8_t count = p[8];

    if (pkt->payload_len < 9u + (size_t)count * 2u)
        return;
    if (origin == g.cfg.router_id)
        return;

    (void)seq;
    int ttl = g.cfg.route_timeout;
    if (ttl <= 0)
        ttl = g.cfg.adv_interval * 3;
    if (ttl < 10)
        ttl = 10;

    int from_idx = peer_find(from);
    int from_is_peer = from_idx >= 0;
    if (from_is_peer && g.peers[from_idx].no_accept) {
        /* Peer is configured with "no accept-routes": announcements arrive
         * but are not turned into routes (triangle without a loop). */
        stats_inc(&g.stats.routing_rx);
        return;
    }

    if (from_is_peer) {
        for (int i = 0; i < count; i++) {
            uint8_t type = p[9 + i * 2];
            uint8_t metric = p[10 + i * 2];
            if (type <= DR_TYPE_ROUTING)
                continue;
            int m = metric + 1;
            if (m > g.cfg.max_hops)
                continue;
            if (!peer_permits_type(from, type))
                continue;
            route_set_dynamic(type, from, (uint8_t)m, ttl);
        }
    }

    size_t offset = 9u + (size_t)count * 2u;
    if (pkt->payload_len > offset) {
        uint8_t dst_count = p[offset++];
        size_t remaining = pkt->payload_len - offset;
        int entry_len = 0;
        if (dst_count && remaining >= (size_t)dst_count * 10u)
            entry_len = 10;      /* id, type, metric */
        else if (dst_count && remaining >= (size_t)dst_count * 9u)
            entry_len = 9;       /* legacy: id, metric */
        for (int i = 0; i < dst_count && entry_len; i++) {
            uint64_t dst_id = dr_get64(p + offset);
            uint8_t dst_type = entry_len == 10 ? p[offset + 8] : 0;
            uint8_t metric = p[offset + entry_len - 1];
            offset += (size_t)entry_len;
            /* dst_id 0 mit Protokoll ist die Broadcast-Route dieses Typs
             * (z.B. MQTT, Typ 16): ankuendbar, aber kein Einzelziel. */
            if (!dst_id && dst_type <= DR_TYPE_ROUTING)
                continue;
            if (from_is_peer) {
                if (!peer_permits_type(from, dst_type))
                    continue;
                int m = metric + 1;
                if (m > g.cfg.max_hops)
                    continue;
                dst_route_set_remote(dst_id, dst_type, from, (uint8_t)m, ttl);
            } else {
                char via[64];
                int eid = net_data_endpoint_id(from, src_fd, src);
                if (eid >= 0)
                    snprintf(via, sizeof(via), "%s:%d", from, eid);
                else
                    snprintf(via, sizeof(via), "%s", from);
                /* A router attached to a data interface is a dynamic peer:
                 * its destinations point back to exactly that endpoint. */
                int m = metric + 1;
                if (m > g.cfg.max_hops)
                    continue;
                dst_route_set_remote(dst_id, dst_type, via, (uint8_t)m, ttl);
            }
        }
    }

    /* Topologieblock der Gegenseite merken (nur von Peers): hinter den
     * Zielen steht "N" + Anzahl + Eintraege, siehe build_topology(). */
    if (from_is_peer && offset < pkt->payload_len && p[offset] == 'N') {
        size_t tl = pkt->payload_len - offset;
        if (tl > sizeof(g.peers[from_idx].topo))
            tl = sizeof(g.peers[from_idx].topo);
        pthread_mutex_lock(&g.peers[from_idx].lock);
        memcpy(g.peers[from_idx].topo, p + offset, tl);
        g.peers[from_idx].topo_len = (uint16_t)tl;
        g.peers[from_idx].topo_when = time(NULL);
        pthread_mutex_unlock(&g.peers[from_idx].lock);
    }
    stats_inc(&g.stats.routing_rx);
}

int router_handle_packet_src(const uint8_t *buf, size_t len, const char *from,
                             const struct sockaddr_in *src, int src_fd)
{
    struct dr_packet pkt;
    if (!packet_decode(buf, len, &pkt)) {
        if (len >= DR_HEADER_LEN) {
            if (log_throttle())
                dr_log("malformed: len=%zu magic=%08x ver=%u type=%u plen=%u crc=%08x",
                       len, dr_get32(buf), buf[4], buf[5],
                       dr_get32(buf + 48), dr_get32(buf + 52));
        } else if (log_throttle()) {
            dr_log("malformed: short packet len=%zu", len);
        }
        stats_inc(&g.stats.dropped_malformed);
        return -1;
    }

    stats_inc(&g.stats.rx_packets);
    monitor_packet(&pkt, "RX", from);

    if (pkt.type == DR_TYPE_HEARTBEAT) {
        stats_inc(&g.stats.heartbeats);
        return 0;
    }


    if (pkt.type <= DR_TYPE_RESERVED_MAX) {
        stats_inc(&g.stats.dropped_reserved);
        return -1;
    }

    /* CCCam-style node id check: a packet that carries our own router id
     * has already travelled through this node and is a loop. */
    if (pkt.origin == g.cfg.router_id) {
        stats_inc(&g.stats.dropped_loop);
        if (log_throttle())
            dr_log("loop to origin: id=%016llx type=%u from %s",
                   (unsigned long long)pkt.id, pkt.type, from ? from : "local");
        return -1;
    }

    if (cache_seen(pkt.id, pkt.origin, g.cfg.cache_ttl)) {
        stats_inc(&g.stats.dropped_loop);
        if (log_throttle())
            dr_log("loop detected: id=%016llx type=%u from %s",
                   (unsigned long long)pkt.id, pkt.type, from ? from : "local");
        return -1;
    }

    if (pkt.type == DR_TYPE_ROUTING) {
        process_routing_info(&pkt, from, src, src_fd);
        /* Ankuendigungen weiterreichen, damit ein Map-Dienst hinter einem
         * beliebigen Router das ganze Netz sieht.  Hops hochzaehlen,
         * Pruefsumme neu - fertig.  Doppelte faengt der Cache ab. */
        int max_hops = pkt.max_hops ? pkt.max_hops : g.cfg.max_hops;
        if (pkt.hops < max_hops && len <= DR_MAX_PACKET) {
            uint8_t fwd[DR_MAX_PACKET];
            memcpy(fwd, buf, len);
            fwd[7] = (uint8_t)(pkt.hops + 1);
            uint32_t crc = 0xFFFFFFFFu;
            for (size_t i = 0; i < 52; i++) {
                crc ^= fwd[i];
                for (int b = 0; b < 8; b++)
                    crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
            }
            crc = ~crc;
            fwd[52] = (uint8_t)(crc >> 24); fwd[53] = (uint8_t)(crc >> 16);
            fwd[54] = (uint8_t)(crc >> 8);  fwd[55] = (uint8_t)crc;

            net_send_routing_subscribers(fwd, len, src_fd);

            char names[DR_MAX_PEERS][32];
            int n = 0;
            pthread_mutex_lock(&g.peer_lock);
            for (int i = 0; i < DR_MAX_PEERS; i++) {
                struct dr_peer *p = &g.peers[i];
                if (!p->used || p->stop || p->no_announce)
                    continue;
                if (from && !strcmp(p->name, from))
                    continue;
                snprintf(names[n++], sizeof(names[0]), "%s", p->name);
            }
            pthread_mutex_unlock(&g.peer_lock);
            for (int k = 0; k < n; k++)
                if (peer_wants_routing(names[k]))
                    peer_send_name(names[k], fwd, len);
        }
        return 0;
    }

    if (g.cfg.max_age > 0 && pkt.timestamp) {
        uint64_t now = dr_now_ms();
        if (now > pkt.timestamp &&
            now - pkt.timestamp > (uint64_t)g.cfg.max_age * 1000ull) {
            stats_inc(&g.stats.dropped_old);
            {
                static int logged;
                if (logged < 8) {
                    logged++;
                    dr_log("old: id=%016llx type=%u ts=%llu now=%llu diff=%llus from %s",
                           (unsigned long long)pkt.id, pkt.type,
                           (unsigned long long)pkt.timestamp, (unsigned long long)now,
                           (unsigned long long)((now - pkt.timestamp) / 1000),
                           from ? from : "local");
                }
            }
            return -1;
        }
    }

    if (pkt.hops >= (pkt.max_hops ? pkt.max_hops : g.cfg.max_hops)) {
        stats_inc(&g.stats.dropped_hop);
        return -1;
    }

    /* Addressed packets go to the endpoint or peer that announced the
     * destination, not to every data interface (that produced duplicates).
     * Broadcasts and unannounced destinations still reach all endpoints. */
    if (pkt.dst_id) {
        if (forward_by_destination(buf, len, &pkt, from))
            return 0;
        /* Addressed but nobody announced this destination.  No flood: a
         * target that does not announce itself is not reachable, which also
         * keeps unknown or spoofed senders from spraying the whole network. */
        stats_inc(&g.stats.dropped_noroute);
        {
            /* Einmal pro Sekunde eine Zeile, damit ein fehlendes Ziel
             * im Betrieb sofort auffaellt. */
            static time_t last_log;
            static unsigned long suppressed;
            time_t now = time(NULL);
            if (now != last_log) {
                char label[24] = "";
                if (pkt.type == 8)
                    ax25_label(pkt.dst_id, label, sizeof(label));
                dr_log("kein Weg fuer Typ %u Ziel 0x%016llx "
                       "%s%s%s von %s (%lu weitere)",
                        pkt.type, (unsigned long long)pkt.dst_id,
                        label[0] ? "(" : "", label,
                        label[0] ? ")" : "",
                        from ? from : "?", suppressed);
                last_log = now;
                suppressed = 0;
            } else {
                suppressed++;
            }
        }
        return -1;
    }

    /* dst_id 0 is an explicit broadcast and is flooded */
    int delivered = net_deliver_data(&pkt, buf, len, from, src, src_fd);
    if (delivered)
        stats_inc(&g.stats.delivered);
    return forward_packet(buf, len, &pkt, from);
}

int router_handle_packet(const uint8_t *buf, size_t len, const char *from)
{
    return router_handle_packet_src(buf, len, from, NULL, -1);
}

int router_inject_ids(uint8_t type, uint64_t src_id, uint64_t dst_id,
                       const uint8_t *payload, size_t len)
{
    if (type <= DR_TYPE_ROUTING || type == 0)
        return -1;
    if (len > DR_MAX_PAYLOAD)
        return -1;

    struct dr_packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = type;
    pkt.hops = 0;
    pkt.max_hops = (uint8_t)g.cfg.max_hops;
    pkt.id = packet_new_id();
    pkt.timestamp = dr_now_ms();
    pkt.origin = g.cfg.router_id;
    pkt.src_id = src_id;
    pkt.dst_id = dst_id;
    pkt.payload = payload;
    pkt.payload_len = (uint32_t)len;

    uint8_t buf[DR_MAX_PACKET];
    size_t blen = packet_encode(&pkt, buf, sizeof(buf));
    if (!blen)
        return -1;

    cache_seen(pkt.id, pkt.origin, g.cfg.cache_ttl);
    stats_inc(&g.stats.injected);
    monitor_packet(&pkt, "INJ", "local");
    int delivered = net_deliver_data(&pkt, buf, blen, NULL, NULL, -1);

    /* locally injected data always leaves the router; it is not echoed
     * back to the local delivery sink */
    int rc = forward_packet(buf, blen, &pkt, NULL);
    return (rc == 0 || delivered > 0) ? 0 : -1;
}

int router_inject(uint8_t type, const uint8_t *payload, size_t len)
{
    return router_inject_ids(type, 0, 0, payload, len);
}

struct adv_item {
    uint8_t type;
    uint8_t metric;
    char peer[32];
};


/* ---------------- Topologie (Nachbarn fuer die Karte) ----------------
 *
 * Jeder Router schickt in seiner Routing-Ankuendigung hinter den Zielen
 * einen Block mit seinen eigenen Nachbarn:
 *
 *   u8 'N', u8 count, dann je Eintrag
 *     u8 kind     'P' Peer, 'E' Endpunkt
 *     u8 flags    bit0 = verbunden
 *     u8 nlen, name
 *     u8 alen, addr
 *     u8 tlen, typen ("8,10"; leer = alles)
 *
 * Aeltere Router sehen den Block nicht: sie lesen nur Typen und Ziele und
 * ignorieren, was dahinter steht.
 */
static size_t build_topology(uint8_t *out, size_t cap)
{
    if (cap < 4)
        return 0;
    size_t off = 2;
    int count = 0;
    out[0] = 'N';
    out[1] = 0;

    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS && count < 32; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used || p->stop || p->no_announce)
            continue;
        char nm[33], ad[72], ty[96];
        int up;
        pthread_mutex_lock(&p->lock);
        /* Der Peer nennt sich im Handshake selbst; die lokale Bezeichnung
         * ("name OE3XVF") ist nur unser Etikett und fuer eine Karte
         * irrefuehrend. */
        snprintf(nm, sizeof(nm), "%s", p->remote_host[0] ? p->remote_host :
                 (p->label[0] ? p->label : p->name));
        if (p->addr[0])
            snprintf(ad, sizeof(ad), "%s:%u", p->addr, (unsigned)p->port);
        else
            snprintf(ad, sizeof(ad), "%s", p->name);
        /* TCP-Peers sind nur verbunden, wenn die Verbindung steht; bei UDP
         * gibt es kein "connected", dort zaehlt eine gueltige Adresse und
         * ein frischer Empfang.  Vorher galt ein konfigurierter, aber toter
         * TCP-Peer als "up", weil sa_valid schon beim Aufloesen gesetzt wird. */
        if (p->transport == DR_TCP)
            up = p->connected ? 1 : 0;
        else
            up = (p->sa_valid && p->last_rx &&
                  time(NULL) - p->last_rx < 60) ? 1 : 0;
        ty[0] = 0;
        if (p->types_known) {
            size_t tl = 0;
            for (int t = 0; t < 256; t++) {
                if (!(p->types[t >> 3] & (1u << (t & 7))))
                    continue;
                int w = snprintf(ty + tl, sizeof(ty) - tl, "%s%d",
                                 tl ? "," : "", t);
                if (w < 0 || tl + (size_t)w >= sizeof(ty))
                    break;
                tl += (size_t)w;
            }
        }
        pthread_mutex_unlock(&p->lock);

        size_t nl = strlen(nm), al = strlen(ad), tl = strlen(ty);
        if (off + 3 + nl + 1 + al + 1 + tl > cap)
            break;
        out[off++] = 'P';
        out[off++] = (uint8_t)(up ? 1 : 0);
        out[off++] = (uint8_t)nl; memcpy(out + off, nm, nl); off += nl;
        out[off++] = (uint8_t)al; memcpy(out + off, ad, al); off += al;
        out[off++] = (uint8_t)tl; memcpy(out + off, ty, tl); off += tl;
        count++;
    }
    pthread_mutex_unlock(&g.peer_lock);

    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA && count < 96; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        for (struct data_endpoint *e = d->endpoints; e && count < 96; e = e->next) {
            char nm[65], ad[64], ty[96];
            snprintf(nm, sizeof(nm), "%s", e->client[0] ? e->client : d->name);
            if (e->tcp_fd >= 0) {
                struct sockaddr_in sa;
                socklen_t sl = sizeof(sa);
                if (getpeername(e->tcp_fd, (struct sockaddr *)&sa, &sl) == 0)
                    snprintf(ad, sizeof(ad), "%s:%u", inet_ntoa(sa.sin_addr),
                             (unsigned)ntohs(sa.sin_port));
                else
                    snprintf(ad, sizeof(ad), "%s:%d", d->name, e->id);
            } else {
                snprintf(ad, sizeof(ad), "%s:%u", inet_ntoa(e->udp_address.sin_addr),
                         (unsigned)ntohs(e->udp_address.sin_port));
            }
            ty[0] = 0;
            if (e->types_known) {
                size_t tl = 0;
                for (int t = 0; t < 256; t++) {
                    if (!(e->types[t >> 3] & (1u << (t & 7))))
                        continue;
                    int w = snprintf(ty + tl, sizeof(ty) - tl, "%s%d",
                                     tl ? "," : "", t);
                    if (w < 0 || tl + (size_t)w >= sizeof(ty))
                        break;
                    tl += (size_t)w;
                }
            }
            int up = e->tcp_fd >= 0 ? 1 : 0;
            size_t nl = strlen(nm), al = strlen(ad), tl = strlen(ty);
            if (off + 3 + nl + 1 + al + 1 + tl > cap)
                break;
            out[off++] = 'E';
            out[off++] = (uint8_t)up;
            out[off++] = (uint8_t)nl; memcpy(out + off, nm, nl); off += nl;
            out[off++] = (uint8_t)al; memcpy(out + off, ad, al); off += al;
            out[off++] = (uint8_t)tl; memcpy(out + off, ty, tl); off += tl;
            count++;
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);

    if (!count)
        return 0;
    out[1] = (uint8_t)count;
    return off;
}

void router_advertise(void)
{
    uint8_t local_type[256];
    uint8_t best_metric[256];
    uint8_t second_metric[256];
    char best_peer[256][32];
    char second_peer[256][32];
    memset(local_type, 0, sizeof(local_type));
    memset(best_peer, 0, sizeof(best_peer));
    memset(second_peer, 0, sizeof(second_peer));
    for (int type = 0; type < 256; type++) {
        best_metric[type] = 255;
        second_metric[type] = 255;
    }

    /* local types are the explicitly permitted data-interface types */
    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        pthread_mutex_lock(&d->lock);
        if (d->filter_active) {
            for (int type = 5; type <= 255; type++)
                if (d->filter[type >> 3] & (1u << (type & 7)))
                    local_type[type] = 1;
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);

    static struct dr_route routes[DR_MAX_ROUTES];
    int route_count = route_list(routes, DR_MAX_ROUTES);
    for (int i = 0; i < route_count; i++) {
        if (routes[i].is_default)
            continue;
        if (routes[i].type <= DR_TYPE_ROUTING)
            continue;
        uint8_t type = routes[i].type;
        uint8_t metric = routes[i].metric;
        if (!best_peer[type][0] || metric < best_metric[type]) {
            second_metric[type] = best_metric[type];
            snprintf(second_peer[type], sizeof(second_peer[type]), "%s",
                     best_peer[type]);
            best_metric[type] = metric;
            snprintf(best_peer[type], sizeof(best_peer[type]), "%s",
                     routes[i].peer);
        } else if (strcmp(routes[i].peer, best_peer[type]) != 0 &&
                   metric < second_metric[type]) {
            second_metric[type] = metric;
            snprintf(second_peer[type], sizeof(second_peer[type]), "%s",
                     routes[i].peer);
        }
    }

    static struct dr_dst_route dst_routes[DR_MAX_DST_ROUTES];
    int dst_total = dst_route_list(dst_routes, DR_MAX_DST_ROUTES);

    static char names[DR_MAX_PEERS][32];
    int pn = 0;
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        if (g.peers[i].used && !g.peers[i].stop && !g.peers[i].no_announce)
            snprintf(names[pn++], sizeof(names[0]), "%s", g.peers[i].name);
    }
    pthread_mutex_unlock(&g.peer_lock);

    for (int k = 0; k < pn; k++) {
        /* 255 Typen (2 Byte) + 255 Ziele (10 Byte) muessen voll reinpassen */
        uint8_t payload[9 + 2 * 256 + 1 + 10 * 256 + 3072];
        uint8_t count = 0;
        /* Alle bekannten Typen an jeden Peer, der sie erlaubt. Kein
         * Split-Horizon: Doppelmeldungen sind erwuenscht, veraltete Ziele
         * laufen ueber route_expire() aus. */
        for (int type = 5; type <= 255 && count < 255; type++) {
            if (!local_type[type] && !best_peer[type][0])
                continue;
            if (!peer_permits_type(names[k], (uint8_t)type))
                continue;
            payload[9 + count * 2] = (uint8_t)type;
            payload[10 + count * 2] = 0;
            count++;
        }
        size_t payload_length = 9u + (size_t)count * 2u;
        uint8_t dst_count_field = 0;
        payload[payload_length++] = 0;   /* placeholder for dst_count */
        for (int d = 0; d < dst_total && dst_count_field < 255; d++) {
            /* Split-Horizon nur beim SENDEN: ein Ziel, das wir von genau
             * diesem Peer gelernt haben, geht nicht zu ihm zurueck. Sonst
             * schaukeln sich zwei Router gegenseitig hoch (Flapping).
             * In der Tabelle bleiben lokale und Remote-Eintraege weiterhin
             * gleichzeitig stehen. */
            if (!dst_routes[d].local && !strcmp(dst_routes[d].peer, names[k]))
                continue;
            if (!peer_permits_type(names[k], dst_routes[d].type))
                continue;
            dr_put64(payload + payload_length, dst_routes[d].dst_id);
            payload[payload_length + 8] = dst_routes[d].type;
            /* Ziele lokaler Daten-Endpunkte (udphub, winlinkserver, ...)
             * sind lokal angeschlossen und gehen ohne den lokalen +1-Hop
             * an Peers; sonst waeren sie beim direkten Nachbarn Metrik 2. */
            uint8_t adv_metric = dst_routes[d].metric;
            if (!dst_routes[d].local &&
                !strncmp(dst_routes[d].peer, "data", 4) && adv_metric > 0)
                adv_metric--;
            payload[payload_length + 9] = adv_metric;
            payload_length += 10;
            dst_count_field++;
        }
        payload[9u + (size_t)count * 2u] = dst_count_field;

        /* Nachbarn mitschicken (Karte) */
        {
            size_t tl = build_topology(payload + payload_length,
                                       sizeof(payload) - payload_length);
            payload_length += tl;
        }
        /* Eigener Name und Standort als "S"-Block: damit ein Map-Dienst
         * weiss, WER diese Ankuendigung geschickt hat und wo er steht.
         *   u8 'S', u8 nlen, name, i32 lat*1e5, i32 lon*1e5, u8 has_pos */
        {
            char nm[64];
            snprintf(nm, sizeof(nm), "%s", g.cfg.hostname);
            size_t nl = strlen(nm);
            if (nl > 63) nl = 63;
            if (payload_length + 1 + 1 + nl + 8 + 1 > sizeof(payload))
                nl = 0;
            if (payload_length + 1 + 1 + nl + 8 + 1 <= sizeof(payload)) {
                payload[payload_length++] = 'S';
                payload[payload_length++] = (uint8_t)nl;
                memcpy(payload + payload_length, nm, nl);
                payload_length += nl;
                int32_t la = g.cfg.has_pos ? (int32_t)lround(g.cfg.pos_lat * 100000.0) : 0;
                int32_t lo = g.cfg.has_pos ? (int32_t)lround(g.cfg.pos_lon * 100000.0) : 0;
                uint32_t ula = (uint32_t)la, ulo = (uint32_t)lo;
                payload[payload_length++] = (uint8_t)(ula >> 24);
                payload[payload_length++] = (uint8_t)(ula >> 16);
                payload[payload_length++] = (uint8_t)(ula >> 8);
                payload[payload_length++] = (uint8_t)ula;
                payload[payload_length++] = (uint8_t)(ulo >> 24);
                payload[payload_length++] = (uint8_t)(ulo >> 16);
                payload[payload_length++] = (uint8_t)(ulo >> 8);
                payload[payload_length++] = (uint8_t)ulo;
                payload[payload_length++] = g.cfg.has_pos ? 1 : 0;
            }
        }

        dr_put32(payload, g.cfg.router_id);
        dr_put32(payload + 4, ++g.adv_seq);
        payload[8] = count;

        struct dr_packet pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.type = DR_TYPE_ROUTING;
        pkt.hops = 0;
        pkt.max_hops = (uint8_t)g.cfg.max_hops;
        pkt.id = packet_new_id();
        pkt.timestamp = dr_now_ms();
        pkt.origin = g.cfg.router_id;
        pkt.payload = payload;
        pkt.payload_len = (uint32_t)payload_length;

        uint8_t buf[DR_MAX_PACKET];
        size_t blen = packet_encode(&pkt, buf, sizeof(buf));
        if (!blen)
            continue;
        cache_seen(pkt.id, pkt.origin, g.cfg.cache_ttl);
        /* Nur Peers, die im Heartbeat Typ 4 anmelden, wollen Ankuendigungen. */
        if (!peer_wants_routing(names[k]))
            continue;
        if (peer_send_name(names[k], buf, blen) == 0)
            stats_inc(&g.stats.routing_tx);
    }

    /*
     * Also announce our local destinations to data interfaces.  A router
     * attached there as a plain data client then learns that these users
     * are reachable through us, instead of relying on flooding.  Can be
     * switched off per interface with "no announce-routes".
     */
    {
        uint8_t payload[9 + 2 * 256 + 1 + 10 * 256 + 3072];
        uint8_t count = 0;
        for (int type = 5; type <= 255 && count < 255; type++) {
            if (!local_type[type])
                continue;
            payload[9 + count * 2] = (uint8_t)type;
            payload[10 + count * 2] = 0;
            count++;
        }
        size_t payload_length = 9u + (size_t)count * 2u;
        uint8_t dst_count_field = 0;
        payload[payload_length++] = 0;
        /* local destinations first ... */
        for (int d = 0; d < dst_total && dst_count_field < 255; d++) {
            if (!dst_routes[d].local)
                continue;
            dr_put64(payload + payload_length, dst_routes[d].dst_id);
            payload[payload_length + 8] = dst_routes[d].type;
            payload[payload_length + 9] = dst_routes[d].metric;
            payload_length += 10;
            dst_count_field++;
        }
        /* ... then everything learned from other peers, so a router
         * attached here as a data client knows the whole picture */
        for (int d = 0; d < dst_total && dst_count_field < 255; d++) {
            if (dst_routes[d].local)
                continue;
            dr_put64(payload + payload_length, dst_routes[d].dst_id);
            payload[payload_length + 8] = dst_routes[d].type;
            payload[payload_length + 9] = (uint8_t)(dst_routes[d].metric + 1);
            payload_length += 10;
            dst_count_field++;
        }
        payload[9u + (size_t)count * 2u] = dst_count_field;
        {
            size_t tl = build_topology(payload + payload_length,
                                       sizeof(payload) - payload_length);
            payload_length += tl;
        }
        {
            char nm[64];
            snprintf(nm, sizeof(nm), "%s", g.cfg.hostname);
            size_t nl = strlen(nm);
            if (nl > 63) nl = 63;
            if (payload_length + 2 + nl + 9 <= sizeof(payload)) {
                payload[payload_length++] = 'S';
                payload[payload_length++] = (uint8_t)nl;
                memcpy(payload + payload_length, nm, nl);
                payload_length += nl;
                int32_t la = g.cfg.has_pos ? (int32_t)lround(g.cfg.pos_lat * 100000.0) : 0;
                int32_t lo = g.cfg.has_pos ? (int32_t)lround(g.cfg.pos_lon * 100000.0) : 0;
                uint32_t ula = (uint32_t)la, ulo = (uint32_t)lo;
                payload[payload_length++] = (uint8_t)(ula >> 24);
                payload[payload_length++] = (uint8_t)(ula >> 16);
                payload[payload_length++] = (uint8_t)(ula >> 8);
                payload[payload_length++] = (uint8_t)ula;
                payload[payload_length++] = (uint8_t)(ulo >> 24);
                payload[payload_length++] = (uint8_t)(ulo >> 16);
                payload[payload_length++] = (uint8_t)(ulo >> 8);
                payload[payload_length++] = (uint8_t)ulo;
                payload[payload_length++] = g.cfg.has_pos ? 1 : 0;
            }
        }
        dr_put32(payload, g.cfg.router_id);
        dr_put32(payload + 4, ++g.adv_seq);
        payload[8] = count;

        struct dr_packet pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.type = DR_TYPE_ROUTING;
        pkt.hops = 0;
        pkt.max_hops = (uint8_t)g.cfg.max_hops;
        pkt.id = packet_new_id();
        pkt.timestamp = dr_now_ms();
        pkt.origin = g.cfg.router_id;
        pkt.payload = payload;
        pkt.payload_len = (uint32_t)payload_length;

        uint8_t buf[DR_MAX_PACKET];
        size_t blen = packet_encode(&pkt, buf, sizeof(buf));
        if (blen) {
            cache_seen(pkt.id, pkt.origin, g.cfg.cache_ttl);
            if (net_data_announce(buf, blen) > 0)
                stats_inc(&g.stats.routing_tx);
        }
    }
}
