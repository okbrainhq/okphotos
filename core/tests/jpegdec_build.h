/*
 * jpegdec_build.h - a small JPEG writer for the decoder's tests (test_jpegdec.c, the seeds of
 * fuzz_jpegdec.c). Synthetic input only (PLAN 10.1).
 *
 * It writes what the core's own encoder does not: any sampling factors (4:4:4, 4:2:2, 4:4:0,
 * 4:2:0, 4:1:1, greyscale), restart intervals, SOF1, 16-bit quantisation tables, extra APPn
 * segments; and it keeps its own reconstruction of every component (dequantised coefficients
 * through a floating-point inverse DCT), which is the reference the decoder is compared with.
 * Huffman coding uses the typical tables of T.81 Annex K.3 (okp__jpeg_std_huff).
 */
#ifndef JPEGDEC_BUILD_H
#define JPEGDEC_BUILD_H

#include "encode/okp_jpeg.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct jb_opts {
    int w, h;
    int ncomp;        /* 1 or 3 (4 writes a CMYK-like frame for the "unsupported" tests) */
    int hs[4], vs[4]; /* sampling factors */
    int restart;      /* MCUs per restart interval, 0 = none */
    int quality;      /* 1..100 */
    int sof;          /* frame marker: 0xC0 baseline, 0xC1 extended sequential, others for tests */
    int dqt16;        /* write 16-bit quantisation tables */
    int precision;    /* sample precision written in the frame header (8) */
    int pattern;      /* 0 smooth, 1 smooth with fine detail */
    int no_jfif;      /* omit APP0 */
} jb_opts;

typedef struct jb_jpeg {
    uint8_t *data;
    size_t   len, cap;
    size_t   scan_off;   /* offset of the entropy-coded data */
    uint8_t *recon[4];   /* reconstructed samples of each component, rw[c] x rh[c] (block padded) */
    int      rw[4], rh[4];
    int      hmax, vmax;
    /* bit writer */
    uint32_t acc;
    int      nacc;
} jb_jpeg;

static inline void jb_put(jb_jpeg *j, const void *p, size_t n)
{
    if (j->len + n > j->cap) {
        j->cap = (j->cap ? j->cap * 2 : 4096) + n;
        j->data = realloc(j->data, j->cap);
    }
    memcpy(j->data + j->len, p, n);
    j->len += n;
}
static inline void jb_u8(jb_jpeg *j, int v)
{
    uint8_t b = (uint8_t)v;
    jb_put(j, &b, 1);
}
static inline void jb_u16(jb_jpeg *j, int v)
{
    jb_u8(j, v >> 8);
    jb_u8(j, v & 255);
}
static inline void jb_bits(jb_jpeg *j, uint32_t code, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        j->acc = (j->acc << 1) | ((code >> i) & 1);
        if (++j->nacc == 8) {
            jb_u8(j, (int)(j->acc & 255));
            if ((j->acc & 255) == 255) jb_u8(j, 0);
            j->acc = 0;
            j->nacc = 0;
        }
    }
}
static inline void jb_flush(jb_jpeg *j)
{
    while (j->nacc) jb_bits(j, 1, 1);
}

typedef struct jb_codes {
    uint16_t code[256];
    uint8_t  len[256];
} jb_codes;

static inline void jb_make_codes(const okp__jpeg_huff *h, jb_codes *c)
{
    memset(c, 0, sizeof *c);
    uint32_t code = 0;
    int      k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < h->bits[l]; i++, k++, code++) {
            c->code[h->vals[k]] = (uint16_t)code;
            c->len[h->vals[k]] = (uint8_t)l;
        }
        code <<= 1;
    }
}

static inline int jb_size(int v)
{
    int a = v < 0 ? -v : v, s = 0;
    while (a) {
        s++;
        a >>= 1;
    }
    return s;
}

static const uint8_t jb_zigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                      12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                      35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                      58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/* The picture: component c (0 Y, 1 Cb, 2 Cr) at the pixel position (x, y). Pattern 0 is smooth
 * at every picture size (periods of 70 pixels and more); pattern 1 adds fine detail. */
static inline double jb_source(int c, double x, double y, int pattern)
{
    const double pi = 3.14159265358979323846;
    double       s;
    if (c == 0)
        s = 128 + 60 * sin(2 * pi * (x / 97 + y / 211)) + 30 * cos(2 * pi * y / 71) + 0.1 * x;
    else if (c == 1)
        s = 128 + 50 * cos(2 * pi * (x / 131 - y / 173)) - 0.12 * y;
    else
        s = 128 + 45 * sin(2 * pi * (x / 190 + y / 89)) + 0.15 * x;
    if (pattern == 1) s += 25 * sin(2 * pi * x / 7) * cos(2 * pi * y / 9);
    return s < 0 ? 0 : s > 255 ? 255 : s;
}

