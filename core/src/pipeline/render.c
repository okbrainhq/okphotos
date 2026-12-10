/*
 * render.c - okp_render, okp_render_size and okp_histogram.
 *
 * WP-00 STUB of pipeline stages 7-13. It applies the geometry (stage 12, point of view only:
 * bilinear sampling, no area filter), exposure (stage 8) and a plain output transform (stage 13:
 * Rec.2020 -> sRGB matrix, clip, sRGB transfer curve, no gamut mapping, no dither). Every other
 * parameter is accepted and ignored. WP-A5 replaces this file with the scalar reference pipeline;
 * the entry-point argument checks below are part of the contract and stay.
 */
#include "okp_internal.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int okp__cap_render(void)
{
    return 0; /* WP-A5 returns 1 */
}

/* sRGB transfer curve (IEC 61966-2-1), linear 0..1 -> encoded 0..1. */
static float srgb_encode(float v)
{
    return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

/* 8-bit output goes through a table indexed by 16-bit linear values. */
static uint8_t       g_lut8[65536];
static pthread_once_t g_lut_once = PTHREAD_ONCE_INIT;

static void lut_init(void)
{
    for (int i = 0; i < 65536; i++) {
        float e = srgb_encode((float)i / 65535.0f);
        g_lut8[i] = (uint8_t)(e * 255.0f + 0.5f);
    }
}

static inline float clamp01(float v)
{
    /* Written so that NaN maps to 0. */
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

/* Bilinear sample of the base at continuous base coordinates; black outside the image. */
static void sample(const okp_base *base, double bx, double by, float rgb[3])
{
    double fx = bx - 0.5, fy = by - 0.5;
    if (fx < -0.5 || fy < -0.5 || fx > base->width - 0.5 || fy > base->height - 0.5) {
        rgb[0] = rgb[1] = rgb[2] = 0.0f;
        return;
    }
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy;
    if (x0 > base->width - 1) x0 = base->width - 1;
    if (y0 > base->height - 1) y0 = base->height - 1;
    uint32_t x1 = x0 + 1 < base->width ? x0 + 1 : x0;
    uint32_t y1 = y0 + 1 < base->height ? y0 + 1 : y0;
    float ax = (float)(fx - x0), ay = (float)(fy - y0);
    if (ax > 1.0f) ax = 1.0f;
    if (ay > 1.0f) ay = 1.0f;
    const float *r0 = base->px + (size_t)y0 * base->stride;
    const float *r1 = base->px + (size_t)y1 * base->stride;
    for (int c = 0; c < 3; c++) {
        float top = r0[(size_t)x0 * 3 + c] * (1.0f - ax) + r0[(size_t)x1 * 3 + c] * ax;
        float bot = r1[(size_t)x0 * 3 + c] * (1.0f - ax) + r1[(size_t)x1 * 3 + c] * ax;
        rgb[c] = top * (1.0f - ay) + bot * ay;
    }
}

static int check_view(const okp_view *view, okp_err *err)
{
    if (!(view->w > 0.0) || !(view->h > 0.0) || !(view->x >= -1e-6) || !(view->y >= -1e-6) ||
        !(view->x + view->w <= 1.0 + 1e-6) || !(view->y + view->h <= 1.0 + 1e-6))
        return okp__fail(err, OKP_E_INVALID, "okp_render: view rectangle is outside the image");
    if (view->out_w < 1 || view->out_h < 1 || view->out_w > OKP_MAX_OUT_DIM || view->out_h > OKP_MAX_OUT_DIM)
        return okp__fail(err, OKP_E_INVALID, "okp_render: output size %ux%u is outside 1..%u",
                         (unsigned)view->out_w, (unsigned)view->out_h, OKP_MAX_OUT_DIM);
    if (view->flags & ~(uint32_t)OKP_VIEW_NO_CROP) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown view flag");
    if (view->colorspace == OKP_CS_DISPLAY_P3)
        return okp__fail(err, OKP_E_UNSUPPORTED, "okp_render: Display P3 output is not available yet");
    if (view->colorspace != OKP_CS_SRGB) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown colour space");
    return OKP_OK;
}

int okp_render_size(const okp_base *base, const okp_params *params, uint32_t view_flags, uint32_t *w,
                    uint32_t *h, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !w || !h) return okp__fail(err, OKP_E_INVALID, "okp_render_size: NULL argument");
    okp__geom g;
    int rc = okp__geom_init(&g, base->width, base->height, base->img->orientation, params, view_flags, err);
    if (rc != OKP_OK) return rc;
    *w = g.dev_w;
    *h = g.dev_h;
    return OKP_OK;
}

int okp_render(okp_base *base, const okp_params *params, const okp_view *view, okp_pixfmt fmt,
               uint8_t *dst, size_t stride, const okp_cancel *cancel, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !view || !dst) return okp__fail(err, OKP_E_INVALID, "okp_render: NULL argument");
    size_t bpp = okp_pixfmt_bytes(fmt);
    if (bpp == 0) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown pixel format %d", (int)fmt);
    int rc = check_view(view, err);
    if (rc != OKP_OK) return rc;
    if (stride < (size_t)view->out_w * bpp)
        return okp__fail(err, OKP_E_INVALID, "okp_render: stride %zu is smaller than a row (%zu bytes)", stride,
                         (size_t)view->out_w * bpp);
    if (!base->px) return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "tile-based bases are not implemented yet (WP-A4)");
    okp__geom g;
    rc = okp__geom_init(&g, base->width, base->height, base->img->orientation, params, view->flags, err);
    if (rc != OKP_OK) return rc;
    pthread_once(&g_lut_once, lut_init);

    const float gain = powf(2.0f, params->exposure);
    const int sixteen = fmt == OKP_PIX_RGBA16 || fmt == OKP_PIX_RGB16;
    const int alpha = fmt == OKP_PIX_RGBA8 || fmt == OKP_PIX_RGBA16;

    for (uint32_t oy = 0; oy < view->out_h; oy++) {
        if ((oy & 15u) == 0 && okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
        uint8_t *row = dst + (size_t)oy * stride;
        double v = view->y + (oy + 0.5) / view->out_h * view->h;
        for (uint32_t ox = 0; ox < view->out_w; ox++) {
            double u = view->x + (ox + 0.5) / view->out_w * view->w;
            double bx, by;
            okp__geom_dev_to_base(&g, u, v, &bx, &by);
            float in[3], lin[3];
            sample(base, bx, by, in);
            for (int c = 0; c < 3; c++) {
                lin[c] = clamp01(gain * (okp__rec2020_to_srgb[c][0] * in[0] + okp__rec2020_to_srgb[c][1] * in[1] +
                                         okp__rec2020_to_srgb[c][2] * in[2]));
            }
            if (sixteen) {
                uint16_t px[4];
                for (int c = 0; c < 3; c++) px[c] = (uint16_t)(srgb_encode(lin[c]) * 65535.0f + 0.5f);
                px[3] = 65535;
                memcpy(row + (size_t)ox * bpp, px, bpp);
            } else {
                uint8_t *px = row + (size_t)ox * bpp;
                for (int c = 0; c < 3; c++) px[c] = g_lut8[(uint32_t)(lin[c] * 65535.0f + 0.5f)];
                if (alpha) px[3] = 255;
            }
        }
    }
    return OKP_OK;
}

