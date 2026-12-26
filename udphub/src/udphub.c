/*
 * udphub.c - AXUDP hub with datarouter uplink
 *
 * Reimplementation of the dxlAPRS udphub behaviour (OE5DXL) in plain C.
 * Incoming AXUDP datagrams are AX.25 frames including the two byte FCS
 * (CRC-16/X.25).  The hub learns users from the AX.25 source call, keeps a
 * routing table, supports broadcast/get-all flags, deduplicates frames and
 * forwards every accepted frame to the datarouter and back.
 *
 * Extension: every accepted frame is also sent to a datarouter data
 * interface as a DRTR packet type 8, and frames coming back from the
 * datarouter are fed into the hub like a local user.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "webapi.h"

/* Log mit Zeitstempel, damit sich Abwuerfe im Mitschnitt zuordnen lassen. */
static FILE *log_stream;

static void ulog(const char *fmt, ...)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "[%02d:%02d:%02d.%03d] ", tm.tm_hour,
             tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));

    fputs(stamp, stderr);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);

    if (log_stream) {
        fputs(stamp, log_stream);
        va_start(ap, fmt);
        vfprintf(log_stream, fmt, ap);
        va_end(ap);
        fflush(log_stream);
    }
}

#define AX25_MIN_FRAME       17
#define AX25_MAX_FRAME       338
#define AX25_ADDRESS_LEN     7
#define MAX_DUPE_ENTRIES     64
#define HOUSEKEEPING_SECONDS 15

#define DR_HEADER_LEN        56
#define DR_MAX_PAYLOAD       8192
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_AX25         8
#define DR_TYPE_ROUTING      4

struct hub_user {
    struct hub_user *next;
    uint8_t  callsign[AX25_ADDRESS_LEN];
    uint32_t ip_address;
    uint16_t port;
    int      no_spoof;
    int      no_purge;
    int      broadcast_in;
    int      broadcast_out;
    int      get_all;
    int      all_ssids;
    time_t   last_heard;
    uint64_t frames_in;
    uint64_t frames_out;
    int      marked;
};

struct duplicate_entry {
    uint16_t crc;
    uint64_t time_ms;
};

static struct hub_user *user_list;
static int user_count;
static int table_modified;

static int users_socket = -1;
static int router_socket = -1;

static struct sockaddr_in router_address;
static int router_enabled = 0;
static int aprs_forward = 0;   /* --aprs: APRS-Frames direkt als Typ 10 in den Router */
static int router_use_tcp = 1;
static time_t last_heartbeat;
static time_t last_routing_announce;
static time_t last_router_connect;

static int router_connect(void)
{
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    last_router_connect = time(NULL);

    int socket_type = router_use_tcp ? SOCK_STREAM : SOCK_DGRAM;
    int fd = socket(AF_INET, socket_type, 0);
    if (fd < 0) {
        ulog( "udphub: router socket: %s\n", strerror(errno));
        return -1;
    }
    {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    if (connect(fd, (struct sockaddr *)&router_address,
                sizeof(router_address)) != 0) {
        ulog( "udphub: connect router: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    router_socket = fd;
    ulog( "udphub: datarouter uplink connected (%s)\n",
            router_use_tcp ? "tcp" : "udp");
    return 0;
}

static uint16_t user_port = 93;      /* klassischer AXUDP-Port */
static uint16_t api_port;          /* kein Web-API im Original (dxlAPRS);
                                    * bei Bedarf mit --api <port> einschalten */
static time_t   started_at;
static int peer_to_peer;
static int default_broadcast_in;
static int default_broadcast_out;
static uint32_t user_lifetime = 604800;
static uint32_t max_user_entries = 1000;
/* Duplicate window in milliseconds.  The DXL udphub deduplicates frames by
 * default; without it a frame that arrives over two paths is relayed twice and
 * clients drop the connection.  -d <ms> overrides this. */
/* Frames we send to the router can come back (the router hands them to the
 * endpoint that announced the destination).  They must not be relayed to the
 * users again - that is the "reflection" that kills client connections. */
static int verbose_logging;
static int show_frames;
static int trace_frames;

static void trace_frame(const char *direction, const uint8_t *frame,
                        size_t length, int sent, int duplicate);
static void reorder_input(const uint8_t *frame, size_t length);
static int check_ax25_crc = 1;

static uint8_t broadcast_callsign[AX25_ADDRESS_LEN];
static int broadcast_configured;

static char init_filename[1024];
static char table_filename[1024];

static uint64_t total_frames;
static uint64_t next_packet_id = 1;

static uint64_t random_start_id(void)
{
    uint64_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, sizeof(v), 1, f) != 1)
            v = 0;
        fclose(f);
    }
    if (!v)   /* Fallback ohne /dev/urandom, ohne librt */
        v = ((uint64_t)time(NULL) << 32) ^ ((uint64_t)getpid() << 16) ^ 1u;
    return v ? v : 1;
}

static volatile sig_atomic_t keep_running = 1;

static void stop_handler(int signal_number)
{
    (void)signal_number;
    keep_running = 0;
}

/* ------------------------------------------------------------------ */
/* basic helpers                                                      */
/* ------------------------------------------------------------------ */

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

static uint32_t crc32_datarouter(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static int ax25_crc_is_valid(const uint8_t *frame, size_t length)
{
    if (length < 2)
        return 0;
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < length - 2; i++) {
        crc ^= frame[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0x8408u & (uint16_t)-(int16_t)(crc & 1u));
    }
    crc = (uint16_t)~crc;
    return frame[length - 2] == (uint8_t)(crc & 0xFF) &&
           frame[length - 1] == (uint8_t)(crc >> 8);
}

static void ax25_update_crc(uint8_t *frame, size_t length)
{
    if (length < 2)
        return;
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < length - 2; i++) {
        crc ^= frame[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0x8408u & (uint16_t)-(int16_t)(crc & 1u));
    }
    crc = (uint16_t)~crc;
    frame[length - 2] = (uint8_t)(crc & 0xFF);
    frame[length - 1] = (uint8_t)(crc >> 8);
}

static void normalize_callsign(uint8_t callsign[AX25_ADDRESS_LEN])
{
    callsign[6] = (uint8_t)((callsign[6] & 0x1E) | 0x01);
}

static int callsign_is_equal(const uint8_t a[AX25_ADDRESS_LEN],
                             const uint8_t b[AX25_ADDRESS_LEN],
                             int compare_ssid)
{
    if (memcmp(a, b, 6) != 0)
        return 0;
    if (!compare_ssid)
        return 1;
    return ((a[6] >> 1) & 0x0F) == ((b[6] >> 1) & 0x0F);
}

static void format_callsign(const uint8_t callsign[AX25_ADDRESS_LEN],
                            char *text, size_t text_size,
                            int include_zero_ssid)
{
    size_t out = 0;
    for (int i = 0; i < 6 && out + 1 < text_size; i++) {
        uint8_t character = (uint8_t)(callsign[i] >> 1);
        if (character <= ' ')
            break;
        text[out++] = (char)character;
    }
    int ssid = (callsign[6] >> 1) & 0x0F;
    if ((ssid > 0 || include_zero_ssid) && out + 4 < text_size)
        out += (size_t)snprintf(text + out, text_size - out, "-%d", ssid);
    text[out] = '\0';
}

static int parse_callsign(const char *text,
                          uint8_t callsign[AX25_ADDRESS_LEN],
                          int *has_ssid)
{
    memset(callsign, 0x40, 6);          /* shifted spaces */
    callsign[6] = 0x01;
    *has_ssid = 0;

    size_t i = 0;
    size_t out = 0;
    while (text[i] && text[i] != '-' && out < 6) {
        callsign[out++] = (uint8_t)((uint8_t)toupper((unsigned char)text[i]) << 1);
        i++;
    }
    if (text[i] == '-') {
        *has_ssid = 1;
        i++;
        int ssid = atoi(text + i);
        if (ssid < 0 || ssid > 15)
            return -1;
        callsign[6] = (uint8_t)((ssid << 1) | 0x01);
    }
    return 0;
}

static int parse_ipv4_port(const char *text, uint32_t *ip, uint16_t *port,
                           int allow_zero_port)
{
    char host[128];
    const char *colon = strrchr(text, ':');
    if (!colon)
        return -1;
    size_t host_length = (size_t)(colon - text);
    if (host_length >= sizeof(host))
        return -1;
    memcpy(host, text, host_length);
    host[host_length] = '\0';
    int numeric_port = atoi(colon + 1);
    if (numeric_port < 0 || numeric_port > 65535)
        return -1;
    if (!allow_zero_port && numeric_port == 0)
        return -1;

    struct in_addr address;
    if (inet_pton(AF_INET, host, &address) != 1)
        return -1;
    *ip = ntohl(address.s_addr);
    *port = (uint16_t)numeric_port;
    return 0;
}

