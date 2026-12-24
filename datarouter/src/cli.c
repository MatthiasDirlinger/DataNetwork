/*
 * cli.c - Cisco-IOS like command line interface on telnet
 */
#include "datarouter.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

enum cli_mode {
    M_LOGIN_USER = 0,
    M_LOGIN_PASS,
    M_EXEC,
    M_ENABLE_PASS,
    M_PRIV,
    M_CONFIG,
    M_CONFIG_PEER,
    M_IF_TELNET,
    M_IF_WEB,
    M_IF_PEERLINK,
    M_IF_LOCAL,
    M_LINE_VTY
};

struct cli {
    int      fd;
    enum cli_mode mode;
    char     line[1024];
    size_t   len;
    int      iac;
    int      iac_cmd;
    int      skip_lf;
    int      peer_idx;
    int      monitoring;
    struct dr_monitor_filter mon;
    int      auth_is_user;
    char     auth_secret[64];
    int      data_idx;
    int      escape_state;
    char     history[32][1024];
    int      history_count;
    int      history_index;
    char     history_saved[1024];
};

static void cli_write_raw(struct cli *c, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < len && c->fd >= 0) {
        ssize_t n = send(c->fd, p + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            c->fd = -1;
            return;
        }
        if (n == 0)
            break;
        off += (size_t)n;
    }
}

static void cli_out(struct cli *c, const char *s)
{
    cli_write_raw(c, s, strlen(s));
}

static void cli_printf(struct cli *c, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    cli_out(c, buf);
}

static void prompt(struct cli *c)
{
    pthread_mutex_lock(&g.cfg_lock);
    char host[64];
    snprintf(host, sizeof(host), "%s", g.cfg.hostname);
    pthread_mutex_unlock(&g.cfg_lock);

    switch (c->mode) {
    case M_LOGIN_USER: cli_out(c, "\r\nUsername: "); break;
    case M_LOGIN_PASS: cli_out(c, "Password: "); break;
    case M_ENABLE_PASS: cli_out(c, "Password: "); break;
    case M_EXEC: cli_printf(c, "%s> ", host); break;
    case M_PRIV: cli_printf(c, "%s# ", host); break;
    case M_CONFIG: cli_printf(c, "%s(config)# ", host); break;
    case M_CONFIG_PEER: cli_printf(c, "%s(config-if)# ", host); break;
    case M_IF_TELNET:
    case M_IF_WEB:
    case M_IF_PEERLINK:
    case M_IF_LOCAL: cli_printf(c, "%s(config-if)# ", host); break;
    case M_LINE_VTY: cli_printf(c, "%s(config-line)# ", host); break;
    }
}

static const char *const exec_commands[] = {
    "enable", "disable", "show", "help", "exit", "logout", "quit", NULL
};
static const char *const priv_commands[] = {
    "enable", "disable", "configure", "show", "send", "monitor", "clear",
    "write", "copy", "help", "exit", NULL
};
static const char *const config_commands[] = {
    "hostname", "router-id", "position", "max-hops", "max-age", "cache-ttl",
    "route-interval", "route-timeout", "interface", "username", "no",
    "enable", "exit", "end", "write", "help", NULL
};
static const char *const peer_commands[] = {
    "address", "local-port", "remote-port", "port", "protocol", "transport",
    "passive", "permit", "filter", "name", "description", "remote-id",
    "announce-routes", "accept-routes",
    "shutdown", "no", "exit", "end", "write", NULL
};
static const char *const data_commands[] = {
    "name", "description", "port", "remote", "protocol", "maxconnect", "timeout",
    "announce-routes",
    "permit", "filter", "no", "exit", "end", "write", NULL
};
static const char *const telnet_commands[] = {
    "port", "username", "secret", "enable-secret", "exit", "end", NULL
};
static const char *const line_commands[] = {
    "password", "login", "transport", "exec-timeout", "no", "exit", "end",
    NULL
};
static const char *const show_commands[] = {
    "version", "running-config", "interfaces", "peers", "routes", "cache",
    "statistics", "clock", NULL
};
static const char *const protocol_commands[] = { "tcp", "udp", NULL };
static const char *const terminal_commands[] = { "terminal", NULL };
static const char *const interface_commands[] = {
    "telnet", "http", "data", "peer", NULL
};

static void redraw_line(struct cli *c)
{
    cli_out(c, "\r\x1b[K");
    prompt(c);
    cli_write_raw(c, c->line, c->len);
}

static void history_add(struct cli *c, const char *line)
{
    if (!line || !*line)
        return;
    if (c->history_count > 0 &&
        !strcmp(c->history[c->history_count - 1], line))
        return;
    if (c->history_count == 32) {
        memmove(c->history[0], c->history[1], sizeof(c->history[0]) * 31);
        c->history_count--;
    }
    snprintf(c->history[c->history_count], sizeof(c->history[0]), "%s", line);
    c->history_count++;
    c->history_index = c->history_count;
}

static void history_previous(struct cli *c)
{
    if (c->history_count == 0)
        return;
    if (c->history_index == c->history_count)
        snprintf(c->history_saved, sizeof(c->history_saved), "%s", c->line);
    if (c->history_index > 0)
        c->history_index--;
    snprintf(c->line, sizeof(c->line), "%s",
             c->history[c->history_index]);
    c->len = strlen(c->line);
    redraw_line(c);
}

static void history_next(struct cli *c)
{
    if (c->history_count == 0 || c->history_index >= c->history_count)
        return;
    c->history_index++;
    if (c->history_index == c->history_count)
        snprintf(c->line, sizeof(c->line), "%s", c->history_saved);
    else
        snprintf(c->line, sizeof(c->line), "%s",
                 c->history[c->history_index]);
    c->len = strlen(c->line);
    redraw_line(c);
}

static const char *const *completion_table(struct cli *c, int token_index,
                                           const char *first_token,
                                           int *count)
{
    const char *const *table = NULL;
    if (token_index == 0) {
        switch (c->mode) {
        case M_EXEC: table = exec_commands; break;
        case M_PRIV: table = priv_commands; break;
        case M_CONFIG: table = config_commands; break;
        case M_CONFIG_PEER: table = peer_commands; break;
        case M_IF_LOCAL: table = data_commands; break;
        case M_IF_TELNET: table = telnet_commands; break;
        case M_LINE_VTY: table = line_commands; break;
        default: table = NULL; break;
        }
    } else if (first_token && !strcasecmp(first_token, "show") &&
               token_index == 1) {
        table = show_commands;
    } else if (first_token && !strcasecmp(first_token, "configure") &&
               token_index == 1) {
        table = terminal_commands;
    } else if (first_token && !strcasecmp(first_token, "interface") &&
               token_index == 1) {
        table = interface_commands;
    } else if (first_token && token_index == 1 &&
               (!strcasecmp(first_token, "protocol") ||
                !strcasecmp(first_token, "transport"))) {
        table = protocol_commands;
    }

    *count = 0;
    if (table)
        while (table[*count])
            (*count)++;
    return table;
}

static void replace_token(struct cli *c, size_t token_start,
                          const char *replacement, int add_space)
{
    char new_line[1024];
    size_t used = token_start;
    if (used > sizeof(new_line) - 1)
        used = sizeof(new_line) - 1;
    memcpy(new_line, c->line, used);
    snprintf(new_line + used, sizeof(new_line) - used, "%s%s",
             replacement, add_space ? " " : "");
    snprintf(c->line, sizeof(c->line), "%s", new_line);
    c->len = strlen(c->line);
    redraw_line(c);
}

