/*
 * obpstub - kleiner OpenBridge-Master zum Testen
 *
 * Nimmt OpenBridge-Pakete (73 Byte) an, prueft die Signatur und wirft die
 * Sprachrahmen als Echo zum Absender zurueck.  Damit laesst sich die Kette
 * Hotspot -> Router -> dmropenbridge -> Master -> zurueck ohne fremde
 * Gegenstelle pruefen: man hoert sich selbst.
 *
 * Kein Produktivbetrieb, nur ein Pruefwerkzeug.
 */
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "sha1.h"

#define OBP_PACKET_LEN 73

static int verbose;
static char key[64];
static uint64_t frames_in, frames_out, bad, wrong_hmac;

static void stamp(void)
{
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    fprintf(stderr, "%02d:%02d:%02d ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

int main(int argc, char **argv)
{
    int port = 62035;
    int echo = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--key") && i + 1 < argc)
            snprintf(key, sizeof(key), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--no-echo"))
            echo = 0;
        else if (!strcmp(argv[i], "--verbose"))
            verbose = 1;
        else {
            fprintf(stderr, "usage: %s [--port n] [--key k] [--no-echo] [--verbose]\n",
                    argv[0]);
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind");
        return 1;
    }

    fprintf(stderr, "obpstub: listening on udp %d%s%s\n", port,
            key[0] ? ", key set" : ", no key", echo ? ", echo on" : "");

    uint64_t last_report = 0;
    for (;;) {
        uint8_t buf[512];
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&from, &fl);
        if (n <= 0)
            continue;

        if (n != OBP_PACKET_LEN || memcmp(buf, "DMRD", 4) != 0) {
            bad++;
            continue;
        }

        if (key[0]) {
            uint8_t mac[20];
            hmac_sha1(key, strlen(key), buf, 53, mac);
            if (memcmp(mac, buf + 53, 20) != 0) {
                wrong_hmac++;
                if (verbose) {
                    stamp();
                    fprintf(stderr, "obpstub: Signatur falsch von %s:%u\n",
                            inet_ntoa(from.sin_addr), ntohs(from.sin_port));
                }
                continue;
            }
        }

        frames_in++;
        uint32_t src = ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
        uint32_t dst = ((uint32_t)buf[8] << 16) | ((uint32_t)buf[9] << 8) | buf[10];
        uint32_t stream = ((uint32_t)buf[16] << 24) | ((uint32_t)buf[17] << 16) |
                          ((uint32_t)buf[18] << 8) | buf[19];

        if (verbose) {
            stamp();
            fprintf(stderr, "rx src=%u dst=%u %s slot=%u stream=%08x seq=%u\n",
                    src, dst, (buf[15] & 0x40) ? "Einzel" : "Gruppe",
                    (buf[15] & 0x80) ? 2u : 1u, stream, buf[4]);
        }

        if (echo) {
            /* Echo: denselben Rahmen zurueck, nur die Sequenz hochzaehlen. */
            uint8_t out[OBP_PACKET_LEN];
            memcpy(out, buf, sizeof(out));
            out[4] = (uint8_t)(buf[4] + 1);
            if (key[0])
                hmac_sha1(key, strlen(key), out, 53, out + 53);
            if (sendto(fd, out, OBP_PACKET_LEN, 0,
                       (struct sockaddr *)&from, fl) == OBP_PACKET_LEN)
                frames_out++;
        }

        time_t now = time(NULL);
        if (verbose && now != (time_t)last_report && (frames_in % 50) == 0) {
            last_report = (uint64_t)now;
            fprintf(stderr, "obpstub: %llu rein, %llu raus, %llu verworfen\n",
                    (unsigned long long)frames_in, (unsigned long long)frames_out,
                    (unsigned long long)(bad + wrong_hmac));
        }
    }
}
