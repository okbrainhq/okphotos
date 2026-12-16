/* mkdng.c - a synthetic DNG for the native tests: every byte comes from this program (the core's
 * own test builder, core/tests/base_build.h), no real photo is used. A W x H 16-bit RGGB CFA of
 * smooth gradients, shifted by SEED so each file has its own content (and hash), with the
 * camera model of core/tests (LEICA Q2, which has a profile): the core decodes and develops it.
 *
 * With PREVIEW.JPG, the file also carries it as its embedded preview (a second IFD with a
 * JPEGInterchangeFormat pointer, as camera files do); the tests make it by exporting the
 * preview-less file with okphotoctl, so the preview shows the same picture.
 *
 *   cc -std=c11 -O1 -Icore/tests -o mkdng native/tests/mkdng.c
 *   mkdng W H SEED OUT.DNG [PREVIEW.JPG]
 */
#include "base_build.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct preview {
    uint8_t *p;
    size_t n;
} preview;

static void add_preview(tb_file *f, int ifd0, void *arg)
{
    (void)ifd0;
    const preview *pv = arg;
    int ifd = tb_ifd(f);
    tb_chain(f, ifd);
    uint32_t sub = 1, len = (uint32_t)pv->n;
    tb_u32(f, ifd, 0x00FE, 1, &sub); /* NewSubFileType: reduced resolution */
    tb_ref(f, ifd, 0x0201, TB_BLOB, tb_blob(f, pv->p, pv->n));
    tb_u32(f, ifd, 0x0202, 1, &len);
}

static int read_file(const char *path, preview *pv)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t cap = 1 << 16;
    pv->p = malloc(cap);
    pv->n = 0;
    size_t got;
    while (pv->p && (got = fread(pv->p + pv->n, 1, cap - pv->n, f)) > 0) {
        pv->n += got;
        if (pv->n == cap) {
            uint8_t *q = cap < (64u << 20) ? realloc(pv->p, cap * 2) : NULL;
            if (!q) {
                free(pv->p);
                pv->p = NULL;
                break;
            }
            pv->p = q;
            cap *= 2;
        }
    }
    int bad = ferror(f) || !pv->p || pv->n < 4;
    fclose(f);
    return bad ? -1 : 0;
}

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6) {
        fprintf(stderr, "usage: mkdng W H SEED OUT [PREVIEW.JPG]\n");
        return 2;
    }
    preview pv = {NULL, 0};
    if (argc == 6 && read_file(argv[5], &pv) != 0) {
        perror(argv[5]);
        return 1;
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
    if (pv.p) {
        o.extra = add_preview;
        o.extra_arg = &pv;
    }
    size_t n = 0;
    uint8_t *p = bb_dng(cfa, W, H, &o, &n);
    free(cfa);
    free(pv.p);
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