static void complete_line(struct cli *c)
{
    size_t token_start = c->len;
    while (token_start > 0 && c->line[token_start - 1] != ' ')
        token_start--;
    char first_token[64] = {0};
    int token_index = 0;
    int seen_token = 0;
    size_t scan = 0;
    while (scan < c->len) {
        while (scan < c->len && c->line[scan] == ' ')
            scan++;
        if (scan >= c->len)
            break;
        size_t start = scan;
        while (scan < c->len && c->line[scan] != ' ')
            scan++;
        if (!seen_token) {
            size_t length = scan - start;
            if (length >= sizeof(first_token))
                length = sizeof(first_token) - 1;
            memcpy(first_token, c->line + start, length);
            first_token[length] = '\0';
            seen_token = 1;
        }
        if (start < token_start)
            token_index++;
        else
            break;
    }

    int table_count = 0;
    const char *const *table = completion_table(c, token_index, first_token,
                                                &table_count);
    if (!table)
        return;

    const char *prefix = c->line + token_start;
    size_t prefix_len = c->len - token_start;
    const char *first_match = NULL;
    int matches = 0;
    char common[128] = {0};
    size_t common_len = 0;

    for (int i = 0; i < table_count; i++) {
        if (strncasecmp(table[i], prefix, prefix_len) != 0)
            continue;
        if (!first_match) {
            first_match = table[i];
            snprintf(common, sizeof(common), "%s", table[i]);
            common_len = strlen(common);
        } else {
            matches++;
            size_t j = 0;
            while (j < common_len && common[j] == table[i][j])
                j++;
            common_len = j;
            common[j] = '\0';
        }
    }
    if (!first_match)
        return;
    if (matches == 0) {
        replace_token(c, token_start, first_match, 1);
        return;
    }
    if (common_len > prefix_len) {
        char partial[128];
        snprintf(partial, sizeof(partial), "%.*s", (int)common_len, common);
        replace_token(c, token_start, partial, 0);
        return;
    }

    cli_out(c, "\r\n");
    for (int i = 0; i < table_count; i++) {
        if (strncasecmp(table[i], prefix, prefix_len) != 0)
            continue;
        cli_out(c, table[i]);
        cli_out(c, "  ");
    }
    cli_out(c, "\r\n");
    redraw_line(c);
}

static int split_args(char *line, char **argv, int max)
{
    int argc = 0;
    char *p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        if (argc >= max)
            break;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (*p)
            *p++ = '\0';
    }
    return argc;
}

static char *next_token(char **sp)
{
    char *p = *sp;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        *sp = p;
        return NULL;
    }
    char *start = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (*p)
        *p++ = '\0';
    *sp = p;
    return start;
}

static int parse_u8(const char *s, uint8_t *out)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!s || *s == '\0' || *end != '\0' || v < 0 || v > 255)
        return -1;
    *out = (uint8_t)v;
    return 0;
}

static int parse_u16(const char *s, uint16_t *out)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!s || *s == '\0' || *end != '\0' || v < 0 || v > 65535)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (!s || *s == '\0' || *end != '\0' || v == 0)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (!s || *s == '\0' || *end != '\0' || errno != 0)
        return -1;
    *out = (uint64_t)v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* show commands                                                       */
/* ------------------------------------------------------------------ */

static void show_version(struct cli *c)
{
    time_t up = time(NULL) - g.stats.started;
    cli_printf(c, "datarouter version %s (built %s %s)\r\n",
               DR_SOFTWARE_VERSION, __DATE__, __TIME__);
    cli_printf(c, "hostname %s  router-id %u\r\n",
               g.cfg.hostname, g.cfg.router_id);
    cli_printf(c, "uptime %ld seconds\r\n", (long)up);
    cli_printf(c, "telnet port %u  route-interval %d  route-timeout %d\r\n",
               g.cfg.telnet_port, g.cfg.adv_interval, g.cfg.route_timeout);
}

static void show_interfaces(struct cli *c)
{
    cli_printf(c,
        "%-14s %-5s %-5s %-5s %-10s %-24s %-40s %8s %8s\r\n",
        "Interface", "Proto", "Port", "Local", "State", "Remote",
        "Client", "RX", "TX");
    cli_printf(c, "%-14s %-5s %-5u %-5s %-10s %-24s %-40s %8llu %8llu\r\n",
               "telnet", "tcp", g.cfg.telnet_port, "-",
               g.telnet_fd >= 0 ? "up" : "down", "-", "-", 0ull, 0ull);
    if (g.cfg.web_port)
        cli_printf(c, "%-14s %-5s %-5u %-5s %-10s %-24s %-40s %8llu %8llu\r\n",
                   "http", "tcp", g.cfg.web_port, "-",
                   g.web_fd >= 0 ? "up" : "down", "-", "web api", 0ull, 0ull);

    pthread_mutex_lock(&g.data_lock);
    for (int i = 0; i < DR_MAX_DATA; i++) {
        struct dr_data_if *d = &g.data[i];
        if (!d->used)
            continue;

        pthread_mutex_lock(&d->lock);
        char state[32];
        int interface_up = d->remote_addr[0]
            ? (d->endpoint_count > 0) : (d->listen_fd >= 0);
        snprintf(state, sizeof(state), "%s (%d eps)",
                 interface_up ? "up" : "down", d->endpoint_count);
        cli_printf(c, "%-14s %-5s %-5u %-5s %-10s %-24s %-40s %8llu %8llu\r\n",
                   d->name, d->protocol == DR_TCP ? "tcp" : "udp", d->port,
                   "-", state, d->label[0] ? d->label : "-", "-",
                   (unsigned long long)d->rx_packets,
                   (unsigned long long)d->tx_packets);

        for (struct data_endpoint *endpoint = d->endpoints; endpoint;
             endpoint = endpoint->next) {
            char endpoint_name[32];
            char remote[64] = "-";
            snprintf(endpoint_name, sizeof(endpoint_name), "%s:%d",
                     d->name, endpoint->id);
            if (endpoint->tcp_fd >= 0) {
                struct sockaddr_in peer_address;
                socklen_t peer_length = sizeof(peer_address);
                if (getpeername(endpoint->tcp_fd,
                                (struct sockaddr *)&peer_address,
                                &peer_length) == 0) {
                    char ip[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &peer_address.sin_addr, ip, sizeof(ip));
                    snprintf(remote, sizeof(remote), "%s:%u", ip,
                             ntohs(peer_address.sin_port));
                }
            } else {
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &endpoint->udp_address.sin_addr, ip,
                          sizeof(ip));
                snprintf(remote, sizeof(remote), "%s:%u", ip,
                         ntohs(endpoint->udp_address.sin_port));
            }
            cli_printf(c,
                "%-14s %-5s %-5u %-5s %-10s %-24s %-40s %8llu %8llu\r\n",
                endpoint_name, d->protocol == DR_TCP ? "tcp" : "udp",
                d->port, "-",
                endpoint->tcp_fd >= 0 ? "connected" : "learned",
                remote, endpoint->client[0] ? endpoint->client : "-",
                (unsigned long long)endpoint->rx_packets,
                (unsigned long long)endpoint->tx_packets);
        }
        pthread_mutex_unlock(&d->lock);
    }
    pthread_mutex_unlock(&g.data_lock);

    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        char local_port[8];
        if (p->local_port)
            snprintf(local_port, sizeof(local_port), "%u", p->local_port);
        else
            snprintf(local_port, sizeof(local_port), "-");

        pthread_mutex_lock(&p->lock);
        char state[40];
        if (p->transport == DR_UDP)
            snprintf(state, sizeof(state), "%s",
                     p->sa_valid ? "connected" : "down");
        else
            snprintf(state, sizeof(state), "%s",
                     p->connected ? "connected" :
                     (p->passive ? "passive" : "down"));
        char remote[64];
        if (p->remote_ip[0])
            snprintf(remote, sizeof(remote), "%s:%u", p->remote_ip,
                     p->remote_port);
        else if (p->addr[0])
            snprintf(remote, sizeof(remote), "%s:%u", p->addr, p->port);
        else
            snprintf(remote, sizeof(remote), "-");
        if (p->label[0]) {
            size_t used = strlen(remote);
            snprintf(remote + used, sizeof(remote) - used, " %s", p->label);
        }
        cli_printf(c, "%-14s %-5s %-5u %-5s %-10s %-24s %-40s %8llu %8llu\r\n",
                   p->name, p->transport == DR_TCP ? "tcp" : "udp",
                   p->port, local_port, state, remote,
                   p->client[0] ? p->client : "-",
                   (unsigned long long)p->rx_packets,
                   (unsigned long long)p->tx_packets);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&g.peer_lock);

    cli_printf(c, "router-id       %u\r\n", g.cfg.router_id);
    cli_printf(c, "max-hops        %d\r\n", g.cfg.max_hops);
    cli_printf(c, "max-age         %d s\r\n", g.cfg.max_age);
    cli_printf(c, "cache-ttl       %d s\r\n", g.cfg.cache_ttl);
    cli_printf(c, "route-timeout   %d s\r\n", g.cfg.route_timeout);
    cli_printf(c, "route-interval  %d s\r\n", g.cfg.adv_interval);
}

