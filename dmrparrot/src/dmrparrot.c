/*
 * dmrparrot.c - DMR echo/parrot service for the datarouter
 *
 * Connects directly to a datarouter data interface (DRTR type 32), buffers
 * one transmission addressed to the configured talkgroup and plays it back
 * when the sender releases PTT.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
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
#define DR_TYPE_HEARTBEAT    1
#define DR_TYPE_ROUTING      4
#define DR_TYPE_DMR          32
#define DMRD_LENGTH          55
#define MAX_FRAMES           600
#define RECONNECT_SECONDS    10

static int router_socket = -1;
static int router_use_tcp = 1;
static int verbose;
static int stats_interval;
#define MAX_PARROT_TGS 32
static uint32_t parrot_tgs[MAX_PARROT_TGS] = { 262997 };
static int parrot_tg_count = 1;

static int parrot_matches(uint32_t id)
{
    for (int i = 0; i < parrot_tg_count; i++)
        if (parrot_tgs[i] == id)
            return 1;
    return 0;
}

static void parrot_add_tgs(const char *text)
{
    char buffer[256];
    snprintf(buffer, sizeof(buffer), "%s", text);
    char *save = NULL;
    for (char *token = strtok_r(buffer, ", ;", &save); token;
         token = strtok_r(NULL, ", ;", &save)) {
        uint32_t id = (uint32_t)strtoul(token, NULL, 10);
        if (!id)
            continue;
        if (parrot_tg_count == 1 && parrot_tgs[0] == 262997 &&
            !strstr(text, "262997"))
            parrot_tg_count = 0;   /* first explicit --tg replaces the default */
        int known = 0;
        for (int i = 0; i < parrot_tg_count; i++)
            if (parrot_tgs[i] == id)
                known = 1;
        if (!known && parrot_tg_count < MAX_PARROT_TGS)
            parrot_tgs[parrot_tg_count++] = id;
    }
}
static uint32_t replay_delay_ms = 400;
static struct sockaddr_in router_address;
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
static uint32_t announce_seq;
static time_t last_connect_attempt;
static time_t last_stats;
static uint64_t total_calls, total_frames;

#define MIN_FRAMES 3
#define CAPTURE_TIMEOUT 4

struct capture {
    int used;
    uint32_t src;
    uint32_t dst;
    uint32_t stream;
    int count;
    time_t last_frame;
    uint8_t frames[MAX_FRAMES][DMRD_LENGTH];
};

