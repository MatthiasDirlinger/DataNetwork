/* dstarcall - Testruf: bucht sich als DCS-Client ein und sendet einen
 * synthetischen D-Star-Sprachstrom. Damit laesst sich die Kette
 * Server -> Router -> Bruecke ohne Funkgeraet pruefen.
 *
 *   dstarcall --host 127.0.0.1 --port 30051 --call OE3CDW --module Z
 *             --text tone --seconds 5
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include "mbevocoder/mbevocoder.h"

#define DCS_CONNECT_LEN 519
#define DCS_PACKET_LEN  100
#define HEADER_LEN       39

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
    if (module)
        dst[7] = (uint8_t)module;
}

static void put_call8(uint8_t *dst, const char *call)
{
    memset(dst, ' ', 8);
    size_t n = strlen(call);
    if (n > 8) n = 8;
    memcpy(dst, call, n);
}

static void build_header(uint8_t *h, const char *call, char module,
                         const char *refname)
{
    memset(h, 0, HEADER_LEN);
    h[0] = h[1] = h[2] = 0x00;
    uint8_t id[8];
    put_call(id, refname, module);
    memcpy(h + 3, id, 8);          /* RPT2 */
    memcpy(h + 11, id, 8);         /* RPT1 */
    memcpy(h + 19, "CQCQCQ  ", 8); /* UR */
    put_call8(h + 27, call);       /* MY */
    memcpy(h + 35, "DUDE", 4);     /* Suffix wie DudeShield */
}

static short *load_wav(const char *path, int *count_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 44) { fclose(f); return NULL; }
    unsigned char *raw = malloc((size_t)sz);
    if (!raw) { fclose(f); return NULL; }
    if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(raw); return NULL; }
    fclose(f);
    if (memcmp(raw, "RIFF", 4) || memcmp(raw + 8, "WAVE", 4)) {
        fprintf(stderr, "dstarcall: %s ist keine WAV-Datei\n", path);
        free(raw);
        return NULL;
    }
    int fmt = 0, ch = 1, rate = 8000, bits = 16;
    unsigned char *data = NULL;
    unsigned int data_len = 0;
    size_t pos = 12;
    while (pos + 8 <= (size_t)sz) {
        unsigned int len = (unsigned int)raw[pos + 4] |
                           ((unsigned int)raw[pos + 5] << 8) |
                           ((unsigned int)raw[pos + 6] << 16) |
                           ((unsigned int)raw[pos + 7] << 24);
        unsigned char *c = raw + pos + 8;
        if (!memcmp(raw + pos, "fmt ", 4) && len >= 16) {
            int af = c[0] | (c[1] << 8);
            ch = c[2] | (c[3] << 8);
            rate = c[4] | (c[5] << 8) | (c[6] << 16) | (c[7] << 24);
            bits = c[14] | (c[15] << 8);
            fmt = (af == 1);
        } else if (!memcmp(raw + pos, "data", 4)) {
            data = c;
            data_len = len;
            if (pos + 8 + len > (size_t)sz) data_len = (unsigned int)((size_t)sz - pos - 8);
        }
        pos += 8 + len + (len & 1);
    }
    int bytes = bits / 8;
    if (!data || !fmt || ch < 1 || (bytes != 1 && bytes != 2) || rate < 1000) {
        fprintf(stderr, "dstarcall: WAV nicht unterstuetzt (PCM 8/16 Bit erwartet)\n");
        free(raw);
        return NULL;
    }
    int frames = (int)(data_len / ((unsigned int)bytes * (unsigned int)ch));
    short *mono = malloc(sizeof(short) * (size_t)(frames ? frames : 1));
    if (!mono) { free(raw); return NULL; }
    for (int i = 0; i < frames; i++) {
        const unsigned char *p = data + (size_t)i * (unsigned int)bytes * (unsigned int)ch;
        short v;
        if (bytes == 1) v = (short)(((int)p[0] - 128) << 8);
        else v = (short)(p[0] | (p[1] << 8));
        mono[i] = v;
    }
    free(raw);
    if (rate != 8000 && frames > 0) {
        double ratio = (double)rate / 8000.0;
        int outn = (int)(frames / ratio);
        if (outn < 1) outn = 1;
        short *out = malloc(sizeof(short) * (size_t)outn);
        if (!out) { free(mono); return NULL; }
        for (int i = 0; i < outn; i++) {
            double src = i * ratio;
            int i0 = (int)src;
            double frac = src - i0;
            int i1 = i0 + 1 < frames ? i0 + 1 : i0;
            double a = mono[i0], b = mono[i1];
            long v = (long)(a + (b - a) * frac);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[i] = (short)v;
        }
        free(mono);
        mono = out;
        frames = outn;
    }
    *count_out = frames;
    return mono;
}

