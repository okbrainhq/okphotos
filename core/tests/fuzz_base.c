/*
 * fuzz_base.c - libFuzzer target for the base builder (WP-A4, PLAN.md 7.6). Run with
 * `make fuzz`. The base builder is not a parser, but it is the first code that ACTS on what
 * the container parser read from an untrusted file: the active area, the default crop, the
 * CFA pattern, black and white levels and their deltas, the LinearizationTable, white-balance
 * values and colour matrices. This target feeds it mutated files.
 *
 * Seeds in core/tests/corpus/fuzz_base/ are synthetic developable files written by
 * `build/core-tests/test_base --write-seeds DIR` (core/tests/base_build.h).
 *
 * The input is a whole file. When it opens and is developable:
 *   - a base is built at scales 8, 4 and 2; each either fails with a status or succeeds, and
 *     then every float in it is finite (weird levels must not produce NaN or infinity);
 *   - a scale-1 base is read through a tile cache of two tiles: a rectangle chosen by the
 *     input must equal the same rectangle developed on its own, bit for bit (tiles == whole);
 *   - okp_render and okp_histogram run on the scale-1 base with a rotated, angled crop.
 * Always: no crash, no sanitizer report, nothing read or written outside its buffers.
 * Pictures are limited to 2^16 pixels so that one input costs milliseconds.
 */
#include "base/base.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static okp_ctx *ctx;

static void check_finite(const float *px, size_t stride, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++)
        for (size_t i = 0; i < (size_t)w * 3; i++)
            if (!isfinite(px[(size_t)y * stride + i])) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!ctx) {
        okp_ctx_opts o = {0};
        o.threads = 2;
        o.max_pixels = 1u << 16;
        o.tile_cache_bytes = 2 * 256 * 256 * 3 * sizeof(float);
        ctx = okp_ctx_new(&o);
        if (!ctx) abort();
    }
    if (size == 0) return 0;
    /* okp_open_mem keeps the pointer, and ASan should see reads past the end: copy. */
    uint8_t *copy = malloc(size);
    if (!copy) abort();
    memcpy(copy, data, size);
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, copy, size, &img, &err) != OKP_OK) {
        free(copy);
        return 0;
    }
    okp_image_info info;
    if (okp_image_get_info(img, &info, &err) != OKP_OK) abort();

    for (int scale = 8; scale >= 1; scale /= 2) {
        okp_base *base = NULL;
        int rc = okp_base_build(img, scale, data[size - 1] & OKP_LENS_ALL, NULL, &base, &err);
        if (rc != OKP_OK) {
            if (base || err.status != rc) abort();
            /* A file that is flagged developable may still be refused (levels, CFA layout),
             * but never with "not implemented" or an internal error. */
            if (rc == OKP_E_NOT_IMPLEMENTED || rc == OKP_E_INTERNAL) abort();
            continue;
        }
        if (!(info.flags & OKP_IMG_DEVELOPABLE)) abort();
        okp_base_info bi;
        if (okp_base_get_info(base, &bi, &err) != OKP_OK || bi.width == 0 || bi.height == 0) abort();
        const size_t stride = (size_t)bi.width * 3;
        if (scale > 1) {
            float *px = malloc(stride * bi.height * sizeof(float));
            if (!px) abort();
            if (okp__base_read_rect(base, 0, 0, bi.width, bi.height, px, stride, 1, NULL, &err) != OKP_OK) abort();
            check_finite(px, stride, bi.width, bi.height);
            free(px);
        } else {
            /* A rectangle picked by the input, through the tile cache and on its own. */
            const uint32_t a = data[0], b = data[size / 2], c = data[size / 3], d = data[size - 1];
            const uint32_t x = a * 7u % bi.width, y = b * 5u % bi.height;
            const uint32_t w = 1 + c * 3u % (bi.width - x), h = 1 + d * 3u % (bi.height - y);
            float *p = malloc((size_t)w * 3 * h * sizeof(float)), *q = malloc((size_t)w * 3 * h * sizeof(float));
            if (!p || !q) abort();
            rc = okp__base_read_rect(base, x, y, w, h, p, (size_t)w * 3, 2, NULL, &err);
            if (rc == OKP_OK) {
                check_finite(p, (size_t)w * 3, w, h);
                if (okp__develop_rect(okp__base_develop(base), 1, x, y, w, h, q, (size_t)w * 3, NULL, &err) != OKP_OK) abort();
                if (memcmp(p, q, (size_t)w * 3 * h * sizeof(float)) != 0) abort();
            } else if (rc != OKP_E_FORMAT && rc != OKP_E_NOMEM) {
                abort(); /* the decoder may still reject the strip table; nothing else may fail */
            }
            free(p);
            free(q);

            okp_params params;
            okp_params_init(&params);
            params.crop_x = 0.1f;
            params.crop_y = 0.05f;
            params.crop_w = 0.8f;
            params.crop_h = 0.9f;
            params.crop_angle = 17.0f;
            params.rotate = 90;
            params.wb_mode = OKP_WB_AUTO;
            uint8_t out[24 * 20 * 4];
            okp_view view = {0, 0, 1, 1, 24, 20, 0, OKP_CS_SRGB};
            rc = okp_render(base, &params, &view, OKP_PIX_RGBA8, out, 24 * 4, NULL, &err);
            if (rc != OKP_OK && rc != OKP_E_FORMAT && rc != OKP_E_NOMEM) abort();
            uint32_t hist[4][256];
            rc = okp_histogram(base, &params, hist, &err);
            if (rc != OKP_OK && rc != OKP_E_FORMAT && rc != OKP_E_NOMEM) abort();
        }
        okp_base_free(base);
    }
    okp_close(img);
    free(copy);
    return 0;
}