static inline void jb_free(jb_jpeg *j)
{
    free(j->data);
    for (int c = 0; c < 4; c++) free(j->recon[c]);
    memset(j, 0, sizeof *j);
}

static inline void jb_defaults(jb_opts *o, int w, int h, int ncomp, int hs, int vs)
{
    memset(o, 0, sizeof *o);
    o->w = w;
    o->h = h;
    o->ncomp = ncomp;
    for (int c = 0; c < 4; c++) o->hs[c] = o->vs[c] = 1;
    o->hs[0] = hs;
    o->vs[0] = vs;
    o->quality = 90;
    o->sof = 0xC0;
    o->precision = 8;
}

static inline void jb_build(const jb_opts *o, jb_jpeg *j)
{
    memset(j, 0, sizeof *j);
    static double cosv[8][8];
    if (cosv[0][0] == 0)
        for (int x = 0; x < 8; x++)
            for (int u = 0; u < 8; u++)
                cosv[x][u] = (u ? 0.5 : 0.35355339059327373) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16);
    int hmax = 1, vmax = 1;
    for (int c = 0; c < o->ncomp; c++) {
        if (o->hs[c] > hmax) hmax = o->hs[c];
        if (o->vs[c] > vmax) vmax = o->vs[c];
    }
    if (o->ncomp == 1) hmax = vmax = 1;
    j->hmax = hmax;
    j->vmax = vmax;
    const int mcux = (o->w + 8 * hmax - 1) / (8 * hmax), mcuy = (o->h + 8 * vmax - 1) / (8 * vmax);

    uint16_t q[2][64]; /* natural order */
    okp__jpeg_quant_table(o->quality, 0, q[0]);
    okp__jpeg_quant_table(o->quality, 1, q[1]);

    jb_u16(j, 0xFFD8);
    if (!o->no_jfif) {
        static const uint8_t jfif[] = {0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 2, 0, 0, 1, 0, 1, 0, 0};
        jb_put(j, jfif, sizeof jfif);
    }
    /* An APP1 segment with marker-like bytes inside: skipped by its length. */
    static const uint8_t app1[] = {0xFF, 0xE1, 0, 12, 'E', 'x', 'i', 'f', 0, 0, 0xFF, 0xD9, 0xFF, 0xDA};
    jb_put(j, app1, sizeof app1);
    for (int t = 0; t < (o->ncomp == 1 ? 1 : 2); t++) {
        jb_u16(j, 0xFFDB);
        jb_u16(j, o->dqt16 ? 131 : 67);
        jb_u8(j, (o->dqt16 ? 0x10 : 0) | t);
        for (int i = 0; i < 64; i++) {
            if (o->dqt16)
                jb_u16(j, q[t][jb_zigzag[i]]);
            else
                jb_u8(j, q[t][jb_zigzag[i]]);
        }
    }
    jb_u8(j, 0xFF);
    jb_u8(j, o->sof);
    jb_u16(j, 8 + 3 * o->ncomp);
    jb_u8(j, o->precision);
    jb_u16(j, o->h);
    jb_u16(j, o->w);
    jb_u8(j, o->ncomp);
    for (int c = 0; c < o->ncomp; c++) {
        jb_u8(j, c + 1);
        jb_u8(j, (o->hs[c] << 4) | o->vs[c]);
        jb_u8(j, c ? 1 : 0);
    }
    jb_codes codes[4];
    for (int t = 0; t < 4; t++) {
        const okp__jpeg_huff *h = okp__jpeg_std_huff(t);
        jb_make_codes(h, &codes[t]);
        if (o->ncomp == 1 && t >= 2) continue;
        jb_u16(j, 0xFFC4);
        jb_u16(j, 19 + h->nvals);
        jb_u8(j, ((t & 1) << 4) | (t >> 1));
        jb_put(j, h->bits + 1, 16);
        jb_put(j, h->vals, (size_t)h->nvals);
    }
    if (o->restart) {
        jb_u16(j, 0xFFDD);
        jb_u16(j, 4);
        jb_u16(j, o->restart);
    }
    jb_u16(j, 0xFFDA);
    jb_u16(j, 6 + 2 * o->ncomp);
    jb_u8(j, o->ncomp);
    for (int c = 0; c < o->ncomp; c++) {
        jb_u8(j, c + 1);
        jb_u8(j, c ? 0x11 : 0x00);
    }
    jb_u8(j, 0);
    jb_u8(j, 63);
    jb_u8(j, 0);
    j->scan_off = j->len;

    int hs[4], vs[4];
    for (int c = 0; c < o->ncomp; c++) {
        hs[c] = o->ncomp == 1 ? 1 : o->hs[c];
        vs[c] = o->ncomp == 1 ? 1 : o->vs[c];
        j->rw[c] = mcux * hs[c] * 8;
        j->rh[c] = mcuy * vs[c] * 8;
        j->recon[c] = calloc((size_t)j->rw[c] * j->rh[c], 1);
    }
    int pred[4] = {0, 0, 0, 0}, rst = 0, left = o->restart;
    for (int my = 0; my < mcuy; my++) {
        for (int mx = 0; mx < mcux; mx++) {
            if (o->restart) {
                if (left == 0) {
                    jb_flush(j);
                    jb_u16(j, 0xFFD0 + rst);
                    rst = (rst + 1) & 7;
                    left = o->restart;
                    memset(pred, 0, sizeof pred);
                }
                left--;
            }
            for (int c = 0; c < o->ncomp; c++) {
                const uint16_t *qt = q[c ? 1 : 0];
                const jb_codes *dcc = &codes[c ? 2 : 0], *acc = &codes[c ? 3 : 1];
                for (int by = 0; by < vs[c]; by++) {
                    for (int bx = 0; bx < hs[c]; bx++) {
                        const int x0 = (mx * hs[c] + bx) * 8, y0 = (my * vs[c] + by) * 8;
                        double    f[64], F[64];
                        for (int y = 0; y < 8; y++)
                            for (int x = 0; x < 8; x++) {
                                /* Centre of the component sample in picture coordinates; the
                                 * padding beyond the picture repeats its last column and row, as
                                 * encoders do. */
                                const int cw = (o->w * hs[c] + hmax - 1) / hmax, ch = (o->h * vs[c] + vmax - 1) / vmax;
                                const int sx = x0 + x < cw ? x0 + x : cw - 1, sy = y0 + y < ch ? y0 + y : ch - 1;
                                const double px = (sx + 0.5) * hmax / hs[c], py = (sy + 0.5) * vmax / vs[c];
                                f[y * 8 + x] = jb_source(o->ncomp == 1 ? 0 : c, px, py, o->pattern) - 128;
                            }
                        int zq[64];
                        for (int v = 0; v < 8; v++)
                            for (int u = 0; u < 8; u++) {
                                double s = 0;
                                for (int y = 0; y < 8; y++)
                                    for (int x = 0; x < 8; x++) s += f[y * 8 + x] * cosv[x][u] * cosv[y][v];
                                F[v * 8 + u] = s;
                            }
                        double deq[64];
                        for (int i = 0; i < 64; i++) {
                            const int n = jb_zigzag[i];
                            zq[i] = (int)lrint(F[n] / qt[n]);
                            deq[n] = (double)zq[i] * qt[n];
                        }
                        for (int y = 0; y < 8; y++)
                            for (int x = 0; x < 8; x++) {
                                double s = 0;
                                for (int v = 0; v < 8; v++)
                                    for (int u = 0; u < 8; u++) s += deq[v * 8 + u] * cosv[x][u] * cosv[y][v];
                                long p = lrint(s) + 128;
                                j->recon[c][(size_t)(y0 + y) * j->rw[c] + x0 + x] = (uint8_t)(p < 0 ? 0 : p > 255 ? 255 : p);
                            }
                        /* entropy coding */
                        int diff = zq[0] - pred[c];
                        pred[c] = zq[0];
                        int s = jb_size(diff);
                        jb_bits(j, dcc->code[s], dcc->len[s]);
                        if (s) jb_bits(j, (uint32_t)(diff < 0 ? diff + (1 << s) - 1 : diff), s);
                        int run = 0;
                        for (int i = 1; i < 64; i++) {
                            if (zq[i] == 0) {
                                run++;
                                continue;
                            }
                            while (run > 15) {
                                jb_bits(j, acc->code[0xF0], acc->len[0xF0]);
                                run -= 16;
                            }
                            s = jb_size(zq[i]);
                            jb_bits(j, acc->code[(run << 4) | s], acc->len[(run << 4) | s]);
                            jb_bits(j, (uint32_t)(zq[i] < 0 ? zq[i] + (1 << s) - 1 : zq[i]), s);
                            run = 0;
                        }
                        if (run) jb_bits(j, acc->code[0], acc->len[0]);
                    }
                }
            }
        }
    }
    jb_flush(j);
    jb_u16(j, 0xFFD9);
}

#endif /* JPEGDEC_BUILD_H */
