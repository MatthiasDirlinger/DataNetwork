/*
 * ax25bridge.c - transparent AXUDP <-> datarouter bridge
 *
 * AXUDP side : raw AX.25 datagrams on a local UDP port (one peer, --axremote)
 * Router side: DRTR type-8 packets on a datarouter data interface
 *
 * No routing table, no call sign handling: bytes go in on one side and come
 * out unchanged on the other side.  Only a short duplicate filter protects
 * against loops when both ends of a link feed each other.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DR_HEADER_LEN        56
#define DR_MAX_PAYLOAD       8192
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_AX25         8
#define AX25_MIN_FRAME       15
#define AX25_MAX_FRAME       400
#define MAX_DATAGRAM         65536
#define DUPE_SLOTS           64
#define RECONNECT_SECONDS    10

static int axudp_socket = -1;
static int router_socket = -1;
static int router_use_tcp = 1;
static int verbose_logging;
static int dupe_window_ms = 300;
static int broadcast_ids;   /* send AX.25 with destination id 0 (APRS) */
static int stats_interval;
static struct sockaddr_in router_address;
static struct sockaddr_in axremote_address;
static volatile sig_atomic_t keep_running = 1;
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
static time_t last_heartbeat;
static time_t last_connect_attempt;
static time_t last_stats;

struct counters {
    uint64_t to_router;
    uint64_t to_axudp;
    uint64_t duplicates;
    uint64_t bad_packets;
    uint64_t oversize;
};

static struct counters totals;

struct dupe_entry {
    uint32_t hash;
    uint64_t when_ms;
    int used;
};

static struct dupe_entry dupes[DUPE_SLOTS];

static void stop_handler(int signal_number)
{
    (void)signal_number;
    keep_running = 0;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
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

static uint32_t frame_hash(const uint8_t *frame, size_t length)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < length; i++) {
        hash ^= frame[i];
        hash *= 16777619u;
    }
    return hash;
}

/* Returns 1 when this frame is a duplicate inside the filter window. */
static int dupe_seen(const uint8_t *frame, size_t length)
{
    if (dupe_window_ms <= 0)
        return 0;
    uint32_t hash = frame_hash(frame, length);
    uint64_t now = now_ms();
    int free_slot = -1;
    for (int i = 0; i < DUPE_SLOTS; i++) {
        if (!dupes[i].used) {
            if (free_slot < 0)
                free_slot = i;
            continue;
        }
        if (now - dupes[i].when_ms > (uint64_t)dupe_window_ms) {
            dupes[i].used = 0;
            if (free_slot < 0)
                free_slot = i;
            continue;
        }
        if (dupes[i].hash == hash)
            return 1;
    }
    if (free_slot < 0)
        free_slot = (int)(hash % DUPE_SLOTS);
    dupes[free_slot].hash = hash;
    dupes[free_slot].when_ms = now;
    dupes[free_slot].used = 1;
    return 0;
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

static uint64_t pack_address(const uint8_t *address)
{
    uint64_t value = 0;
    for (int i = 0; i < 6; i++)
        value = (value << 8) | (uint64_t)(address[i] >> 1);
    value = (value << 8) | (uint64_t)((address[6] >> 1) & 0x0F);
    return value;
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
        fprintf(stderr, "ax25bridge: bind port %u: %s\n", port,
                strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int router_connect(void)
{
    last_connect_attempt = time(NULL);
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    int socket_type = router_use_tcp ? SOCK_STREAM : SOCK_DGRAM;
    int fd = socket(AF_INET, socket_type, 0);
    if (fd < 0) {
        fprintf(stderr, "ax25bridge: socket: %s\n", strerror(errno));
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&router_address,
                sizeof(router_address)) != 0) {
        if (verbose_logging)
            fprintf(stderr, "ax25bridge: connect router: %s\n",
                    strerror(errno));
        close(fd);
        return -1;
    }
    router_socket = fd;
    fprintf(stderr, "ax25bridge: datarouter uplink connected (%s)\n",
            router_use_tcp ? "tcp" : "udp");
    return 0;
}

static int send_router_raw(const uint8_t *packet, size_t length)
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
    if (router_socket < 0)
        return;
    char info[64];
    client_label(info, sizeof(info), "ax25bridge", "1.0");
    /* Typen fuer den Router: nur diese bekommt das Programm */
    int info_length = (int)strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|8"); }
    info_length = (int)strlen(info);
    uint8_t packet[DR_HEADER_LEN + sizeof(info)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = 1;                       /* heartbeat */
    packet[8] = 32;
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x41584252u);   /* origin "AXBR" */
    memcpy(packet + DR_HEADER_LEN, info, (size_t)info_length);
    write_be32(packet + 48, (uint32_t)info_length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    if (send_router_raw(packet, DR_HEADER_LEN + (size_t)info_length) < 0) {
        if (verbose_logging)
            fprintf(stderr, "ax25bridge: heartbeat send failed\n");
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
    }
}

static void forward_to_router(const uint8_t *frame, size_t length)
{
    if (length < AX25_MIN_FRAME || length > AX25_MAX_FRAME) {
        totals.oversize++;
        if (verbose_logging)
            fprintf(stderr, "ax25bridge: odd frame length %zu\n", length);
        return;
    }
    if (router_socket < 0)
        return;

    uint8_t packet[DR_HEADER_LEN + AX25_MAX_FRAME];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_AX25;
    packet[8] = 32;

    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x41584252u);   /* origin "AXBR" */
    write_be64(packet + 32, pack_address(frame + 7));   /* source call */
    /* APRS has no per-station destination field (it is always APRS/APxxxx),
     * so routing by call is meaningless there: the frame goes out as a
     * broadcast and every site receives it. */
    write_be64(packet + 40,
               broadcast_ids ? 0 : pack_address(frame));
    write_be32(packet + 48, (uint32_t)length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, frame, length);

    if (send_router_raw(packet, DR_HEADER_LEN + length) < 0) {
        if (verbose_logging)
            fprintf(stderr, "ax25bridge: send to router failed\n");
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
        return;
    }
    totals.to_router++;
    if (verbose_logging)
        fprintf(stderr, "ax25bridge: AXUDP -> router, %zu bytes\n", length);
}

static void forward_to_axudp(const uint8_t *frame, size_t length)
{
    if (length > MAX_DATAGRAM)
        return;
    ssize_t sent = sendto(axudp_socket, frame, length, 0,
                          (struct sockaddr *)&axremote_address,
                          sizeof(axremote_address));
    if (sent < 0) {
        fprintf(stderr, "ax25bridge: send to axremote: %s\n", strerror(errno));
        return;
    }
    totals.to_axudp++;
    if (verbose_logging)
        fprintf(stderr, "ax25bridge: router -> AXUDP, %zu bytes\n", length);
}

static void handle_router_packet(const uint8_t *packet, size_t length)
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
        DR_HEADER_LEN + (size_t)payload_length != length) {
        totals.bad_packets++;
        return;
    }
    if (read_be32(packet + 52) != crc32_datarouter(packet, 52)) {
        totals.bad_packets++;
        return;
    }
    const uint8_t *frame = packet + DR_HEADER_LEN;
    if (dupe_seen(frame, payload_length)) {
        totals.duplicates++;
        return;
    }
    forward_to_axudp(frame, payload_length);
}