static void send_dcs(int fd, struct sockaddr_in *to, const uint8_t *hdr,
                     uint16_t stream, uint8_t flag, const uint8_t *data)
{
    uint8_t pkt[DCS_PACKET_LEN];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, "0001", 4);
    memcpy(pkt + 4, hdr, HEADER_LEN);
    pkt[43] = (uint8_t)(stream & 0xff);
    pkt[44] = (uint8_t)(stream >> 8);
    pkt[45] = flag;
    if (data)
        memcpy(pkt + 46, data, 12);
    sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)to, sizeof(*to));
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    int port = 30051;
    const char *call = "OE3CDW";
    char module = 'Z';
    const char *refname = "DCS030";
    int seconds = 5;
    const char *replay = NULL;
    const char *wavfile = NULL;
    int repeat = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--call") && i + 1 < argc) call = argv[++i];
        else if (!strcmp(argv[i], "--module") && i + 1 < argc) module = argv[++i][0];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) refname = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--replay") && i + 1 < argc) replay = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wavfile = argv[++i];
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = atoi(argv[++i]);
    }

    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &to.sin_addr) != 1) {
        fprintf(stderr, "dstarcall: ungueltige Adresse %s\n", host);
        return 1;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    /* Verbindungspaket genau wie DudeShield: Rufzeichen (8), Modul,
     * Modul, 0x0b, 508 Nullbytes. */
    uint8_t con[DCS_CONNECT_LEN];
    memset(con, 0, sizeof(con));
    put_call8(con, call);
    con[8] = (uint8_t)module;
    con[9] = (uint8_t)module;
    con[10] = 0x0b;
    int got_ack = 0;
    for (int tries = 0; tries < 5 && !got_ack; tries++) {
        sendto(fd, con, sizeof(con), 0, (struct sockaddr *)&to, sizeof(to));
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval tv = {1, 0};
        if (select(fd + 1, &set, NULL, NULL, &tv) > 0) {
            uint8_t ack[64];
            ssize_t r = recvfrom(fd, ack, sizeof(ack), 0, NULL, NULL);
            if (r >= 13 && !memcmp(ack + 10, "ACK", 3))
                got_ack = 1;
        }
    }
    if (!got_ack) {
        fprintf(stderr, "dstarcall: kein ACK von %s:%d\n", host, port);
        close(fd);
        return 1;
    }

    uint8_t hdr[HEADER_LEN];
    build_header(hdr, call, module, refname);
    uint16_t stream = (uint16_t)((rand() & 0x3fff) | 1);

    mbe_encoder *enc = mbe_encoderCreate(MBE_RATE_AMBE3600x2400, NULL);
    if (!enc) { fprintf(stderr, "dstarcall: Encoder fehlt\n"); return 1; }

    send_dcs(fd, &to, hdr, stream, 0x00, NULL);   /* Kopf */

    if (replay) {
        /* Aufgezeichnete echte Rahmen abspielen: 12 Byte je Paket ab
         * Offset 46 aus den Log-Zeilen (voll=<hex>). */
        uint8_t pl[1024][12];
        int cnt = 0;
        FILE *fp = fopen(replay, "r");
        if (!fp) { perror(replay); return 1; }
        char line[512];
        while (fgets(line, sizeof(line), fp) && cnt < 1024) {
            char *q = strstr(line, "voll=");
            if (!q) continue;
            q += 5;
            if (strlen(q) < 100 * 2) continue;
            uint8_t b[100];
            int ok = 1;
            for (int i = 0; i < 100; i++) {
                unsigned v;
                if (sscanf(q + i * 2, "%2x", &v) != 1) { ok = 0; break; }
                b[i] = (uint8_t)v;
            }
            if (!ok) continue;
            int zero = 1;
            for (int i = 46; i < 58; i++) if (b[i]) { zero = 0; break; }
            if (zero) continue;
            memcpy(pl[cnt++], b + 46, 12);
        }
        fclose(fp);
        if (!cnt) { fprintf(stderr, "dstarcall: keine Rahmen in %s\n", replay); return 1; }
        fprintf(stderr, "dstarcall: %d echte Rahmen, %d Durchlaeufe\n", cnt, repeat);
        for (int r = 0; r < repeat; r++)
            for (int f = 0; f < cnt; f++) {
                uint8_t flag = (uint8_t)((r * cnt + f) % 21);
                send_dcs(fd, &to, hdr, stream, flag, pl[f]);
                struct timespec ts = {0, 20000000L};
                nanosleep(&ts, NULL);
            }
        send_dcs(fd, &to, hdr, stream, 0x40, pl[cnt - 1]);
        mbe_encoderDestroy(enc);
        close(fd);
        return 0;
    }

    int wav_frames = 0;
    short *wav_pcm = NULL;
    int frames = seconds * 50;
    if (wavfile) {
        wav_pcm = load_wav(wavfile, &wav_frames);
        if (!wav_pcm) { mbe_encoderDestroy(enc); close(fd); return 1; }
        frames = (wav_frames + 159) / 160;
        fprintf(stderr, "dstarcall: WAV %s (%d Samples, %d Rahmen, %.2f s)\n",
                wavfile, wav_frames, frames, frames * 0.020);
    }
    uint32_t crc = 0;
    short pcm[160];
    char bits[160];
    uint8_t payload[12];

    for (int f = 0; f < frames; f++) {
        if (wav_pcm) {
            for (int i = 0; i < 160; i++) {
                int idx = f * 160 + i;
                pcm[i] = idx < wav_frames ? wav_pcm[idx] : 0;
            }
        } else {
            double t0 = f * 0.020;
            for (int i = 0; i < 160; i++) {
                double t = t0 + i / 8000.0;
                /* Zwei Toene im Wechsel, damit man den Test erkennt */
                double f1 = (f < frames / 2) ? 700.0 : 1100.0;
                pcm[i] = (short)(9000.0 * sin(2 * M_PI * f1 * t));
            }
        }
        memset(bits, 0, sizeof(bits));
        if (mbe_encoderEncode(enc, pcm, MBE_LAYOUT_DSTAR, bits) != 0)
            continue;
        memset(payload, 0, sizeof(payload));
        for (int i = 0; i < 72; i++)          /* LSB-first, wie auf der Luft */
            if (bits[i] & 1)
                payload[i >> 3] |= (uint8_t)(1u << (i & 7));
        uint8_t flag = (uint8_t)((f + 1) % 21);
        if (f == frames - 1)
            flag |= 0x40;
        crc = crc32_calc(payload, 12) ^ ((crc << 1) | (crc >> 31));
        send_dcs(fd, &to, hdr, stream, flag, payload);
        struct timespec ts = {0, 20000000L};
        nanosleep(&ts, NULL);
    }

    fprintf(stderr, "dstarcall: %d Rahmen gesendet (Stream %04x, Ruf %s, Modul %c, CRC %08x)\n",
            frames, stream, call, module, crc);
    free(wav_pcm);
    mbe_encoderDestroy(enc);
    close(fd);
    return 0;
}