static void __attribute__((unused)) show_peers(struct cli *c)
{
    cli_printf(c, "%-12s %-16s %-16s %-5s %-5s %-5s %-10s %-8s %8s %8s\r\n",
               "Peer", "Name", "Address", "Port", "Local", "Type", "State",
               "Filter", "RX", "TX");
    pthread_mutex_lock(&g.peer_lock);
    for (int i = 0; i < DR_MAX_PEERS; i++) {
        struct dr_peer *p = &g.peers[i];
        if (!p->used)
            continue;
        const char *state;
        if (p->transport == DR_TCP)
            state = p->connected ? "connected" :
                    (p->passive ? "passive" : "down");
        else
            state = p->sa_valid ? "udp" : "down";
        pthread_mutex_lock(&p->lock);
        int active = p->filter_active;
        int types = 0;
        if (active)
            for (int t = 0; t < 256; t++)
                if (p->filter[t >> 3] & (1u << (t & 7)))
                    types++;
        pthread_mutex_unlock(&p->lock);
        char filt[16];
        if (active)
            snprintf(filt, sizeof(filt), "%d", types);
        else
            snprintf(filt, sizeof(filt), "all");
        char lport[8];
        if (p->local_port)
            snprintf(lport, sizeof(lport), "%u", p->local_port);
        else
            snprintf(lport, sizeof(lport), "-");
        cli_printf(c, "%-12s %-16s %-16s %-5u %-5s %-5s %-10s %-8s %8llu %8llu\r\n",
                   p->name, p->label[0] ? p->label : "-",
                   p->addr[0] ? p->addr : "-", p->port,
                   lport,
                   p->transport == DR_TCP ? "tcp" :
                   p->transport == DR_UDP ? "udp" : "-",
                   state, filt,
                   (unsigned long long)p->rx_packets,
                   (unsigned long long)p->tx_packets);
    }
    pthread_mutex_unlock(&g.peer_lock);
}

static void show_routes(struct cli *c)
{
    struct dr_route rt[DR_MAX_ROUTES];
    int n = route_list(rt, DR_MAX_ROUTES);
    cli_printf(c, "%-8s %-10s %-12s %-6s %-6s\r\n",
               "Type", "Kind", "Peer", "Metric", "Age");
    for (int i = 0; i < n; i++) {
        char type[16];
        if (rt[i].is_default)
            snprintf(type, sizeof(type), "default");
        else
            snprintf(type, sizeof(type), "%u", rt[i].type);
        cli_printf(c, "%-8s %-10s %-12s %-6u %-6ld\r\n",
                   type, rt[i].dynamic ? "dynamic" : "static",
                   rt[i].peer, rt[i].metric,
                   (long)(time(NULL) - rt[i].updated));
    }
    struct dr_dst_route destinations[DR_MAX_DST_ROUTES];
    int destination_count = dst_route_list(destinations, DR_MAX_DST_ROUTES);
    if (destination_count) {
        cli_printf(c, "\r\n%-18s %-5s %-10s %-26s %-6s %-6s\r\n",
                   "Dst-ID", "Type", "Kind", "Via/Peer", "Metric", "Age");
        int shown = destination_count < 100 ? destination_count : 100;
        for (int i = 0; i < shown; i++) {
            char id[24];
            snprintf(id, sizeof(id), "0x%016llx",
                     (unsigned long long)destinations[i].dst_id);
            char dst_type[8];
            if (destinations[i].type)
                snprintf(dst_type, sizeof(dst_type), "%u",
                         destinations[i].type);
            else
                snprintf(dst_type, sizeof(dst_type), "any");
            cli_printf(c, "%-18s %-5s %-10s %-26s %-6u %-6ld\r\n",
                       id, dst_type,
                       destinations[i].local
                           ? (destinations[i].via[0] ? "data" : "local")
                           : "peer",
                       destinations[i].local
                           ? (destinations[i].via[0] ? destinations[i].via : "-")
                           : destinations[i].peer,
                       destinations[i].metric,
                       (long)(time(NULL) - destinations[i].updated));
        }
        if (destination_count > shown)
            cli_printf(c, "... %d more destinations\r\n",
                       destination_count - shown);
    }
    if (!n && !destination_count)
        cli_printf(c, "No routes.\r\n");
}

static void show_cache(struct cli *c)
{
    cli_printf(c, "Loop cache: %d entries used of %d, ttl %d s\r\n",
               cache_count(), DR_CACHE_SIZE, g.cfg.cache_ttl);
}

static void show_statistics(struct cli *c)
{
    cli_printf(c, "rx packets       %llu\r\n", (unsigned long long)g.stats.rx_packets);
    cli_printf(c, "tx packets       %llu\r\n", (unsigned long long)g.stats.tx_packets);
    cli_printf(c, "forwarded        %llu\r\n", (unsigned long long)g.stats.forwarded);
    cli_printf(c, "delivered local  %llu\r\n", (unsigned long long)g.stats.delivered);
    cli_printf(c, "injected local   %llu\r\n", (unsigned long long)g.stats.injected);
    cli_printf(c, "routing info rx  %llu\r\n", (unsigned long long)g.stats.routing_rx);
    cli_printf(c, "routing info tx  %llu\r\n", (unsigned long long)g.stats.routing_tx);
    cli_printf(c, "heartbeats       %llu\r\n", (unsigned long long)g.stats.heartbeats);
    cli_printf(c, "dropped loop     %llu\r\n", (unsigned long long)g.stats.dropped_loop);
    cli_printf(c, "dropped hop      %llu\r\n", (unsigned long long)g.stats.dropped_hop);
    cli_printf(c, "dropped old      %llu\r\n", (unsigned long long)g.stats.dropped_old);
    cli_printf(c, "dropped reserved %llu\r\n", (unsigned long long)g.stats.dropped_reserved);
    cli_printf(c, "dropped malformed %llu\r\n", (unsigned long long)g.stats.dropped_malformed);
    cli_printf(c, "dropped no route %llu\r\n", (unsigned long long)g.stats.dropped_noroute);
}

