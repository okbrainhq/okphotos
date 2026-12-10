/*
 * bench_render.c - timing of the interactive path on the synthetic chart (PLAN.md 7.7).
 *
 * WP-A5 wrote it for the scalar, single-threaded reference pipeline (stages 7-13); WP-A6 runs
 * every case in four configurations: the scalar reference on one thread and on the context's
 * worker pool, the SIMD kernels (the CPU's best set) on one thread and on the pool. The
 * program always exits 0; `make bench-gate` compares the "preview" lines (SIMD on the pool,
 * what the daemon runs) with tests/bench/budgets.txt (render.c.*: a slider change to a 2048 px
 * frame <= 16 ms in C).
 *
 * Groups:
 *   configurations  every preview case in the four configurations, side by side;
 *   preview    okp_render of a 2048 px frame from the scale-4 base of a 47 MP image, for params
 *              that switch on more and more stages (SIMD, pool);
 *   1:1        the same base rendered pixel for pixel (no resampling filter);
 *   histogram  okp_histogram, scalar on one thread and SIMD on the pool;
 *   kernels    each stage kernel on its own, in nanoseconds per pixel, scalar and SIMD.
 */
#include "pipeline/stages.h"
#include "simd/okp_simd.h"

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
    /* Stage 9's locally adaptive part on its own (appended: the indexes above are used below). */
    {"highlights -100, shadows +100 (local)", "{\"highlights\":-100,\"shadows\":100}"},
};
#define CASE_TONE_LOCAL (NCASES - 1)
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

/* One configuration: a context, the synthetic 47 MP image and its scale-4 base. */
typedef struct config {
    const char *name;
    okp_ctx    *ctx;
    okp_image  *img;
    okp_base   *base;
} config;

static int config_open(config *c, const char *name, uint32_t threads, uint32_t flags)
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    o.flags = flags;
    okp_err err;
    c->name = name;
    c->ctx = okp_ctx_new(&o);
    c->img = NULL;
    c->base = NULL;
    /* A 47 MP sensor (Leica Q2 active area) at scale 4 is a 2092 x 1396 preview base. */
    return c->ctx && okp_open_synthetic(c->ctx, 8368, 5584, &c->img, &err) == OKP_OK &&
           okp_base_build(c->img, 4, OKP_LENS_ALL, NULL, &c->base, &err) == OKP_OK;
}

static void config_close(config *c)
{
    okp_base_free(c->base);
    okp_close(c->img);
    okp_ctx_free(c->ctx);
}

