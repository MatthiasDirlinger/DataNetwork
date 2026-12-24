/* dsdecode - dekodiert mitgeschnittene DCS-Pakete (Hexzeilen) zu WAV und
 * meldet die Fehlerkorrektur je Rahmen. So laesst sich ein echter
 * Geraete-Mitschnitt gegen den eigenen Decoder pruefen.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    int bitoff = 0, lsb = 1;   /* LSB-first ist die reale Lage */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-i") && i + 1 < argc) in = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--bitoff") && i + 1 < argc) bitoff = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lsb")) lsb = 1;
    }
    if (!in || !out) {
        fprintf(stderr, "dsdecode -i pakete.txt -o ausgabe.wav\n");
        return 1;
    }
    FILE *fi = fopen(in, "r");
    if (!fi) { perror(in); return 1; }
    FILE *fo = fopen(out, "wb");
    if (!fo) { perror(out); return 1; }

    uint8_t h[44];
    memset(h, 0, sizeof(h));
    memcpy(h, "RIFF", 4); memcpy(h + 8, "WAVEfmt ", 8);
    h[16] = 16; h[20] = 1; h[22] = 1;
    h[24] = 0x40; h[25] = 0x1f;      /* 8000 Hz */
    h[28] = 0x80; h[29] = 0x3e;      /* 16000 Byte/s */
    h[32] = 2; h[34] = 16;
    memcpy(h + 36, "data", 4);
    fwrite(h, 1, 44, fo);

    mbe_parms *cur = calloc(1, sizeof(mbe_parms));
    mbe_parms *prev = calloc(1, sizeof(mbe_parms));
    mbe_parms *enh = calloc(1, sizeof(mbe_parms));

    char line[512];
    int frames = 0, err_sum = 0, err_max = 0;
    uint32_t samples = 0;

    while (fgets(line, sizeof(line), fi)) {
        char *p = strstr(line, "voll=");
        if (!p) continue;
        p += 5;
        uint8_t b[100];
        int n = 0;
        while (n < 100 && p[0] && p[1] &&
               ((p[0] >= '0' && p[0] <= '9') || (p[0] >= 'a' && p[0] <= 'f'))) {
            unsigned v;
            if (sscanf(p, "%2x", &v) != 1) break;
            b[n++] = (uint8_t)v;
            p += 2;
        }
        if (n < 100) continue;
        int all_zero = 1;
        for (int i = 46; i < 58; i++) if (b[i]) { all_zero = 0; break; }
        if (all_zero) continue;              /* Kopf-Paket */

        char bits[72], fr[4][24], d[49];
        short pcm[160];
        memset(d, 0, sizeof(d));
        for (int i = 0; i < 72; i++) {
            int bit = i + bitoff;
            int byte = 46 + (bit >> 3);
            int sh = lsb ? (bit & 7) : (7 - (bit & 7));
            if (byte >= 100) { bits[i] = 0; continue; }
            bits[i] = (char)((b[byte] >> sh) & 1);
        }
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR, bits, fr);
        int e1 = 0, e2 = 0;
        char es[64] = {0};
        mbe1_processAmbe3600x2400Frame(pcm, &e1, &e2, es, (char (*)[24])fr,
                                       d, cur, prev, enh, 3);
        fwrite(pcm, sizeof(short), 160, fo);
        samples += 160;
        fprintf(stderr, "  Rahmen %d: Korrekturen %d+%d\n", frames, e1, e2);
        frames++;
        err_sum += e1 + e2;
        if (e1 + e2 > err_max) err_max = e1 + e2;
    }

    fseek(fo, 40, SEEK_SET);
    uint8_t sz[4] = {(uint8_t)(samples * 2), (uint8_t)((samples * 2) >> 8),
                     (uint8_t)((samples * 2) >> 16), (uint8_t)((samples * 2) >> 24)};
    fwrite(sz, 1, 4, fo);
    fseek(fo, 4, SEEK_SET);
    uint32_t riff = samples * 2 + 36;
    uint8_t rs[4] = {(uint8_t)riff, (uint8_t)(riff >> 8), (uint8_t)(riff >> 16), (uint8_t)(riff >> 24)};
    fwrite(rs, 1, 4, fo);
    fclose(fo); fclose(fi);

    printf("dsdecode: %d Rahmen, %u Samples (%.2f s), Korrekturen gesamt %d, Maximum %d je Rahmen\n",
           frames, samples, samples / 8000.0, err_sum, err_max);
    return 0;
}