static void print_stats(void)
{
    fprintf(stderr,
            "ax25bridge: to_router=%llu to_axudp=%llu duplicates=%llu "
            "bad=%llu odd=%llu\n",
            (unsigned long long)totals.to_router,
            (unsigned long long)totals.to_axudp,
            (unsigned long long)totals.duplicates,
            (unsigned long long)totals.bad_packets,
            (unsigned long long)totals.oversize);
}

static void print_usage(const char *program_name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --router <host:port>     datarouter data interface "
                                        "(default 127.0.0.1:4500)\n"
        "  --axudp-port <port>      local AXUDP UDP port (default 93)\n"
        "  --axremote <host:port>   AXUDP destination for router frames "
                                        "(required)\n"
        "  --udp                    use UDP for the datarouter uplink\n"
        "  --tcp                    use TCP for the datarouter uplink (default)\n"
        "  --broadcast              send frames as broadcast (dst id 0), for APRS\n"
        "  --dupe-ms <ms>           duplicate filter window (default 300,\n"
        "                           0 = off)\n"
        "  --stats <seconds>        print counters every N seconds\n"
        "  --verbose                log forwarded datagrams\n"
        "  --help\n"
        "\n"
        "Aliases: -router, -port, -axremote, -v\n", program_name);
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    int axudp_port = 93;
    int have_axremote = 0;

    if (resolve_endpoint("127.0.0.1:4500", &router_address, 4500) != 0) {
        fprintf(stderr, "ax25bridge: bad default router address\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose_logging = 1;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--tcp")) {
            router_use_tcp = 1;
        } else if ((!strcmp(argv[i], "--router") ||
                    !strcmp(argv[i], "-router")) && i + 1 < argc) {
            if (resolve_endpoint(argv[++i], &router_address, 4500) != 0) {
                fprintf(stderr, "ax25bridge: invalid router address\n");
                return 1;
            }
        } else if ((!strcmp(argv[i], "--axudp-port") ||
                    !strcmp(argv[i], "-port")) && i + 1 < argc) {
            axudp_port = atoi(argv[++i]);
        } else if ((!strcmp(argv[i], "--axremote") ||
                    !strcmp(argv[i], "-axremote")) && i + 1 < argc) {
            if (resolve_endpoint(argv[++i], &axremote_address, 0) != 0) {
                fprintf(stderr, "ax25bridge: invalid axremote address\n");
                return 1;
            }
            have_axremote = 1;
        } else if (!strcmp(argv[i], "--broadcast")) {
            broadcast_ids = 1;
        } else if (!strcmp(argv[i], "--dupe-ms") && i + 1 < argc) {
            dupe_window_ms = atoi(argv[++i]);
            if (dupe_window_ms < 0)
                dupe_window_ms = 0;
        } else if (!strcmp(argv[i], "--stats") && i + 1 < argc) {
            stats_interval = atoi(argv[++i]);
            if (stats_interval < 0)
                stats_interval = 0;
        } else {
            fprintf(stderr, "ax25bridge: unknown option %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (axudp_port <= 0 || axudp_port > 65535) {
        fprintf(stderr, "ax25bridge: invalid AXUDP port\n");
        return 1;
    }
    if (!have_axremote) {
        fprintf(stderr, "ax25bridge: --axremote is required\n");
        return 1;
    }

    axudp_socket = bind_udp((uint16_t)axudp_port);
    if (axudp_socket < 0)
        return 1;

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    char router_text[64], remote_text[64];
    inet_ntop(AF_INET, &router_address.sin_addr, router_text,
              sizeof(router_text));
    inet_ntop(AF_INET, &axremote_address.sin_addr, remote_text,
              sizeof(remote_text));
    fprintf(stderr,
            "ax25bridge: AXUDP port %d, router %s:%u (%s), axremote %s:%u, "
            "dupe filter %d ms\n",
            axudp_port, router_text, ntohs(router_address.sin_port),
            router_use_tcp ? "tcp" : "udp",
            remote_text, ntohs(axremote_address.sin_port), dupe_window_ms);

    router_connect();          /* retried in the main loop if it fails */
    last_heartbeat = 0;
    last_stats = time(NULL);

    while (keep_running) {
        struct pollfd descriptors[2];
        int count = 0;
        descriptors[count].fd = axudp_socket;
        descriptors[count].events = POLLIN;
        descriptors[count].revents = 0;
        count++;
        if (router_socket >= 0) {
            descriptors[count].fd = router_socket;
            descriptors[count].events = POLLIN;
            descriptors[count].revents = 0;
            count++;
        }

        int ready = poll(descriptors, (nfds_t)count, 500);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        for (int i = 0; i < count; i++) {
            if (!(descriptors[i].revents & POLLIN))
                continue;
            if (descriptors[i].fd == axudp_socket) {
                uint8_t frame[MAX_DATAGRAM];
                ssize_t received = recv(axudp_socket, frame, sizeof(frame), 0);
                if (received <= 0)
                    continue;
                if (dupe_seen(frame, (size_t)received)) {
                    totals.duplicates++;
                    continue;
                }
                forward_to_router(frame, (size_t)received);
            } else if (descriptors[i].fd == router_socket) {
                if (router_use_tcp) {
                    uint8_t header[DR_HEADER_LEN];
                    if (receive_all_fd(router_socket, header,
                                       sizeof(header)) != 0) {
                        fprintf(stderr,
                                "ax25bridge: datarouter connection closed, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint32_t payload_length = read_be32(header + 48);
                    if (payload_length > DR_MAX_PAYLOAD) {
                        fprintf(stderr,
                                "ax25bridge: bad datarouter packet, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                    memcpy(packet, header, sizeof(header));
                    if (payload_length &&
                        receive_all_fd(router_socket, packet + DR_HEADER_LEN,
                                       payload_length) != 0) {
                        fprintf(stderr,
                                "ax25bridge: datarouter connection lost, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    handle_router_packet(packet,
                                         DR_HEADER_LEN + payload_length);
                } else {
                    uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                    ssize_t received = recv(router_socket, packet,
                                            sizeof(packet), 0);
                    if (received > 0)
                        handle_router_packet(packet, (size_t)received);
                }
            }
        }

        time_t now = time(NULL);
        if (router_socket < 0 &&
            now - last_connect_attempt >= RECONNECT_SECONDS)
            router_connect();
        if (now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
        if (stats_interval > 0 && now - last_stats >= stats_interval) {
            print_stats();
            last_stats = now;
        }
    }

    if (router_socket >= 0)
        close(router_socket);
    close(axudp_socket);
    print_stats();
    fprintf(stderr, "ax25bridge: stopped\n");
    return 0;
}
