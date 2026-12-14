/*
 * fuzz_render.c - libFuzzer target for pipeline stages 7-13 (PLAN.md 7.6). Run with `make fuzz`.
 *
 * The input is a params JSON document, optionally followed by a NUL and bytes that choose the
 * view, the pixel format and a few float values planted in the base (so NaN, infinities and
 * out-of-range data reach every kernel). Checks: no crash and no sanitizer report for any params
 * the parser accepts, the render and the histogram succeed, and alpha is opaque.
 */
#include "okp_internal.h"

#include <stdlib.h>
#include <string.h>

static okp_ctx *g_ctx;
static okp_image *g_img;
static okp_base *g_base;
static float *g_clean; /* a copy of the chart to restore the base from */

static void setup(void)
{
    okp_err err;
    g_ctx = okp_ctx_new(NULL);
    if (!g_ctx || okp_open_synthetic(g_ctx, 96, 64, &g_img, &err) != OKP_OK ||
        okp_base_build(g_img, 1, OKP_LENS_ALL, NULL, &g_base, &err) != OKP_OK)
        abort();
    size_t bytes = g_base->stride * g_base->height * sizeof(float);
    g_clean = malloc(bytes);
    if (!g_clean) abort();
    memcpy(g_clean, g_base->px, bytes);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!g_ctx) setup();
    const uint8_t *nul = memchr(data, 0, size);
    size_t json_len = nul ? (size_t)(nul - data) : size;
    const uint8_t *extra = nul ? nul + 1 : data + size;
    size_t extra_len = nul ? size - json_len - 1 : 0;

    okp_params *p = malloc(sizeof *p);
    if (!p) abort();
    okp_err err;
    if (okp_params_parse((const char *)data, json_len, p, &err) != OKP_OK) {
        free(p);
        return 0;
    }

    uint8_t ctl[8] = {0};
    memcpy(ctl, extra, extra_len < sizeof ctl ? extra_len : sizeof ctl);
    okp_view view = {0, 0, 1, 1, 1 + ctl[0] % 80u, 1 + ctl[1] % 60u, (ctl[2] & 1u) ? OKP_VIEW_NO_CROP : 0, OKP_CS_SRGB};
    if (ctl[2] & 2u) {
        view.w = (1 + ctl[3] % 64u) / 64.0;
        view.h = (1 + ctl[4] % 64u) / 64.0;
        view.x = (1.0 - view.w) * (ctl[5] / 255.0);
        view.y = (1.0 - view.h) * (ctl[6] / 255.0);
    }
    okp_pixfmt fmt = (okp_pixfmt)(1 + ctl[7] % 4u);

    /* Plant raw float values in the base. */
    size_t floats = g_base->stride * g_base->height;
    int dirty = 0;
    for (size_t off = 8; off + 6 <= extra_len; off += 6) {
        uint16_t where;
        float value;
        memcpy(&where, extra + off, 2);
        memcpy(&value, extra + off + 2, 4);
        g_base->px[((size_t)where * 7919u) % floats] = value;
        dirty = 1;
    }

    size_t bpp = okp_pixfmt_bytes(fmt), stride = (size_t)view.out_w * bpp;
    uint8_t *out = malloc(stride * view.out_h);
    if (!out) abort();
    if (okp_render(g_base, p, &view, fmt, out, stride, NULL, &err) != OKP_OK) abort();
    if (fmt == OKP_PIX_RGBA8) {
        for (size_t i = 0; i < (size_t)view.out_w * view.out_h; i++)
            if (out[i * 4 + 3] != 255) abort();
    }
    free(out);
    uint32_t hist[4][256];
    if (okp_histogram(g_base, p, hist, &err) != OKP_OK) abort();
    uint64_t sum = 0;
    for (int i = 0; i < 256; i++) sum += hist[3][i];
    if (sum == 0) abort();

    if (dirty) memcpy(g_base->px, g_clean, floats * sizeof(float));
    free(p);
    return 0;
}