static int cmd_show(struct cli *c, int argc, char **argv)
{
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }

    if (!strcasecmp(argv[1], "version"))
        show_version(c);
    else if (!strcasecmp(argv[1], "running-config") ||
             !strcasecmp(argv[1], "run"))
        config_print_fd(c->fd);
    else if (!strcasecmp(argv[1], "interfaces"))
        show_interfaces(c);
    else if (!strcasecmp(argv[1], "peers") ||
             !strcasecmp(argv[1], "peer"))
        show_interfaces(c);
    else if (!strcasecmp(argv[1], "routes") ||
             !strcasecmp(argv[1], "route") ||
             !strcasecmp(argv[1], "ip"))
        show_routes(c);
    else if (!strcasecmp(argv[1], "cache"))
        show_cache(c);
    else if (!strcasecmp(argv[1], "statistics") ||
             !strcasecmp(argv[1], "stats"))
        show_statistics(c);
    else if (!strcasecmp(argv[1], "clock"))
        cli_printf(c, "%s", ctime(&(time_t){ time(NULL) }));
    else
        cli_out(c, "% Invalid show command.\r\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* send / clear                                                        */
/* ------------------------------------------------------------------ */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int cmd_send(struct cli *c, char *line)
{
    char *p = line;
    next_token(&p); /* send */
    char *tok = next_token(&p);
    int hex = 0;
    if (tok && !strcasecmp(tok, "hex")) {
        hex = 1;
        tok = next_token(&p);
    }
    if (!tok) {
        cli_out(c, "% Usage: send [hex] <type> <payload>\r\n");
        return 0;
    }
    uint8_t type;
    if (parse_u8(tok, &type) != 0 || type <= DR_TYPE_ROUTING) {
        cli_out(c, "% Invalid data type (5-255).\r\n");
        return 0;
    }

    while (*p == ' ' || *p == '\t')
        p++;

    uint8_t payload[DR_MAX_PAYLOAD];
    size_t plen = 0;

    if (hex) {
        for (char *q = p; *q; q++) {
            if (*q == ' ' || *q == '\t')
                continue;
            int hi = hexval((unsigned char)*q);
            if (hi < 0) {
                cli_out(c, "% Invalid hex digit.\r\n");
                return 0;
            }
            q++;
            while (*q == ' ' || *q == '\t')
                q++;
            if (!*q) {
                cli_out(c, "% Odd number of hex digits.\r\n");
                return 0;
            }
            int lo = hexval((unsigned char)*q);
            if (lo < 0) {
                cli_out(c, "% Invalid hex digit.\r\n");
                return 0;
            }
            if (plen < sizeof(payload))
                payload[plen++] = (uint8_t)((hi << 4) | lo);
        }
    } else {
        size_t n = strlen(p);
        while (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
            p++;
            n -= 2;
        }
        if (n > sizeof(payload))
            n = sizeof(payload);
        memcpy(payload, p, n);
        plen = n;
    }

    int rc = router_inject(type, payload, plen);
    if (rc == 0)
        cli_printf(c, "Sent type %u, %zu bytes.\r\n", type, plen);
    else
        cli_out(c, "% Packet could not be sent (no route?).\r\n");
    return 0;
}

static int cmd_clear(struct cli *c, int argc, char **argv)
{
    if (argc < 2) {
        cli_out(c, "% Usage: clear cache|counters\r\n");
        return 0;
    }
    if (!strcasecmp(argv[1], "cache")) {
        cache_clear();
        cli_out(c, "Loop cache cleared.\r\n");
    } else if (!strcasecmp(argv[1], "counters") ||
               !strcasecmp(argv[1], "statistics")) {
        pthread_mutex_lock(&g.stats_lock);
        memset(&g.stats, 0, sizeof(g.stats));
        g.stats.started = time(NULL);
        pthread_mutex_unlock(&g.stats_lock);
        cli_out(c, "Counters cleared.\r\n");
    } else {
        cli_out(c, "% Invalid clear command.\r\n");
    }
    return 0;
}

static int cmd_monitor(struct cli *c, char *line)
{
    char *p = line;
    next_token(&p); /* monitor */
    char *tok = next_token(&p);

    if (!tok || !strcasecmp(tok, "all")) {
        memset(&c->mon, 0, sizeof(c->mon));
        c->monitoring = 1;
        if (monitor_update(c->fd, &c->mon) != 0) {
            cli_out(c, "% Monitor table full.\r\n");
            c->monitoring = 0;
            return 0;
        }
        cli_out(c, "Monitoring all packets.\r\n");
        return 0;
    }
    if (!strcasecmp(tok, "off") || !strcasecmp(tok, "stop")) {
        monitor_remove(c->fd);
        c->monitoring = 0;
        memset(&c->mon, 0, sizeof(c->mon));
        cli_out(c, "Monitoring stopped.\r\n");
        return 0;
    }
    if (!strcasecmp(tok, "status")) {
        cli_printf(c, "Monitor: %s\r\n", c->monitoring ? "active" : "inactive");
        if (c->mon.have_type)
            cli_printf(c, "  type %u\r\n", c->mon.type);
        if (c->mon.have_src)
            cli_printf(c, "  src  0x%016llx\r\n", (unsigned long long)c->mon.src);
        if (c->mon.have_dst)
            cli_printf(c, "  dst  0x%016llx\r\n", (unsigned long long)c->mon.dst);
        if (c->mon.peer[0])
            cli_printf(c, "  peer %s\r\n", c->mon.peer);
        if (c->mon.text[0])
            cli_printf(c, "  text %s\r\n", c->mon.text);
        return 0;
    }
    if (!strcasecmp(tok, "reset")) {
        memset(&c->mon, 0, sizeof(c->mon));
        if (c->monitoring)
            monitor_update(c->fd, &c->mon);
        cli_out(c, "Monitor filters cleared.\r\n");
        return 0;
    }

    if (!strcasecmp(tok, "type")) {
        tok = next_token(&p);
        uint8_t type;
        if (!tok || parse_u8(tok, &type) != 0) {
            cli_out(c, "% Usage: monitor type <0-255>\r\n");
            return 0;
        }
        c->mon.have_type = 1;
        c->mon.type = type;
    } else if (!strcasecmp(tok, "src") || !strcasecmp(tok, "dst")) {
        int is_src = !strcasecmp(tok, "src");
        tok = next_token(&p);
        uint64_t id;
        if (!tok || parse_u64(tok, &id) != 0) {
            cli_out(c, "% Usage: monitor src|dst <id> (decimal or 0x...)\r\n");
            return 0;
        }
        if (is_src) {
            c->mon.have_src = 1;
            c->mon.src = id;
        } else {
            c->mon.have_dst = 1;
            c->mon.dst = id;
        }
    } else if (!strcasecmp(tok, "peer")) {
        tok = next_token(&p);
        if (!tok) {
            cli_out(c, "% Usage: monitor peer <name>\r\n");
            return 0;
        }
        snprintf(c->mon.peer, sizeof(c->mon.peer), "%s", tok);
    } else if (!strcasecmp(tok, "text")) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p) {
            cli_out(c, "% Usage: monitor text <string>\r\n");
            return 0;
        }
        snprintf(c->mon.text, sizeof(c->mon.text), "%s", p);
    } else {
        cli_out(c, "% Usage: monitor [all|off|status|reset|type N|src ID|dst ID|peer P|text S]\r\n");
        return 0;
    }

    c->monitoring = 1;
    if (monitor_update(c->fd, &c->mon) != 0) {
        cli_out(c, "% Monitor table full.\r\n");
        c->monitoring = 0;
        return 0;
    }
    cli_out(c, "Monitor active.\r\n");
    return 0;
}

static void help(struct cli *c, int priv)
{
    cli_out(c, "Commands:\r\n");
    cli_out(c, "  enable\r\n");
    cli_out(c, "  disable\r\n");
    if (priv) {
        cli_out(c, "  configure terminal\r\n");
        cli_out(c, "  write memory\r\n");
        cli_out(c, "  send [hex] <type> <payload>\r\n");
        cli_out(c, "  monitor [all|off|status|type N|src ID|dst ID|peer P|text S]\r\n");
        cli_out(c, "  clear cache|counters\r\n");
    }
    cli_out(c, "  show version|interfaces|peers|routes|cache|statistics|clock\r\n");
    cli_out(c, "  show running-config\r\n");
    cli_out(c, "  exit\r\n");
}

/* ------------------------------------------------------------------ */
/* exec / privileged commands                                          */
/* ------------------------------------------------------------------ */