int okp_histogram(okp_base *base, const okp_params *params, uint32_t hist[4][256], okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !hist) return okp__fail(err, OKP_E_INVALID, "okp_histogram: NULL argument");
    uint32_t w, h;
    int rc = okp_render_size(base, params, 0, &w, &h, err);
    if (rc != OKP_OK) return rc;
    /* Reduce so that the long edge is at most 1024 pixels. */
    uint32_t longest = w > h ? w : h;
    if (longest > 1024) {
        w = (uint32_t)((uint64_t)w * 1024 / longest);
        h = (uint32_t)((uint64_t)h * 1024 / longest);
        if (w == 0) w = 1;
        if (h == 0) h = 1;
    }
    size_t stride = (size_t)w * 4;
    uint8_t *px = okp_pixels_alloc(stride * h);
    if (!px) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    okp_view view = {0.0, 0.0, 1.0, 1.0, w, h, 0, OKP_CS_SRGB};
    rc = okp_render(base, params, &view, OKP_PIX_RGBA8, px, stride, NULL, err);
    if (rc == OKP_OK) {
        memset(hist, 0, 4 * 256 * sizeof(uint32_t));
        for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
            const uint8_t *p = px + i * 4;
            hist[0][p[0]]++;
            hist[1][p[1]]++;
            hist[2][p[2]]++;
            uint32_t luma = (uint32_t)(0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2] + 0.5f);
            hist[3][luma > 255 ? 255 : luma]++;
        }
    }
    okp_pixels_free(px);
    return rc;
}
