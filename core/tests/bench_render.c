/*
 * bench_render.c - timing of the interactive path on the synthetic chart (PLAN.md 7.7).
 *
 * WP-00 prints timings only and always passes: the renderer is a stub. WP-A6 turns the numbers
 * into pass/fail budgets (slider change to a 2048 px frame: <= 16 ms in C).
 */
#include "okphoto.h"

#include <stdio.h>
#include <time.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    /* A 47 MP sensor (Leica Q2 active area) at scale 4 is a 2092 x 1396 preview base. */
    if (okp_open_synthetic(ctx, 8368, 5584, &img, &err) != OKP_OK) return 1;
    double t0 = now_ms();
    if (okp_base_build(img, 4, OKP_LENS_ALL, NULL, &base, &err) != OKP_OK) return 1;
    double t_base = now_ms() - t0;

    okp_params p;
    okp_params_init(&p);
    uint32_t w, h;
    if (okp_render_size(base, &p, 0, &w, &h, &err) != OKP_OK) return 1;
    uint8_t *px = okp_pixels_alloc((size_t)w * h * 4);
    if (!px) return 1;
    okp_view view = {0, 0, 1, 1, w, h, 0, OKP_CS_SRGB};
    double best = 1e9;
    for (int i = 0; i < 5; i++) {
        p.exposure = 0.1f * (float)i;
        t0 = now_ms();
        if (okp_render(base, &p, &view, OKP_PIX_RGBA8, px, (size_t)w * 4, NULL, &err) != OKP_OK) return 1;
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    printf("base build  scale 4  %ux%u   %8.1f ms\n", (unsigned)w, (unsigned)h, t_base);
    printf("render      rgba8    %ux%u   %8.1f ms  (budget 16 ms once WP-A5/A6 land; stub is not gated)\n",
           (unsigned)w, (unsigned)h, best);
    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
    okp_ctx_free(ctx);
    return 0;
}
