/* mkdng.c - a synthetic DNG for the native tests: every byte comes from this program (the core's
 * own test builder, core/tests/base_build.h), no real photo is used. A W x H 16-bit RGGB CFA of
 * smooth gradients, shifted by SEED so each file has its own content (and hash), with the
 * camera model of core/tests (LEICA Q2, which has a profile): the core decodes and develops it.
 *
 *   cc -std=c11 -O1 -Icore/tests -o mkdng native/tests/mkdng.c
 *   mkdng W H SEED OUT.DNG
 */
#include "base_build.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: mkdng W H SEED OUT\n");
        return 2;
    }
    long w = strtol(argv[1], NULL, 10), h = strtol(argv[2], NULL, 10), seed = strtol(argv[3], NULL, 10);
    if (w < 64 || h < 64 || w > 8192 || h > 8192 || (w & 1) || (h & 1) || seed < 0) {
        fprintf(stderr, "mkdng: W and H must be even, 64..8192; SEED >= 0\n");
        return 2;
    }
    uint32_t W = (uint32_t)w, H = (uint32_t)h;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    if (!cfa) return 1;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            uint32_t v = 600 + (x * 9000u) / W + (y * 5000u) / H + (uint32_t)((seed * 37) % 997);
            if (((x / 32) + (y / 32)) & 1) v += 700;
            cfa[(size_t)y * W + x] = (uint16_t)(v > 16383 ? 16383 : v);
        }
    bb_opts o = BB_DEFAULTS;
    size_t n = 0;
    uint8_t *p = bb_dng(cfa, W, H, &o, &n);
    free(cfa);
    if (!p) return 1;
    FILE *f = fopen(argv[4], "wb");
    int ok = f && fwrite(p, 1, n, f) == n;
    if (f && fclose(f) != 0) ok = 0;
    free(p);
    if (!ok) {
        perror(argv[4]);
        return 1;
    }
    return 0;
}
