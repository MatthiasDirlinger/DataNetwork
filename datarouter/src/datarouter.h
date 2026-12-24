/*
 * datarouter.h - common definitions for the universal data router
 */
#ifndef DATAROUTER_H
#define DATAROUTER_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <limits.h>
#include <netinet/in.h>

#define DR_MAGIC        0x44525452u   /* "DRTR" */
#define DR_SOFTWARE_VERSION "1.0"     /* eine Quelle fuer CLI, API und Client-Label */
#define DR_VERSION      2
#define DR_HEADER_LEN   56
#define DR_MAX_PAYLOAD  8192
#define DR_MAX_PACKET   (DR_HEADER_LEN + DR_MAX_PAYLOAD)

#define DR_MAX_PEERS    1000
#define DR_MAX_DST_ROUTES 4096
#define DR_MAX_USERS    16

/* Web-API: Basis 8000, letzte Stelle = Komponententyp (Router = 1) */
#define DR_WEB_PORT_BASE     8000
#define DR_WEB_TYPE_ROUTER   1
#define DR_WEB_DEFAULT_PORT  (DR_WEB_PORT_BASE + DR_WEB_TYPE_ROUTER)
#define DR_MAX_DATA     1000
#define DR_MAX_ROUTES   4096
#define DR_MAX_LOCAL    128
#define DR_MAX_MONITORS 8
#define DR_CACHE_SIZE   65536

#define DR_TYPE_HEARTBEAT 1
#define DR_TYPE_HELLO     2      /* Endpunkt nennt die Typen, die er kann */

/* client kinds announced in the heartbeat payload */
#define DR_CLIENT_UNKNOWN    0
#define DR_CLIENT_UDPHUB     1
#define DR_CLIENT_AX25BRIDGE 2
#define DR_CLIENT_MMDVMBRIDGE 3
#define DR_CLIENT_DMRPARROT  4
#define DR_TYPE_ROUTING   4
#define DR_TYPE_RESERVED_MAX 3

/* type ranges:  5..31  text based protocols (8 AX.25, 9 POCSAG)
 *              32..    voice based protocols (32 DMR) */

enum dr_transport {
    DR_TCP = 1,
    DR_UDP = 2
};

struct dr_packet {
    uint8_t  type;
    uint8_t  flags;
    uint8_t  hops;
    uint8_t  max_hops;
    uint64_t id;
    uint64_t timestamp;
    uint32_t origin;
    uint64_t src_id;     /* endpoint source id (protocol specific) */
    uint64_t dst_id;     /* endpoint destination id (0 = unspecified) */
    const uint8_t *payload;
    uint32_t payload_len;
};

struct dr_user {
    char name[32];
    char secret[64];
};

struct dr_config {
    char     hostname[64];
    uint32_t router_id;
    char     config_path[PATH_MAX];

    /* interface telnet */
    uint16_t telnet_port;

    /* interface http (web API), 0 = disabled */
    uint16_t web_port;
    char     enable_secret[64];
    struct dr_user users[DR_MAX_USERS];
    int      user_count;
    char     vty_password[64];
    int      vty_login;   /* 0 = none, 1 = line password, 2 = local users */

    /* interface peer-link */
    uint16_t peer_tcp_port;
    uint16_t peer_udp_port;
    int      max_hops;
    int      max_age;          /* seconds, 0 = disabled */
    int      cache_ttl;        /* seconds */

    /* Standort dieses Routers (fuer die Karte), 0 = unbekannt */
    int      has_pos;
    double   pos_lat;
    double   pos_lon;
    int      adv_interval;     /* seconds */
    int      route_timeout;    /* seconds for learned routes */
    int      buffer_age;       /* Sekunden, die ungesendete Daten warten duerfen */

    /* interface local */
    uint16_t inject_port;
    char     deliver_addr[64];
    uint16_t deliver_port;

    uint8_t  local_types[DR_MAX_LOCAL];
    int      local_count;
};

struct dr_peer {
    int      used;
    int      dynamic;
    char     name[32];
    char     label[64];
    char     addr[64];
    uint16_t port;
    int      transport;

    volatile int stop;
    int      tcp_fd;
    int      connected;
    uint16_t local_port;   /* dedicated listener, 0 = none */
    int      passive;      /* TCP: never initiate a connection */
    int      connector;    /* raw data connector: no DRHELLO handshake */
    int      no_announce;  /* 1 = never send routing info to this peer */
    int      no_accept;    /* 1 = ignore routing info from this peer */
    int      listen_fd;
    pthread_t listen_thread;
    int      has_listen_thread;
    pthread_mutex_t lock;
    pthread_t thread;
    int      has_thread;

    uint32_t remote_id;
    char     remote_host[64];
    char     client[64];      /* announced in the heartbeat payload */
    uint8_t  types[32];        /* Typen, die hinter diesem Peer erreichbar sind */
    int      types_known;
    time_t   last_rx;
    time_t   last_heartbeat;

