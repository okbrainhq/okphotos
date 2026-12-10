/*
 * fuzz_proxy.c - libFuzzer target for the proxy loader (WP-E3, docs/PIPELINE.md 19). Run with
 * `make fuzz`. Seeds in core/tests/corpus/fuzz_proxy/ are written by
 * `build/core-tests/test_proxy --write-seeds DIR`.
 *
 * Every input is opened twice:
 *   1. as it is: almost every mutation must be caught by the checksum, the size field or the
 *      header checks;
 *   2. with the file size field and the checksum recomputed for the mutated bytes, so that the
 *      checks behind the checksum (key, sizes, offsets, the colour block, the metadata JSON,
 *      non-finite pixels) see hostile values too.
 * When an image opens: its stored base is built, rendered (a rotated, angled crop and a zoomed
 * view), its histogram, white-balance pick, metadata JSON and image defaults are computed, and
 * a base of another scale must be refused. Always: no crash, no sanitizer report, no read
 * outside the input.
 */
#include "okp_internal.h"

#include <stdlib.h>
#include <string.h>

static okp_ctx *ctx;

static void exercise(okp_image *img)
{
    okp_err err;
    okp_proxy_key key;
    if (okp_proxy_get_key(img, &key, &err) != OKP_OK) abort();
    okp_base *base = NULL;
    if (okp_base_build(img, (int)key.scale, key.lens, NULL, &base, &err) != OKP_OK) abort();
    okp_base *other = NULL;
    if (okp_base_build(img, key.scale == 8 ? 2 : 8, key.lens, NULL, &other, &err) != OKP_E_NOT_FOUND) abort();

    static const char *params[] = {
        "{\"v\":1}",
        "{\"v\":1,\"profile\":\"sony_ilce-7cm2\",\"wb\":{\"mode\":\"custom\",\"temp\":3100,\"tint\":-20},"
        "\"crop\":{\"x\":0.1,\"y\":0.1,\"w\":0.7,\"h\":0.8,\"angle\":-12},\"rotate\":270,\"flip_h\":true}",
    };
    for (int k = 0; k < 2; k++) {
        okp_params p;
        if (okp_params_parse(params[k], strlen(params[k]), &p, &err) != OKP_OK) abort();
        uint32_t w, h;
        if (okp_render_size(base, &p, 0, &w, &h, &err) != OKP_OK) abort();
        okp_view v = {0, 0, 1, 1, w > 96 ? 96 : w, h > 64 ? 64 : h, 0, OKP_CS_SRGB};
        okp_view z = {0.3, 0.2, 0.25, 0.3, 40, 33, 0, OKP_CS_SRGB};
        uint8_t *dst = malloc((size_t)96 * 64 * 8);
        if (!dst) abort();
        if (okp_render(base, &p, &v, OKP_PIX_RGBA8, dst, (size_t)v.out_w * 4, NULL, &err) != OKP_OK) abort();
        if (okp_render(base, &p, &z, OKP_PIX_RGBA16, dst, (size_t)z.out_w * 8, NULL, &err) != OKP_OK) abort();
        free(dst);
        uint32_t hist[4][256];
        if (okp_histogram(base, &p, hist, &err) != OKP_OK) abort();
        okp_wb_pick pick;
        if (okp_base_wb_pick(base, &p, 0.5, 0.5, 0, &pick, &err) != OKP_OK) abort();
    }
    okp_buf b = OKP_BUF_INIT;
    if (okp_meta_json(img, &b, &err) != OKP_OK) abort();
    if (okp_params_default(img, &b, &err) != OKP_OK) abort();
    okp_params p;
    if (okp_params_parse((const char *)b.data, b.len, &p, &err) != OKP_OK) abort();
    okp_buf_free(&b);
    okp_base_free(base);
}

static void try_open(const uint8_t *data, size_t size)
{
    /* okp_open_proxy_mem keeps the pointer, and ASan should see reads past the end: copy. */
    uint8_t *copy = malloc(size ? size : 1);
    if (!copy) abort();
    memcpy(copy, data, size);
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_proxy_mem(ctx, copy, size, NULL, &img, &err) == OKP_OK) {
        exercise(img);
        okp_close(img);
    }
    free(copy);
}

static void put64(uint8_t *q, uint64_t v)
{
    for (int i = 0; i < 8; i++) q[i] = (uint8_t)(v >> (8 * i));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!ctx) {
        okp_ctx_opts o = {0};
        o.threads = 2;
        o.max_pixels = 1u << 20;
        o.max_file_bytes = 16u << 20;
        ctx = okp_ctx_new(&o);
        if (!ctx) abort();
    }
    try_open(data, size);
    if (size >= 256) {
        uint8_t *fixed = malloc(size);
        if (!fixed) abort();
        memcpy(fixed, data, size);
        put64(fixed + 24, size);
        put64(fixed + 16, okp__xxh64(fixed + 24, size - 24));
        try_open(fixed, size);
        free(fixed);
    }
    return 0;
}
