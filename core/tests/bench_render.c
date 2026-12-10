/*
 * bench_render.c - timing of the interactive path on the synthetic chart (PLAN.md 7.7).
 *
 * WP-A5: the SCALAR, single-threaded reference pipeline (stages 7-13). The numbers printed here
 * are the baseline WP-A6 measures its SIMD kernels and thread pool against; nothing is gated yet,
 * so this program always exits 0. WP-A6 turns the "preview" lines into pass/fail budgets (slider
 * change to a 2048 px frame: <= 16 ms in C).
 *
 * Three groups:
 *   preview    okp_render of a 2048 px frame from the scale-4 base of a 47 MP image, for params
 *              that switch on more and more stages;
 *   1:1        the same base rendered pixel for pixel (no resampling filter);
 *   kernels    each stage kernel on its own, in nanoseconds per pixel.
 */
#include "pipeline/stages.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static const struct {
    const char *name;
    const char *json;
} CASES[] = {
    {"look linear, neutral (output transform only)", "{\"look\":\"linear\"}"},
    {"defaults (look standard)", "{}"},
    {"exposure + white balance", "{\"exposure\":0.7,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":10}}"},
    {"tone: highlights shadows whites blacks", "{\"highlights\":-50,\"shadows\":40,\"whites\":10,\"blacks\":-10}"},
    {"contrast + curve.rgb", "{\"contrast\":30,\"curve\":{\"rgb\":[[0,0],[0.3,0.25],[0.7,0.78],[1,1]],\"r\":null,\"g\":null,\"b\":null}}"},
    {"channel curves", "{\"curve\":{\"rgb\":null,\"r\":[[0,0],[1,0.95]],\"g\":null,\"b\":[[0,0.03],[1,1]]}}"},
    {"vibrance + saturation", "{\"vibrance\":30,\"saturation\":15}"},
    {"HSL", "{\"hsl\":{\"h\":[10,0,0,-20,0,0,0,0],\"s\":[0,20,0,0,0,30,0,0],\"l\":[0,0,0,10,0,-20,0,0]}}"},
    {"everything",
     "{\"exposure\":0.7,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":10},\"highlights\":-50,\"shadows\":40,"
     "\"whites\":10,\"blacks\":-10,\"contrast\":30,\"curve\":{\"rgb\":[[0,0],[0.3,0.25],[0.7,0.78],[1,1]],"
     "\"r\":[[0,0],[1,0.95]],\"g\":null,\"b\":null},\"vibrance\":30,\"saturation\":15,"
     "\"hsl\":{\"h\":[10,0,0,-20,0,0,0,0],\"s\":[0,20,0,0,0,30,0,0],\"l\":[0,0,0,10,0,-20,0,0]}}"},
    {"everything + crop angle",
     "{\"exposure\":0.7,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":10},\"highlights\":-50,\"shadows\":40,"
     "\"whites\":10,\"blacks\":-10,\"contrast\":30,\"curve\":{\"rgb\":[[0,0],[0.3,0.25],[0.7,0.78],[1,1]],"
     "\"r\":[[0,0],[1,0.95]],\"g\":null,\"b\":null},\"vibrance\":30,\"saturation\":15,"
     "\"hsl\":{\"h\":[10,0,0,-20,0,0,0,0],\"s\":[0,20,0,0,0,30,0,0],\"l\":[0,0,0,10,0,-20,0,0]},"
     "\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.9,\"h\":0.9,\"angle\":4}}"},
};
#define NCASES (sizeof CASES / sizeof CASES[0])

/* Best of `runs` renders, in milliseconds; negative on error. */
static double time_render(okp_base *base, const okp_params *p, const okp_view *view, okp_pixfmt fmt, uint8_t *px,
                          int runs)
{
    okp_err err;
    double best = 1e30;
    for (int i = 0; i < runs; i++) {
        double t0 = now_ms();
        if (okp_render(base, p, view, fmt, px, (size_t)view->out_w * okp_pixfmt_bytes(fmt), NULL, &err) != OKP_OK) {
            fprintf(stderr, "render failed: %s\n", err.msg);
            return -1;
        }
        double dt = now_ms() - t0;
        if (dt < best) best = dt;
    }
    return best;
}

#define KERNEL_N 4096
#define KERNEL_REPS 400

static float g_r[KERNEL_N + OKP__ROW_PAD], g_g[KERNEL_N + OKP__ROW_PAD], g_b[KERNEL_N + OKP__ROW_PAD];
static float g_r0[KERNEL_N], g_g0[KERNEL_N], g_b0[KERNEL_N];

