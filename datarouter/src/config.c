/*
 * config.c - Cisco-IOS like configuration file
 *
 * Sections:
 *   interface telnet
 *   interface data0..data999
 *   interface peer0..peer999
 */
#include "datarouter.h"

#include <ctype.h>
#include <errno.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum cfg_block {
    B_NONE = 0,
    B_TELNET,
    B_PEER,
    B_DATA,
    B_WEB
};

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

void config_defaults(void)
{
    memset(&g.cfg, 0, sizeof(g.cfg));
    snprintf(g.cfg.hostname, sizeof(g.cfg.hostname), "datarouter");
    g.cfg.router_id = 0;
    snprintf(g.cfg.config_path, sizeof(g.cfg.config_path), "datarouter.conf");
    g.cfg.telnet_port = 5000;
    g.cfg.max_hops = 32;
    g.cfg.max_age = 300;
    g.cfg.cache_ttl = 60;
    g.cfg.adv_interval = 10;
    g.cfg.route_timeout = 60;
    g.cfg.buffer_age = 10;      /* ungesendete Daten nach 10 s verwerfen */
}

int cfg_add_user(const char *name, const char *secret)
{
    if (!name || !*name)
        return -1;
    int rc = 0;
    pthread_mutex_lock(&g.cfg_lock);
    for (int i = 0; i < g.cfg.user_count; i++) {
        if (!strcmp(g.cfg.users[i].name, name)) {
            snprintf(g.cfg.users[i].secret, sizeof(g.cfg.users[i].secret),
                     "%s", secret ? secret : "");
            goto out;
        }
    }
    if (g.cfg.user_count >= DR_MAX_USERS) {
        rc = -1;
        goto out;
    }
    int i = g.cfg.user_count++;
    snprintf(g.cfg.users[i].name, sizeof(g.cfg.users[i].name), "%s", name);
    snprintf(g.cfg.users[i].secret, sizeof(g.cfg.users[i].secret),
             "%s", secret ? secret : "");
out:
    pthread_mutex_unlock(&g.cfg_lock);
    return rc;
}