static int exec_command(struct cli *c, char *line, int priv)
{
    if (!strncasecmp(line, "monitor", 7) &&
        (line[7] == ' ' || line[7] == '\t' || line[7] == '\0')) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        return cmd_monitor(c, line);
    }
    if (!strncasecmp(line, "no monitor", 10) &&
        (line[10] == ' ' || line[10] == '\t' || line[10] == '\0')) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        monitor_remove(c->fd);
        c->monitoring = 0;
        memset(&c->mon, 0, sizeof(c->mon));
        cli_out(c, "Monitoring stopped.\r\n");
        return 0;
    }

    /* send is parsed before tokenizing because it carries free-form payload */
    if (!strncasecmp(line, "send", 4) &&
        (line[4] == ' ' || line[4] == '\t' || line[4] == '\0')) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        return cmd_send(c, line);
    }

    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;

    if (!strcasecmp(argv[0], "enable")) {
        if (priv) {
            cli_out(c, "% Already in privileged mode.\r\n");
        } else if (g.cfg.enable_secret[0]) {
            c->mode = M_ENABLE_PASS;
        } else {
            c->mode = M_PRIV;
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "disable")) {
        if (priv) {
            c->mode = M_EXEC;
        } else {
            cli_out(c, "% Not in privileged mode.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "configure")) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        if (argc >= 2 && (!strcasecmp(argv[1], "terminal") ||
                          !strcasecmp(argv[1], "t"))) {
            c->mode = M_CONFIG;
        } else {
            cli_out(c, "% Usage: configure terminal\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "show"))
        return cmd_show(c, argc, argv);
    if (!strcasecmp(argv[0], "send")) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        return cmd_send(c, line);
    }
    if (!strcasecmp(argv[0], "clear")) {
        if (!priv) {
            cli_out(c, "% Invalid input.\r\n");
            return 0;
        }
        return cmd_clear(c, argc, argv);
    }
    if (!strcasecmp(argv[0], "write") ||
        (!strcasecmp(argv[0], "copy") && argc >= 2)) {
        if (config_save() == 0)
            cli_out(c, "Configuration saved.\r\n");
        else
            cli_out(c, "% Save failed.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "help") || !strcmp(argv[0], "?")) {
        help(c, priv);
        return 0;
    }
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "logout") ||
        !strcasecmp(argv[0], "quit")) {
        return -1;
    }

    cli_out(c, "% Invalid command.\r\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* configuration commands                                              */
/* ------------------------------------------------------------------ */

static void cfg_set_str(char *dst, size_t cap, const char *src)
{
    pthread_mutex_lock(&g.cfg_lock);
    snprintf(dst, cap, "%s", src);
    pthread_mutex_unlock(&g.cfg_lock);
}

static int config_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;

    if (!strcasecmp(argv[0], "help") || !strcmp(argv[0], "?")) {
        cli_out(c, "Configuration commands:\r\n");
        for (int i = 0; config_commands[i]; i++)
            cli_printf(c, "  %s\r\n", config_commands[i]);
        return 0;
    }
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        c->mode = M_PRIV;
        return 0;
    }
    if (!strcasecmp(argv[0], "write")) {
        if (config_save() == 0)
            cli_out(c, "Configuration saved.\r\n");
        else
            cli_out(c, "% Save failed.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "hostname") && argc >= 2) {
        cfg_set_str(g.cfg.hostname, sizeof(g.cfg.hostname), argv[1]);
        return 0;
    }
    if (!strcasecmp(argv[0], "position") && argc >= 2) {
        double la = 0.0, lo = 0.0;
        if ((sscanf(argv[1], "%lf/%lf", &la, &lo) == 2 ||
             sscanf(argv[1], "%lf,%lf", &la, &lo) == 2) &&
            la >= -90.0 && la <= 90.0 && lo >= -180.0 && lo <= 180.0) {
            pthread_mutex_lock(&g.cfg_lock);
            g.cfg.has_pos = 1;
            g.cfg.pos_lat = la;
            g.cfg.pos_lon = lo;
            pthread_mutex_unlock(&g.cfg_lock);
            cli_printf(c, "Position set to %.5f/%.5f.\r\n", la, lo);
        } else {
            cli_out(c, "% Usage: position <lat>/<lon> (z.B. 48.12345/15.67890)\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "position")) {
        pthread_mutex_lock(&g.cfg_lock);
        g.cfg.has_pos = 0;
        g.cfg.pos_lat = 0.0;
        g.cfg.pos_lon = 0.0;
        pthread_mutex_unlock(&g.cfg_lock);
        cli_out(c, "Position cleared.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "router-id") && argc >= 2) {
        uint32_t id;
        if (parse_u32(argv[1], &id) == 0)
            g.cfg.router_id = id;
        else
            cli_out(c, "% Invalid router-id.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "username") && argc >= 4 &&
        (!strcasecmp(argv[2], "secret") ||
         !strcasecmp(argv[2], "password"))) {
        if (cfg_add_user(argv[1], argv[3]) == 0)
            cli_printf(c, "User %s configured.\r\n", argv[1]);
        else
            cli_out(c, "% User table full.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 3 &&
        !strcasecmp(argv[1], "username")) {
        cfg_del_user(argv[2]);
        cli_out(c, "User removed.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "enable") && argc >= 3 &&
        (!strcasecmp(argv[1], "secret") ||
         !strcasecmp(argv[1], "password"))) {
        pthread_mutex_lock(&g.cfg_lock);
        snprintf(g.cfg.enable_secret, sizeof(g.cfg.enable_secret),
                 "%s", argv[2]);
        pthread_mutex_unlock(&g.cfg_lock);
        cli_out(c, "Enable secret set.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "line") && argc >= 2 &&
        !strcasecmp(argv[1], "vty")) {
        c->mode = M_LINE_VTY;
        return 0;
    }
    if (!strcasecmp(argv[0], "interface") && argc >= 2) {
        if (!strcasecmp(argv[1], "telnet")) {
            c->mode = M_IF_TELNET;
        } else if (!strcasecmp(argv[1], "http") || !strcasecmp(argv[1], "web")) {
            c->mode = M_IF_WEB;
        } else if (!strncasecmp(argv[1], "data", 4)) {
            unsigned int n = 0;
            char extra = 0;
            if (sscanf(argv[1] + 4, "%u%c", &n, &extra) != 1 || n > 999) {
                cli_out(c, "% Interface must be data0..data999.\r\n");
                return 0;
            }
            char iname[32];
            snprintf(iname, sizeof(iname), "data%u", n);
            int idx = data_if_find(iname);
            if (idx < 0)
                idx = data_if_upsert(iname, NULL, 0, 0);
            if (idx < 0) {
                cli_out(c, "% Data interface table full.\r\n");
                return 0;
            }
            c->data_idx = idx;
            c->mode = M_IF_LOCAL;
        } else if (!strncasecmp(argv[1], "peer", 4)) {
            unsigned int n = 0;
            char extra = 0;
            if (sscanf(argv[1] + 4, "%u%c", &n, &extra) != 1 || n > 999) {
                cli_out(c, "% Interface must be peer0..peer999.\r\n");
                return 0;
            }
            char iname[32];
            snprintf(iname, sizeof(iname), "peer%u", n);
            int idx = peer_find(iname);
            if (idx < 0)
                idx = peer_upsert(iname, "", 0, 0, 0);
            if (idx < 0) {
                cli_out(c, "% Peer table full.\r\n");
                return 0;
            }
            c->peer_idx = idx;
            c->mode = M_CONFIG_PEER;
        } else {
            cli_out(c, "% Unknown interface.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 3 &&
        !strcasecmp(argv[1], "interface")) {
        if (!strncasecmp(argv[2], "peer", 4))
            peer_remove(argv[2]);
        else if (!strncasecmp(argv[2], "data", 4))
            data_if_remove(argv[2]);
        else {
            cli_out(c, "% Interface cannot be removed.\r\n");
            return 0;
        }
        cli_out(c, "Interface removed.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "max-hops") && argc >= 2) {
        int v = atoi(argv[1]);
        if (v > 0 && v < 256) g.cfg.max_hops = v;
        else cli_out(c, "% Invalid value.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "max-age") && argc >= 2) {
        g.cfg.max_age = atoi(argv[1]);
        return 0;
    }
    if (!strcasecmp(argv[0], "cache-ttl") && argc >= 2) {
        int v = atoi(argv[1]);
        if (v > 0) g.cfg.cache_ttl = v;
        return 0;
    }
    if ((!strcasecmp(argv[0], "adv-interval") ||
         !strcasecmp(argv[0], "routing-heartbeat") ||
         !strcasecmp(argv[0], "route-interval")) && argc >= 2) {
        int v = atoi(argv[1]);
        if (v > 0) g.cfg.adv_interval = v;
        return 0;
    }
    if (!strcasecmp(argv[0], "route-timeout") && argc >= 2) {
        int v = atoi(argv[1]);
        if (v >= 0) g.cfg.route_timeout = v;
        else cli_out(c, "% Invalid value.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "route")) {
        cli_out(c, "% Routing is filter-based; use 'permit type N' inside a peer.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "route")) {
        cli_out(c, "% Routing is filter-based; use 'no permit type N' inside a peer.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "local") && argc >= 3 &&
        !strcasecmp(argv[1], "type")) {
        uint8_t type;
        if (parse_u8(argv[2], &type) != 0 || type <= DR_TYPE_ROUTING) {
            cli_out(c, "% Invalid data type (5-255).\r\n");
            return 0;
        }
        cfg_add_local(type);
        cli_printf(c, "Type %u terminated locally.\r\n", type);
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 4 &&
        !strcasecmp(argv[1], "local") && !strcasecmp(argv[2], "type")) {
        uint8_t type;
        if (parse_u8(argv[3], &type) == 0)
            cfg_del_local(type);
        cli_out(c, "Local type removed.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "deliver") && argc >= 3) {
        uint16_t port;
        if (parse_u16(argv[2], &port) != 0) {
            cli_out(c, "% Invalid port.\r\n");
            return 0;
        }
        pthread_mutex_lock(&g.cfg_lock);
        snprintf(g.cfg.deliver_addr, sizeof(g.cfg.deliver_addr), "%s", argv[1]);
        g.cfg.deliver_port = port;
        pthread_mutex_unlock(&g.cfg_lock);

        if (net_set_deliver(argv[1], port) == 0)
            cli_out(c, "Delivery endpoint set.\r\n");
        else
            cli_out(c, "% Cannot resolve address.\r\n");
        return 0;
    }

    cli_out(c, "% Invalid configuration command.\r\n");
    return 0;
}

static void print_peer_filter(struct cli *c, struct dr_peer *p)
{
    pthread_mutex_lock(&p->lock);
    if (!p->filter_active) {
        cli_out(c, "Filter: all types\r\n");
    } else {
        char line[1024];
        int off = snprintf(line, sizeof(line), "Filter:");
        for (int t = 5; t <= 255; t++) {
            if (p->filter[t >> 3] & (1u << (t & 7))) {
                int n = snprintf(line + off, sizeof(line) - (size_t)off,
                                 " %d", t);
                if (n < 0 || n >= (int)sizeof(line) - off)
                    break;
                off += n;
            }
        }
        cli_printf(c, "%s\r\n", line);
    }
    pthread_mutex_unlock(&p->lock);
}

static int config_peer_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;

    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        peer_apply(c->peer_idx);
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (!strcasecmp(argv[0], "write")) {
        config_save();
        cli_out(c, "Configuration saved.\r\n");
        return 0;
    }
    struct dr_peer *p = &g.peers[c->peer_idx];

    if (!strcasecmp(argv[0], "passive")) {
        p->passive = 1;
        cli_out(c, "Peer is passive (no outgoing connection).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "passive")) {
        p->passive = 0;
        cli_out(c, "Peer is active.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "connector")) {
        p->connector = 1;
        cli_out(c, "Peer uses raw data connector mode (no handshake).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "connector")) {
        p->connector = 0;
        cli_out(c, "Peer connector mode disabled.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "accept-routes")) {
        p->no_accept = 0;
        cli_out(c, "Routing information from this peer is accepted.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "accept-routes")) {
        p->no_accept = 1;
        cli_out(c, "Routing information from this peer is ignored.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "announce-routes")) {
        p->no_announce = 0;
        cli_out(c, "Routing information is sent to this peer.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "announce-routes")) {
        p->no_announce = 1;
        cli_out(c, "Routing information is not sent to this peer.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "permit")) {
        if (argc == 1) {
            print_peer_filter(c, p);
            return 0;
        }
        if (!strcasecmp(argv[1], "all")) {
            peer_filter_clear(p->name);
            cli_out(c, "Peer filter cleared (all types).\r\n");
            return 0;
        }
        if (!strcasecmp(argv[1], "type") && argc >= 3) {
            uint8_t type;
            if (parse_u8(argv[2], &type) != 0 || type <= DR_TYPE_ROUTING) {
                cli_out(c, "% Invalid data type (5-255).\r\n");
                return 0;
            }
            peer_filter_add(p->name, type);
            cli_printf(c, "Permit type %u.\r\n", type);
            return 0;
        }
        cli_out(c, "% Usage: permit all | permit type <5-255>\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "filter")) {
        print_peer_filter(c, p);
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 4 &&
        !strcasecmp(argv[1], "permit") && !strcasecmp(argv[2], "type")) {
        uint8_t type;
        if (parse_u8(argv[3], &type) == 0) {
            peer_filter_del(p->name, type);
            cli_printf(c, "Type %u no longer permitted.\r\n", type);
        }
        return 0;
    }
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }

    if (!strcasecmp(argv[0], "name") ||
        !strcasecmp(argv[0], "description")) {
        char text[64] = {0};
        size_t off = 0;
        for (int i = 1; i < argc; i++) {
            int n = snprintf(text + off, sizeof(text) - off, "%s%s",
                             i > 1 ? " " : "", argv[i]);
            if (n < 0 || (size_t)n >= sizeof(text) - off)
                break;
            off += (size_t)n;
        }
        snprintf(p->label, sizeof(p->label), "%s", text);
        cli_out(c, "Name set (applied on exit).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "address")) {
        peer_set_addr(c->peer_idx, argv[1]);
        return 0;
    }
    if (!strcasecmp(argv[0], "local-port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            p->local_port = port;
            cli_printf(c, "Local listen port set to %u (applied on exit).\r\n", port);
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "local-port")) {
        p->local_port = 0;
        cli_out(c, "Local listen port disabled (applied on exit).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "port") ||
        !strcasecmp(argv[0], "remote-port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            p->port = port;
            if (p->addr[0])
                peer_set_addr(c->peer_idx, p->addr);
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "transport") ||
        !strcasecmp(argv[0], "protocol")) {
        if (!strcasecmp(argv[1], "tcp"))
            p->transport = DR_TCP;
        else if (!strcasecmp(argv[1], "udp"))
            p->transport = DR_UDP;
        else
            cli_out(c, "% Transport must be tcp or udp.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "remote-id")) {
        uint32_t id;
        if (parse_u32(argv[1], &id) == 0)
            p->remote_id = id;
        return 0;
    }
    if (!strcasecmp(argv[0], "shutdown")) {
        peer_remove(p->name);
        cli_out(c, "Peer disabled.\r\n");
        return 0;
    }

    cli_out(c, "% Invalid peer command.\r\n");
    return 0;
}

static int if_web_command(struct cli *c, char *line)
{
    char *argv[8];
    int argc = split_args(line, argv, 8);
    if (argc == 0)
        return 0;
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (!strcasecmp(argv[0], "shutdown") || !strcasecmp(argv[0], "disable")) {
        /* port 0 turns the listener off; a rebind to the same port after
         * the socket is closed would fail, so only report it here */
        cli_out(c, "% To move the port use 'port <n>'; shutdown is applied "
                   "on restart.\r\n");
        return 0;
    }
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0 && port > 0) {
            if (web_rebind(port) == 0)
                cli_printf(c, "Web api port is now %u.\r\n", port);
            else
                cli_out(c, "% Cannot bind that port.\r\n");
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
    } else {
        cli_out(c, "% Unknown interface http command.\r\n");
    }
    return 0;
}

static int if_telnet_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            uint16_t old = g.cfg.telnet_port;
            if (net_rebind_telnet(port) == 0)
                cli_printf(c, "Telnet port is now %u.\r\n", port);
            else {
                g.cfg.telnet_port = old;
                cli_out(c, "% Cannot bind that port.\r\n");
            }
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
    } else if (!strcasecmp(argv[0], "username") ||
               !strcasecmp(argv[0], "secret") ||
               !strcasecmp(argv[0], "enable-secret")) {
        cli_out(c, "% Use 'username NAME secret PASS', 'enable secret PASS' "
                   "or 'line vty' in config mode.\r\n");
    } else {
        cli_out(c, "% Invalid command.\r\n");
    }
    return 0;
}

static int line_vty_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (!strcasecmp(argv[0], "password") && argc >= 2) {
        pthread_mutex_lock(&g.cfg_lock);
        snprintf(g.cfg.vty_password, sizeof(g.cfg.vty_password),
                 "%s", argv[1]);
        pthread_mutex_unlock(&g.cfg_lock);
        cli_out(c, "Line password set.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "login")) {
        pthread_mutex_lock(&g.cfg_lock);
        g.cfg.vty_login = (argc >= 2 && !strcasecmp(argv[1], "local")) ? 2 : 1;
        pthread_mutex_unlock(&g.cfg_lock);
        cli_printf(c, "Login %s.\r\n",
                   g.cfg.vty_login == 2 ? "local" : "enabled");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "login")) {
        pthread_mutex_lock(&g.cfg_lock);
        g.cfg.vty_login = 0;
        pthread_mutex_unlock(&g.cfg_lock);
        cli_out(c, "Login disabled.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "transport") ||
        !strcasecmp(argv[0], "exec-timeout")) {
        return 0;
    }
    cli_out(c, "% Invalid line command.\r\n");
    return 0;
}

static int if_data_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        data_if_apply(c->data_idx);
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (!strcasecmp(argv[0], "write")) {
        config_save();
        cli_out(c, "Configuration saved.\r\n");
        return 0;
    }

    struct dr_data_if *d = &g.data[c->data_idx];

    if (!strcasecmp(argv[0], "permit")) {
        if (argc == 1) {
            pthread_mutex_lock(&d->lock);
            if (!d->filter_active)
                cli_out(c, "Permit: all types\r\n");
            else {
                cli_out(c, "Permit:");
                for (int t = 5; t <= 255; t++)
                    if (d->filter[t >> 3] & (1u << (t & 7)))
                        cli_printf(c, " %d", t);
                cli_out(c, "\r\n");
            }
            pthread_mutex_unlock(&d->lock);
            return 0;
        }
        if (!strcasecmp(argv[1], "all")) {
            data_if_permit_clear(d->name);
            cli_out(c, "All types permitted.\r\n");
            return 0;
        }
        if (!strcasecmp(argv[1], "type") && argc >= 3) {
            uint8_t type;
            if (parse_u8(argv[2], &type) != 0 || type <= DR_TYPE_ROUTING) {
                cli_out(c, "% Invalid data type (5-255).\r\n");
                return 0;
            }
            data_if_permit_add(d->name, type);
            cli_printf(c, "Permit type %u.\r\n", type);
            return 0;
        }
        cli_out(c, "% Usage: permit all | permit type <5-255>\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 4 &&
        !strcasecmp(argv[1], "permit") && !strcasecmp(argv[2], "type")) {
        uint8_t type;
        if (parse_u8(argv[3], &type) == 0) {
            data_if_permit_del(d->name, type);
            cli_printf(c, "Type %u no longer permitted.\r\n", type);
        }
        return 0;
    }
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }

    if (!strcasecmp(argv[0], "name") ||
        !strcasecmp(argv[0], "description")) {
        char text[64] = {0};
        size_t off = 0;
        for (int i = 1; i < argc; i++) {
            int n = snprintf(text + off, sizeof(text) - off, "%s%s",
                             i > 1 ? " " : "", argv[i]);
            if (n < 0 || (size_t)n >= sizeof(text) - off)
                break;
            off += (size_t)n;
        }
        snprintf(d->label, sizeof(d->label), "%s", text);
        cli_out(c, "Name set (applied on exit).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            d->port = port;
            cli_printf(c, "Port set to %u (applied on exit).\r\n", port);
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "remote")) {
        char spec[64];
        snprintf(spec, sizeof(spec), "%s", argv[1]);
        char *colon = strrchr(spec, ':');
        if (colon) {
            *colon = '\0';
            uint16_t port;
            if (parse_u16(colon + 1, &port) == 0) {
                snprintf(d->remote_addr, sizeof(d->remote_addr), "%s", spec);
                d->remote_port = port;
                cli_printf(c, "Remote endpoint set to %s:%u (applied on exit).\r\n",
                           d->remote_addr, d->remote_port);
                return 0;
            }
        }
        cli_out(c, "% Usage: remote <host:port>\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "remote")) {
        d->remote_addr[0] = '\0';
        d->remote_port = 0;
        cli_out(c, "Remote endpoint disabled (applied on exit).\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "maxconnect")) {
        long value = strtol(argv[1], NULL, 10);
        if (value >= 0 && value <= 65535) {
            d->max_connect = (int)value;
            cli_printf(c, "Max connections set to %ld.\r\n", value);
        } else {
            cli_out(c, "% Invalid value.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "maxconnect")) {
        d->max_connect = 0;
        cli_out(c, "Max connections unlimited.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "announce-routes")) {
        d->no_announce = 0;
        cli_out(c, "Routing information is sent to this interface.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "announce-routes")) {
        d->no_announce = 1;
        cli_out(c, "Routing information is not sent to this interface.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "timeout")) {
        long value = strtol(argv[1], NULL, 10);
        if (value >= 0 && value <= 86400) {
            d->timeout = (int)value;
            cli_printf(c, "Timeout set to %ld s.\r\n", value);
        } else {
            cli_out(c, "% Invalid value.\r\n");
        }
        return 0;
    }
    if (!strcasecmp(argv[0], "no") && argc >= 2 &&
        !strcasecmp(argv[1], "timeout")) {
        d->timeout = 0;
        cli_out(c, "Timeout disabled.\r\n");
        return 0;
    }
    if (!strcasecmp(argv[0], "protocol")) {
        if (!strcasecmp(argv[1], "tcp"))
            d->protocol = DR_TCP;
        else if (!strcasecmp(argv[1], "udp"))
            d->protocol = DR_UDP;
        else
            cli_out(c, "% Protocol must be tcp or udp.\r\n");
        return 0;
    }

    cli_out(c, "% Invalid data interface command.\r\n");
    return 0;
}

static int if_peerlink_command(struct cli *c, char *line)
{
    char *argv[32];
    int argc = split_args(line, argv, 32);
    if (argc == 0)
        return 0;
    if (!strcasecmp(argv[0], "exit") || !strcasecmp(argv[0], "end")) {
        c->mode = !strcasecmp(argv[0], "end") ? M_PRIV : M_CONFIG;
        return 0;
    }
    if (argc < 2) {
        cli_out(c, "% Incomplete command.\r\n");
        return 0;
    }

    long v = strtol(argv[1], NULL, 10);

    if (!strcasecmp(argv[0], "port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            if (net_rebind_peer(port) == 0)
                cli_printf(c, "Peer link ports are now tcp=%u udp=%u.\r\n", port, port);
            else
                cli_out(c, "% Cannot bind that port.\r\n");
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
    } else if (!strcasecmp(argv[0], "tcp-port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            if (net_rebind_peer_tcp(port) == 0)
                cli_printf(c, "Peer link TCP port is now %u.\r\n", port);
            else
                cli_out(c, "% Cannot bind that port.\r\n");
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
    } else if (!strcasecmp(argv[0], "udp-port")) {
        uint16_t port;
        if (parse_u16(argv[1], &port) == 0) {
            if (net_rebind_peer_udp(port) == 0)
                cli_printf(c, "Peer link UDP port is now %u.\r\n", port);
            else
                cli_out(c, "% Cannot bind that port.\r\n");
        } else {
            cli_out(c, "% Invalid port.\r\n");
        }
    } else if (!strcasecmp(argv[0], "max-hops")) {
        if (v > 0 && v < 256) g.cfg.max_hops = (int)v;
        else cli_out(c, "% Invalid value.\r\n");
    } else if (!strcasecmp(argv[0], "max-age")) {
        if (v >= 0) g.cfg.max_age = (int)v;
    } else if (!strcasecmp(argv[0], "cache-ttl")) {
        if (v > 0) g.cfg.cache_ttl = (int)v;
    } else if (!strcasecmp(argv[0], "adv-interval")) {
        if (v > 0) g.cfg.adv_interval = (int)v;
    } else {
        cli_out(c, "% Invalid command.\r\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* line handling                                                       */
/* ------------------------------------------------------------------ */

static void leave_submode(struct cli *c)
{
    if (c->mode == M_CONFIG_PEER) {
        peer_apply(c->peer_idx);
    } else if (c->mode == M_IF_LOCAL) {
        data_if_apply(c->data_idx);
    }
    if (c->mode == M_CONFIG_PEER || c->mode == M_IF_LOCAL ||
        c->mode == M_IF_TELNET || c->mode == M_IF_PEERLINK ||
        c->mode == M_LINE_VTY)
        c->mode = M_CONFIG;
}

static int is_global_config_line(const char *line)
{
    static const char *const commands[] = {
        "hostname", "router-id", "max-hops", "max-age", "cache-ttl",
        "route-interval", "route-timeout", "username", "enable", "interface",
        "no interface", "no username", "line", NULL
    };
    for (int i = 0; commands[i]; i++) {
        size_t length = strlen(commands[i]);
        if (!strncasecmp(line, commands[i], length) &&
            (line[length] == '\0' || line[length] == ' ' ||
             line[length] == '\t'))
            return 1;
    }
    return 0;
}

static int execute_line(struct cli *c, char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t'))
        line[--n] = '\0';

    switch (c->mode) {
    case M_LOGIN_USER: {
        int found = 0;
        pthread_mutex_lock(&g.cfg_lock);
        for (int i = 0; i < g.cfg.user_count; i++) {
            if (!strcmp(line, g.cfg.users[i].name)) {
                snprintf(c->auth_secret, sizeof(c->auth_secret), "%s",
                         g.cfg.users[i].secret);
                found = 1;
                break;
            }
        }
        pthread_mutex_unlock(&g.cfg_lock);
        if (!found) {
            cli_out(c, "\r\n% Login incorrect\r\n");
            return -1;
        }
        c->auth_is_user = 1;
        c->mode = M_LOGIN_PASS;
        return 0;
    }
    case M_LOGIN_PASS: {
        int okpass;
        if (c->auth_is_user) {
            okpass = !strcmp(line, c->auth_secret);
        } else {
            pthread_mutex_lock(&g.cfg_lock);
            okpass = !strcmp(line, g.cfg.vty_password);
            pthread_mutex_unlock(&g.cfg_lock);
        }
        if (!okpass) {
            cli_out(c, "\r\n% Login incorrect\r\n");
            return -1;
        }
        c->mode = M_EXEC;
        return 0;
    }
    case M_ENABLE_PASS: {
        pthread_mutex_lock(&g.cfg_lock);
        int ok = !strcmp(line, g.cfg.enable_secret);
        pthread_mutex_unlock(&g.cfg_lock);
        if (ok) {
            c->mode = M_PRIV;
        } else {
            cli_out(c, "\r\n% Access denied\r\n");
            c->mode = M_EXEC;
        }
        return 0;
    }
    default:
        break;
    }

    if (!*line)
        return 0;

    /* Cisco-style separators/comments, also useful for pasted configs */
    if (*line == '!' || *line == '#') {
        if (c->mode == M_CONFIG_PEER || c->mode == M_IF_LOCAL ||
            c->mode == M_IF_TELNET || c->mode == M_IF_PEERLINK ||
            c->mode == M_LINE_VTY)
            leave_submode(c);
        return 0;
    }

    if (c->mode != M_LOGIN_USER && c->mode != M_LOGIN_PASS &&
        c->mode != M_ENABLE_PASS)
        history_add(c, line);

    if ((c->mode == M_CONFIG_PEER || c->mode == M_IF_LOCAL ||
         c->mode == M_IF_TELNET || c->mode == M_IF_PEERLINK ||
         c->mode == M_LINE_VTY) && is_global_config_line(line))
        leave_submode(c);

    switch (c->mode) {
    case M_EXEC:
        return exec_command(c, line, 0);
    case M_PRIV:
        return exec_command(c, line, 1);
    case M_CONFIG:
        return config_command(c, line);
    case M_CONFIG_PEER:
        return config_peer_command(c, line);
    case M_IF_TELNET:
        return if_telnet_command(c, line);
    case M_IF_WEB:
        return if_web_command(c, line);
    case M_IF_PEERLINK:
        return if_peerlink_command(c, line);
    case M_IF_LOCAL:
        return if_data_command(c, line);
    case M_LINE_VTY:
        return line_vty_command(c, line);
    default:
        return 0;
    }
}

static void process_char(struct cli *c, uint8_t b)
{
    if (c->escape_state == 1) {
        if (b == '[' || b == 'O')
            c->escape_state = 2;
        else
            c->escape_state = 0;
        return;
    }
    if (c->escape_state == 2) {
        if (b == 'A')
            history_previous(c);
        else if (b == 'B')
            history_next(c);
        if (b >= 0x40 && b <= 0x7E)
            c->escape_state = 0;
        return;
    }
    if (b == 0x1b) {
        c->escape_state = 1;
        return;
    }
    if (b == '\t') {
        complete_line(c);
        return;
    }
    if (b == '\r') {
        c->skip_lf = 1;
        cli_out(c, "\r\n");
        c->line[c->len] = '\0';
        int rc = execute_line(c, c->line);
        c->len = 0;
        if (rc < 0) {
            c->fd = -1;
            return;
        }
        prompt(c);
        return;
    }
    if (b == '\n') {
        if (c->skip_lf) {
            c->skip_lf = 0;
            return;
        }
        cli_out(c, "\r\n");
        c->line[c->len] = '\0';
        int rc = execute_line(c, c->line);
        c->len = 0;
        if (rc < 0) {
            c->fd = -1;
            return;
        }
        prompt(c);
        return;
    }
    c->skip_lf = 0;

    if (b == 0x03) { /* Ctrl-C */
        cli_out(c, "^C\r\n");
        c->len = 0;
        prompt(c);
        return;
    }
    if (b == 0x04) { /* Ctrl-D */
        c->fd = -1;
        return;
    }
    if (b == 0x7f || b == 0x08) {
        if (c->len > 0) {
            c->len--;
            cli_out(c, "\b \b");
        }
        return;
    }
    if (b < 0x20 || b == 0x7f)
        return;

    if (c->len + 1 < sizeof(c->line)) {
        c->line[c->len++] = (char)b;
        if (c->mode != M_LOGIN_PASS && c->mode != M_ENABLE_PASS) {
            char ch = (char)b;
            cli_write_raw(c, &ch, 1);
        }
    }
}

static void process_byte(struct cli *c, uint8_t b)
{
    switch (c->iac) {
    case 0:
        if (b == 255)
            c->iac = 1;
        else
            process_char(c, b);
        break;
    case 1:
        if (b == 255) {
            process_char(c, 255);
            c->iac = 0;
        } else if (b == 250) {
            c->iac = 3;
        } else if (b >= 251 && b <= 254) {
            c->iac_cmd = b;
            c->iac = 2;
        } else {
            c->iac = 0;
        }
        break;
    case 2: {
        uint8_t resp[3] = { 255, 0, b };
        if (c->iac_cmd == 253) {          /* DO */
            if (b != 1 && b != 3) {
                resp[1] = 252;            /* WONT */
                cli_write_raw(c, resp, 3);
            }
        } else if (c->iac_cmd == 251) {   /* WILL */
            resp[1] = 254;                /* DONT */
            cli_write_raw(c, resp, 3);
        } else if (c->iac_cmd == 254) {   /* DONT */
            /* fine */
        } else if (c->iac_cmd == 252) {   /* WONT */
            /* fine */
        }
        c->iac = 0;
        break;
    }
    case 3:
        if (b == 255)
            c->iac = 4;
        break;
    case 4:
        c->iac = (b == 240) ? 0 : 3;
        break;
    }
}

void cli_serve(int fd)
{
    struct cli c;
    memset(&c, 0, sizeof(c));
    c.fd = fd;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    /* Schreib-Timeout: ein haengender Konsolen-Client darf den Thread nicht
     * ewig festhalten (CLOSE-WAIT auf 5000, 14.12.2026). */
    struct timeval stv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    static const uint8_t neg[] = { 255, 251, 1, 255, 251, 3, 255, 253, 3 };
    cli_write_raw(&c, neg, sizeof(neg));

    pthread_mutex_lock(&g.cfg_lock);
    int need_local = g.cfg.user_count > 0;
    pthread_mutex_unlock(&g.cfg_lock);
    c.auth_is_user = need_local;
    c.mode = need_local ? M_LOGIN_USER : M_EXEC;

    prompt(&c);

    while (c.fd >= 0 && g.running) {
        uint8_t buf[512];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        for (ssize_t i = 0; i < n && c.fd >= 0; i++)
            process_byte(&c, buf[i]);
    }
    monitor_remove(fd);
    close(fd);
}
