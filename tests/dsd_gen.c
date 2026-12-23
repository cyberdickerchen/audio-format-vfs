/* SPDX-License-Identifier: GPL-3.0-or-later
 * dsd_gen <out.dsf> <rate_multiplier 1|2|4|8> <channel_type 1..7> <channels> <seconds>
 * 2nd-order sigma-delta of a sine (different pitch per channel) plus a little noise, as DSF. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
static void u32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void u64(FILE *f, uint64_t v) { fwrite(&v, 8, 1, f); }
int main(int argc, char **argv)
{
    if (argc != 6) { fprintf(stderr, "usage: dsd_gen out.dsf rate_multiplier(1|2|4|8) channel_type(1..7) channels seconds\n"); return 1; }
    int mult = atoi(argv[2]), ctype = atoi(argv[3]), ch = atoi(argv[4]);
    if (mult < 1 || mult > 8 || ctype < 1 || ctype > 7 || ch < 1 || ch > 6) { fprintf(stderr, "dsd_gen: bad arguments\n"); return 1; }
    double secs = atof(argv[5]);
    uint32_t rate = 2822400u * mult;
    uint64_t n = (uint64_t)(rate * secs);
    uint64_t blocks = (n / 8 + 4095) / 4096;           /* per channel */
    uint64_t data = blocks * 4096 * ch;
    FILE *f = fopen(argv[1], "wb");
    if (!f) { perror(argv[1]); return 1; }
    fwrite("DSD ", 1, 4, f); u64(f, 28); u64(f, 28 + 52 + 12 + data); u64(f, 0);
    fwrite("fmt ", 1, 4, f); u64(f, 52); u32(f, 1); u32(f, 0); u32(f, ctype); u32(f, ch);
    u32(f, rate); u32(f, 1); u64(f, n); u32(f, 4096); u32(f, 0);
    fwrite("data", 1, 4, f); u64(f, 12 + data);
    double s1[8] = {0}, s2[8] = {0}; int y[8] = {0};
    unsigned char *blk = calloc(ch, 4096);
    srand(1);
    for (uint64_t b = 0; b < blocks; b++) {
        memset(blk, 0, (size_t)ch * 4096);
        for (int c = 0; c < ch; c++)
            for (int byte = 0; byte < 4096; byte++)
                for (int bit = 0; bit < 8; bit++) {
                    uint64_t i = (b * 4096 + byte) * 8 + bit;
                    if (i >= n) continue;
                    double t = (double)i / rate;
                    double x = 0.4 * sin(2 * M_PI * (220.0 * (c + 1)) * t) + 0.001 * ((double)rand() / RAND_MAX - 0.5);
                    s1[c] += x - y[c]; s2[c] += s1[c] - y[c];
                    y[c] = s2[c] >= 0 ? 1 : -1;
                    if (y[c] > 0) blk[c * 4096 + byte] |= 1 << bit;      /* LSB first */
                }
        fwrite(blk, 1, (size_t)ch * 4096, f);
    }
    fclose(f);
    return 0;
}