int cfg_del_user(const char *name)
{
    int rc = -1;
    pthread_mutex_lock(&g.cfg_lock);
    for (int i = 0; i < g.cfg.user_count; i++) {
        if (!strcmp(g.cfg.users[i].name, name)) {
            g.cfg.users[i] = g.cfg.users[--g.cfg.user_count];
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g.cfg_lock);
    return rc;
}

int cfg_auth_user(const char *name, const char *secret)
{
    int ok = 0;
    pthread_mutex_lock(&g.cfg_lock);
    for (int i = 0; i < g.cfg.user_count; i++) {
        if (!strcmp(g.cfg.users[i].name, name) &&
            !strcmp(g.cfg.users[i].secret, secret ? secret : "")) {
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g.cfg_lock);
    return ok;
}

/* legacy helpers kept for the old CLI symbols */
int cfg_is_local(uint8_t type)
{
    (void)type;
    return 0;
}
int cfg_add_local(uint8_t type) { (void)type; return -1; }
int cfg_del_local(uint8_t type) { (void)type; return -1; }

struct pending_peer {
    char     name[32];
    char     label[64];
    char     addr[64];
    uint16_t port;
    uint16_t local_port;
    int      transport;
    int      passive;
    int      connector;
    int      no_announce;
    int      no_accept;
    int      used;
    uint8_t  filter[32];
    int      filter_active;
};

struct pending_data {
    char     name[32];
    char     label[64];
    uint16_t port;
    char     remote_addr[64];
    uint16_t remote_port;
    int      protocol;
    int      max_connect;
    int      timeout;
    int      timeout_set;
    int      no_announce;
    int      used;
    uint8_t  filter[32];
    int      filter_active;
};

static void add_permit(uint8_t *filter, int *active, const char *arg)
{
    while (*arg == ' ' || *arg == '\t')
        arg++;
    if (!strcasecmp(arg, "all")) {
        memset(filter, 0, 32);
        *active = 0;
        return;
    }
    unsigned int type = 0;
    if (sscanf(arg, "type %u", &type) == 1 && type >= 5 && type <= 255) {
        filter[type >> 3] |= (uint8_t)(1u << (type & 7));
        *active = 1;
    } else {
        dr_log("config: invalid permit '%s'", arg);
    }
}

static void flush_peer(struct pending_peer *pp)
{
    if (!pp->used)
        return;
    if (pp->name[0] && (pp->addr[0] || pp->port || pp->local_port)) {
        int idx = peer_upsert(pp->name, pp->addr, pp->port, pp->transport, 0);
        if (idx >= 0) {
            struct dr_peer *p = &g.peers[idx];
            if (pp->label[0])
                snprintf(p->label, sizeof(p->label), "%s", pp->label);
            p->local_port = pp->local_port;
            p->passive = pp->passive;
            p->connector = pp->connector;
            p->no_announce = pp->no_announce;
            p->no_accept = pp->no_accept;
            if (pp->filter_active) {
                pthread_mutex_lock(&p->lock);
                memcpy(p->filter, pp->filter, sizeof(p->filter));
                p->filter_active = 1;
                pthread_mutex_unlock(&p->lock);
            }
        }
    }
    memset(pp, 0, sizeof(*pp));
    pp->transport = DR_TCP;     /* TCP is the default transport */
}

static void flush_data(struct pending_data *pd)
{
    if (!pd->used)
        return;
    int idx = data_if_upsert(pd->name, pd->label, pd->port, pd->protocol);
    if (idx >= 0) {
        g.data[idx].max_connect = pd->max_connect;
        if (pd->remote_addr[0]) {
            snprintf(g.data[idx].remote_addr,
                     sizeof(g.data[idx].remote_addr), "%s", pd->remote_addr);
            g.data[idx].remote_port = pd->remote_port;
        }
        g.data[idx].timeout = (pd->remote_addr[0] && !pd->timeout_set)
                              ? 0 : pd->timeout;
        g.data[idx].no_announce = pd->no_announce;
    }
    if (idx >= 0 && pd->filter_active) {
        struct dr_data_if *d = &g.data[idx];
        pthread_mutex_lock(&d->lock);
        memcpy(d->filter, pd->filter, sizeof(d->filter));
        d->filter_active = 1;
        pthread_mutex_unlock(&d->lock);
    }
    memset(pd, 0, sizeof(*pd));
    pd->protocol = DR_TCP;
}

void config_generate(FILE *f)
{
    pthread_mutex_lock(&g.cfg_lock);
    fprintf(f, "! datarouter configuration\n");
    fprintf(f, "hostname %s\n", g.cfg.hostname);
    if (g.cfg.router_id)
        fprintf(f, "router-id %u\n", g.cfg.router_id);
    fprintf(f, "!\n");
    if (g.cfg.has_pos)
        fprintf(f, "position %.5f/%.5f\n", g.cfg.pos_lat, g.cfg.pos_lon);
    fprintf(f, "buffer-age %d\n", g.cfg.buffer_age);
    fprintf(f, "max-hops %d\n", g.cfg.max_hops);
    fprintf(f, "max-age %d\n", g.cfg.max_age);
    fprintf(f, "cache-ttl %d\n", g.cfg.cache_ttl);
    fprintf(f, "route-interval %d\n", g.cfg.adv_interval);
    fprintf(f, "route-timeout %d\n", g.cfg.route_timeout);
    fprintf(f, "!\n");
    if (g.cfg.enable_secret[0])
        fprintf(f, "enable secret %s\n", g.cfg.enable_secret);
    for (int i = 0; i < g.cfg.user_count; i++)
        fprintf(f, "username %s secret %s\n",
                g.cfg.users[i].name, g.cfg.users[i].secret);
    fprintf(f, "!\n");
    fprintf(f, "interface telnet\n");
    fprintf(f, " port %u\n", g.cfg.telnet_port);
    fprintf(f, "!\n");
    if (g.cfg.web_port)
        fprintf(f, "interface http\n port %u\n!\n", g.cfg.web_port);
    pthread_mutex_unlock(&g.cfg_lock);

    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;
        fprintf(f, "interface %s\n", d->name);
        if (d->label[0])
            fprintf(f, " name %s\n", d->label);
        fprintf(f, " port %u\n", d->port);
        fprintf(f, " protocol %s\n",
                d->protocol == DR_TCP ? "tcp" : "udp");
        if (d->remote_addr[0])
            fprintf(f, " remote %s:%u\n", d->remote_addr, d->remote_port);
        if (d->max_connect > 0)
            fprintf(f, " maxconnect %d\n", d->max_connect);
        fprintf(f, " timeout %d\n", d->timeout);
        if (d->no_announce)
            fprintf(f, " no announce-routes\n");
        pthread_mutex_lock(&d->lock);
        if (d->filter_active) {
            for (int type = 5; type <= 255; type++)
                if (d->filter[type >> 3] & (1u << (type & 7)))
                    fprintf(f, " permit type %d\n", type);
        }
        pthread_mutex_unlock(&d->lock);
        fprintf(f, "!\n");
    }
    pthread_mutex_unlock(&g.data_lock);

    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used || p->dynamic)
            continue;
        fprintf(f, "interface %s\n", p->name);
        if (p->label[0])
            fprintf(f, " name %s\n", p->label);
        if (p->addr[0])
            fprintf(f, " address %s\n", p->addr);
        if (p->local_port)
            fprintf(f, " local-port %u\n", p->local_port);
        if (p->port)
            fprintf(f, " remote-port %u\n", p->port);
        if (p->transport)
            fprintf(f, " protocol %s\n",
                    p->transport == DR_TCP ? "tcp" : "udp");
        if (p->passive)
            fprintf(f, " passive\n");
        if (p->connector)
            fprintf(f, " connector\n");
        if (p->no_announce)
            fprintf(f, " no announce-routes\n");
        if (p->no_accept)
            fprintf(f, " no accept-routes\n");
        pthread_mutex_lock(&p->lock);
        if (p->filter_active) {
            for (int type = 5; type <= 255; type++)
                if (p->filter[type >> 3] & (1u << (type & 7)))
                    fprintf(f, " permit type %d\n", type);
        }
        pthread_mutex_unlock(&p->lock);
        fprintf(f, "!\n");
    }
    pthread_mutex_unlock(&g.peer_lock);
    fprintf(f, "end\n");
}