    /* Standort des Peers, aus seinem Heartbeat gelernt */
    int      has_pos;
    double   pos_lat;
    double   pos_lon;
    time_t   pos_seen;

    /* Rohblock der Topologie-Ankuendigung dieses Peers ("N"-Block) */
    uint8_t  topo[1024];
    uint16_t topo_len;
    time_t   topo_when;

    uint64_t tx_packets;
    uint64_t rx_packets;
    time_t   send_stuck;       /* seit wann nimmt der Peer nichts mehr an */

    struct sockaddr_in sa;
    int      sa_valid;
    char     remote_ip[INET_ADDRSTRLEN];
    uint16_t remote_port;

    /* protocol filter: filter_active=0 means all types are allowed */
    uint8_t  filter[32];
    int      filter_active;
};

struct data_endpoint {
    struct data_endpoint *next;
    int      id;
    int      tcp_fd;          /* -1 for UDP endpoints */
    struct sockaddr_in udp_address;
    time_t   last_seen;
    uint64_t rx_packets;
    uint64_t tx_packets;
    char     client[64];      /* announced in the heartbeat payload */
    /* Vom Endpunkt im Heartbeat gemeldete Typen (Bitmaske ueber 0..255 -
     * DMR ist Typ 32, D-STAR 33, deshalb reichen 32 Bit nicht).
     * types_known = 0 heisst: nichts gemeldet, dann bekommt er nichts. */
    uint8_t  types[32];
    int      types_known;
    /* Zeitpunkt, seit dem dieser Endpunkt keine Daten mehr annimmt.
     * Nach cfg.buffer_age wird die Verbindung verworfen. */
    time_t   send_stuck;
};

struct dr_data_if {
    int      used;
    char     name[32];
    char     label[64];
    uint16_t port;
    char     remote_addr[64];
    uint16_t remote_port;
    int      protocol;      /* DR_TCP or DR_UDP */
    int      max_connect;   /* 0 = unlimited endpoints */
    int      timeout;       /* idle timeout in seconds, 0 = off */
    int      no_announce;   /* 1 = do not send routing info to endpoints */
    uint8_t  filter[32];
    int      filter_active;

    volatile int stop;
    int      listen_fd;
    pthread_t thread;
    int      has_thread;
    struct data_endpoint *endpoints;
    int      endpoint_count;
    int      next_endpoint_id;
    uint64_t rx_packets, tx_packets;
    time_t   last_heartbeat;
    pthread_mutex_t lock;
};

struct dr_dst_route {
    int      used;
    uint64_t dst_id;
    uint8_t  type;      /* protocol type, 0 = any */
    char     peer[32];
    char     via[64];   /* source connection the route was learned from */
    uint8_t  metric;
    int      local;
    time_t   updated;
    time_t   expires;
};

struct dr_route {
    int      used;
    int      is_default;
    uint8_t  type;
    uint8_t  metric;
    int      dynamic;
    char     peer[32];
    time_t   updated;
    time_t   expires;
};

struct dr_monitor_filter {
    int      have_type;
    uint8_t  type;
    int      have_src;
    uint64_t src;
    int      have_dst;
    uint64_t dst;
    char     peer[32];
    char     text[64];
};

struct dr_stats {
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t forwarded;
    uint64_t delivered;
    uint64_t injected;
    uint64_t dropped_loop;
    uint64_t dropped_hop;
    uint64_t dropped_old;
    uint64_t dropped_reserved;
    uint64_t dropped_malformed;
    uint64_t dropped_noroute;
    uint64_t dropped_filtered;
    uint64_t routing_rx;
    uint64_t routing_tx;
    uint64_t heartbeats;
    time_t   started;
};

struct dr_state {
    struct dr_config cfg;
    struct dr_peer   peers[DR_MAX_PEERS];
    struct dr_data_if data[DR_MAX_DATA];
    struct dr_route  routes[DR_MAX_ROUTES];
    struct dr_dst_route dst_routes[DR_MAX_DST_ROUTES];
    struct dr_stats  stats;

    pthread_mutex_t cfg_lock;
    pthread_mutex_t peer_lock;
    pthread_mutex_t data_lock;
    pthread_mutex_t route_lock;
    pthread_mutex_t cache_lock;
    pthread_mutex_t stats_lock;
    pthread_mutex_t id_lock;

    struct { uint64_t id; uint32_t origin; time_t exp; } cache[DR_CACHE_SIZE];
    int cache_used;

    struct {
        int used;
        int fd;
        struct dr_monitor_filter f;
    } monitors[DR_MAX_MONITORS];
    pthread_mutex_t monitor_lock;

    int telnet_fd;
    int web_fd;
    int udp_fd;
    int tcp_fd;
    int inject_fd;
    int deliver_fd;
    struct sockaddr_in deliver_sa;
    int deliver_sa_valid;

    volatile int running;
    uint32_t adv_seq;
    uint64_t packet_counter;
};

extern struct dr_state g;

