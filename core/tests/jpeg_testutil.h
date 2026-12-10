/*
 * jpeg_testutil.h - synthetic test images and an in-memory sink for the JPEG encoder and resize
 * tests and benches (test_jpeg.c, bench_jpeg.c). Synthetic input only (PLAN 10.1).
 */
#ifndef JPEG_TESTUTIL_H
#define JPEG_TESTUTIL_H

#include "okphoto.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Growable byte sink for okp_write_fn. fail_after >= 0 makes the write that would pass that many
 * bytes fail. */
typedef struct memsink {
    uint8_t *data;
    size_t   len, cap;
    long     fail_after;
    int      calls;
} memsink;

static inline int memsink_write(void *user, const uint8_t *d, size_t n)
{
    memsink *m = user;
    m->calls++;
    if (m->fail_after >= 0 && m->len + n > (size_t)m->fail_after) return 1;
    if (m->len + n > m->cap) {
        size_t cap = m->cap ? m->cap : 4096;
        while (cap < m->len + n) cap *= 2;
        uint8_t *p = realloc(m->data, cap);
        if (!p) return 1;
        m->data = p;
        m->cap = cap;
    }
    memcpy(m->data + m->len, d, n);
    m->len += n;
    return 0;
}

static inline void memsink_init(memsink *m)
{
    memset(m, 0, sizeof *m);
    m->fail_after = -1;
}

static inline void memsink_free(memsink *m)
{
    free(m->data);
    memset(m, 0, sizeof *m);
    m->fail_after = -1;
}

/* xorshift32, deterministic */
static uint32_t tu_rand_state = 2463534242u;
static inline uint32_t tu_rand(void)
{
    uint32_t x = tu_rand_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return tu_rand_state = x;
}

enum { IMG_GRADIENT = 0, IMG_NOISE = 1, IMG_CHART = 2, IMG_PHOTO = 3 };

/*
 * RGB8 (bpp 3) or RGBA8 (bpp 4) test image, rows packed. IMG_PHOTO is a smooth, photo-like mix of
 * gradients, soft discs and mild noise (fast to make at any size). IMG_CHART renders the built-in
 * chart through the public API when the size allows (>= 16 x 16), else falls back to the
 * gradient. Free with free().
 */
static inline uint8_t *tu_image(int kind, uint32_t w, uint32_t h, uint32_t bpp)
{
    uint8_t *p = malloc((size_t)w * h * bpp + 1);
    if (!p) return NULL;
    if (kind == IMG_CHART && w >= 16 && h >= 16) {
        okp_ctx *ctx = okp_ctx_new(NULL);
        okp_image *img = NULL;
        okp_base *base = NULL;
        okp_err err;
        okp_params prm;
        okp_params_init(&prm);
        int ok = ctx && okp_open_synthetic(ctx, w, h, &img, &err) == OKP_OK &&
                 okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err) == OKP_OK;
        okp_view view = {0, 0, 1, 1, w, h, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
        if (ok)
            ok = okp_render(base, &prm, &view, bpp == 3 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8, p,
                            (size_t)w * bpp, NULL, &err) == OKP_OK;
        okp_base_free(base);
        okp_close(img);
        okp_ctx_free(ctx);
        if (ok) return p;
        kind = IMG_GRADIENT;
    }
    if (kind == IMG_CHART) kind = IMG_GRADIENT;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *o = p + ((size_t)y * w + x) * bpp;
            double u = w > 1 ? (double)x / (w - 1) : 0.5, v = h > 1 ? (double)y / (h - 1) : 0.5;
            if (kind == IMG_NOISE) {
                uint32_t r = tu_rand();
                o[0] = (uint8_t)r;
                o[1] = (uint8_t)(r >> 8);
                o[2] = (uint8_t)(r >> 16);
            } else if (kind == IMG_GRADIENT) {
                o[0] = (uint8_t)(255 * u + 0.5);
                o[1] = (uint8_t)(255 * v + 0.5);
                o[2] = (uint8_t)(255 * (1 - (u + v) / 2) + 0.5);
            } else {
                double dx = u - 0.35, dy = v - 0.45, d1 = dx * dx + dy * dy;
                double ex = u - 0.7, ey = v - 0.6, d2 = ex * ex + ey * ey;
                double r = 60 + 120 * u + 70 / (1 + 40 * d1);
                double g = 50 + 90 * v + 80 / (1 + 60 * d2);
                double b = 140 - 80 * v + 40 * u;
                int n = (int)(tu_rand() % 9) - 4;
                double c[3] = {r + n, g + n, b + n};
                for (int i = 0; i < 3; i++) o[i] = (uint8_t)(c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i]);
            }
            if (bpp == 4) o[3] = 255;
        }
    }
    return p;
}

#endif /* JPEG_TESTUTIL_H */