static void fill_rows(float scale)
{
    unsigned seed = 99;
    for (int i = 0; i < KERNEL_N; i++) {
        seed = seed * 1664525u + 1013904223u;
        g_r0[i] = (float)(seed >> 8) / 16777216.0f * scale;
        seed = seed * 1664525u + 1013904223u;
        g_g0[i] = (float)(seed >> 8) / 16777216.0f * scale;
        seed = seed * 1664525u + 1013904223u;
        g_b0[i] = (float)(seed >> 8) / 16777216.0f * scale;
    }
}

#define TIME_KERNEL(label, call)                                                         \
    do {                                                                                 \
        double tk_best = 1e30;                                                           \
        for (int tk_rep = 0; tk_rep < 5; tk_rep++) {                                     \
            double tk_total = 0;                                                         \
            for (int tk_i = 0; tk_i < KERNEL_REPS; tk_i++) {                             \
                memcpy(g_r, g_r0, sizeof g_r0);                                          \
                memcpy(g_g, g_g0, sizeof g_g0);                                          \
                memcpy(g_b, g_b0, sizeof g_b0);                                          \
                double tk_t0 = now_ms();                                                 \
                call;                                                                    \
                tk_total += now_ms() - tk_t0;                                            \
            }                                                                            \
            if (tk_total < tk_best) tk_best = tk_total;                                  \
        }                                                                                \
        printf("  %-38s %7.2f ns/pixel\n", label, tk_best * 1e6 / ((double)KERNEL_REPS * KERNEL_N)); \
    } while (0)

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

    okp_params params[NCASES];
    for (size_t i = 0; i < NCASES; i++) {
        if (okp_params_parse(CASES[i].json, strlen(CASES[i].json), &params[i], &err) != OKP_OK) {
            fprintf(stderr, "bench params %zu: %s (%s)\n", i, err.msg, err.field);
            return 1;
        }
    }
    uint32_t w, h;
    if (okp_render_size(base, &params[0], 0, &w, &h, &err) != OKP_OK) return 1;
    uint8_t *px = okp_pixels_alloc((size_t)w * h * 8);
    if (!px) return 1;

    printf("scalar reference pipeline, one thread (WP-A5 baseline for WP-A6; nothing is gated)\n");
    printf("base build  scale 4  %ux%u (synthetic chart)   %8.1f ms\n\n", (unsigned)w, (unsigned)h, t_base);

    /* The 2048 px preview: the whole developed image resampled to 2048 pixels on the long edge. */
    const uint32_t pw = 2048, ph = (uint32_t)((uint64_t)h * 2048 / w);
    printf("preview  rgba8  %ux%u from the %ux%u base (PLAN 7.7 target with SIMD and threads: 16 ms)\n", (unsigned)pw,
           (unsigned)ph, (unsigned)w, (unsigned)h);
    for (size_t i = 0; i < NCASES; i++) {
        uint32_t dw, dh;
        if (okp_render_size(base, &params[i], 0, &dw, &dh, &err) != OKP_OK) return 1;
        okp_view view = {0, 0, 1, 1, pw, (uint32_t)((uint64_t)dh * pw / dw), 0, OKP_CS_SRGB};
        double ms = time_render(base, &params[i], &view, OKP_PIX_RGBA8, px, 5);
        if (ms < 0) return 1;
        printf("  %-44s %7.1f ms  %6.1f ns/pixel\n", CASES[i].name, ms, ms * 1e6 / ((double)view.out_w * view.out_h));
    }

    printf("\n1:1  %ux%u, no resampling filter\n", (unsigned)w, (unsigned)h);
    {
        okp_view view = {0, 0, 1, 1, w, h, 0, OKP_CS_SRGB};
        static const size_t pick[3] = {0, 1, 8};
        for (int i = 0; i < 3; i++) {
            double ms = time_render(base, &params[pick[i]], &view, OKP_PIX_RGBA8, px, 5);
            if (ms < 0) return 1;
            printf("  rgba8   %-36s %7.1f ms  %6.1f ns/pixel\n", CASES[pick[i]].name, ms, ms * 1e6 / ((double)w * h));
        }
        double ms = time_render(base, &params[1], &view, OKP_PIX_RGBA16, px, 3);
        if (ms < 0) return 1;
        printf("  rgba16  %-36s %7.1f ms  %6.1f ns/pixel\n", CASES[1].name, ms, ms * 1e6 / ((double)w * h));
    }

    printf("\nhistogram (whole image reduced to 1024 px)\n");
    {
        static uint32_t hist[4][256];
        static const size_t pick[2] = {1, 8};
        for (int i = 0; i < 2; i++) {
            double best = 1e30;
            for (int k = 0; k < 5; k++) {
                t0 = now_ms();
                if (okp_histogram(base, &params[pick[i]], hist, &err) != OKP_OK) return 1;
                double dt = now_ms() - t0;
                if (dt < best) best = dt;
            }
            printf("  %-44s %7.1f ms\n", CASES[pick[i]].name, best);
        }
    }

    /* Each kernel on its own (stage numbers of docs/PIPELINE.md section 3). */
    printf("\nkernels, %d-pixel rows\n", KERNEL_N);
    {
        okp__plan *plan = malloc(sizeof *plan);
        if (!plan || okp__plan_build(plan, base, &params[8], &err) != OKP_OK) return 1;
        const okp__kernels *k = okp__render_kernels(ctx);
        static uint8_t out[KERNEL_N * 8];
        okp__geom geom;
        okp__sampler s;
        okp_params neutral;
        okp_params_init(&neutral);

        okp_view exact = {0, 0, 1, 1, w, h, 0, OKP_CS_SRGB};
        if (okp__geom_init(&geom, w, h, 1, &neutral, 0, &err) != OKP_OK || okp__sampler_init(&s, base, &geom, &exact, &err) != OKP_OK) return 1;
        double best = 1e30;
        static float rr[4096 + OKP__ROW_PAD], rg[4096 + OKP__ROW_PAD], rb[4096 + OKP__ROW_PAD], rtmp[4096 * 3 + 64];
        for (int rep = 0; rep < 5; rep++) {
            t0 = now_ms();
            for (uint32_t y = 0; y < h; y++) k->resample(&s, y, rr, rg, rb, rtmp);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        printf("  %-38s %7.2f ns/pixel\n", "12  resample, 1:1 (fetch)", best * 1e6 / ((double)w * h));
        okp__sampler_free(&s);
        okp_view reduce = {0, 0, 1, 1, pw, ph, 0, OKP_CS_SRGB};
        if (okp__sampler_init(&s, base, &geom, &reduce, &err) != OKP_OK) return 1;
        best = 1e30;
        for (int rep = 0; rep < 5; rep++) {
            t0 = now_ms();
            for (uint32_t y = 0; y < ph; y++) k->resample(&s, y, rr, rg, rb, rtmp);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        printf("  %-38s %7.2f ns/pixel  (%u x %u taps)\n", "12  resample, 2092 -> 2048", best * 1e6 / ((double)pw * ph),
               (unsigned)s.nx, (unsigned)s.ny);
        okp__sampler_free(&s);
        neutral.crop_angle = 4;
        if (okp__geom_init(&geom, w, h, 1, &neutral, 0, &err) != OKP_OK || okp__sampler_init(&s, base, &geom, &reduce, &err) != OKP_OK) return 1;
        best = 1e30;
        for (int rep = 0; rep < 5; rep++) {
            t0 = now_ms();
            for (uint32_t y = 0; y < ph; y++) k->resample(&s, y, rr, rg, rb, rtmp);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        printf("  %-38s %7.2f ns/pixel  (%u x %u taps)\n", "12  resample, affine (crop angle)", best * 1e6 / ((double)pw * ph),
               (unsigned)s.nx, (unsigned)s.ny);
        okp__sampler_free(&s);

        fill_rows(1.5f); /* scene-referred, some values above white */
        TIME_KERNEL("7+8 matrix", k->matrix(plan->matrix, g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("9   tone", k->tone(&plan->tone, g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("10  curve (hue-preserving table)", k->curve(&plan->curve, g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("10  clamp01 (look linear)", k->clamp01(g_r, g_g, g_b, KERNEL_N));
        fill_rows(1.0f); /* display-referred from here on */
        TIME_KERNEL("10  channel_curves", k->channel_curves(&plan->channel_curves, g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("11  colour: HSL + vibrance + saturation", k->colour(&plan->colour, g_r, g_g, g_b, KERNEL_N));
        okp_params sat;
        okp_params_init(&sat);
        sat.saturation = 20;
        okp__colour *only_sat = malloc(sizeof *only_sat);
        if (!only_sat) return 1;
        okp__colour_build(only_sat, &sat);
        TIME_KERNEL("11  colour: saturation only", k->colour(only_sat, g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("13a to_display", k->to_display(g_r, g_g, g_b, KERNEL_N));
        TIME_KERNEL("13b encode8 (rgba)", k->encode8(g_r, g_g, g_b, KERNEL_N, 0, (uint32_t)tk_i, 4, out));
        TIME_KERNEL("13b encode16 (rgba)", k->encode16(g_r, g_g, g_b, KERNEL_N, 4, out));
        free(only_sat);
        free(plan);
    }

    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
    okp_ctx_free(ctx);
    return 0;
}