void config_print_fd(int fd)
{
    char *buffer = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&buffer, &size);
    if (!stream)
        return;
    config_generate(stream);
    fclose(stream);

    size_t offset = 0;
    while (offset < size) {
        char *newline = memchr(buffer + offset, '\n', size - offset);
        size_t chunk = newline ? (size_t)(newline - (buffer + offset))
                               : size - offset;
        size_t written = 0;
        while (written < chunk) {
            ssize_t n = write(fd, buffer + offset + written, chunk - written);
            if (n <= 0)
                break;
            written += (size_t)n;
        }
        if (!newline)
            break;
        const char crlf[2] = { '\r', '\n' };
        written = 0;
        while (written < sizeof(crlf)) {
            ssize_t n = write(fd, crlf + written, sizeof(crlf) - written);
            if (n <= 0)
                break;
            written += (size_t)n;
        }
        offset += chunk + 1;
    }
    free(buffer);
}

int config_save(void)
{
    char path[PATH_MAX];
    pthread_mutex_lock(&g.cfg_lock);
    snprintf(path, sizeof(path), "%s", g.cfg.config_path);
    pthread_mutex_unlock(&g.cfg_lock);

    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *f = fopen(tmp, "w");
    if (!f) {
        dr_log("config: cannot write %s: %s", tmp, strerror(errno));
        return -1;
    }
    config_generate(f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0666);
    if (rename(tmp, path) != 0) {
        dr_log("config: rename %s -> %s failed: %s", tmp, path, strerror(errno));
        return -1;
    }
    dr_log("config: saved to %s", path);
    return 0;
}