static struct capture capture;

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

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void write_be64(uint8_t *p, uint64_t v)
{
    write_be32(p, (uint32_t)(v >> 32));
    write_be32(p + 4, (uint32_t)v);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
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
        memcpy(host, host_length ? colon - host_length : text, host_length);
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

static int router_connect(void)
{
    last_connect_attempt = time(NULL);
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    int fd = socket(AF_INET, router_use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) {
        fprintf(stderr, "dmrparrot: socket: %s\n", strerror(errno));
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&router_address,
                sizeof(router_address)) != 0) {
        if (verbose)
            fprintf(stderr, "dmrparrot: connect: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    router_socket = fd;
    fprintf(stderr, "dmrparrot: datarouter connected (%s)\n",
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

static int send_dmr(const uint8_t *frame)
{
    uint8_t packet[DR_HEADER_LEN + DMRD_LENGTH];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_DMR;
    packet[8] = 32;
    uint32_t source = ((uint32_t)frame[5] << 16) |
                      ((uint32_t)frame[6] << 8) | frame[7];
    uint32_t destination = ((uint32_t)frame[8] << 16) |
                           ((uint32_t)frame[9] << 8) | frame[10];
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x50415252u);        /* origin "PARR" */
    write_be64(packet + 32, source);
/* Ziel ist die DMR-TG bzw. Teilnehmer-ID; der Router stellt nur an
     * Standorte zu, die dieses Ziel angekuendigt haben. */
    write_be64(packet + 40, destination);
    write_be32(packet + 48, DMRD_LENGTH);
    write_be32(packet + 52, crc32_datarouter(packet, 52));

    uint8_t out[DMRD_LENGTH];
    memcpy(out, frame, DMRD_LENGTH);
    out[11] = 0; out[12] = 0; out[13] = 0; out[14] = 0;
    memcpy(packet + DR_HEADER_LEN, out, DMRD_LENGTH);

    if (send_router_raw(packet, sizeof(packet)) < 0) {
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
        return -1;
    }
    return 0;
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

/* Announce the IDs this parrot answers for, so the router sends calls for
 * them here.  Without it a direct call to the parrot's own ID is routed
 * elsewhere (or dropped) and the parrot never sees it. */
static void send_destination_announce(void)
{
    if (router_socket < 0 || parrot_tg_count <= 0)
        return;
    uint8_t payload[9 + 1 + 10 * MAX_PARROT_TGS];
    memset(payload, 0, sizeof(payload));
    payload[8] = 0;                       /* no type entries */
    size_t offset = 9;
    payload[offset++] = (uint8_t)parrot_tg_count;
    for (int i = 0; i < parrot_tg_count; i++) {
        write_be64(payload + offset, parrot_tgs[i]);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;          /* metric */
        offset += 10;
    }
    write_be32(payload, 0x50415252u);     /* origin "PARR" */
    write_be32(payload + 4, ++announce_seq);

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_ROUTING;
    packet[8] = 32;
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x50415252u);
    write_be32(packet + 48, (uint32_t)offset);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);
    if (send_router_raw(packet, DR_HEADER_LEN + offset) < 0 && router_use_tcp) {
        close(router_socket);
        router_socket = -1;
        return;
    }
    if (verbose)
        fprintf(stderr, "dmrparrot: announced %d destination(s)\n",
                parrot_tg_count);
}

static void send_heartbeat(void)
{
    if (router_socket < 0)
        return;
    char info[64];
    client_label(info, sizeof(info), "dmrparrot", "1.0");
    /* Typen fuer den Router: nur diese bekommt das Programm */
    int info_length = (int)strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|32"); }
    info_length = (int)strlen(info);
    uint8_t packet[DR_HEADER_LEN + 1 + sizeof(info)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_HEARTBEAT;
    packet[8] = 32;
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x50415252u);
    memcpy(packet + DR_HEADER_LEN, info, (size_t)info_length);
    write_be32(packet + 48, (uint32_t)info_length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    if (send_router_raw(packet, DR_HEADER_LEN + (size_t)info_length) < 0
        && router_use_tcp) {
        close(router_socket);
        router_socket = -1;
    }
}


static uint16_t ccitt16(const uint8_t *data, size_t length)
{
    uint16_t crc = 0x0000;
    for (size_t i = 0; i < length; i++) {
        crc ^= (uint16_t)(data[i] << 8);
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
    }
    return (uint16_t)~crc;
}

/* Hamming (15,11,3) and (13,9,3) parity for the BPTC(196,96) block. */
static void hamming_15113(unsigned char *d)
{
    d[11] = d[0] ^ d[1] ^ d[2] ^ d[3] ^ d[5] ^ d[7] ^ d[8];
    d[12] = d[1] ^ d[2] ^ d[3] ^ d[4] ^ d[6] ^ d[8] ^ d[9];
    d[13] = d[2] ^ d[3] ^ d[4] ^ d[5] ^ d[7] ^ d[9] ^ d[10];
    d[14] = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7] ^ d[10];
}

static void hamming_1393(unsigned char *d)
{
    d[9]  = d[0] ^ d[1] ^ d[3] ^ d[5] ^ d[6];
    d[10] = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7];
    d[11] = d[0] ^ d[1] ^ d[2] ^ d[3] ^ d[5] ^ d[7] ^ d[8];
    d[12] = d[0] ^ d[2] ^ d[4] ^ d[5] ^ d[8];
}

/* BPTC(196,96) encode: 12 data bytes -> 33 byte burst payload.  The slot type
 * and sync bits inside the burst (bytes 13..19 and parts of 12/20) are left
 * untouched; MMDVMHost regenerates them anyway. */
static void bptc_encode(const uint8_t in[12], uint8_t out[33])
{
    static const int start[9] = { 4, 16, 31, 46, 61, 76, 91, 106, 121 };
    static const int count[9] = { 8, 11, 11, 11, 11, 11, 11, 11, 11 };
    unsigned char d[196];
    unsigned char raw[196];

    for (int i = 0; i < 196; i++)
        d[i] = 0;

    int pos = 0;
    for (int k = 0; k < 9; k++)
        for (int a = start[k]; a < start[k] + count[k]; a++, pos++)
            d[a] = (in[pos / 8] >> (7 - (pos % 8))) & 1u;

    for (int r = 0; r < 9; r++)
        hamming_15113(d + r * 15 + 1);

    for (int c = 0; c < 15; c++) {
        unsigned char col[13];
        for (int a = 0; a < 13; a++)
            col[a] = d[c + 1 + a * 15];
        hamming_1393(col);
        for (int a = 0; a < 13; a++)
            d[c + 1 + a * 15] = col[a];
    }

    for (int a = 0; a < 196; a++)
        raw[(a * 181) % 196] = d[a];

    for (int b = 0; b < 12; b++) {
        uint8_t v = 0;
        for (int i = 0; i < 8; i++)
            v = (uint8_t)((v << 1) | raw[b * 8 + i]);
        out[b] = v;
    }
    out[12] = (uint8_t)((out[12] & 0x3Fu) | (raw[96] << 7) | (raw[97] << 6));
    out[20] = (uint8_t)((out[20] & 0xFCu) | (raw[98] << 1) | raw[99]);
    for (int b = 0; b < 12; b++) {
        uint8_t v = 0;
        for (int i = 0; i < 8; i++)
            v = (uint8_t)((v << 1) | raw[100 + b * 8 + i]);
        out[21 + b] = v;
    }
}

/* Inverse: take the 33 byte burst payload and recover the 10 CSBK bytes plus
 * CRC.  Returns 1 when the CCITT checksum matches (byte 10/11 are masked with
 * 0xA5 on air). */
static int bptc_decode(const uint8_t in[33], uint8_t csbk[10])
{
    static const int start[9] = { 4, 16, 31, 46, 61, 76, 91, 106, 121 };
    static const int count[9] = { 8, 11, 11, 11, 11, 11, 11, 11, 11 };
    unsigned char raw[196];
    unsigned char d[196];
    uint8_t bytes[12];

    for (int b = 0; b < 12; b++) {
        uint8_t v = in[b];
        for (int i = 0; i < 8; i++)
            raw[b * 8 + i] = (v >> (7 - i)) & 1u;
    }
    raw[96] = (in[12] >> 7) & 1u;
    raw[97] = (in[12] >> 6) & 1u;
    raw[98] = (in[20] >> 1) & 1u;
    raw[99] = in[20] & 1u;
    for (int b = 0; b < 12; b++) {
        uint8_t v = in[21 + b];
        for (int i = 0; i < 8; i++)
            raw[100 + b * 8 + i] = (v >> (7 - i)) & 1u;
    }

    for (int a = 0; a < 196; a++)
        d[a] = raw[(a * 181) % 196];

    int pos = 0;
    unsigned char data[96];
    for (int k = 0; k < 9; k++)
        for (int a = start[k]; a < start[k] + count[k]; a++, pos++)
            data[pos] = d[a];

    for (int b = 0; b < 12; b++) {
        uint8_t v = 0;
        for (int i = 0; i < 8; i++)
            v = (uint8_t)((v << 1) | data[b * 8 + i]);
        bytes[b] = v;
    }

    uint16_t crc = ccitt16(bytes, 10);
    int ok = ((bytes[10] ^ 0xA5u) == (uint8_t)(crc >> 8)) &&
             ((bytes[11] ^ 0xA5u) == (uint8_t)(crc & 0xFFu));
    memcpy(csbk, bytes, 10);
    return ok;
}

static void *replay_thread(void *arg)
{
    struct capture *job = arg;
    usleep((useconds_t)replay_delay_ms * 1000u);
    uint32_t stream = (uint32_t)(now_ms() & 0xFFFFFFFFu) | 1u;

    /* Start at a voice sync frame: the first frame of a superframe carries the
     * sync bit, and beginning mid-superframe makes MMDVMHost insert silence
     * frames (it reports that as packet loss). */
    int first = 0;
    for (int i = 0; i < job->count; i++) {
        if ((job->frames[i][15] & 0x10u) != 0u) {
            first = i;
            break;
        }
    }

    uint64_t start = now_ms();
    int sent = 0;
    for (int i = first; i < job->count; i++) {
        uint8_t frame[DMRD_LENGTH];
        memcpy(frame, job->frames[i], DMRD_LENGTH);
        uint8_t type = frame[15];
        frame[4] = (uint8_t)(sent & 0xFF);
        /* Renumber continuously: the capture itself may have gaps (frames
         * lost on the way here), and MMDVMHost would report every hole as
         * packet loss in the replay. */
        int n = sent % 6;
        frame[15] = (uint8_t)((type & 0xC0u) | (n == 0 ? 0x10u : 0x00u) |
                              (uint8_t)n);
        int individual = (type & 0x40u) != 0;
        if (individual) {
            uint8_t src[3] = { frame[5], frame[6], frame[7] };
            frame[5] = frame[8];
            frame[6] = frame[9];
            frame[7] = frame[10];
            frame[8] = src[0];
            frame[9] = src[1];
            frame[10] = src[2];
        }
        frame[16] = (uint8_t)(stream >> 24);
        frame[17] = (uint8_t)(stream >> 16);
        frame[18] = (uint8_t)(stream >> 8);
        frame[19] = (uint8_t)stream;
        /* The captured voice-LC-header still carries the original IDs inside
         * its payload.  Blank it, so MMDVMHost rebuilds the LC from the
         * swapped header - otherwise the radio shows the caller as itself. */
        if ((type & 0x30u) == 0x20u && (type & 0x0Fu) == 0x01u)
            memset(frame + 20, 0, 33);
        /* Embedded signalling (EMB) carries LC fragments with the original
         * IDs.  Zeroing it makes MMDVMHost rely on the LC from the header
         * (262997), so the radio stops showing the caller as itself. */
        if ((type & 0x30u) != 0x20u) {
            frame[20 + 13] = 0;
            frame[20 + 14] = 0;
            frame[20 + 18] = 0;
            frame[20 + 19] = 0;
        }
        if (send_dmr(frame) < 0)
            break;
        sent++;
        /* absolute pacing: drifting sleeps make the modem insert silence */
        uint64_t due = start + (uint64_t)sent * 60u;
        uint64_t now = now_ms();
        if (due > now)
            usleep((useconds_t)(due - now) * 1000u);
    }
    if (sent) {
        /* Proper terminator: without it MMDVMHost lets the network watchdog
         * expire and reports the stream as partial packet loss. */
        uint8_t end[DMRD_LENGTH];
        memcpy(end, job->frames[job->count - 1], DMRD_LENGTH);
        uint8_t etype = end[15];
        end[4] = (uint8_t)(sent & 0xFF);
        end[15] = (uint8_t)((etype & 0xC0u) | 0x20u | 0x02u);
        if ((etype & 0x40u) != 0) {
            uint8_t s3[3] = { end[5], end[6], end[7] };
            end[5] = end[8]; end[6] = end[9]; end[7] = end[10];
            end[8] = s3[0]; end[9] = s3[1]; end[10] = s3[2];
        }
        end[16] = (uint8_t)(stream >> 24);
        end[17] = (uint8_t)(stream >> 16);
        end[18] = (uint8_t)(stream >> 8);
        end[19] = (uint8_t)stream;
        memset(end + 20, 0, 33);
        send_dmr(end);
    }

    if (verbose)
        fprintf(stderr, "dmrparrot: replayed %d frames (src %u dst %u)\n",
                sent, job->src, job->dst);
    free(job);
    return NULL;
}
static void start_replay(void)
{
    struct capture *job = malloc(sizeof(*job));
    if (!job) {
        memset(&capture, 0, sizeof(capture));
        return;
    }
    *job = capture;
    memset(&capture, 0, sizeof(capture));
    total_calls++;
    total_frames += (uint64_t)job->count;
    pthread_t thread;
    if (pthread_create(&thread, NULL, replay_thread, job) == 0)
        pthread_detach(thread);
    else
        free(job);
}

static void send_csbk_frame(const uint8_t *request, uint32_t src, uint32_t dst,
                           uint8_t opcode, uint8_t cbf, uint8_t seq,
                           uint32_t stream)
{
    uint8_t frame[DMRD_LENGTH];
    memcpy(frame, request, DMRD_LENGTH);
    frame[4] = seq;
    frame[5] = (uint8_t)(src >> 16);
    frame[6] = (uint8_t)(src >> 8);
    frame[7] = (uint8_t)src;
    frame[8] = (uint8_t)(dst >> 16);
    frame[9] = (uint8_t)(dst >> 8);
    frame[10] = (uint8_t)dst;
    frame[11] = 0; frame[12] = 0; frame[13] = 0; frame[14] = 0;
    /* data sync + CSBK + individual call, same slot as the request */
    frame[15] = (uint8_t)((request[15] & 0x80u) | 0x40u | 0x20u | 0x03u);
    frame[16] = (uint8_t)(stream >> 24);
    frame[17] = (uint8_t)(stream >> 16);
    frame[18] = (uint8_t)(stream >> 8);
    frame[19] = (uint8_t)stream;

    memset(frame + 20, 0, 33);
    uint8_t csbk[12];
    memset(csbk, 0, sizeof(csbk));
    /* bit 0x80 = "last block": real radios set it on single block CSBKs and
     * ignore answers that arrive without it (MMDVMHost masks it away when
     * parsing, so it only matters on air). */
    csbk[0] = (uint8_t)(opcode | 0x80u);
    csbk[1] = 0x00;                       /* FID */
    csbk[3] = cbf;                        /* blocks to follow (preamble) */
    csbk[4] = (uint8_t)(dst >> 16);
    csbk[5] = (uint8_t)(dst >> 8);
    csbk[6] = (uint8_t)dst;
    csbk[7] = (uint8_t)(src >> 16);
    csbk[8] = (uint8_t)(src >> 8);
    csbk[9] = (uint8_t)src;
    /* CSBK checksum is CCITT over the 10 bytes, masked with 0xA5 on air */
    uint16_t csbk_crc = ccitt16(csbk, 10);
    csbk[10] = (uint8_t)((csbk_crc >> 8) ^ 0xA5u);
    csbk[11] = (uint8_t)((csbk_crc & 0xFFu) ^ 0xA5u);
    bptc_encode(csbk, frame + 20);        /* MMDVMHost decodes a BPTC block */
    /* Slot type and data sync inside the burst: copied from a BrandMeister
     * answer, since the on-air burst has to look exactly like theirs. */
    frame[20 + 12] = (uint8_t)((frame[20 + 12] & 0xC3u) | 0x04u);
    frame[20 + 13] = 0xCDu;
    frame[20 + 14] = 0xFFu;
    frame[20 + 15] = 0x57u;
    frame[20 + 16] = 0xD7u;
    frame[20 + 17] = 0x5Du;
    frame[20 + 18] = 0xF5u;
    frame[20 + 19] = 0xDAu;
    frame[20 + 20] = (uint8_t)((frame[20 + 20] & 0xFCu) | 0x03u);

    send_dmr(frame);
}

struct grant_job {
    uint8_t frame[DMRD_LENGTH];
    uint32_t caller;
    uint32_t target;
};

static void *grant_thread(void *arg)
{
    struct grant_job *job = arg;

    /* BrandMeister answers a unit call roughly 280 ms after the request and
     * without any preamble CSBKs - answering earlier makes the radio drop the
     * grant because it is still finishing its own burst. */
    usleep(280000);

    uint32_t stream = (uint32_t)(now_ms() & 0xFFFFFFFFu) | 1u;
    /* Byte 3 of the answer is 0x20 (BrandMeister sends 85 00 00 20 ...);
     * without it the radio keeps waiting in "call connect". */
    send_csbk_frame(job->frame, job->target, job->caller, 0x05u, 0x20u, 0, stream);

    if (verbose)
        fprintf(stderr, "dmrparrot: granted private call %u -> %u\n",
                job->caller, job->target);
    free(job);
    return NULL;
}

static void send_csbk_answer(const uint8_t *request, uint32_t caller,
                             uint32_t target)
{
    struct grant_job *job = malloc(sizeof(*job));
    if (!job)
        return;
    memcpy(job->frame, request, DMRD_LENGTH);
    job->caller = caller;
    job->target = target;
    pthread_t thread;
    if (pthread_create(&thread, NULL, grant_thread, job) == 0)
        pthread_detach(thread);
    else
        free(job);
}
static void *voice_burst_thread(void *arg)
{
    struct capture *job = arg;
    static const uint8_t silence[33] = {
        0xB9, 0xE8, 0x81, 0x52, 0x61, 0x73, 0x00, 0x2A, 0x6B, 0xB9, 0xE8,
        0x81, 0x52, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x73, 0x00,
        0x2A, 0x6B, 0xB9, 0xE8, 0x81, 0x52, 0x61, 0x73, 0x00, 0x2A, 0x6B
    };
    uint32_t stream = (uint32_t)(now_ms() & 0xFFFFFFFFu) | 1u;
    usleep(400000);   /* let the preamble/answer bursts finish on air */

    uint8_t frame[DMRD_LENGTH];
    memcpy(frame, job->frames[0], DMRD_LENGTH);
    frame[4] = 0;
    frame[5] = (uint8_t)(job->dst >> 16);
    frame[6] = (uint8_t)(job->dst >> 8);
    frame[7] = (uint8_t)job->dst;
    frame[8] = (uint8_t)(job->src >> 16);
    frame[9] = (uint8_t)(job->src >> 8);
    frame[10] = (uint8_t)job->src;
    frame[11] = 0; frame[12] = 0; frame[13] = 0; frame[14] = 0;
    /* Voice LC header: MMDVMHost rebuilds a correct LC from src/dst when the
     * payload does not decode, so zeros are fine here. */
    frame[15] = (uint8_t)((frame[15] & 0x80u) | 0x40u | 0x20u | 0x01u);
    frame[16] = (uint8_t)(stream >> 24);
    frame[17] = (uint8_t)(stream >> 16);
    frame[18] = (uint8_t)(stream >> 8);
    frame[19] = (uint8_t)stream;
    memset(frame + 20, 0, 33);
    send_dmr(frame);
    usleep(60000);

    for (int i = 0; i < 6; i++) {
        frame[4] = (uint8_t)(i + 1);        /* sequence: otherwise MMDVMHost
                                             * reports packet loss and kills
                                             * the call immediately */
        /* frame 0 of every superframe carries the voice sync bit */
        frame[15] = (uint8_t)((frame[15] & 0x80u) | 0x40u |
                              ((i % 6) == 0 ? 0x10u : 0x00u) |
                              (uint8_t)(i % 6));
        memcpy(frame + 20, silence, 33);
        send_dmr(frame);
        usleep(60000);
    }
    free(job);
    return NULL;
}

static void send_voice_burst(const uint8_t *request, uint32_t caller,
                             uint32_t target)
{
    struct capture *job = malloc(sizeof(*job));
    if (!job)
        return;
    memset(job, 0, sizeof(*job));
    job->src = caller;
    job->dst = target;
    memcpy(job->frames[0], request, DMRD_LENGTH);
    pthread_t thread;
    if (pthread_create(&thread, NULL, voice_burst_thread, job) == 0)
        pthread_detach(thread);
    else
        free(job);
}
static void handle_dmr(const uint8_t *frame)
{
    if (memcmp(frame, "DMRD", 4) != 0)
        return;
    uint32_t source = ((uint32_t)frame[5] << 16) |
                      ((uint32_t)frame[6] << 8) | frame[7];
    uint32_t destination = ((uint32_t)frame[8] << 16) |
                           ((uint32_t)frame[9] << 8) | frame[10];
    uint32_t stream = ((uint32_t)frame[16] << 24) |
                      ((uint32_t)frame[17] << 16) |
                      ((uint32_t)frame[18] << 8) | frame[19];

    /* CSBK: answer a private call setup so the radio starts sending.  The
     * network always delivers a BPTC(196,96) block, so the opcode only shows
     * up after decoding. */
    if ((frame[15] & 0x20u) && (frame[15] & 0x0Fu) == 0x03u) {
        uint8_t csbk[10];
        if (bptc_decode(frame + 20, csbk)) {
            if (verbose)
                fprintf(stderr, "dmrparrot: request csbk %02x %02x %02x %02x "
                        "%02x %02x %02x %02x %02x %02x\n", csbk[0], csbk[1],
                        csbk[2], csbk[3], csbk[4], csbk[5], csbk[6], csbk[7],
                        csbk[8], csbk[9]);
            if ((csbk[0] & 0x3Fu) == 0x04u) {   /* unit to unit request */
                uint32_t target = ((uint32_t)csbk[4] << 16) |
                                  ((uint32_t)csbk[5] << 8) | csbk[6];
                uint32_t caller = ((uint32_t)csbk[7] << 16) |
                                  ((uint32_t)csbk[8] << 8) | csbk[9];
                if (parrot_matches(target)) {
                    if (!capture.used || capture.src != caller) {
                        memset(&capture, 0, sizeof(capture));
                        capture.used = 1;
                        capture.src = caller;
                        capture.dst = target;
                    }
                    capture.last_frame = time(NULL);
                    send_csbk_answer(frame, caller, target);
                    /* Open the audio path: the radio sits on "call connect"
                     * until it hears voice from the called party. */
                    /* No voice burst: the channel has to be free so the
                     * radio can transmit right after the grant. */
                    (void)send_voice_burst;
                }
            }
            return;
        }
        /* Not a valid CSBK: fall through and treat it as voice.  Some hotspots
         * tag ordinary voice bursts with the data-sync bit and DT=3, which
         * used to swallow the whole call here. */
    }

    /* Like the BrandMeister echo this is a private-call service: group
     * traffic is none of our business and answering it would double every
     * talkgroup transmission. */
    if ((frame[15] & 0x40u) == 0u) {
        if (verbose)
            fprintf(stderr, "dmrparrot: ignore group call dst=%u src=%u\n",
                    destination, source);
        return;
    }

    /* Our own replay comes back through the router: ignore it. */
    if (!parrot_matches(destination)) {
        if (verbose)
            fprintf(stderr, "dmrparrot: ignore dst=%u src=%u dt=%02x (not mine)\n",
                    destination, source, frame[15]);
        return;
    }

    /* Group by source only: some hotspots change the stream id with every
     * burst, which used to split one call into many one-frame captures. */
    if (!capture.used || capture.src != source) {
        if (verbose)
            fprintf(stderr, "dmrparrot: capture src=%u dst=%u dt=%02x stream=%08x\n",
                    source, destination, frame[15], stream);
        memset(&capture, 0, sizeof(capture));
        capture.used = 1;
        capture.src = source;
        capture.dst = destination;
        capture.stream = stream;
    }
    capture.last_frame = time(NULL);
    if (capture.count < MAX_FRAMES)
        memcpy(capture.frames[capture.count++], frame, DMRD_LENGTH);

    int terminator = ((frame[15] & 0x30) == 0x20) && ((frame[15] & 0x0F) == 2);
    if (terminator || capture.count >= MAX_FRAMES) {
        if (capture.count < MIN_FRAMES) {
            if (verbose)
                fprintf(stderr, "dmrparrot: ignored short call (%d frames)\n",
                        capture.count);
            memset(&capture, 0, sizeof(capture));
        } else {
            start_replay();
        }
    }
}

static void handle_router_packet(const uint8_t *packet, size_t length)
{
    if (length < DR_HEADER_LEN)
        return;
    if (read_be32(packet) != 0x44525452u ||
        packet[4] != DR_PROTOCOL_VERSION)
        return;
    if (packet[5] != DR_TYPE_DMR)
        return;
    if (verbose) {
        const uint8_t *f = packet + DR_HEADER_LEN;
        fprintf(stderr, "dmrparrot: rx dmr src=%u dst=%u dt=%02x stream=%08x\n",
                ((uint32_t)f[5] << 16) | ((uint32_t)f[6] << 8) | f[7],
                ((uint32_t)f[8] << 16) | ((uint32_t)f[9] << 8) | f[10],
                f[15],
                ((uint32_t)f[16] << 24) | ((uint32_t)f[17] << 16) |
                ((uint32_t)f[18] << 8) | f[19]);
    }
    uint32_t payload_length = read_be32(packet + 48);
    if (payload_length != DMRD_LENGTH ||
        DR_HEADER_LEN + (size_t)payload_length != length)
        return;
    if (read_be32(packet + 52) != crc32_datarouter(packet, 52))
        return;
    /* Our own replay comes back through the router (new stream id, same
     * origin).  Ignoring it here prevents the parrot from echoing itself
     * forever. */
    if (read_be32(packet + 28) == 0x50415252u)
        return;
    handle_dmr(packet + DR_HEADER_LEN);
}

static void print_usage(const char *name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --router <host:port>   datarouter data interface "
                                        "(default 127.0.0.1:4500)\n"
        "  --id <id>              talkgroup or subscriber id to answer\n"
        "                         (repeatable, default 262997)\n"
        "  --delay <ms>           pause before replay (default 400)\n"
        "  --udp / --tcp          transport to the router (default tcp)\n"
        "  --stats <seconds>      print counters periodically\n"
        "  --verbose              log captures and replays\n"
        "  --help\n", name);
}