/* util (main.c) */
void     state_init(void);
int      web_start(void);
int      web_rebind(uint16_t port);
void     dr_log(const char *fmt, ...);
uint64_t dr_now_ms(void);
uint64_t packet_new_id(void);

static inline uint32_t dr_get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static inline uint64_t dr_get64(const uint8_t *p)
{
    return ((uint64_t)dr_get32(p) << 32) | (uint64_t)dr_get32(p + 4);
}
static inline void dr_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static inline void dr_put64(uint8_t *p, uint64_t v)
{
    dr_put32(p, (uint32_t)(v >> 32)); dr_put32(p + 4, (uint32_t)v);
}

/* config.c */
void config_defaults(void);
int  config_load(const char *path);
int  config_save(void);
void config_generate(FILE *f);
void config_print_fd(int fd);
int  cfg_is_local(uint8_t type);
int  cfg_add_local(uint8_t type);
int  cfg_del_local(uint8_t type);
int  cfg_add_user(const char *name, const char *secret);
int  cfg_del_user(const char *name);
int  cfg_auth_user(const char *name, const char *secret);

/* packet.c */
size_t packet_encode(const struct dr_packet *pkt, uint8_t *out, size_t cap);
int    packet_decode(const uint8_t *in, size_t len, struct dr_packet *pkt);

/* cache.c */
int  cache_seen(uint64_t id, uint32_t origin, int ttl);
void cache_clear(void);
int  cache_count(void);

/* router.c */
void router_init(void);
int  router_handle_packet(const uint8_t *buf, size_t len, const char *from);
int  router_handle_packet_src(const uint8_t *buf, size_t len, const char *from,
                              const struct sockaddr_in *src, int src_fd);
int  router_inject(uint8_t type, const uint8_t *payload, size_t len);
int  router_inject_ids(uint8_t type, uint64_t src_id, uint64_t dst_id,
                       const uint8_t *payload, size_t len);
void router_advertise(void);
int  route_add_static(uint8_t type, int is_default, const char *peer);
int  route_del_static(uint8_t type, int is_default);
void route_set_dynamic(uint8_t type, const char *peer, uint8_t metric, int ttl);
int  route_lookup(uint8_t type, char *peer, size_t peer_len, uint8_t *metric);
int  route_lookup_all(uint8_t type, struct dr_route *out, int max);
void dst_route_set_local(uint64_t dst_id, uint8_t type, const char *via, int ttl);
void dst_route_set_remote(uint64_t dst_id, uint8_t type, const char *peer,
                          uint8_t metric, int ttl);
int  dst_route_lookup(uint64_t dst_id, uint8_t type,
                      struct dr_dst_route *out, int max);
int  dst_route_list(struct dr_dst_route *out, int max);
void dst_route_purge_peer(const char *peer);
void dst_route_expire(void);
int  route_list(struct dr_route *out, int max);
void route_expire(void);

/* net.c */
int  peer_upsert(const char *name, const char *addr, uint16_t port,
                 int transport, int dynamic);
int  peer_find(const char *name);
void peer_set_addr(int idx, const char *addr);
void peer_apply(int idx);
void peer_remove(const char *name);
int  peer_send_name(const char *name, const uint8_t *buf, size_t len);
int  peer_filter_add(const char *name, uint8_t type);
int  peer_filter_del(const char *name, uint8_t type);
int  peer_filter_clear(const char *name);
void net_flood(const uint8_t *buf, size_t len, const char *except);
void net_deliver(const uint8_t *buf, size_t len);
int  net_start(void);
int  net_rebind_telnet(uint16_t port);
int  net_rebind_peer(uint16_t port);
int  net_rebind_peer_tcp(uint16_t port);
int  net_rebind_peer_udp(uint16_t port);
void net_shutdown(void);
int  net_set_deliver(const char *addr, uint16_t port);

/* data interfaces */
int  data_if_upsert(const char *name, const char *label, uint16_t port,
                    int protocol);
int  data_if_find(const char *name);
void data_if_apply(int idx);
void data_if_remove(const char *name);
int  data_if_permit_add(const char *name, uint8_t type);
int  data_if_permit_del(const char *name, uint8_t type);
int  data_if_permit_clear(const char *name);
int  net_data_announce(const uint8_t *wire, size_t len);
/* Ankuendigungen an Typ-4-Abonnenten (Karten-Dienst) weiterreichen */
int  net_send_routing_subscribers(const uint8_t *wire, size_t len, int except_fd);
int  net_data_endpoint_id(const char *iface, int tcp_fd,
                          const struct sockaddr_in *src);
int  net_deliver_data(const struct dr_packet *pkt, const uint8_t *wire,
                      size_t len, const char *except,
                      const struct sockaddr_in *src, int src_fd);
int  net_deliver_endpoint(const char *name, const uint8_t *wire, size_t len);

/* monitor.c */
void monitor_packet(const struct dr_packet *pkt, const char *dir,
                    const char *peer);
int  monitor_update(int fd, const struct dr_monitor_filter *f);
void monitor_remove(int fd);

/* cli.c */
void cli_serve(int fd);

#endif
