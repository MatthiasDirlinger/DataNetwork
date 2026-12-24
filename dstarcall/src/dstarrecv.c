/* dstarrecv - Gegenstelle fuer den Test: bucht sich als DCS-Client auf ein
 * Modul ein, prueft die empfangenen Sprachrahmen bitgenau (CRC32) und
 * schreibt sie optional als WAV mit.
 *
 *   dstarrecv --host <ip> --port 30051 --call TESTRX --module Z \
 *             --seconds 8 [--wav /tmp/empfang.wav]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"

#define DCS_CONNECT_LEN 519
#define DCS_PACKET_LEN  100

static uint32_t crc32_calc(const uint8_t *d, size_t n)
{
    static uint32_t table[256];
    static int init;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
            table[i] = c;
        }
        init = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void put_call(uint8_t *dst, const char *call, char module)
{
    memset(dst, ' ', 8);
    size_t n = strlen(call);
    if (n > 7) n = 7;
    memcpy(dst, call, n);
    if (module) dst[7] = (uint8_t)module;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *wav_path = NULL;
    int port = 30051, seconds = 8;
    const char *call = "TESTRX";
    char module = 'Z';
    const char *refname = "DCS030";

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--call") && i + 1 < argc) call = argv[++i];
        else if (!strcmp(argv[i], "--module") && i + 1 < argc) module = argv[++i][0];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) refname = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_path = argv[++i];
    }

    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &to.sin_addr) != 1) {
        fprintf(stderr, "dstarrecv: ungueltige Adresse\n");
        return 1;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    uint8_t con[DCS_CONNECT_LEN];
    memset(con, 0, sizeof(con));
    put_call(con, call, 'D');
    con[8] = (uint8_t)'D';
    con[9] = (uint8_t)module;
    { char nm[9]; snprintf(nm, sizeof(nm), "%-8.8s", refname); memcpy(con + 10, nm, 8); }
    sendto(fd, con, sizeof(con), 0, (struct sockaddr *)&to, sizeof(to));

    FILE *wav = NULL;
    uint32_t samples = 0;
    if (wav_path) {
        wav = fopen(wav_path, "wb");
        if (!wav) { perror(wav_path); return 1; }
        uint8_t h[44]; memset(h, 0, sizeof(h));
        memcpy(h, "RIFF", 4); memcpy(h + 8, "WAVEfmt ", 8);
        put_le32(h + 4, 36); put_le32(h + 16, 16); h[20] = 1; h[22] = 1;
        put_le32(h + 24, 8000); put_le32(h + 28, 16000);
        h[32] = 2; h[34] = 16; memcpy(h + 36, "data", 4);
        fwrite(h, 1, 44, wav);
    }

    mbe_parms *cur = calloc(1, sizeof(mbe_parms));
    mbe_parms *prev = calloc(1, sizeof(mbe_parms));
    mbe_parms *enh = calloc(1, sizeof(mbe_parms));
    if (!cur || !prev || !enh) return 1;

    uint8_t buf[2048];
    uint32_t frames = 0, crc = 0;
    int err_sum = 0, err_max = 0;
    uint16_t last_stream = 0;
    time_t start = time(NULL), last_keep = 0;

    while (time(NULL) - start < seconds) {
        if (time(NULL) - last_keep >= 5) {
            sendto(fd, con, sizeof(con), 0, (struct sockaddr *)&to, sizeof(to));
            last_keep = time(NULL);
        }
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        struct timeval tv = {0, 200000};
        if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0)
            continue;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n != DCS_PACKET_LEN)
            continue;
        if (memcmp(buf, "0001", 4) != 0)
            continue;
        /* Kopf-Pakete tragen keine Sprachdaten (12 Byte Null) - nicht
         * mitzaehlen, sonst sieht es nach Duplikaten aus. */
        int all_zero = 1;
        for (int i = 46; i < 58; i++)
            if (buf[i]) { all_zero = 0; break; }
        if (all_zero)
            continue;
        uint8_t flag = buf[45];
        uint16_t stream = (uint16_t)(buf[43] | (buf[44] << 8));
        const uint8_t *p = buf + 46;
        crc = crc32_calc(p, 12) ^ ((crc << 1) | (crc >> 31));
        frames++;
        last_stream = stream;

        {
            char bits[72], fr[4][24], d[49];
            short pcm[160];
            memset(d, 0, sizeof(d));
            for (int i = 0; i < 72; i++)
                bits[i] = (char)((p[i >> 3] >> (i & 7)) & 1);
            mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR, bits, fr);
            int e1 = 0, e2 = 0;
            char es[64] = {0};
            mbe1_processAmbe3600x2400Frame(pcm, &e1, &e2, es, (char (*)[24])fr,
                                           d, cur, prev, enh, 3);
            err_sum += e1 + e2;
            if (e1 + e2 > err_max) err_max = e1 + e2;
            if (wav) {
                fwrite(pcm, sizeof(short), 160, wav);
                samples += 160;
            }
        }
    }

    if (wav) {
        fseek(wav, 40, SEEK_SET);
        uint8_t sz[4];
        put_le32(sz, samples * 2);
        fwrite(sz, 1, 4, wav);
        fseek(wav, 4, SEEK_SET);
        put_le32(sz, samples * 2 + 36);
        fwrite(sz, 1, 4, wav);
        fclose(wav);
    }

    printf("dstarrecv: %u Rahmen, Stream %04x, CRC %08x, Korrekturen %d (max %d)\n",
           frames, last_stream, crc, err_sum, err_max);
    return 0;
}