int main(int argc, char **argv)
{
    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    if (resolve_endpoint("127.0.0.1:4500", &router_address, 4500) != 0) {
        fprintf(stderr, "dmrparrot: bad default address\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--tcp")) {
            router_use_tcp = 1;
        } else if ((!strcmp(argv[i], "--router") ||
                    !strcmp(argv[i], "-router")) && i + 1 < argc) {
            if (resolve_endpoint(argv[++i], &router_address, 4500) != 0) {
                fprintf(stderr, "dmrparrot: invalid router address\n");
                return 1;
            }
        } else if (!strcmp(argv[i], "--id") && i + 1 < argc) {
            parrot_add_tgs(argv[++i]);
        } else if (!strcmp(argv[i], "--delay") && i + 1 < argc) {
            replay_delay_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--stats") && i + 1 < argc) {
            stats_interval = atoi(argv[++i]);
        } else {
            fprintf(stderr, "dmrparrot: unknown option %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    /* Start with a random packet id: a low constant collides with ids the
     * router still has in its loop cache and every frame is dropped. */
    next_packet_id = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() << 8) ^ 1u;

    char text[64];
    inet_ntop(AF_INET, &router_address.sin_addr, text, sizeof(text));
    char list[256];
    size_t used = 0;
    for (int i = 0; i < parrot_tg_count && used < sizeof(list); i++)
        used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%u",
                                 i ? "," : "", parrot_tgs[i]);
    if (!parrot_tg_count)
        snprintf(list, sizeof(list), "-");
    fprintf(stderr, "dmrparrot: router %s:%u (%s), ids %s, delay %u ms\n",
            text, ntohs(router_address.sin_port),
            router_use_tcp ? "tcp" : "udp", list, replay_delay_ms);

    router_connect();
    last_heartbeat = 0;
    last_stats = time(NULL);

    while (keep_running) {
        struct pollfd pfd;
        int count = 0;
        if (router_socket >= 0) {
            pfd.fd = router_socket;
            pfd.events = POLLIN;
            pfd.revents = 0;
            count = 1;
        }
        int ready = poll(&pfd, (nfds_t)count, 500);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (count && (pfd.revents & POLLIN)) {
            if (router_use_tcp) {
                uint8_t header[DR_HEADER_LEN];
                if (receive_all_fd(router_socket, header,
                                   sizeof(header)) != 0) {
                    fprintf(stderr, "dmrparrot: connection closed, "
                                    "reconnecting\n");
                    close(router_socket);
                    router_socket = -1;
                } else {
                    uint32_t payload_length = read_be32(header + 48);
                    if (payload_length > DR_MAX_PAYLOAD) {
                        close(router_socket);
                        router_socket = -1;
                    } else {
                        uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                        memcpy(packet, header, sizeof(header));
                        if (payload_length &&
                            receive_all_fd(router_socket,
                                           packet + DR_HEADER_LEN,
                                           payload_length) != 0) {
                            close(router_socket);
                            router_socket = -1;
                        } else {
                            handle_router_packet(packet,
                                DR_HEADER_LEN + payload_length);
                        }
                    }
                }
            } else {
                uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                ssize_t received = recv(router_socket, packet,
                                        sizeof(packet), 0);
                if (received > 0)
                    handle_router_packet(packet, (size_t)received);
            }
        }

        time_t now = time(NULL);
        if (capture.used && now - capture.last_frame > CAPTURE_TIMEOUT) {
            if (verbose)
                fprintf(stderr, "dmrparrot: capture timed out (%d frames), "
                                "replaying\n", capture.count);
            if (capture.count > 0)
                start_replay();
            else
                memset(&capture, 0, sizeof(capture));
        }
        if (router_socket < 0 &&
            now - last_connect_attempt >= RECONNECT_SECONDS)
            router_connect();
        if (now - last_heartbeat >= 10) {
            send_heartbeat();
            send_destination_announce();
            last_heartbeat = now;
        }
        if (stats_interval > 0 && now - last_stats >= stats_interval) {
            fprintf(stderr, "dmrparrot: calls=%llu frames=%llu\n",
                    (unsigned long long)total_calls,
                    (unsigned long long)total_frames);
            last_stats = now;
        }
    }

    if (router_socket >= 0)
        close(router_socket);
    fprintf(stderr, "dmrparrot: stopped\n");
    return 0;
}