int main(void)
{
    okp_err err;
    enum { SCALAR_1T, SCALAR_POOL, SIMD_1T, SIMD_POOL, NCONF };
    config conf[NCONF];
    const char *isa = okp__simd_isa_name(okp__simd_isa());
    double t0 = now_ms();
    if (!config_open(&conf[SIMD_POOL], "simd pool", 0, 0)) return 1;
    double t_base = now_ms() - t0;
    if (!config_open(&conf[SCALAR_1T], "scalar 1t", 1, OKP_CTX_NO_SIMD) ||
        !config_open(&conf[SCALAR_POOL], "scalar pool", 0, OKP_CTX_NO_SIMD) || !config_open(&conf[SIMD_1T], "simd 1t", 1, 0))
        return 1;
    okp_ctx *ctx = conf[SIMD_POOL].ctx;
    okp_base *base = conf[SIMD_POOL].base;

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

    printf("bench_render: %u threads on the pool; kernels: scalar reference and %s (bit-identical)\n",
           (unsigned)ctx->opts.threads, isa);
    printf("base build  scale 4  %ux%u (synthetic chart)   %8.1f ms\n\n", (unsigned)w, (unsigned)h, t_base);

    /* The 2048 px preview: the whole developed image resampled to 2048 pixels on the long edge. */
    const uint32_t pw = 2048, ph = (uint32_t)((uint64_t)h * 2048 / w);
    printf("configurations  rgba8 %ux%u, ms: scalar 1 thread | scalar, pool | %s, 1 thread | %s, pool\n", (unsigned)pw,
           (unsigned)ph, isa, isa);
    double ms_pool[NCASES];
    for (size_t i = 0; i < NCASES; i++) {
        uint32_t dw, dh;
        if (okp_render_size(base, &params[i], 0, &dw, &dh, &err) != OKP_OK) return 1;
        okp_view view = {0, 0, 1, 1, pw, (uint32_t)((uint64_t)dh * pw / dw), 0, OKP_CS_SRGB};
        double ms[NCONF];
        for (int c = 0; c < NCONF; c++) {
            ms[c] = time_render(conf[c].base, &params[i], &view, OKP_PIX_RGBA8, px, c == SIMD_POOL ? 9 : 5);
            if (ms[c] < 0) return 1;
        }
        ms_pool[i] = ms[SIMD_POOL];
        printf("  %-44s %8.1f %8.1f %8.1f %8.1f ms\n", CASES[i].name, ms[SCALAR_1T], ms[SCALAR_POOL], ms[SIMD_1T],
               ms[SIMD_POOL]);
    }

    printf("\npreview  rgba8  %ux%u from the %ux%u base, %s on the pool (PLAN 7.7: 16 ms in C)\n", (unsigned)pw,
           (unsigned)ph, (unsigned)w, (unsigned)h, isa);
    for (size_t i = 0; i < NCASES; i++) {
        uint32_t dw, dh;
        if (okp_render_size(base, &params[i], 0, &dw, &dh, &err) != OKP_OK) return 1;
        const double npx = (double)pw * (uint32_t)((uint64_t)dh * pw / dw);
        printf("  %-44s %7.1f ms  %6.1f ns/pixel\n", CASES[i].name, ms_pool[i], ms_pool[i] * 1e6 / npx);
    }

    printf("\n1:1  %ux%u, no resampling filter, %s on the pool\n", (unsigned)w, (unsigned)h, isa);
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

    /* Stage 9's grid (pipeline/tone_local.c): what the first render with highlights or shadows
     * pays once per base, and what a change of white balance or exposure pays after that. */
    printf("\ntone-grid  %ux%u base, %s on the pool\n", (unsigned)w, (unsigned)h, isa);
    {
        okp__plan *plan = malloc(sizeof *plan);
        if (!plan) return 1;
        double first = 1e30, again = 1e30;
        for (int rep = 0; rep < 5; rep++) {
            okp_base *fresh = NULL;
            if (okp_base_build(conf[SIMD_POOL].img, 4, 0, NULL, &fresh, &err) != OKP_OK) return 1;
            okp_params tp = params[CASE_TONE_LOCAL];
            t0 = now_ms();
            if (okp__plan_build(plan, fresh, &tp, &err) != OKP_OK) return 1;
            double dt = now_ms() - t0;
            if (dt < first) first = dt;
            tp.exposure = 0.1f * (float)(rep + 1);
            t0 = now_ms();
            if (okp__plan_build(plan, fresh, &tp, &err) != OKP_OK) return 1;
            dt = now_ms() - t0;
            if (dt < again) again = dt;
            okp_base_free(fresh);
        }
        printf("  %-44s %7.2f ms\n", "one-off build (grid + coefficients)", first);
        printf("  %-44s %7.2f ms\n", "coefficients only (exposure or WB changed)", again);
        free(plan);
    }

    printf("\nhistogram (whole image reduced to 1024 px), ms: scalar 1 thread | %s, pool\n", isa);
    {
        static uint32_t hist[4][256];
        static const size_t pick[2] = {1, 8};
        for (int i = 0; i < 2; i++) {
            double best[2] = {1e30, 1e30};
            for (int c = 0; c < 2; c++) {
                okp_base *hb = conf[c ? SIMD_POOL : SCALAR_1T].base;
                for (int k = 0; k < 5; k++) {
                    t0 = now_ms();
                    if (okp_histogram(hb, &params[pick[i]], hist, &err) != OKP_OK) return 1;
                    double dt = now_ms() - t0;
                    if (dt < best[c]) best[c] = dt;
                }
            }
            printf("  %-44s %8.1f %8.1f\n", CASES[pick[i]].name, best[0], best[1]);
        }
    }

    /* Each kernel on its own (stage numbers of docs/PIPELINE.md section 3). */
    for (int set = 0; set < 2; set++) {
        const okp__kernels *k = set ? okp__render_kernels(ctx) : &okp__kernels_scalar;
        if (set && k == &okp__kernels_scalar) break;
        printf("\nkernels, %d-pixel rows, %s\n", KERNEL_N, set ? isa : "scalar");
        okp__plan *plan = malloc(sizeof *plan);
        if (!plan || okp__plan_build(plan, base, &params[8], &err) != OKP_OK) return 1;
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
        {
            static const float pos[4] = {3.0f, 0.12f, 40.0f, 0.0f};
            TIME_KERNEL("9   tone_local (highlights, shadows)", k->tone_local(&plan->tone_local, pos, g_r, g_g, g_b, KERNEL_N));
        }
        TIME_KERNEL("9   tone (whites, blacks)", k->tone(&plan->tone, g_r, g_g, g_b, KERNEL_N));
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
    for (int c = 0; c < NCONF; c++) config_close(&conf[c]);
    return 0;
}
