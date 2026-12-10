/*
 * fuzz_jpegdec.c - libFuzzer target for the JPEG decoder (decode/jpegdec.c). Run with
 * `make fuzz`. The input is given to okp_jpeg_read_info and, when the headers are accepted and
 * the frame is at most 1 MP (so a run stays fast), decoded at all four scales into buffers of
 * exactly the documented size, in both pixel formats and with the scalar and the best kernels.
 * Checks: no crash or sanitizer report (every buffer is an exact-size heap block, so a read
 * past the input or a write past the picture is reported); the scalar and SIMD kernels give
 * the same bytes and the same status. Seeds in core/tests/corpus/fuzz_jpegdec/ are synthetic
 * files written by `build/core-tests/test_jpegdec --write-seeds DIR` (core/tests/jpegdec_build.h).
 */
#include "decode/okp_jpegdec.h"
#include "okphoto.h"
#include "simd/okp_simd.h"

#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* An exact-size copy: libFuzzer's buffer may have readable bytes behind it. */
    uint8_t *in = malloc(size ? size : 1);
    if (!in) return 0;
    memcpy(in, data, size);
    okp_jpeg_info info;
    okp_err       err;
    if (okp_jpeg_read_info(in, size, &info, &err) != OKP_OK || (uint64_t)info.width * info.height > (1u << 20)) {
        free(in);
        return 0;
    }
    for (int scale = 1; scale <= 8; scale *= 2) {
        const size_t   w = (info.width + (uint32_t)scale - 1) / (uint32_t)scale;
        const size_t   h = (info.height + (uint32_t)scale - 1) / (uint32_t)scale;
        const uint32_t fmt = scale == 2 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8;
        const size_t   bpp = fmt == OKP_PIX_RGB8 ? 3 : 4;
        uint8_t       *a = malloc(w * h * bpp), *b = malloc(w * h * bpp);
        if (a && b) {
            const int ra = okp__jpeg_decode(in, size, scale, fmt, a, w * bpp, OKP__ISA_SCALAR, NULL, &err);
            const int rb = okp__jpeg_decode(in, size, scale, fmt, b, w * bpp, -1, NULL, &err);
            if (ra != rb) abort();
            if (ra == OKP_OK && memcmp(a, b, w * h * bpp) != 0) abort();
        }
        free(a);
        free(b);
    }
    free(in);
    return 0;
}
