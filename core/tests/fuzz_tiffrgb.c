/*
 * fuzz_tiffrgb.c - libFuzzer target for the baseline TIFF reader, its codecs and the export of a
 * TIFF image (WP-A8b). Run with `make fuzz`. The input is fed to inflate (zlib and raw), LZW and
 * PackBits as a compressed stream, to the ICC profile reader, and opened as a file: when it is a
 * plain TIFF every band is decoded and the image is exported to a small JPEG. Checks: no crash
 * or sanitizer report; decoders never report more output than their buffer. Pixel count is
 * limited to 1 MP so a run stays fast. Seeds in core/tests/corpus/fuzz_tiffrgb/ are synthetic
 * files written by `build/core-tests/test_tiffrgb --write-seeds DIR` (core/tests/tiffrgb_build.h).
 */
#include "okphoto.h"
#include "decode/tiffrgb.h"
#include "encode/okp_export.h"

#include <stdlib.h>

static int null_sink(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    (void)data;
    (void)len;
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static okp_ctx *ctx;
    static uint8_t out[1 << 16];
    if (!ctx) {
        okp_ctx_opts o = {0};
        o.threads = 2;
        o.max_pixels = 1u << 20;
        ctx = okp_ctx_new(&o);
    }
    size_t n;
    (void)okp__inflate(data, size, out, sizeof out, &n, 1);
    if (n > sizeof out) abort();
    (void)okp__inflate(data, size, out, sizeof out, &n, 0);
    if (n > sizeof out) abort();
    (void)okp__lzw_decode(data, size, out, sizeof out, &n);
    if (n > sizeof out) abort();
    (void)okp__packbits_decode(data, size, out, sizeof out, &n);
    if (n > sizeof out) abort();
    okp__icc_info info;
    if (okp__icc_parse(data, size, &info) == 0)
        for (int c = 0; c < 3; c++) (void)okp__icc_curve_eval(&info.trc[c], 0.5);

    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, data, size, &img, &err) != OKP_OK) return 0;
    okp__tiffrgb t;
    if (okp__tiffrgb_open(&t, img, &err) == OKP_OK) {
        uint8_t *band = malloc(t.row_bytes * t.band_h + 1), *scratch = malloc(okp__tiffrgb_scratch_bytes(&t) + 1);
        for (uint32_t b = 0; band && scratch && b < t.nbands; b++) (void)okp__tiffrgb_band(&t, b, band, scratch, &err);
        free(band);
        free(scratch);
    }
    okp__tiffrgb_free(&t);
    okp_params p;
    okp_params_init(&p);
    okp_export_opts eo = {0};
    eo.format = OKP_EXPORT_JPEG;
    eo.max_width = eo.max_height = 48;
    (void)okp_export(img, &p, &eo, null_sink, NULL, &err);
    okp_close(img);
    return 0;
}