static int resolve_endpoint(const char *text, struct sockaddr_in *endpoint,
                            int default_port)
{
    char host[128];
    int port = default_port;
    const char *colon = strrchr(text, ':');
    if (colon) {
        size_t host_length = (size_t)(colon - text);
        if (host_length >= sizeof(host))
            return -1;
        memcpy(host, text, host_length);
        host[host_length] = '\0';
        port = atoi(colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", text);
    }
    if (port <= 0 || port > 65535)
        return -1;

    memset(endpoint, 0, sizeof(*endpoint));
    endpoint->sin_family = AF_INET;
    endpoint->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &endpoint->sin_addr) == 1)
        return 0;

    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &result) != 0 || !result)
        return -1;
    endpoint->sin_addr = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
    freeaddrinfo(result);
    return 0;
}

static int send_all_fd(int fd, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    size_t offset = 0;
    while (offset < length) {
        ssize_t sent = send(fd, bytes + offset, length - offset, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (sent == 0)
            return -1;
        offset += (size_t)sent;
    }
    return 0;
}

static int receive_all_fd(int fd, void *data, size_t length)
{
    uint8_t *bytes = data;
    size_t offset = 0;
    while (offset < length) {
        ssize_t received = recv(fd, bytes + offset, length - offset, 0);
        if (received < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (received == 0)
            return -1;
        offset += (size_t)received;
    }
    return 0;
}

static int bind_udp(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ulog( "udphub: bind port %u: %s\n", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* user table                                                         */
/* ------------------------------------------------------------------ */

static struct hub_user *find_user(const uint8_t callsign[AX25_ADDRESS_LEN],
                                  int compare_ssid)
{
    for (struct hub_user *user = user_list; user; user = user->next)
        if (callsign_is_equal(user->callsign, callsign, compare_ssid))
            return user;
    return NULL;
}

static struct hub_user *add_or_update_user(
    const uint8_t callsign[AX25_ADDRESS_LEN], uint32_t ip, uint16_t port,
    int from_init_file, int no_spoof, int broadcast_in, int broadcast_out,
    int get_all, int all_ssids)
{
    struct hub_user *user = find_user(callsign, 1);
    if (!user) {
        user = calloc(1, sizeof(*user));
        if (!user)
            return NULL;
        memcpy(user->callsign, callsign, AX25_ADDRESS_LEN);
        normalize_callsign(user->callsign);
        user->ip_address = ip;
        user->port = port;
        user->last_heard = 0;
        user->next = user_list;
        user_list = user;
        user_count++;
        table_modified = 1;
    }

    if (!user->no_spoof) {
        user->ip_address = ip;
        user->port = port;
    }
    if (from_init_file) {
        user->no_purge = 1;
        user->no_spoof = no_spoof;
        user->broadcast_in = broadcast_in;
        user->broadcast_out = broadcast_out;
        user->get_all = get_all;
        user->all_ssids = all_ssids;
    }
    return user;
}

/* Tabellen-Key fuer gelernte Eintraege: der letzte wiederholte Via-Hop
 * (H-Bit gesetzt) = der Digipeater, der den Frame gebracht hat. Ohne
 * Via-Pfad bzw. ohne wiederholten Hop: das Quellrufzeichen. */
static const uint8_t *learn_callsign_from_frame(const uint8_t *frame,
                                                size_t length)
{
    const uint8_t *src = frame + 7;
    if (length < 14 || (frame[13] & 0x01))   /* keine Digis im Pfad */
        return src;
    const uint8_t *last = NULL;
    int off = 14;
    while (off + AX25_ADDRESS_LEN <= (int)length) {
        const uint8_t *a = frame + off;
        if (a[6] & 0x80)                     /* H-Bit: wiederholt */
            last = a;
        if (a[6] & 0x01)                     /* letzter Eintrag */
            break;
        off += AX25_ADDRESS_LEN;
    }
    return last ? last : src;
}

static struct hub_user *learn_user_from_frame(const uint8_t *frame,
                                              size_t length,
                                              const struct sockaddr_in *source)
{
    if (length < 14 || !source)
        return NULL;

    uint8_t callsign[AX25_ADDRESS_LEN];
    memcpy(callsign, learn_callsign_from_frame(frame, length),
           AX25_ADDRESS_LEN);
    normalize_callsign(callsign);

    struct hub_user *user = find_user(callsign, 1);
    if (!user) {
        user = add_or_update_user(callsign, ntohl(source->sin_addr.s_addr),
                                  ntohs(source->sin_port), 0, 0,
                                  default_broadcast_in,
                                  default_broadcast_out, 0, 0);
        if (!user)
            return NULL;
        if (verbose_logging) {
            char call_text[16];
            format_callsign(user->callsign, call_text, sizeof(call_text), 0);
            ulog( "udphub: learned user %s\n", call_text);
        }
    } else if (!user->no_spoof) {
        user->ip_address = ntohl(source->sin_addr.s_addr);
        user->port = ntohs(source->sin_port);
    }
    user->last_heard = time(NULL);
    user->frames_in++;
    return user;
}

static void purge_users(void)
{
    time_t now = time(NULL);
    int kept = 0;
    struct hub_user **link = &user_list;
    while (*link) {
        struct hub_user *user = *link;
        int expired = !user->no_purge && user->last_heard > 0 &&
                      user->last_heard + (time_t)user_lifetime < now;
        int too_many = kept >= (int)max_user_entries && !user->no_purge;
        if (expired || too_many) {
            if (verbose_logging) {
                char call[16];
                format_callsign(user->callsign, call, sizeof(call), 1);
                ulog( "udphub: purge %s (%s, last heard %ld s ago)\n",
                        call, too_many ? "table full" : "expired",
                        (long)(now - user->last_heard));
            }
            *link = user->next;
            free(user);
            user_count--;
            table_modified = 1;
            continue;
        }
        kept++;
        link = &user->next;
    }
}

/* ------------------------------------------------------------------ */
/* routing                                                            */
/* ------------------------------------------------------------------ */

static int routing_destination_offset(const uint8_t *frame, size_t length)
{
    if (length < 14)
        return 0;
    if (frame[13] & 0x01)       /* source address is the last address */
        return 0;

    int offset = 14;            /* first digipeater */
    while (offset + AX25_ADDRESS_LEN + 2 <= (int)length) {
        uint8_t ssid_byte = frame[offset + 6];
        if (!(ssid_byte & 0x80))     /* H bit not set: routing destination */
            return offset;
        if (ssid_byte & 0x01)        /* last address */
            break;
        offset += AX25_ADDRESS_LEN;
    }
    return 0;
}

static int send_to_users(const uint8_t *frame, size_t length,
                         int from_router,
                         uint32_t source_ip, uint16_t source_port,
                         int sender_broadcast_in)
{
    int destination_offset = routing_destination_offset(frame, length);
    int broadcast = (from_router || sender_broadcast_in) &&
                    destination_offset == 0 && broadcast_configured &&
                    callsign_is_equal(broadcast_callsign,
                                      frame, 1);
    int to_peer = !broadcast && (peer_to_peer || from_router);

    struct hub_user *exact_user = NULL;
    if (to_peer && destination_offset + AX25_ADDRESS_LEN <= (int)length)
        exact_user = find_user(frame + destination_offset, 1);

    for (struct hub_user *user = user_list; user; user = user->next)
        user->marked = 0;

    int sent = 0;
    for (struct hub_user *user = user_list; user; user = user->next) {
        if (!user->port)
            continue;
        if (!from_router && source_ip &&
            user->ip_address == source_ip && user->port == source_port)
            continue;

        int address_matches = 0;
        if (destination_offset + AX25_ADDRESS_LEN <= (int)length)
            address_matches = callsign_is_equal(user->callsign,
                                                frame + destination_offset, 0);

        int eligible = user->get_all ||
                       user == exact_user ||
                       (broadcast && user->broadcast_out) ||
                       (user->all_ssids && to_peer && !exact_user &&
                        address_matches);
        if (!eligible)
            continue;

        int already_sent = 0;
        for (struct hub_user *previous = user_list; previous != user;
             previous = previous->next) {
            if (previous->marked &&
                previous->ip_address == user->ip_address &&
                previous->port == user->port) {
                already_sent = 1;
                break;
            }
        }
        if (already_sent)
            continue;

        struct sockaddr_in destination;
        memset(&destination, 0, sizeof(destination));
        destination.sin_family = AF_INET;
        destination.sin_addr.s_addr = htonl(user->ip_address);
        destination.sin_port = htons(user->port);
        ssize_t result = sendto(users_socket, frame, length, 0,
                                (struct sockaddr *)&destination,
                                sizeof(destination));
        if (result >= 0) {
            user->marked = 1;
            user->frames_out++;
            sent++;
            if (show_frames) {
                char call_text[16];
                format_callsign(user->callsign, call_text, sizeof(call_text), 1);
                ulog( "udphub: -> user %s\n", call_text);
            }
        }
    }
    return sent;
}

/* ------------------------------------------------------------------ */
/* datarouter uplink                                                  */
/* ------------------------------------------------------------------ */

static uint64_t pack_address(const uint8_t address[AX25_ADDRESS_LEN])
{
    uint64_t value = 0;
    for (int i = 0; i < 6; i++)
        value = (value << 8) | (uint64_t)(address[i] >> 1);
    value = (value << 8) | (uint64_t)((address[6] >> 1) & 0x0F);
    return value;
}

static void write_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void write_be64(uint8_t *p, uint64_t value)
{
    write_be32(p, (uint32_t)(value >> 32));
    write_be32(p + 4, (uint32_t)value);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int send_datarouter_raw(const uint8_t *packet, size_t length)
{
    if (router_socket < 0)
        return -1;
    if (router_use_tcp)
        return send_all_fd(router_socket, packet, length);
    ssize_t sent = send(router_socket, packet, length, 0);
    return (sent == (ssize_t)length) ? 0 : -1;
}

static void client_label(char *out, size_t size, const char *name,
                         const char *version)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;          /* "Mmm dd yyyy" */
    int month = 1;
    for (int i = 0; i < 12; i++) {
        if (!strncmp(d, months + i * 3, 3)) {
            month = i + 1;
            break;
        }
    }
    snprintf(out, size, "%s %s %04d-%02d-%02d %s", name, version,
             atoi(d + 7), month, atoi(d + 4), __TIME__);
}

static void send_heartbeat(void)
{
    if (!router_enabled)
        return;
    char info[64];
    client_label(info, sizeof(info), "udphub", "1.0");
    /* Typen fuer den Router: nur diese bekommt das Programm */
    int info_length = (int)strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|8"); }
    info_length = (int)strlen(info);
    uint8_t packet[DR_HEADER_LEN + 1 + sizeof(info)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = 1;                       /* heartbeat */
    packet[8] = 32;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, (uint64_t)now.tv_sec * 1000ull +
                            (uint64_t)(now.tv_nsec / 1000000));
    write_be32(packet + 28, 0x55504448u);
    memcpy(packet + DR_HEADER_LEN, info, (size_t)info_length);
    write_be32(packet + 48, (uint32_t)info_length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    if (send_datarouter_raw(packet, DR_HEADER_LEN + (size_t)info_length) < 0
        && verbose_logging)
        ulog( "udphub: heartbeat send failed\n");
}

static void send_destination_chunk(uint64_t *ids, int count)
{
    if (count <= 0)
        return;
    uint8_t payload[9 + 1 + 10 * 255];
    memset(payload, 0, sizeof(payload));
    write_be32(payload, 0x55504448u);
    write_be32(payload + 4, (uint32_t)(next_packet_id++));
    payload[8] = 0;                 /* no type entries */
    payload[9] = (uint8_t)count;
    for (int i = 0; i < count; i++) {
        write_be64(payload + 10 + i * 10, ids[i]);
        payload[10 + i * 10 + 8] = DR_TYPE_AX25;
        payload[10 + i * 10 + 9] = 0;   /* metric 0 */
    }

    size_t payload_length = 10u + (size_t)count * 10u;
    uint8_t wire[DR_HEADER_LEN + sizeof(payload)];
    memset(wire, 0, DR_HEADER_LEN);
    wire[0] = 'D'; wire[1] = 'R'; wire[2] = 'T'; wire[3] = 'R';
    wire[4] = DR_PROTOCOL_VERSION;
    wire[5] = DR_TYPE_ROUTING;
    wire[8] = 1;                    /* not forwarded */
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    write_be64(wire + 12, next_packet_id++);
    write_be64(wire + 20, (uint64_t)now.tv_sec * 1000ull +
                          (uint64_t)(now.tv_nsec / 1000000));
    write_be32(wire + 28, 0x55504448u);
    write_be32(wire + 48, (uint32_t)payload_length);
    memcpy(wire + DR_HEADER_LEN, payload, payload_length);
    write_be32(wire + 52, crc32_datarouter(wire, 52));
    send_datarouter_raw(wire, DR_HEADER_LEN + payload_length);
}

static void send_local_destinations(void)
{
    if (!router_enabled)
        return;
    uint64_t ids[255];
    int count = 0;
    for (struct hub_user *user = user_list; user; user = user->next) {
        if (!user->port)
            continue;
        ids[count++] = pack_address(user->callsign);
        if (count == 255) {
            send_destination_chunk(ids, count);
            count = 0;
        }
    }
    if (count)
        send_destination_chunk(ids, count);

    if (verbose_logging) {
        int total = 0;
        for (struct hub_user *u = user_list; u; u = u->next)
            if (u->port) total++;
        ulog( "udphub: %d Ziele an den Router angekuendigt\n", total);
    }
}

static uint32_t duplicate_time_ms;      /* 0 = aus, wie im DXL-Original */
#define DUPETAB_SIZE 64
static uint16_t dupetab_crc[DUPETAB_SIZE];
static uint64_t dupetab_time[DUPETAB_SIZE];
static int dupetab_wp;

/* Dupefilter wie im DXL-udphub: gleiche CRC innerhalb des Fensters
 * verwerfen.  0 = aus. */
static int is_dupe(const uint8_t *frame, size_t length)
{
    if (duplicate_time_ms == 0 || length < 2)
        return 0;
    uint16_t crc = (uint16_t)(frame[length - 2] | (frame[length - 1] << 8));
    uint64_t now = monotonic_ms();
    for (int i = 0; i < DUPETAB_SIZE; i++) {
        if (!dupetab_time[i])
            continue;
        if (now - dupetab_time[i] >= duplicate_time_ms) {
            dupetab_time[i] = 0;
            continue;
        }
        if (dupetab_crc[i] == crc)
            return 1;
    }
    dupetab_crc[dupetab_wp] = crc;
    dupetab_time[dupetab_wp] = now;
    dupetab_wp = (dupetab_wp + 1) % DUPETAB_SIZE;
    return 0;
}


/* Eigene Paket-IDs der letzten Zeit.  Kommt ein Frame vom Router mit einer
 * ID, die wir selbst vergeben haben, ist es unser eigener Ruecklauf und
 * darf nicht erneut an die lokalen User gehen. */
#define SENT_ID_SLOTS 256
static uint64_t sent_ids[SENT_ID_SLOTS];
static int sent_ids_next;

static uint64_t read_be64_local(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = (v << 8) | (uint64_t)p[i];
    return v;
}

static void sent_id_remember(uint64_t id)
{
    sent_ids[sent_ids_next] = id;
    sent_ids_next = (sent_ids_next + 1) % SENT_ID_SLOTS;
}

static int sent_id_known(uint64_t id)
{
    if (!id)
        return 0;
    for (int i = 0; i < SENT_ID_SLOTS; i++)
        if (sent_ids[i] == id)
            return 1;
    return 0;
}

static void send_router_frame_as(const uint8_t *frame, size_t length,
                                 int dest_offset)
{
    if (!router_enabled || length < 14 || length > AX25_MAX_FRAME)
        return;
    if (dest_offset < 0 ||
        (size_t)dest_offset + AX25_ADDRESS_LEN > length)
        dest_offset = 0;

    uint8_t packet[DR_HEADER_LEN + AX25_MAX_FRAME];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_AX25;
    packet[8] = 32;

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t timestamp_ms = (uint64_t)now.tv_sec * 1000ull +
                            (uint64_t)(now.tv_nsec / 1000000);
    uint64_t own_id = next_packet_id++;
    sent_id_remember(own_id);
    write_be64(packet + 12, own_id);
    write_be64(packet + 20, timestamp_ms);
    write_be32(packet + 28, 0x55504448u);  /* origin "UPDH" */
    write_be64(packet + 32, pack_address(frame + 7));  /* source call */
    /* Routing destination: Zielruf oder erster un-wiederholter Digi */
    write_be64(packet + 40, pack_address(frame + dest_offset));
    write_be32(packet + 48, (uint32_t)length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, frame, length);

    int result = send_datarouter_raw(packet, DR_HEADER_LEN + length);
    if (result < 0 && verbose_logging)
        ulog( "udphub: datarouter send: %s\n", strerror(errno));
}

/* Ziel fuer das Routing in den datarouter: erster un-wiederholter Digi
 * (naechster Via-Hop); sind alle Via-Hops schon wiederholt (Frame kam
 * ueber Funk/xnet herein), der letzte Via-Hop; ohne Via-Pfad das
 * Zielrufzeichen (Rueckgabe 0 = frame[0]). */
static int routing_target_offset(const uint8_t *frame, size_t length)
{
    if (length < 14)
        return 0;
    if (frame[13] & 0x01)       /* source address is the last address */
        return 0;

    int offset = 14;
    int last_repeated = 0;
    while (offset + AX25_ADDRESS_LEN + 2 <= (int)length) {
        uint8_t ssid_byte = frame[offset + 6];
        if (!(ssid_byte & 0x80))     /* H bit not set: next hop */
            return offset;
        last_repeated = offset;
        if (ssid_byte & 0x01)        /* last address */
            break;
        offset += AX25_ADDRESS_LEN;
    }
    return last_repeated;
}

static void forward_to_datarouter(const uint8_t *frame, size_t length)
{
    int dest_offset = routing_target_offset(frame, length);
    send_router_frame_as(frame, length, dest_offset);
}

static void handle_datarouter_packet(const uint8_t *packet, size_t length)
{
    if (length < DR_HEADER_LEN)
        return;
    if (read_be32(packet) != 0x44525452u ||
        packet[4] != DR_PROTOCOL_VERSION)
        return;
    if (packet[5] != DR_TYPE_AX25)
        return;
    uint32_t payload_length = read_be32(packet + 48);
    if (payload_length > DR_MAX_PAYLOAD ||
        DR_HEADER_LEN + (size_t)payload_length != length)
        return;
    if (read_be32(packet + 52) != crc32_datarouter(packet, 52))
        return;

    /* Traegt der Frame eine ID, die wir selbst vergeben haben, ist es unser
     * eigener Ruecklauf ueber einen anderen Weg.  Nicht an die User geben. */
    if (sent_id_known(read_be64_local(packet + 12))) {
        if (verbose_logging)
            ulog( "udphub: eigener Ruecklauf verworfen\n");
        return;
    }

    /* feed it into the hub as a frame from the uplink side */
    const uint8_t *frame = packet + DR_HEADER_LEN;
    size_t frame_length = payload_length;
    if (frame_length < AX25_MIN_FRAME || frame_length > AX25_MAX_FRAME)
        return;
    if (check_ax25_crc && !ax25_crc_is_valid(frame, frame_length))
        return;

    if (verbose_logging)
        ulog( "udphub: frame from datarouter, %zu bytes\n",
                frame_length);

    /* Via-Pfad: Sind wir der naechste un-wiederholte Digipeater (Router-
     * Ziel = dieser Via-Eintrag), H-Bit setzen und mit dem neuen Routing-
     * Ziel ueber den Router weiterleiten. */
    if (frame_length >= 2 * AX25_ADDRESS_LEN) {
        int via_off = routing_destination_offset(frame, frame_length);
        if (via_off > 0 &&
            pack_address(frame + via_off) == read_be64_local(packet + 40)) {
            uint8_t relay[AX25_MAX_FRAME];
            if (frame_length <= sizeof(relay)) {
                memcpy(relay, frame, frame_length);
                relay[via_off + 6] |= 0x80;   /* H-Bit: hier wiederholt */
                ax25_update_crc(relay, frame_length);
                int next_off = routing_destination_offset(relay, frame_length);
                if (verbose_logging)
                    ulog( "udphub: via-Hop wiederholt, weiter (naechster Offset %d)\n",
                            next_off);
                send_router_frame_as(relay, frame_length, next_off);
                return;
            }
        }
    }

    reorder_input(frame, frame_length);
}


/* ------------------------------------------------------------------ */
/* Frame-Diagnose: Steuerfeld lesen und lesbar machen                  */
/* ------------------------------------------------------------------ */

/* Laenge des Adressfeldes: endet beim ersten Byte mit Bit 0 = 1 */
static int ax25_address_length(const uint8_t *frame, size_t length)
{
    for (size_t i = AX25_ADDRESS_LEN - 1; i < length; i += AX25_ADDRESS_LEN)
        if (frame[i] & 0x01)
            return (int)(i + 1);
    return -1;
}

static void describe_control(const uint8_t *frame, size_t length,
                             char *out, size_t out_size)
{
    int addr_len = ax25_address_length(frame, length);
    if (addr_len <= 0 || (size_t)addr_len >= length) {
        snprintf(out, out_size, "?");
        return;
    }
    const uint8_t *p = frame + addr_len;
    uint8_t control = p[0];
    uint8_t pid = ((size_t)addr_len + 1 < length) ? p[1] : 0;

    if ((control & 0x01) == 0) {
        snprintf(out, out_size, "I ns=%u nr=%u P=%u pid=0x%02x",
                 (unsigned)((control >> 1) & 7),
                 (unsigned)((control >> 5) & 7),
                 (unsigned)((control >> 4) & 1), pid);
        return;
    }
    if ((control & 0x03) == 0x01) {
        static const char *names[] = { "RR", "RNR", "REJ", "SREJ" };
        snprintf(out, out_size, "%s nr=%u P/F=%u",
                 names[(control >> 2) & 3],
                 (unsigned)((control >> 5) & 7),
                 (unsigned)((control >> 4) & 1));
        return;
    }
    const char *name = "U?", *extra = "";
    switch (control & 0xEF) {
    case 0x2F: name = "SABM"; break;
    case 0x6F: name = "SABME"; break;
    case 0x43: name = "DISC"; break;
    case 0x63: name = "UA"; break;
    case 0x0F: name = "DM"; break;
    case 0x03: name = "UI"; extra = " pid="; break;
    case 0x13: name = "FRMR"; break;
    case 0x87: name = "XID"; break;
    case 0xAF: name = "TEST"; break;
    default: break;
    }
    if (extra[0])
        snprintf(out, out_size, "%s pid=0x%02x P/F=%u", name, pid,
                 (unsigned)((control >> 4) & 1));
    else
        snprintf(out, out_size, "%s P/F=%u", name,
                 (unsigned)((control >> 4) & 1));
}

/* Eine Zeile pro Frame: Richtung, Quelle, Ziel, Steuerfeld, Empfaenger */
/* Ringpuffer der letzten Frames - im Speicher, nichts auf Platte.
 * Abrufbar ueber /api/frames, damit man ohne Logdatei nachsehen kann. */
#define MON_SLOTS 256
struct mon_frame {
    uint64_t when_ms;
    char     dir[3];
    char     src[16];
    char     dst[16];
    char     ctrl[40];
    unsigned len;
    int      out;
    int      dup;
    unsigned head_len;
    unsigned char head[16];
};
static struct mon_frame mon[MON_SLOTS];
static int mon_next;

static void trace_frame(const char *direction, const uint8_t *frame,
                        size_t length, int sent, int duplicate)
{
    char src[16] = "?", dst[16] = "?", control[48] = "?";
    if (length >= 2 * AX25_ADDRESS_LEN) {
        format_callsign(frame, dst, sizeof(dst), 0);
        format_callsign(frame + AX25_ADDRESS_LEN, src, sizeof(src), 1);
    }
    size_t sl = strlen(src), dl = strlen(dst);
    if (sl > 2 && !strcmp(src + sl - 2, "-0")) src[sl - 2] = 0;
    if (dl > 2 && !strcmp(dst + dl - 2, "-0")) dst[dl - 2] = 0;
    describe_control(frame, length, control, sizeof(control));

    struct mon_frame *m = &mon[mon_next];
    m->when_ms = monotonic_ms();
    snprintf(m->dir, sizeof(m->dir), "%s", direction);
    snprintf(m->src, sizeof(m->src), "%s", src);
    snprintf(m->dst, sizeof(m->dst), "%s", dst);
    snprintf(m->ctrl, sizeof(m->ctrl), "%s", control);
    m->len = (unsigned)length;
    m->out = sent;
    m->dup = duplicate;
    m->head_len = (unsigned)(length < sizeof(m->head) ? length : sizeof(m->head));
    memcpy(m->head, frame, m->head_len);
    mon_next = (mon_next + 1) % MON_SLOTS;

    if (!trace_frames)
        return;
    ulog("trace %s %s>%s  %s  len=%zu out=%d%s\n",
         direction, src, dst, control, length, sent,
         duplicate ? " DUPLIKAT" : "");
}

/* ------------------------------------------------------------------ */
/* duplicate filter                                                   */
/* ------------------------------------------------------------------ */

static void log_frame_summary(const uint8_t *frame, size_t length,
                              const char *direction)
{
    if (!verbose_logging)
        return;
    char source_text[16] = "?";
    char destination_text[16] = "?";
    if (length >= 14) {
        format_callsign(frame + 7, source_text, sizeof(source_text), 0);
        format_callsign(frame, destination_text, sizeof(destination_text), 0);
    }
    ulog( "udphub: %s %s > %s, %zu bytes\n",
            direction, source_text, destination_text, length);
    if (show_frames) {
        char hex[3 * 64 + 8];
        size_t ho = 0;
        for (size_t i = 0; i < length && i < 48 && ho + 4 < sizeof(hex); i++) {
            int n = snprintf(hex + ho, sizeof(hex) - ho, "%02x ", frame[i]);
            if (n <= 0)
                break;
            ho += (size_t)n;
        }
        ulog( "udphub:  %s\n", hex);
    }
}


/* ------------------------------------------------------------------ */
/* Reorder-Puffer: I-Frames pro Link in Reihenfolge bringen            */
/* ------------------------------------------------------------------ */

/* Kommen dieselben Frames ueber zwei Wege an, sind sie doppelt und
 * vertauscht.  AX.25 bricht daran eine laufende Session ab.  Der Hub
 * haelt kurz zurueck und gibt die I-Frames in N(S)-Reihenfolge an den
 * TNC, Duplikate fallen weg.  Ohne --reorder bleibt alles wie vorher. */

#define REORDER_LINKS 128
#define REORDER_SLOTS 8

struct reorder_slot {
    int      used;
    int      ns;
    size_t   len;
    uint64_t due_ms;
    uint8_t  frame[AX25_MAX_FRAME];
};

struct reorder_link {
    int      used;
    uint8_t  src[AX25_ADDRESS_LEN];
    uint8_t  dst[AX25_ADDRESS_LEN];
    int      expected;
    int      known;
    uint64_t emitted_ms[8];
    uint64_t last_ms;
    struct reorder_slot slots[REORDER_SLOTS];
};

static struct reorder_link reorder_links[REORDER_LINKS];
static int reorder_ms = 250;        /* 0 = aus, Default 250 ms */
static uint64_t reorder_flushed, reorder_dropped, reorder_reordered;

static int reorder_address_length(const uint8_t *frame, size_t length)
{
    for (size_t i = AX25_ADDRESS_LEN - 1; i < length; i += AX25_ADDRESS_LEN)
        if (frame[i] & 0x01)
            return (int)(i + 1);
    return -1;
}

static int reorder_is_i_frame(const uint8_t *frame, size_t length, int *ns)
{
    int addr_len = reorder_address_length(frame, length);
    if (addr_len <= 0 || (size_t)addr_len >= length)
        return 0;
    uint8_t control = frame[addr_len];
    if (control & 0x01)
        return 0;                  /* nur I-Frames */
    if (ns)
        *ns = (control >> 1) & 7;
    return 1;
}

static void reorder_send(const uint8_t *frame, size_t length)
{
    int sent = send_to_users(frame, length, 1, 0, 0, 1);
    trace_frame("R>", frame, length, sent, 0);
}

static struct reorder_link *reorder_link_for(const uint8_t *frame,
                                             size_t length, uint64_t now)
{
    struct reorder_link *free_slot = NULL;
    struct reorder_link *oldest = NULL;
    for (int i = 0; i < REORDER_LINKS; i++) {
        struct reorder_link *l = &reorder_links[i];
        if (!l->used) {
            if (!free_slot)
                free_slot = l;
            continue;
        }
        if (!memcmp(l->src, frame + AX25_ADDRESS_LEN, AX25_ADDRESS_LEN) &&
            !memcmp(l->dst, frame, AX25_ADDRESS_LEN)) {
            l->last_ms = now;
            return l;
        }
        if (!oldest || l->last_ms < oldest->last_ms)
            oldest = l;
    }
    if (length < 2 * AX25_ADDRESS_LEN)
        return NULL;
    /* Nur einen wirklich lange unbenutzten Link verdraengen.  Sonst
     * lieber ohne Puffer senden, als den Zustand einer aktiven Session
     * zu verlieren. */
    struct reorder_link *slot = free_slot;
    if (!slot) {
        if (oldest && now - oldest->last_ms > 10000)
            slot = oldest;
        else
            return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    memcpy(slot->dst, frame, AX25_ADDRESS_LEN);
    memcpy(slot->src, frame + AX25_ADDRESS_LEN, AX25_ADDRESS_LEN);
    slot->last_ms = now;
    return slot;
}

static int reorder_recently_sent(const struct reorder_link *link, int ns,
                                 uint64_t now)
{
    uint64_t when = link->emitted_ms[ns & 7];
    return when && now - when < 2000;
}

static void reorder_emit_slot(struct reorder_link *link,
                              struct reorder_slot *slot)
{
    if (!slot->used)
        return;
    slot->used = 0;
    link->emitted_ms[slot->ns & 7] = monotonic_ms();
    link->expected = (slot->ns + 1) & 7;
    link->known = 1;
    reorder_send(slot->frame, slot->len);
}

/* Nach dem Senden die wartenden Frames nachziehen, solange sie passen. */
static void reorder_drain(struct reorder_link *link)
{
    for (;;) {
        struct reorder_slot *next = NULL;
        for (int i = 0; i < REORDER_SLOTS; i++)
            if (link->slots[i].used && link->slots[i].ns == link->expected) {
                next = &link->slots[i];
                break;
            }
        if (!next)
            return;
        reorder_emit_slot(link, next);
    }
}

/* SABM/UA starten einen Link neu: N(S) faengt wieder bei 0 an. */
static int reorder_is_link_start(const uint8_t *frame, size_t length)
{
    int addr_len = reorder_address_length(frame, length);
    if (addr_len <= 0 || (size_t)addr_len >= length)
        return 0;
    uint8_t control = frame[addr_len];
    if ((control & 0x01) == 0)
        return 0;
    uint8_t u = control & 0xEF;
    return u == 0x2F || u == 0x63;      /* SABM oder UA */
}

static void reorder_reset_link(const uint8_t *frame, size_t length)
{
    if (length < 2 * AX25_ADDRESS_LEN)
        return;
    uint64_t now = monotonic_ms();
    struct reorder_link *link = reorder_link_for(frame, length, now);
    if (!link)
        return;
    for (int i = 0; i < REORDER_SLOTS; i++)
        link->slots[i].used = 0;
    memset(link->emitted_ms, 0, sizeof(link->emitted_ms));
    link->expected = 0;
    link->known = 1;
}

static void reorder_input(const uint8_t *frame, size_t length)
{
    int ns = 0;
    if (!reorder_ms) {
        reorder_send(frame, length);
        return;
    }
    if (reorder_is_link_start(frame, length)) {
        reorder_reset_link(frame, length);
        reorder_send(frame, length);
        return;
    }
    if (!reorder_is_i_frame(frame, length, &ns) ||
        length < 2 * AX25_ADDRESS_LEN) {
        reorder_send(frame, length);
        return;
    }

    uint64_t now = monotonic_ms();
    struct reorder_link *link = reorder_link_for(frame, length, now);
    if (!link) {
        reorder_send(frame, length);
        return;
    }
    if (!link->known) {
        link->known = 1;
        link->expected = ns;
    }

    if (ns == link->expected) {
        link->emitted_ms[ns & 7] = now;
        link->expected = (ns + 1) & 7;
        reorder_send(frame, length);
        reorder_drain(link);
        return;
    }

    if (reorder_recently_sent(link, ns, now)) {
        reorder_dropped++;             /* Duplikat */
        return;
    }

    /* Puffern, bis die Luecke gefuellt ist (oder die Zeit ablaeuft). */
    struct reorder_slot *free_slot = NULL;
    struct reorder_slot *oldest = NULL;
    for (int i = 0; i < REORDER_SLOTS; i++) {
        struct reorder_slot *s = &link->slots[i];
        if (!s->used) {
            if (!free_slot)
                free_slot = s;
            continue;
        }
        if (s->ns == ns)
            return;                    /* schon gepuffert */
        if (!oldest || s->due_ms < oldest->due_ms)
            oldest = s;
    }
    if (!free_slot) {
        if (!oldest)
            return;
        reorder_reordered++;;
        reorder_emit_slot(link, oldest);
        reorder_drain(link);
        free_slot = oldest;
    }
    free_slot->used = 1;
    free_slot->ns = ns;
    free_slot->len = length;
    free_slot->due_ms = now + (uint64_t)reorder_ms;
    memcpy(free_slot->frame, frame, length);
    reorder_reordered++;
}

/* Abgelaufene Puffer freigeben: lieber in falscher Reihenfolge weiter als
 * die Session haengen lassen. */
static void reorder_flush(uint64_t now)
{
    if (!reorder_ms)
        return;
    for (int i = 0; i < REORDER_LINKS; i++) {
        struct reorder_link *link = &reorder_links[i];
        if (!link->used)
            continue;
        for (int k = 0; k < REORDER_SLOTS; k++) {
            struct reorder_slot *s = &link->slots[k];
            if (!s->used || s->due_ms > now)
                continue;
            reorder_flushed++;
            reorder_emit_slot(link, s);
            reorder_drain(link);
        }
    }
}

/* ---------- optionaler APRS-Modus (--aprs) ----------
 * Wandelt empfangene AX.25-UI-Frames (PID 0xF0) in APRS-IS-Zeilen um und
 * schickt sie als DRTR Typ 10 (Rundruf) in den Router - wie aprsax25bridge,
 * nur direkt im udphub. */
#define APRS_LINE_MAX   512
#define APRS_DUPE_MAX   128
#define APRS_DUPE_SEC   5
static struct { uint32_t crc; time_t when; } aprs_dupes[APRS_DUPE_MAX];
static int aprs_dupe_next;

static int aprs_convert(const uint8_t *frame, size_t length,
                        char *out, size_t outsz)
{
    if (length < 17 || length > AX25_MAX_FRAME)
        return -1;
    char addr[10][16];
    int hbits[10];
    int count = 0;
    size_t off = 0;
    for (;;) {
        if (off + AX25_ADDRESS_LEN > length || count >= 10)
            return -1;
        const uint8_t *a = frame + off;
        int n = 0;
        for (int k = 0; k < 6; k++) {
            unsigned char c = a[k] >> 1;
            if (c == ' ' || c == 0)
                continue;
            if (!isprint(c))
                return -1;
            addr[count][n++] = (char)toupper(c);
        }
        addr[count][n] = 0;
        if (n == 0)
            return -1;
        int ssid = (a[6] >> 1) & 0x0f;
        if (ssid)
            snprintf(addr[count] + n, sizeof(addr[count]) - (size_t)n,
                     "-%d", ssid);
        hbits[count] = (a[6] & 0x80) != 0;
        int ende = (a[6] & 0x01) != 0;
        count++;
        off += AX25_ADDRESS_LEN;
        if (ende)
            break;
    }
    if (length < 2)
        return -1;
    size_t end = length - 2;        /* AX.25 FCS abschneiden */
    if (count < 2 || off + 2 > end)
        return -1;
    unsigned char ctrl = frame[off], pid = frame[off + 1];
    if ((ctrl & ~0x10) != 0x03)     /* nur UI */
        return -1;
    if (pid != 0xF0)                /* nur APRS */
        return -1;
    const uint8_t *info = frame + off + 2;
    size_t ilen = end - off - 2;
    while (ilen && (info[ilen - 1] == '\r' || info[ilen - 1] == '\n' ||
                    info[ilen - 1] == 0))
        ilen--;
    if (ilen == 0)
        return -1;
    size_t pos = 0;
    int w = snprintf(out + pos, outsz - pos, "%s>%s", addr[1], addr[0]);
    if (w < 0 || (size_t)w >= outsz - pos)
        return -1;
    pos += (size_t)w;
    for (int i = 2; i < count; i++) {
        w = snprintf(out + pos, outsz - pos, ",%s%s", addr[i],
                     hbits[i] ? "*" : "");
        if (w < 0 || (size_t)w >= outsz - pos)
            return -1;
        pos += (size_t)w;
    }
    if (pos + 1 >= outsz)
        return -1;
    out[pos++] = ':';
    if (pos + ilen >= outsz)
        ilen = outsz - pos - 1;
    memcpy(out + pos, info, ilen);
    pos += ilen;
    out[pos] = 0;
    return (int)pos;
}

static int aprs_is_dupe(const char *line, size_t len)
{
    uint32_t crc = crc32_datarouter((const uint8_t *)line, len);
    time_t now = time(NULL);
    for (int i = 0; i < APRS_DUPE_MAX; i++)
        if (aprs_dupes[i].crc == crc && aprs_dupes[i].when &&
            now - aprs_dupes[i].when <= APRS_DUPE_SEC)
            return 1;
    aprs_dupes[aprs_dupe_next].crc = crc;
    aprs_dupes[aprs_dupe_next].when = now;
    aprs_dupe_next = (aprs_dupe_next + 1) % APRS_DUPE_MAX;
    return 0;
}

static void send_aprs_to_router(const char *line, size_t len)
{
    if (!router_enabled || len == 0 || len > APRS_LINE_MAX)
        return;
    uint8_t packet[DR_HEADER_LEN + APRS_LINE_MAX];
    memset(packet, 0, DR_HEADER_LEN);
    memcpy(packet, "DRTR", 4);
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = 10;                 /* DRTR Typ 10 = APRS */
    packet[8] = 32;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, (uint64_t)now.tv_sec * 1000ull +
                            (uint64_t)(now.tv_nsec / 1000000));
    write_be32(packet + 28, 0x55504448u);   /* "UPDH" */
    write_be64(packet + 40, 0);             /* Rundruf */
    write_be32(packet + 48, (uint32_t)len);
    memcpy(packet + DR_HEADER_LEN, line, len);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    send_datarouter_raw(packet, DR_HEADER_LEN + len);
}

static void process_frame(const uint8_t *frame, size_t length,
                          const struct sockaddr_in *source, int from_router)
{
    if (length < AX25_MIN_FRAME || length > AX25_MAX_FRAME) {
        if (verbose_logging)
            ulog( "udphub: invalid frame length %zu\n", length);
        return;
    }
    if (check_ax25_crc && !ax25_crc_is_valid(frame, length)) {
        if (verbose_logging)
            ulog( "udphub: AX.25 FCS error\n");
        return;
    }

    if (!from_router && is_dupe(frame, length)) {
        if (verbose_logging)
            ulog( "udphub: Duplikat verworfen\n");
        return;
    }

    int sender_broadcast_in = 0;
    if (!from_router && source) {
        struct hub_user *sender = learn_user_from_frame(frame, length, source);
        if (sender)
            sender_broadcast_in = sender->broadcast_in;
    }

    total_frames++;
    log_frame_summary(frame, length, from_router ? "router" : "user");

    /* Immer parallel an den Router geben, auch wenn das Ziel lokal bekannt
     * ist.  Der lokale Eintrag kann veraltet oder falsch gelernt sein, und
     * der Routerweg ist genau die Redundanz, die gewuenscht ist.  Doppelte
     * Frames filtert der empfangende Hub ueber die FCS. */
    int forwarded = 0;
    if (!from_router) {
        forward_to_datarouter(frame, length);
        forwarded = 1;
        if (aprs_forward) {
            char aprsline[APRS_LINE_MAX];
            int alen = aprs_convert(frame, length, aprsline, sizeof(aprsline));
            if (alen > 0 && !aprs_is_dupe(aprsline, (size_t)alen))
                send_aprs_to_router(aprsline, (size_t)alen);
        }
    }

    uint32_t source_ip = 0;
    uint16_t source_port = 0;
    if (source) {
        source_ip = ntohl(source->sin_addr.s_addr);
        source_port = ntohs(source->sin_port);
    }
    if (from_router) {
        reorder_input(frame, length);
        return;
    }
    int sent = send_to_users(frame, length, 0, source_ip, source_port,
                             sender_broadcast_in);
    trace_frame("U>", frame, length, sent, 0);
    (void)forwarded;
}

/* ------------------------------------------------------------------ */
/* init file and table file                                           */
/* ------------------------------------------------------------------ */

static void set_default_flag_line(const char *line)
{
    for (const char *p = line; *p; p++) {
        if (*p == 'b') default_broadcast_in = 1;
        else if (*p == 'B') default_broadcast_out = 1;
        else if (*p == 'A') { /* no global get-all default */ }
        else if (!isspace((unsigned char)*p))
            return;
    }
}

/* Restore the user table written by -w at startup.  These entries stay
 * dynamic (they age out normally) but survive a restart. */
static void load_table_file(void)
{
    if (!table_filename[0])
        return;
    FILE *file = fopen(table_filename, "r");
    if (!file)
        return;
    int restored = 0;
    char line[512];
    while (fgets(line, sizeof(line), file)) {
        char *text = line;
        while (isspace((unsigned char)*text))
            text++;
        if (!*text || *text == '#')
            continue;
        char *save = NULL;
        char *token = strtok_r(text, " \t", &save);
        if (!token)
            continue;
        uint8_t callsign[AX25_ADDRESS_LEN];
        int has_ssid = 0;
        if (parse_callsign(token, callsign, &has_ssid) != 0)
            continue;
        int no_spoof = 0, bcast_in = 0, bcast_out = 0, get_all = 0;
        char *address_text = NULL;
        while ((token = strtok_r(NULL, " \t", &save))) {
            if (strchr(token, ':') || strchr(token, '.')) {
                address_text = token;
                break;
            }
            for (char *c = token; *c; c++) {
                if (*c == 'p') no_spoof = 1;
                else if (*c == 'b') bcast_in = 1;
                else if (*c == 'B') bcast_out = 1;
                else if (*c == 'A') get_all = 1;
            }
        }
        if (!address_text)
            continue;
        uint32_t ip = 0;
        uint16_t port = 0;
        if (parse_ipv4_port(address_text, &ip, &port, 1) != 0)
            continue;
        struct hub_user *user = add_or_update_user(callsign, ip, port, 0,
                                                   no_spoof, bcast_in,
                                                   bcast_out, get_all,
                                                   !has_ssid);
        if (user) {
            user->last_heard = time(NULL);   /* grace period after restart */
            restored++;
        }
    }
    fclose(file);
    if (restored && verbose_logging)
        ulog( "udphub: %d dynamic users restored from %s\n",
                restored, table_filename);
}

static void load_init_file(void)
{
    for (struct hub_user *user = user_list; user; user = user->next)
        user->no_purge = 0;

    if (!init_filename[0])
        return;
    FILE *file = fopen(init_filename, "r");
    if (!file) {
        ulog( "udphub: cannot read init file %s\n", init_filename);
        return;
    }

    char line[512];
    while (fgets(line, sizeof(line), file)) {
        char *text = line;
        while (isspace((unsigned char)*text))
            text++;
        char *end = text + strlen(text);
        while (end > text && isspace((unsigned char)end[-1]))
            *--end = '\0';
        if (!*text || *text == '#')
            continue;

        if (strspn(text, "bBA \t") == strlen(text)) {
            set_default_flag_line(text);
            continue;
        }

        char *save = NULL;
        char *token = strtok_r(text, " \t", &save);
        if (!token)
            continue;

        uint8_t callsign[AX25_ADDRESS_LEN];
        int has_ssid = 0;
        if (parse_callsign(token, callsign, &has_ssid) != 0) {
            ulog( "udphub: bad callsign in init file: %s\n", token);
            continue;
        }

        int no_spoof = 0, bcast_in = default_broadcast_in;
        int bcast_out = default_broadcast_out, get_all = 0;
        char *address_text = NULL;

        while ((token = strtok_r(NULL, " \t", &save))) {
            if (strchr(token, ':') || strchr(token, '.')) {
                address_text = token;
                break;
            }
            for (char *p = token; *p; p++) {
                if (*p == 'p') no_spoof = 1;
                else if (*p == 'b') bcast_in = 1;
                else if (*p == 'B') bcast_out = 1;
                else if (*p == 'A') get_all = 1;
            }
        }
        if (!address_text)
            continue;

        uint32_t ip = 0;
        uint16_t port = 0;
        if (parse_ipv4_port(address_text, &ip, &port, 1) != 0) {
            ulog( "udphub: bad address in init file: %s\n",
                    address_text);
            continue;
        }
        add_or_update_user(callsign, ip, port, 1, no_spoof, bcast_in,
                           bcast_out, get_all, !has_ssid);
    }
    fclose(file);
    table_modified = 1;
}

static void write_table_file(void)
{
    if (!table_filename[0] || !table_modified)
        return;
    FILE *file = fopen(table_filename, "w");
    if (!file) {
        ulog( "udphub: cannot write table file %s\n", table_filename);
        return;
    }
    for (struct hub_user *user = user_list; user; user = user->next) {
        char callsign_text[16];
        format_callsign(user->callsign, callsign_text, sizeof(callsign_text),
                        !user->all_ssids);
        char flags[8];
        int flag_count = 0;
        if (user->no_spoof) flags[flag_count++] = 'p';
        if (user->get_all) flags[flag_count++] = 'A';
        if (user->broadcast_in) flags[flag_count++] = 'b';
        if (user->broadcast_out) flags[flag_count++] = 'B';
        flags[flag_count] = '\0';
        char address[32];
        struct in_addr ip;
        ip.s_addr = htonl(user->ip_address);
        inet_ntop(AF_INET, &ip, address, sizeof(address));
        fprintf(file, "%s %s %s:%u\n", callsign_text, flags, address,
                user->port);
    }
    fprintf(file, "# frames=%llu users=%d\n",
            (unsigned long long)total_frames, user_count);
    fprintf(file, "# flags: f=init p=no-spoof B=broadcast-out "
                  "b=broadcast-in A=get-all\n");
    fclose(file);
    table_modified = 0;
}

/* ------------------------------------------------------------------ */
/* command line                                                       */
/* ------------------------------------------------------------------ */

static void print_usage(const char *program_name)
{
    ulog(
        "usage: %s [options]\n"
        "  -a                         also route user-to-user\n"
        "  -b <call>                  broadcast destination call\n"

        "  --log <file>               append log lines to a file\n"
        "  -I                         broadcast input on for new users\n"
        "  -O                         broadcast output on for new users\n"
        "  -i <file>                  init routes from file\n"
        "  -l <minutes>               user lifetime (default 10080)\n"
        "  -m <max>                   max user entries (default 1000)\n"
        "  -p <port>                  UDP port for users (default 93)\n"
        "  -v                         verbose\n"
        "  -V                         verbose with frame data\n"
        "  -d <ms>                    dupefilter, Frames gleicher CRC verwerfen\n"
        "  --trace                    eine Zeile pro Frame (Steuerfeld, Empfaenger)\n"
        "  --reorder <ms>             I-Frames puffern (Default 250, 0 = aus)\n"
        "  -w <file>                  write user table every 15 s\n"
        "  -router <host:port>        datarouter data interface (default off)\n"
        "  --udp                      use UDP for the datarouter uplink\n"
        "  --tcp                      use TCP for the datarouter uplink (default)\n"
        "  --no-crc                   disable AX.25 FCS check\n"
        "  --aprs                     APRS-UI-Frames direkt als DRTR Typ 10 in den Router\n"
        "  --api [port]               HTTP JSON API (Standard aus; ohne Port 8008)\n"
        "  -h                         this help\n", program_name);
}

static int api_handler(webapi_buf *b, const char *path)
{
    if (!strcmp(path, "/api/frames")) {
        webapi_add(b, "{\"frames\":[");
        int first = 1;
        for (int i = 1; i <= MON_SLOTS; i++) {
            int idx = (mon_next - i + MON_SLOTS * 2) % MON_SLOTS;
            struct mon_frame *m = &mon[idx];
            if (!m->when_ms)
                break;
            if (!first)
                webapi_add(b, ",");
            first = 0;
            webapi_addf(b, "{\"t\":%llu,\"dir\":",
                        (unsigned long long)(m->when_ms / 1000ull));
            webapi_str(b, m->dir);
            webapi_add(b, ",\"src\":");
            webapi_str(b, m->src);
            webapi_add(b, ",\"dst\":");
            webapi_str(b, m->dst);
            webapi_add(b, ",\"ctrl\":");
            webapi_str(b, m->ctrl);
            webapi_addf(b, ",\"len\":%u,\"out\":%d,\"dup\":%d,\"hex\":\"",
                        m->len, m->out, m->dup);
            for (unsigned k = 0; k < m->head_len; k++)
                webapi_addf(b, "%02x", m->head[k]);
            webapi_add(b, "\"}");
            if (i >= 200)
                break;
        }
        webapi_add(b, "]}");
        return 0;
    }

    if (!strcmp(path, "/api/status")) {
        int users = 0;
        for (struct hub_user *u = user_list; u; u = u->next)
            if (!u->marked) users++;
        webapi_add(b, "{\"service\":\"udphub\",\"version\":\"1.0\"");
        webapi_addf(b, ",\"build\":\"%s %s\"", __DATE__, __TIME__);
        webapi_addf(b, ",\"uptime\":%lld", (long long)(time(NULL) - started_at));
        webapi_addf(b, ",\"port\":%u", user_port);
        webapi_addf(b, ",\"users\":%d", users);
        webapi_addf(b, ",\"max_users\":%u", max_user_entries);
        webapi_addf(b, ",\"peer_to_peer\":%s", peer_to_peer ? "true" : "false");
        webapi_addf(b, ",\"router\":%s", router_enabled ? "true" : "false");
        webapi_addf(b, ",\"reorder_ms\":%d", reorder_ms);
        webapi_addf(b, ",\"reorder_reordered\":%llu", (unsigned long long)reorder_reordered);
        webapi_addf(b, ",\"reorder_flushed\":%llu", (unsigned long long)reorder_flushed);
        webapi_addf(b, ",\"reorder_dropped\":%llu", (unsigned long long)reorder_dropped);
        if (router_enabled) {
            char ip[INET_ADDRSTRLEN] = "-";
            inet_ntop(AF_INET, &router_address.sin_addr, ip, sizeof(ip));
            webapi_add(b, ",\"router_address\":");
            webapi_str(b, ip);
            webapi_addf(b, ",\"router_port\":%u", ntohs(router_address.sin_port));
        }
        webapi_add(b, "}");
        return 0;
    }
    if (!strcmp(path, "/api/users")) {
        webapi_add(b, "[");
        int first = 1;
        for (struct hub_user *u = user_list; u; u = u->next) {
            char call[16];
            format_callsign(u->callsign, call, sizeof(call), 1);
            char ip[INET_ADDRSTRLEN] = "-";
            struct in_addr addr;
            addr.s_addr = htonl(u->ip_address);   /* stored in host order */
            inet_ntop(AF_INET, &addr, ip, sizeof(ip));
            if (!first) webapi_add(b, ",");
            first = 0;
            webapi_add(b, "{\"call\":");
            webapi_str(b, call);
            webapi_add(b, ",\"address\":");
            webapi_str(b, ip);
            webapi_addf(b, ",\"port\":%u", u->port);
            webapi_addf(b, ",\"last_heard\":%lld", (long long)u->last_heard);
            webapi_addf(b, ",\"frames_in\":%llu", (unsigned long long)u->frames_in);
            webapi_addf(b, ",\"frames_out\":%llu", (unsigned long long)u->frames_out);
            webapi_addf(b, ",\"broadcast_in\":%s", u->broadcast_in ? "true" : "false");
            webapi_addf(b, ",\"broadcast_out\":%s", u->broadcast_out ? "true" : "false");
            webapi_addf(b, ",\"static\":%s", u->no_purge ? "true" : "false");
            webapi_add(b, "}");
        }
        webapi_add(b, "]");
        return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    const char *log_path = NULL;

    if (resolve_endpoint("127.0.0.1:4500", &router_address, 4500) != 0) {
        ulog( "udphub: bad default router address\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "-a")) {
            peer_to_peer = 1;
        } else if (!strcmp(argv[i], "-I")) {
            default_broadcast_in = 1;
        } else if (!strcmp(argv[i], "-O")) {
            default_broadcast_out = 1;
        } else if (!strcmp(argv[i], "-v")) {
            verbose_logging = 1;
        } else if (!strcmp(argv[i], "-V")) {
            verbose_logging = 1;
            show_frames = 1;
        } else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
            int has_ssid = 0;
            if (parse_callsign(argv[++i], broadcast_callsign, &has_ssid) != 0) {
                ulog( "udphub: bad broadcast call\n");
                return 1;
            }
            broadcast_configured = 1;
        } else if (!strcmp(argv[i], "-i") && i + 1 < argc) {
            snprintf(init_filename, sizeof(init_filename), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "-w") && i + 1 < argc) {
            snprintf(table_filename, sizeof(table_filename), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--log") && i + 1 < argc) {
            log_path = argv[++i];
        } else if (!strcmp(argv[i], "-l") && i + 1 < argc) {
            user_lifetime = (uint32_t)strtoul(argv[++i], NULL, 10) * 60u;
        } else if (!strcmp(argv[i], "-m") && i + 1 < argc) {
            max_user_entries = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            int port = atoi(argv[++i]);
            if (port <= 0 || port > 65535) {
                ulog( "udphub: bad user port\n");
                return 1;
            }
            user_port = (uint16_t)port;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--tcp")) {
            router_use_tcp = 1;
        } else if (!strcmp(argv[i], "-router") && i + 1 < argc) {
            if (resolve_endpoint(argv[++i], &router_address, 4500) != 0) {
                ulog( "udphub: bad router address\n");
                return 1;
            }
            router_enabled = 1;
        } else if (!strcmp(argv[i], "--reorder") && i + 1 < argc) {
            reorder_ms = atoi(argv[++i]);
            if (reorder_ms < 0)
                reorder_ms = 0;
            if (reorder_ms > 2000)
                reorder_ms = 2000;
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
            duplicate_time_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--trace")) {
            trace_frames = 1;
        } else if (!strcmp(argv[i], "--aprs")) {
            aprs_forward = 1;
        } else if (!strcmp(argv[i], "--no-crc")) {
            check_ax25_crc = 0;
        } else if (!strcmp(argv[i], "--api")) {
            if (i + 1 < argc && argv[i + 1][0] != '-')
                api_port = (uint16_t)atoi(argv[++i]);   /* 0 = aus */
            else
                api_port = 8008;
        } else {
            ulog( "udphub: unknown option %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!user_port) {
        ulog( "udphub: --port must not be 0\n");
        return 1;
    }
    if (!peer_to_peer && !router_enabled) {
        ulog( "udphub: need -a peer-to-peer or -router <host:port>\n");
        return 1;
    }

    if (log_path) {
        log_stream = fopen(log_path, "a");
        if (!log_stream)
            ulog( "udphub: cannot open log %s\n", log_path);
    }

    users_socket = bind_udp(user_port);
    if (users_socket < 0)
        return 1;

    if (router_enabled && router_socket < 0)
        router_connect();   /* retried in the main loop if it fails */

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    load_init_file();
    load_table_file();
    purge_users();

    ulog("udphub 1.0 build %s %s, pid %ld\n", __DATE__, __TIME__, (long)getpid());
    ulog(
            "udphub: user port %u, peer-to-peer %s, "
            "datarouter %s%s, broadcast %s\n",
            user_port,
            peer_to_peer ? "on" : "off",
            router_enabled ? "on" : "off",
            router_enabled ? (router_use_tcp ? " (tcp)" : " (udp)") : "",
            broadcast_configured ? "on" : "off");

    started_at = time(NULL);
    if (api_port && webapi_start("udphub", api_port, api_handler) == 0)
        ulog( "udphub: api on port %u\n", api_port);
    else if (api_port)
        ulog( "udphub: cannot bind api port %u\n", api_port);

    time_t last_housekeeping = time(NULL);
    last_heartbeat = 0;
    last_routing_announce = 0;

    while (keep_running) {
        struct pollfd descriptors[2];
        int descriptor_count = 0;
        descriptors[descriptor_count].fd = users_socket;
        descriptors[descriptor_count].events = POLLIN;
        descriptors[descriptor_count].revents = 0;
        descriptor_count++;
        if (router_enabled && router_socket >= 0) {
            descriptors[descriptor_count].fd = router_socket;
            descriptors[descriptor_count].events = POLLIN;
            descriptors[descriptor_count].revents = 0;
            descriptor_count++;
        }

        int ready = poll(descriptors, descriptor_count, reorder_ms ? 20 : 500);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        for (int i = 0; i < descriptor_count; i++) {
            if (!(descriptors[i].revents & POLLIN))
                continue;
            uint8_t buffer[AX25_MAX_FRAME * 2];
            struct sockaddr_in sender;
            socklen_t sender_length = sizeof(sender);

            if (descriptors[i].fd == users_socket) {
                ssize_t received = recvfrom(
                    users_socket, buffer, sizeof(buffer), 0,
                    (struct sockaddr *)&sender, &sender_length);
                if (received > 0)
                    process_frame(buffer, (size_t)received, &sender, 0);
            } else if (router_enabled && descriptors[i].fd == router_socket) {
                if (router_use_tcp) {
                    uint8_t header[DR_HEADER_LEN];
                    if (receive_all_fd(router_socket, header, sizeof(header)) != 0) {
                        ulog( "udphub: datarouter connection closed, reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint32_t payload_length = read_be32(header + 48);
                    if (payload_length > DR_MAX_PAYLOAD) {
                        ulog( "udphub: bad datarouter packet, reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                    memcpy(packet, header, sizeof(header));
                    if (payload_length &&
                        receive_all_fd(router_socket, packet + DR_HEADER_LEN,
                                       payload_length) != 0) {
                        ulog( "udphub: datarouter connection lost, reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    handle_datarouter_packet(packet,
                                             DR_HEADER_LEN + payload_length);
                } else {
                    ssize_t received = recv(router_socket, buffer,
                                            sizeof(buffer), 0);
                    if (received > 0)
                        handle_datarouter_packet(buffer, (size_t)received);
                }
            }
        }

        if (reorder_ms)
            reorder_flush(monotonic_ms());

        time_t now = time(NULL);
        if (router_enabled && router_socket < 0 &&
            now - last_router_connect >= 10)
            router_connect();
        if (router_enabled && router_socket >= 0 && now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
        if (router_enabled && router_socket >= 0 &&
            now - last_routing_announce >= 10) {
            send_local_destinations();
            last_routing_announce = now;
        }
        if (now - last_housekeeping >= HOUSEKEEPING_SECONDS) {
            load_init_file();
            purge_users();
            write_table_file();
            last_housekeeping = now;
        }
    }

    write_table_file();
    close(users_socket);
    if (router_socket >= 0)
        close(router_socket);
    ulog( "udphub: stopped\n");
    return 0;
}