int config_load(const char *path)
{
    config_defaults();
    if (path && *path)
        snprintf(g.cfg.config_path, sizeof(g.cfg.config_path), "%s", path);

    FILE *f = fopen(g.cfg.config_path, "r");
    if (!f) {
        dr_log("config: %s not found, using defaults", g.cfg.config_path);
        return -1;
    }

    char *line = NULL;
    size_t cap = 0;
    enum cfg_block block = B_NONE;
    struct pending_peer pp;
    struct pending_data pd;
    memset(&pp, 0, sizeof(pp));
    memset(&pd, 0, sizeof(pd));
    pp.transport = DR_TCP;      /* TCP is the default transport */
    pd.protocol  = DR_TCP;

    while (getline(&line, &cap, f) >= 0) {
        char *s = trim(line);
        if (!*s || *s == '!' || *s == '#')
            continue;

        if (!strcasecmp(s, "end")) {
            flush_peer(&pp);
            flush_data(&pd);
            block = B_NONE;
            continue;
        }

        char a[64] = {0}, b[64] = {0};
        unsigned int u = 0;

        if (!strncasecmp(s, "hostname", 8) &&
            (s[8] == '\0' || s[8] == ' ')) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            char *v = trim(s + 8);
            if (*v)
                snprintf(g.cfg.hostname, sizeof(g.cfg.hostname), "%s", v);
            continue;
        }
        if (!strncasecmp(s, "router-id ", 10)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            if (sscanf(s + 10, "%u", &u) == 1 && u > 0)
                g.cfg.router_id = u;
            continue;
        }
        /* position <lat>/<lon> - Standort fuer die Karte */
        if (!strncasecmp(s, "position ", 9)) {
            double la = 0.0, lo = 0.0;
            if (sscanf(s + 9, "%lf/%lf", &la, &lo) == 2 ||
                sscanf(s + 9, "%lf,%lf", &la, &lo) == 2) {
                if (la >= -90.0 && la <= 90.0 && lo >= -180.0 && lo <= 180.0) {
                    flush_peer(&pp); flush_data(&pd); block = B_NONE;
                    pthread_mutex_lock(&g.cfg_lock);
                    g.cfg.has_pos = 1;
                    g.cfg.pos_lat = la;
                    g.cfg.pos_lon = lo;
                    pthread_mutex_unlock(&g.cfg_lock);
                }
            }
            continue;
        }
        /* buffer-age <sek>: so lange darf ein Paket auf einen Endpunkt
         * warten, danach wird es verworfen (0 = nie). */
        if (!strncasecmp(s, "buffer-age ", 11) && sscanf(s + 11, "%u", &u) == 1) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            pthread_mutex_lock(&g.cfg_lock);
            g.cfg.buffer_age = (int)u;
            pthread_mutex_unlock(&g.cfg_lock);
            continue;
        }
        if (!strncasecmp(s, "max-hops ", 9) && sscanf(s + 9, "%u", &u) == 1) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            g.cfg.max_hops = (int)u;
            continue;
        }
        if (!strncasecmp(s, "max-age ", 8) && sscanf(s + 8, "%u", &u) == 1) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            g.cfg.max_age = (int)u;
            continue;
        }
        if (!strncasecmp(s, "cache-ttl ", 10) && sscanf(s + 10, "%u", &u) == 1) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            g.cfg.cache_ttl = (int)u;
            continue;
        }
        if ((!strncasecmp(s, "adv-interval ", 13) && sscanf(s + 13, "%u", &u) == 1) ||
            (!strncasecmp(s, "routing-heartbeat ", 18) && sscanf(s + 18, "%u", &u) == 1) ||
            (!strncasecmp(s, "route-interval ", 15) && sscanf(s + 15, "%u", &u) == 1)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            g.cfg.adv_interval = (int)u;
            continue;
        }
        if (!strncasecmp(s, "route-timeout ", 14) && sscanf(s + 14, "%u", &u) == 1) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            g.cfg.route_timeout = (int)u;
            continue;
        }
        if (!strncasecmp(s, "enable secret ", 14)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            snprintf(g.cfg.enable_secret, sizeof(g.cfg.enable_secret),
                     "%s", trim(s + 14));
            continue;
        }
        if (!strncasecmp(s, "enable password ", 16)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            snprintf(g.cfg.enable_secret, sizeof(g.cfg.enable_secret),
                     "%s", trim(s + 16));
            continue;
        }
        if (!strncasecmp(s, "username ", 9)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            char name[32] = {0}, kind[16] = {0}, pass[64] = {0};
            if (sscanf(s + 9, "%31s %15s %63s", name, kind, pass) == 3 &&
                (!strcasecmp(kind, "secret") || !strcasecmp(kind, "password")))
                cfg_add_user(name, pass);
            else
                dr_log("config: invalid username line '%s'", s);
            continue;
        }
        if (!strncasecmp(s, "no username ", 12)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            cfg_del_user(trim(s + 12));
            continue;
        }
        if (!strncasecmp(s, "line vty", 8) || !strncasecmp(s, "local type ", 11) ||
            !strncasecmp(s, "deliver ", 8) || !strncasecmp(s, "route ", 6)) {
            flush_peer(&pp); flush_data(&pd); block = B_NONE;
            dr_log("config: obsolete line ignored: '%s'", s);
            continue;
        }
        if (!strncasecmp(s, "interface ", 10)) {
            flush_peer(&pp); flush_data(&pd);
            if (sscanf(s + 10, "%63s", a) != 1)
                continue;
            unsigned int n = 0;
            char extra = 0;
            if (!strcasecmp(a, "telnet")) {
                block = B_TELNET;
            } else if (!strcasecmp(a, "http") || !strcasecmp(a, "web")) {
                /* block present without 'port' -> default 8000 + Typ */
                if (!g.cfg.web_port)
                    g.cfg.web_port = DR_WEB_DEFAULT_PORT;
                block = B_WEB;
            } else if (sscanf(a, "data%u%c", &n, &extra) == 1 && n <= 999) {
                pd.used = 1;
                pd.timeout = 30;
                snprintf(pd.name, sizeof(pd.name), "data%u", n);
                block = B_DATA;
            } else if (sscanf(a, "peer%u%c", &n, &extra) == 1 && n <= 999) {
                pp.used = 1;
                snprintf(pp.name, sizeof(pp.name), "peer%u", n);
                block = B_PEER;
            } else {
                dr_log("config: unknown interface %s", a);
                block = B_NONE;
            }
            continue;
        }

        switch (block) {
        case B_TELNET:
            if (!strncasecmp(s, "port ", 5) && sscanf(s + 5, "%u", &u) == 1 && u <= 65535)
                g.cfg.telnet_port = (uint16_t)u;
            else
                dr_log("config: telnet: unknown '%s'", s);
            break;
        case B_WEB:
            if (!strncasecmp(s, "port ", 5) && sscanf(s + 5, "%u", &u) == 1 && u <= 65535)
                g.cfg.web_port = (uint16_t)u;
            else if (!strcasecmp(s, "shutdown") || !strcasecmp(s, "disable"))
                g.cfg.web_port = 0;
            else
                dr_log("config: http: unknown '%s'", s);
            break;
        case B_DATA:
            if (!strncasecmp(s, "name ", 5))
                snprintf(pd.label, sizeof(pd.label), "%s", trim(s + 5));
            else if (!strncasecmp(s, "description ", 12))
                snprintf(pd.label, sizeof(pd.label), "%s", trim(s + 12));
            else if (!strncasecmp(s, "port ", 5) && sscanf(s + 5, "%u", &u) == 1 && u <= 65535)
                pd.port = (uint16_t)u;
            else if (!strncasecmp(s, "maxconnect ", 11) && sscanf(s + 11, "%u", &u) == 1)
                pd.max_connect = (int)u;
            else if (!strcasecmp(s, "announce-routes") ||
                     !strcasecmp(s, "routing-announce"))
                pd.no_announce = 0;
            else if (!strcasecmp(s, "no announce-routes") ||
                     !strcasecmp(s, "no routing-announce"))
                pd.no_announce = 1;
            else if (!strncasecmp(s, "timeout ", 8) && sscanf(s + 8, "%u", &u) == 1) {
                pd.timeout = (int)u;
                pd.timeout_set = 1;
            } else if (!strncasecmp(s, "remote ", 7)) {
                char spec[64] = {0};
                if (sscanf(s + 7, "%63s", spec) == 1) {
                    char *colon = strrchr(spec, ':');
                    if (colon) {
                        *colon = '\0';
                        snprintf(pd.remote_addr, sizeof(pd.remote_addr),
                                 "%s", spec);
                        pd.remote_port = (uint16_t)atoi(colon + 1);
                    }
                }
            }
            else if (!strncasecmp(s, "protocol ", 9)) {
                b[0] = 0;
                sscanf(s + 9, "%63s", b);
                if (!strcasecmp(b, "tcp"))
                    pd.protocol = DR_TCP;
                else if (!strcasecmp(b, "udp"))
                    pd.protocol = DR_UDP;
            } else if (!strncasecmp(s, "permit ", 7))
                add_permit(pd.filter, &pd.filter_active, s + 7);
            else if (!strncasecmp(s, "filter ", 7))
                add_permit(pd.filter, &pd.filter_active, s + 7);
            else
                dr_log("config: data %s: unknown '%s'", pd.name, s);
            break;
        case B_PEER:
            if (!strncasecmp(s, "name ", 5))
                snprintf(pp.label, sizeof(pp.label), "%s", trim(s + 5));
            else if (!strncasecmp(s, "description ", 12))
                snprintf(pp.label, sizeof(pp.label), "%s", trim(s + 12));
            else if (!strncasecmp(s, "address ", 8))
                snprintf(pp.addr, sizeof(pp.addr), "%s", trim(s + 8));
            else if (!strncasecmp(s, "remote-port ", 12) && sscanf(s + 12, "%u", &u) == 1 && u <= 65535)
                pp.port = (uint16_t)u;
            else if (!strncasecmp(s, "port ", 5) && sscanf(s + 5, "%u", &u) == 1 && u <= 65535)
                pp.port = (uint16_t)u;
            else if (!strncasecmp(s, "local-port ", 11) && sscanf(s + 11, "%u", &u) == 1 && u <= 65535)
                pp.local_port = (uint16_t)u;
            else if (!strncasecmp(s, "protocol ", 9)) {
                b[0] = 0;
                sscanf(s + 9, "%63s", b);
                if (!strcasecmp(b, "tcp"))
                    pp.transport = DR_TCP;
                else if (!strcasecmp(b, "udp"))
                    pp.transport = DR_UDP;
            } else if (!strcasecmp(s, "passive"))
                pp.passive = 1;
            else if (!strcasecmp(s, "no passive"))
                pp.passive = 0;
            else if (!strcasecmp(s, "connector"))
                pp.connector = 1;
            else if (!strcasecmp(s, "no connector"))
                pp.connector = 0;
            else if (!strcasecmp(s, "announce-routes") ||
                     !strcasecmp(s, "routing-announce"))
                pp.no_announce = 0;
            else if (!strcasecmp(s, "no announce-routes") ||
                     !strcasecmp(s, "no routing-announce"))
                pp.no_announce = 1;
            else if (!strcasecmp(s, "accept-routes") ||
                     !strcasecmp(s, "routing-accept"))
                pp.no_accept = 0;
            else if (!strcasecmp(s, "no accept-routes") ||
                     !strcasecmp(s, "no routing-accept"))
                pp.no_accept = 1;
            else if (!strncasecmp(s, "permit ", 7))
                add_permit(pp.filter, &pp.filter_active, s + 7);
            else if (!strncasecmp(s, "filter ", 7))
                add_permit(pp.filter, &pp.filter_active, s + 7);
            else
                dr_log("config: peer %s: unknown '%s'", pp.name, s);
            break;
        default:
            dr_log("config: unknown line '%s'", s);
            break;
        }
    }

    flush_peer(&pp);
    flush_data(&pd);
    free(line);
    fclose(f);
    return 0;
}
