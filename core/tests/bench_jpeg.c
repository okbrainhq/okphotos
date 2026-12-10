/*
 * bench_jpeg.c - JPEG encode and resize throughput (WP-A8a). Reports only; the PLAN 7.7 pass/fail
 * budgets are WP-A6's. Synthetic photo-like input (jpeg_testutil.h).
 *
 * Sizes: 8368 x 5584 (47 MP, Leica Q2 full resolution), 2048 x 1367 (preview), 384 x 256
 * (thumbnail). Rates are megapixels of input per second, best of a few runs.
 */
#include "jpeg_testutil.h"

#include "encode/okp_jpeg.h"
#include "encode/okp_resize.h"
#include "simd/okp_simd.h"

#include <stdio.h>
#include <time.h>

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int null_write(void *user, const uint8_t *d, size_t n)
{
    (void)d;
    *(size_t *)user += n;
    return 0;
}

static void bench_encode(const char *label, const uint8_t *px, uint32_t w, uint32_t h, int q,
                         uint32_t ss, uint32_t flags, uint32_t threads, int isa, int reps)
{
    okp_pixels p = {px, w, h, (size_t)w * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp__jpeg_cfg cfg;
    okp__jpeg_cfg_init(&cfg);
    cfg.quality = q;
    cfg.subsampling = ss;
    cfg.flags = flags;
    cfg.threads = threads;
    cfg.isa = isa;
    double best = 1e30;
    size_t bytes = 0;
    for (int r = 0; r < reps; r++) {
        bytes = 0;
        okp_err err;
        double t0 = now();
        if (okp__jpeg_encode(&p, &cfg, null_write, &bytes, &err) != OKP_OK) {
            printf("%s: error %s\n", label, err.msg);
            return;
        }
        double t = now() - t0;
        if (t < best) best = t;
    }
    double mp = (double)w * h / 1e6;
    printf("encode  %-44s %5ux%-5u %8.1f ms %7.1f MP/s %6.2f bits/px\n", label, w, h, best * 1e3,
           mp / best, 8.0 * (double)bytes / ((double)w * h));
}

static void bench_resize(const char *label, const uint8_t *px, uint32_t w, uint32_t h,
                         uint32_t dw, uint32_t dh, uint32_t flags, int reps)
{
    okp_pixels p = {px, w, h, (size_t)w * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    uint8_t *dst = malloc((size_t)dw * dh * 3);
    double best = 1e30;
    for (int r = 0; r < reps; r++) {
        okp_err err;
        double t0 = now();
        if (okp__resize8(&p, dst, (size_t)dw * 3, dw, dh, flags, NULL, &err) != OKP_OK) {
            printf("%s: error %s\n", label, err.msg);
            break;
        }
        double t = now() - t0;
        if (t < best) best = t;
    }
    free(dst);
    double mp = (double)w * h / 1e6;
    printf("resize  %-44s %5ux%-5u -> %4ux%-4u %8.1f ms %7.1f MP/s\n", label, w, h, dw, dh,
           best * 1e3, mp / best);
}

int main(void)
{
    const uint32_t W = 8368, H = 5584;
    printf("bench_jpeg: best ISA %s\n", okp__simd_isa_name(okp__simd_isa()));
    uint8_t *big = tu_image(IMG_PHOTO, W, H, 3);
    uint8_t *prev = tu_image(IMG_PHOTO, 2048, 1367, 3);
    uint8_t *thumb = tu_image(IMG_PHOTO, 384, 256, 3);
    if (!big || !prev || !thumb) return 1;

    bench_encode("47 MP q90 4:4:4 optimised, 1 thread, scalar", big, W, H, 90, OKP_SS_444, 0, 1, OKP__ISA_SCALAR, 2);
    bench_encode("47 MP q90 4:4:4 optimised, 1 thread, simd", big, W, H, 90, OKP_SS_444, 0, 1, -1, 2);
    bench_encode("47 MP q90 4:4:4 optimised, auto threads", big, W, H, 90, OKP_SS_444, 0, 0, -1, 3);
    bench_encode("47 MP q90 4:2:0 optimised, 1 thread", big, W, H, 90, OKP_SS_420, 0, 1, -1, 2);
    bench_encode("47 MP q90 4:2:0 optimised, auto threads", big, W, H, 90, OKP_SS_420, 0, 0, -1, 3);
    bench_encode("47 MP q90 4:4:4 typical tables, auto threads", big, W, H, 90, OKP_SS_444, OKP__JPEG_FAST_HUFFMAN, 0, -1, 3);
    bench_encode("47 MP q100 4:4:4 optimised, auto threads", big, W, H, 100, OKP_SS_444, 0, 0, -1, 2);
    bench_encode("preview q85 4:2:0 optimised, 1 thread", prev, 2048, 1367, 85, OKP_SS_420, 0, 1, -1, 5);
    bench_encode("thumbnail q85 4:2:0 optimised, 1 thread", thumb, 384, 256, 85, OKP_SS_420, 0, 1, -1, 20);

    bench_resize("47 MP to preview, linear light", big, W, H, 2048, 1367, 0, 2);
    bench_resize("47 MP to preview, gamma", big, W, H, 2048, 1367, OKP__RESIZE_GAMMA, 2);
    bench_resize("47 MP to thumbnail, linear light", big, W, H, 384, 256, 0, 2);
    bench_resize("preview to thumbnail, linear light", prev, 2048, 1367, 384, 256, 0, 10);
    bench_resize("preview enlarged 1.5x, linear light", prev, 2048, 1367, 3072, 2050, 0, 3);

    free(big);
    free(prev);
    free(thumb);
    return 0;
}
