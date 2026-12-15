/*
 * test_presence.c - focused signal and integration tests for Texture, Clarity and Dehaze
 * (pipeline/presence.c, docs/PIPELINE.md section 16.3a / 23):
 *   - neutral bit-exact fast path (no cache allocated, identical bytes), validation, hostile base;
 *   - Texture: luminance-only band-pass selectivity (rejects 2-px noise & coarse waves, peaks on
 *     medium-frequency texture), smooth coring, signed boost/smooth without phase inversion,
 *     tonality/neutral/hue preservation;
 *   - Clarity: broader spatial scale than Texture, midtone bell taper (protects shadows and
 *     highlights), signed boost/soften, combined negative safety;
 *   - Halos: bounded edge overshoot across 0.5..6 stop hard steps for Texture and Clarity;
 *   - Dehaze: spatial dark-channel transmission (acts strongly on hazy region, lightly on clear
 *     region), physical forward scattering with veil/depth even for clear images, highlight and
 *     shadow protection, zero tint (bit-exact neutral);
 *   - Geometry & integration: viewport/strip/crop/rotate/flip/straighten black-border invariance,
 *     scale-1 tiled RAW, TIFF16 & JPEG export (CPU vs GPU), 1 vs 4 threads, SIMD vs scalar,
 *     brush layers (isolated mask, stacked layers, straighten borders), and 2048 px timing.
 */
#include "okp_test.h"
#include "base_build.h"

#include "decode/tiffrgb.h"
#include "pipeline/stages.h"
#include "simd/okp_simd.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static okp_ctx *g_ctx;

typedef void (*scene_fn)(double u, double v, uint32_t x, uint32_t y, float rgb[3]);

static okp_base *scene_base(uint32_t w, uint32_t h, scene_fn fn, okp_image **img)
{
    okp_err err;
    okp_base *b = NULL;
    if (okp_open_synthetic(g_ctx, w, h, img, &err) != OKP_OK) return NULL;
    if (okp_base_build(*img, 1, 0, NULL, &b, &err) != OKP_OK) return NULL;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            fn((x + 0.5) / w, (y + 0.5) / h, x, y, b->px + (size_t)y * b->stride + (size_t)x * 3);
    return b;
}

static okp_params *new_linear_params(void)
{
    okp_params *p = calloc(1, sizeof *p);
    CHECK(p != NULL);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    return p;
}

static okp_params *parse_json(const char *json)
{
    okp_params *p = calloc(1, sizeof *p);
    CHECK(p != NULL);
    okp_params_init(p);
    okp_err err;
    int rc = okp_params_parse(json, strlen(json), p, &err);
    if (rc != OKP_OK) fprintf(stderr, "parse failed (%s %s): %s\n", okp_status_name(rc), err.field, err.msg);
    CHECK_EQ_INT(rc, OKP_OK);
    return p;
}

static uint16_t *render16(okp_base *b, const okp_params *p, const okp_view *v)
{
    okp_err err;
    const size_t stride = (size_t)v->out_w * 6;
    uint16_t *px = (uint16_t *)okp_pixels_alloc(stride * v->out_h);
    CHECK(px != NULL);
    CHECK_EQ_INT(okp_render(b, p, v, OKP_PIX_RGB16, (uint8_t *)px, stride, NULL, &err), OKP_OK);
    return px;
}

static uint8_t *render8(okp_base *b, const okp_params *p, const okp_view *v)
{
    okp_err err;
    const size_t stride = (size_t)v->out_w * 4;
    uint8_t *px = okp_pixels_alloc(stride * v->out_h);
    CHECK(px != NULL);
    CHECK_EQ_INT(okp_render(b, p, v, OKP_PIX_RGBA8, px, stride, NULL, &err), OKP_OK);
    return px;
}

/* Returns encoded sRGB [0, 1] luma plane [h][w] from an RGB16 render. */
static double *render_enc_luma(okp_base *b, const okp_params *p, const okp_view *v)
{
    uint16_t *px = render16(b, p, v);
    const size_t n = (size_t)v->out_w * v->out_h;
    double *out = malloc(n * sizeof *out);
    CHECK(out != NULL);
    for (size_t i = 0; i < n; i++) {
        const double r = px[i * 3] / 65535.0;
        const double g = px[i * 3 + 1] / 65535.0;
        const double bl = px[i * 3 + 2] / 65535.0;
        out[i] = 0.2126 * r + 0.7152 * g + 0.0722 * bl;
    }
    okp_pixels_free((uint8_t *)px);
    return out;
}

static double *render_lin(okp_base *b, const okp_params *p, const okp_view *v)
{
    uint16_t *px = render16(b, p, v);
    const size_t n = (size_t)v->out_w * v->out_h * 3;
    double *out = malloc(n * sizeof *out);
    CHECK(out != NULL);
    for (size_t i = 0; i < n; i++) out[i] = okp__srgb_eotf(px[i] / 65535.0);
    okp_pixels_free((uint8_t *)px);
    return out;
}

/* Mean and RMS deviation (around region mean) over [x0, x1) x [y0, y1). */
static void region_stats(const double *img, uint32_t w, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                         double *out_mean, double *out_rms)
{
    double sum = 0.0;
    size_t cnt = 0;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++) sum += img[(size_t)y * w + x], cnt++;
    const double mean = sum / (double)(cnt ? cnt : 1);
    double sq = 0.0;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++) {
            const double d = img[(size_t)y * w + x] - mean;
            sq += d * d;
        }
    if (out_mean) *out_mean = mean;
    if (out_rms) *out_rms = sqrt(sq / (double)(cnt ? cnt : 1));
}

/* Pearson correlation between a and b over [x0, x1) x [y0, y1). */
static double region_corr(const double *a, const double *b, uint32_t w, uint32_t x0, uint32_t x1, uint32_t y0,
                          uint32_t y1)
{
    double ma, mb, ra, rb;
    region_stats(a, w, x0, x1, y0, y1, &ma, &ra);
    region_stats(b, w, x0, x1, y0, y1, &mb, &rb);
    if (!(ra > 1e-12 && rb > 1e-12)) return 0.0;
    double cov = 0.0;
    size_t cnt = 0;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++) {
            const size_t idx = (size_t)y * w + x;
            cov += (a[idx] - ma) * (b[idx] - mb);
            cnt++;
        }
    return (cov / (double)cnt) / (ra * rb);
}

static unsigned max_diff16(const uint16_t *a, const uint16_t *b, size_t n)
{
    unsigned worst = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned d = a[i] > b[i] ? (unsigned)(a[i] - b[i]) : (unsigned)(b[i] - a[i]);
        if (d > worst) worst = d;
    }
    return worst;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* ---- synthetic scene generators ---- */

#define SW 768u
#define SH 512u

static double g_flat_v;
static void scene_flat(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)u, (void)v, (void)x, (void)y;
    rgb[0] = rgb[1] = rgb[2] = (float)g_flat_v;
}

static void scene_ramp(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)v, (void)x, (void)y;
    double p = 0.15 + 0.70 * u;
    double lin = okp__srgb_eotf(p);
    rgb[0] = rgb[1] = rgb[2] = (float)lin;
}

static double g_wave_p0, g_wave_amp, g_wave_lambda;
static double g_wave_tint[3] = {1.0, 1.0, 1.0};
static int g_wave_checker, g_wave_1d;

static void scene_wave(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)u, (void)v;
    double mod;
    if (g_wave_checker) {
        mod = (((x + y) & 1u) ? 1.0 : -1.0);
    } else if (g_wave_1d) {
        const double k = 2.0 * M_PI / g_wave_lambda;
        mod = sin(k * (double)x);
    } else {
        const double k = 2.0 * M_PI / g_wave_lambda;
        mod = sin(k * (double)x) * sin(k * (double)y);
    }
    double p = g_wave_p0 + g_wave_amp * mod;
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    double lin = okp__srgb_eotf(p);
    rgb[0] = (float)(lin * g_wave_tint[0]);
    rgb[1] = (float)(lin * g_wave_tint[1]);
    rgb[2] = (float)(lin * g_wave_tint[2]);
}

static double g_step_hi, g_step_lo;
static void scene_step(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)v, (void)x, (void)y;
    rgb[0] = rgb[1] = rgb[2] = (float)(u < 0.5 ? g_step_hi : g_step_lo);
}

/* Spatially varying haze: left half clear (t = 0.99), right half hazy (t = 0.42), A = 0.80,
 * structured detail on both halves; optional neutral horizon/sky band (v < 0.10) & colored mode. */
static int g_haze_colored, g_haze_sky;
static void scene_split_haze(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    const double A = 0.80;
    if (g_haze_sky && v < 0.10) {
        rgb[0] = rgb[1] = rgb[2] = (float)A;
        return;
    }
    const double tex = 0.5 + 0.5 * sin(2.0 * M_PI * (double)x / 24.0) * sin(2.0 * M_PI * (double)y / 24.0);
    double j[3];
    if (!g_haze_colored) {
        double yv = 0.04 + 0.24 * tex;
        j[0] = j[1] = j[2] = yv;
    } else if (v < 0.5) {
        /* Colored mountain/foliage pattern on top half. */
        j[0] = 0.04 + 0.08 * tex;
        j[1] = 0.08 + 0.14 * tex;
        j[2] = 0.14 + 0.24 * tex;
    } else {
        /* Strictly neutral pattern on bottom half. */
        double yv = 0.05 + 0.22 * tex;
        j[0] = j[1] = j[2] = yv;
    }
    const double t = u < 0.45 ? 0.99 : (u > 0.55 ? 0.42 : (0.99 + (0.42 - 0.99) * ((u - 0.45) / 0.10)));
    for (int c = 0; c < 3; c++) rgb[c] = (float)(j[c] * t + A * (1.0 - t));
}

/* Completely clear scene (t = 1 everywhere): dark foreground at bottom, bright clear sky at top. */
static void scene_clear_landscape(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)u;
    const double tex = 0.5 + 0.5 * sin(2.0 * M_PI * (double)x / 20.0) * sin(2.0 * M_PI * (double)y / 20.0);
    double yv = v < 0.45 ? (0.50 + 0.20 * tex) : (0.015 + 0.045 * tex);
    rgb[0] = rgb[1] = rgb[2] = (float)yv;
}

/* Rich multi-scale scene for geometry, seam, tiling and export tests. */
static void scene_rich(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    const double fine = 0.06 * sin(2.0 * M_PI * (double)x / 10.0) * sin(2.0 * M_PI * (double)y / 10.0);
    const double broad = 0.10 * sin(2.0 * M_PI * (double)x / 64.0 + 0.7 * (double)y / 64.0);
    const double p = 0.25 + 0.45 * v + fine + broad;
    const double lin = okp__srgb_eotf(p < 0.02 ? 0.02 : (p > 0.96 ? 0.96 : p));
    const double haze = 0.20 * (1.0 - v);
    rgb[0] = (float)(lin * (0.85 + 0.3 * u) + haze);
    rgb[1] = (float)(lin + haze);
    rgb[2] = (float)(lin * (1.15 - 0.3 * u) + haze);
}

/* ---- 1. No-op fast path, cache reuse, validation and hostile inputs ---- */

static void test_noop_and_validation(void)
{
    okp_image *img = NULL;
    okp_base *b = scene_base(256, 192, scene_rich, &img);
    okp_view v = {0, 0, 1, 1, 256, 192, 0, OKP_CS_SRGB};
    okp_err err;

    /* Kernel dispatch table has dehaze and presence on every available ISA. */
    for (int isa = 0; isa <= 2; isa++) {
        const okp__kernels *k = okp__render_kernels_isa(isa);
        if (!k) continue;
        CHECK(k->dehaze != NULL && k->presence != NULL);
    }

    /* Neutral (including -0.0f) builds no presence cache and sets no presence stage bits. */
    okp_params *p = new_linear_params();
    p->exposure = 0.3f, p->highlights = -40, p->shadows = 30, p->whites = -10, p->blacks = 10;
    p->contrast = 20, p->saturation = 15;
    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK((plan->stages & (OKP__ST_DEHAZE | OKP__ST_PRESENCE)) == 0);
    CHECK(b->presence_cache == NULL);
    uint8_t *ref8 = render8(b, p, &v);
    uint16_t *ref16 = render16(b, p, &v);
    CHECK(b->presence_cache == NULL);

    p->texture = -0.0f, p->clarity = -0.0f, p->dehaze = -0.0f;
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK((plan->stages & (OKP__ST_DEHAZE | OKP__ST_PRESENCE)) == 0);
    CHECK(b->presence_cache == NULL);
    uint8_t *got8 = render8(b, p, &v);
    uint16_t *got16 = render16(b, p, &v);
    CHECK(memcmp(ref8, got8, (size_t)256 * 192 * 4) == 0);
    CHECK(memcmp(ref16, got16, (size_t)256 * 192 * 6) == 0);
    okp_pixels_free(ref8), okp_pixels_free(got8);
    okp_pixels_free((uint8_t *)ref16), okp_pixels_free((uint8_t *)got16);

    /* Cache reuse: dragging dehaze / texture / clarity reuses cached buffers. */
    p->dehaze = 40;
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK((plan->stages & OKP__ST_DEHAZE) != 0 && b->presence_cache != NULL);
    const float *dab = plan->dehaze.ab;
    p->dehaze = -65;
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK(plan->dehaze.ab == dab);

    p->texture = 50, p->clarity = -40;
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK((plan->stages & OKP__ST_PRESENCE) != 0);
    const float *tb = plan->presence.tex_band, *cab = plan->presence.clar_ab;
    p->texture = -75, p->clarity = 85;
    CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_OK);
    CHECK(plan->presence.tex_band == tb && plan->presence.clar_ab == cab);
    okp__plan_free(plan);

    /* Validation rejects out-of-range / non-finite hand-built presence fields. */
    static const float bad_vals[] = {NAN, INFINITY, -INFINITY, 100.5f, -100.5f};
    for (unsigned i = 0; i < sizeof bad_vals / sizeof bad_vals[0]; i++) {
        okp_params_init(p);
        p->texture = bad_vals[i];
        CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_E_INVALID);
        okp_params_init(p);
        p->clarity = bad_vals[i];
        CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_E_INVALID);
        okp_params_init(p);
        p->dehaze = bad_vals[i];
        CHECK_EQ_INT(okp__plan_build(plan, b, p, &err), OKP_E_INVALID);
    }

    /* Pixel-less base fallback (as in test_stages.c) succeeds cleanly for global and layers. */
    okp_image empty_img = {0};
    okp_base empty_base = {0};
    empty_base.img = &empty_img;
    okp_params *lp = parse_json(
        "{\"texture\":50,\"clarity\":-40,\"dehaze\":60,"
        "\"layers\":[{\"adjustments\":{\"texture\":30,\"clarity\":30,\"dehaze\":-30},"
        "\"strokes\":[{\"size\":0.3,\"points\":[[0.5,0.5]]}]}]}");
    CHECK_EQ_INT(okp__plan_build(plan, &empty_base, lp, &err), OKP_OK);
    CHECK((plan->stages & (OKP__ST_DEHAZE | OKP__ST_PRESENCE)) == (OKP__ST_DEHAZE | OKP__ST_PRESENCE));
    okp__plan_free(plan);
    free(lp);

    /* Hostile base pixels (NaN, +-Inf, negative, huge) render safely without NaN/crash. */
    static const float hostile[] = {NAN, INFINITY, -INFINITY, -5.0f, 1e20f, -1e20f, -0.0f};
    for (size_t i = 0; i < 70; i++)
        b->px[(i * 97u) % (b->stride * b->height)] = hostile[i % (sizeof hostile / sizeof hostile[0])];
    okp_params_init(p);
    p->texture = 100, p->clarity = 100, p->dehaze = 100;
    uint8_t *h1 = render8(b, p, &v);
    p->texture = -100, p->clarity = -100, p->dehaze = -100;
    uint8_t *h2 = render8(b, p, &v);
    int opaque = 1;
    for (size_t i = 0; i < (size_t)256 * 192; i++) opaque &= h1[i * 4 + 3] == 255 && h2[i * 4 + 3] == 255;
    CHECK(opaque);
    okp_pixels_free(h1), okp_pixels_free(h2);

    okp__aligned_free(plan);
    free(p);
    okp_base_free(b);
    okp_close(img);
}

/* ---- 2. Texture: frequency selectivity, coring, sign, tonality, neutral & hue ---- */

static void test_texture_selectivity_and_sign(void)
{
    okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    okp_params *p = new_linear_params();

    /* A) Flat field stays flat even with active upstream look/exposure/highlights/contrast. */
    g_flat_v = 0.18;
    okp_image *img = NULL;
    okp_base *b = scene_base(256, 192, scene_flat, &img);
    okp_view vf = {0, 0, 1, 1, 256, 192, 0, OKP_CS_SRGB};
    p->look = OKP_LOOK_STANDARD, p->exposure = 0.6f, p->highlights = -50, p->contrast = 25;
    double *f0 = render_enc_luma(b, p, &vf);
    p->texture = 100;
    double *fp = render_enc_luma(b, p, &vf);
    p->texture = -100;
    double *fn = render_enc_luma(b, p, &vf);
    double flat_diff = 0.0;
    for (size_t i = 0; i < (size_t)256 * 192; i++) {
        double dp = fabs(fp[i] - f0[i]), dn = fabs(fn[i] - f0[i]);
        if (dp > flat_diff) flat_diff = dp;
        if (dn > flat_diff) flat_diff = dn;
    }
    CHECK(flat_diff < 2e-4);
    free(f0), free(fp), free(fn);
    okp_base_free(b), okp_close(img);

    /* B) Linear ramp stays nearly untouched in its interior. */
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    b = scene_base(256, 192, scene_ramp, &img);
    f0 = render_enc_luma(b, p, &vf);
    p->texture = 100;
    fp = render_enc_luma(b, p, &vf);
    double ramp_diff = 0.0;
    for (uint32_t y = 24; y < 168; y++)
        for (uint32_t x = 24; x < 232; x++) {
            double d = fabs(fp[(size_t)y * 256 + x] - f0[(size_t)y * 256 + x]);
            if (d > ramp_diff) ramp_diff = d;
        }
    CHECK(ramp_diff < 5e-3);
    free(f0), free(fp);
    okp_base_free(b), okp_close(img);

    /* C) Frequency selectivity: 2-px checker (noise) vs 10-px medium texture vs 80-px coarse wave. */
    static const struct {
        const char *label;
        int         checker;
        double      lambda;
        double      amp;
    } bands[] = {
        {"2-px checker (finest/noise)", 1, 2.0, 0.05},
        {"10-px tiny (coring zone)", 0, 10.0, 0.004},
        {"10-px medium texture", 0, 10.0, 0.05},
        {"80-px coarse wave", 0, 80.0, 0.05},
    };
    double pos_ratio[4] = {0}, neg_ratio[4] = {0}, med_corr_neg = 0.0, med_mean_shift = 0.0;
    g_wave_p0 = 0.50;
    g_wave_tint[0] = g_wave_tint[1] = g_wave_tint[2] = 1.0;

    printf("     Texture frequency response (RMS ratio out/ref at +100 / -100):\n");
    for (int k = 0; k < 4; k++) {
        g_wave_checker = bands[k].checker;
        g_wave_lambda = bands[k].lambda;
        g_wave_amp = bands[k].amp;
        b = scene_base(SW, SH, scene_wave, &img);
        okp_params_init(p);
        p->look = OKP_LOOK_LINEAR;
        double *r0 = render_enc_luma(b, p, &v);
        p->texture = 100;
        double *rp = render_enc_luma(b, p, &v);
        p->texture = -100;
        double *rn = render_enc_luma(b, p, &v);

        double m0, m1, m2, rms0, rmsp, rmsn;
        region_stats(r0, SW, 64, SW - 64, 64, SH - 64, &m0, &rms0);
        region_stats(rp, SW, 64, SW - 64, 64, SH - 64, &m1, &rmsp);
        region_stats(rn, SW, 64, SW - 64, 64, SH - 64, &m2, &rmsn);
        pos_ratio[k] = rmsp / rms0;
        neg_ratio[k] = rmsn / rms0;
        printf("       %-28s +100: %.3f   -100: %.3f\n", bands[k].label, pos_ratio[k], neg_ratio[k]);

        if (k == 2) {
            med_corr_neg = region_corr(r0, rn, SW, 64, SW - 64, 64, SH - 64);
            med_mean_shift = fmax(fabs(m1 - m0), fabs(m2 - m0));
            /* Sweep monotonicity on medium texture across -100..+100. */
            double prev_rms = -1.0;
            for (int sv = -100; sv <= 100; sv += 25) {
                p->texture = (float)sv;
                double *rs = render_enc_luma(b, p, &v);
                double cur_rms;
                region_stats(rs, SW, 64, SW - 64, 64, SH - 64, NULL, &cur_rms);
                if (prev_rms >= 0.0) CHECK(cur_rms >= prev_rms - 1e-5);
                prev_rms = cur_rms;
                free(rs);
            }
            /* Neutral bit-exactness on neutral texture. */
            p->texture = 100;
            uint16_t *px16 = render16(b, p, &v);
            int neutral = 1;
            for (size_t i = 0; i < (size_t)SW * SH; i++)
                neutral &= px16[i * 3] == px16[i * 3 + 1] && px16[i * 3 + 1] == px16[i * 3 + 2];
            CHECK(neutral);
            okp_pixels_free((uint8_t *)px16);
        }
        free(r0), free(rp), free(rn);
        okp_base_free(b), okp_close(img);
    }

    /* Assert band-pass selectivity, coring, signed response, no phase inversion, tonality preserved. */
    CHECK(fabs(pos_ratio[0] - 1.0) < 0.08 && fabs(neg_ratio[0] - 1.0) < 0.08); /* 2-px noise rejected */
    CHECK((pos_ratio[1] - 1.0) < 0.35 * (pos_ratio[2] - 1.0));                 /* coring suppresses tiny amp */
    CHECK(pos_ratio[2] > 1.50 && neg_ratio[2] < 0.55);                         /* strong medium band */
    CHECK(med_corr_neg > 0.99);                                                /* no phase inversion at -100 */
    CHECK(med_mean_shift < 0.006);                                             /* tonality preserved */
    CHECK((pos_ratio[3] - 1.0) < 0.25 * (pos_ratio[2] - 1.0));                 /* coarse wave rejected */

    /* 1D medium wave non-inversion check at Texture = -100 (worst-case 1D band-pass gain). */
    g_wave_checker = 0, g_wave_1d = 1, g_wave_lambda = 10.0, g_wave_amp = 0.04;
    b = scene_base(SW, SH, scene_wave, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    double *w10 = render_enc_luma(b, p, &v);
    p->texture = -100;
    double *w1n = render_enc_luma(b, p, &v);
    CHECK(region_corr(w10, w1n, SW, 64, SW - 64, 64, SH - 64) > 0.98);
    free(w10), free(w1n);
    okp_base_free(b), okp_close(img);
    g_wave_1d = 0;

    /* D) Colored medium texture preserves channel ratios (hue/saturation untouched). */
    g_wave_checker = 0, g_wave_lambda = 10.0, g_wave_amp = 0.05;
    g_wave_tint[0] = 1.25, g_wave_tint[1] = 0.90, g_wave_tint[2] = 0.55;
    b = scene_base(SW, SH, scene_wave, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    double *l0 = render_lin(b, p, &v);
    p->texture = 100;
    double *l1 = render_lin(b, p, &v);
    double worst_ratio = 0.0;
    for (uint32_t y = 64; y < SH - 64; y += 2) {
        for (uint32_t x = 64; x < SW - 64; x += 2) {
            const double *a = l0 + ((size_t)y * SW + x) * 3;
            const double *c = l1 + ((size_t)y * SW + x) * 3;
            if (a[1] < 0.02 || c[0] > 0.95) continue;
            double dr = fabs(c[0] / c[1] - a[0] / a[1]);
            double db = fabs(c[2] / c[1] - a[2] / a[1]);
            if (dr > worst_ratio) worst_ratio = dr;
            if (db > worst_ratio) worst_ratio = db;
        }
    }
    CHECK(worst_ratio < 0.01);
    free(l0), free(l1);
    okp_base_free(b), okp_close(img);
    g_wave_tint[0] = g_wave_tint[1] = g_wave_tint[2] = 1.0;
    free(p);
}

/* ---- 3. Clarity: wider scale vs Texture, midtone taper, signed & combined safety ---- */

static void test_clarity_scale_midtone_and_sign(void)
{
    okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    okp_params *p = new_linear_params();

    /* A) Flat field stays flat even with active upstream look/exposure/tone. */
    g_flat_v = 0.18;
    okp_image *img = NULL;
    okp_base *b = scene_base(256, 192, scene_flat, &img);
    okp_view vf = {0, 0, 1, 1, 256, 192, 0, OKP_CS_SRGB};
    p->look = OKP_LOOK_STANDARD, p->exposure = -0.4f, p->shadows = 40, p->contrast = 15;
    double *f0 = render_enc_luma(b, p, &vf);
    p->clarity = 100;
    double *fp = render_enc_luma(b, p, &vf);
    p->clarity = -100;
    double *fn = render_enc_luma(b, p, &vf);
    double flat_diff = 0.0;
    for (size_t i = 0; i < (size_t)256 * 192; i++) {
        double dp = fabs(fp[i] - f0[i]), dn = fabs(fn[i] - f0[i]);
        if (dp > flat_diff) flat_diff = dp;
        if (dn > flat_diff) flat_diff = dn;
    }
    CHECK(flat_diff < 2e-4);
    free(f0), free(fp), free(fn);
    okp_base_free(b), okp_close(img);

    /* B) Broad midtone wave (lambda = 72 px): Clarity acts strongly while Texture acts weakly. */
    g_wave_checker = 0, g_wave_lambda = 72.0, g_wave_p0 = 0.50, g_wave_amp = 0.06;
    g_wave_tint[0] = g_wave_tint[1] = g_wave_tint[2] = 1.0;
    b = scene_base(SW, SH, scene_wave, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    double *r0 = render_enc_luma(b, p, &v);
    p->clarity = 100;
    double *cp = render_enc_luma(b, p, &v);
    p->clarity = -100;
    double *cn = render_enc_luma(b, p, &v);
    p->clarity = 0, p->texture = 100;
    double *tp = render_enc_luma(b, p, &v);

    double rms0, rmscp, rmscn, rmstp;
    region_stats(r0, SW, 96, SW - 96, 96, SH - 96, NULL, &rms0);
    region_stats(cp, SW, 96, SW - 96, 96, SH - 96, NULL, &rmscp);
    region_stats(cn, SW, 96, SW - 96, 96, SH - 96, NULL, &rmscn);
    region_stats(tp, SW, 96, SW - 96, 96, SH - 96, NULL, &rmstp);
    const double clar_pos = rmscp / rms0, clar_neg = rmscn / rms0, tex_broad = rmstp / rms0;
    const double clar_corr_neg = region_corr(r0, cn, SW, 96, SW - 96, 96, SH - 96);
    printf("     Clarity broad wave (lambda=72): +100 %.3f, -100 %.3f (Texture +100: %.3f)\n", clar_pos, clar_neg,
           tex_broad);
    CHECK(clar_pos > 1.40 && clar_neg < 0.65);
    CHECK(clar_corr_neg > 0.99);
    CHECK((clar_pos - 1.0) > 3.0 * (tex_broad - 1.0));

    /* Monotonic sweep across -100..+100 and bit-exact neutral preservation. */
    p->texture = 0;
    double prev = -1.0;
    for (int sv = -100; sv <= 100; sv += 25) {
        p->clarity = (float)sv;
        double *rs = render_enc_luma(b, p, &v);
        double cur;
        region_stats(rs, SW, 96, SW - 96, 96, SH - 96, NULL, &cur);
        if (prev >= 0.0) CHECK(cur >= prev - 1e-5);
        prev = cur;
        free(rs);
    }
    p->clarity = 100;
    uint16_t *px16 = render16(b, p, &v);
    int neutral = 1;
    for (size_t i = 0; i < (size_t)SW * SH; i++)
        neutral &= px16[i * 3] == px16[i * 3 + 1] && px16[i * 3 + 1] == px16[i * 3 + 2];
    CHECK(neutral);
    okp_pixels_free((uint8_t *)px16);
    free(r0), free(cp), free(cn), free(tp);
    okp_base_free(b), okp_close(img);

    /* C) Midtone taper: same broad wave in deep shadows (0.07), midtones (0.50), highlights (0.93). */
    static const double p_levels[3] = {0.07, 0.50, 0.93};
    double taper_gain[3] = {0};
    for (int k = 0; k < 3; k++) {
        g_wave_p0 = p_levels[k], g_wave_amp = 0.035, g_wave_lambda = 72.0;
        b = scene_base(SW, SH, scene_wave, &img);
        okp_params_init(p);
        p->look = OKP_LOOK_LINEAR;
        double *a = render_enc_luma(b, p, &v);
        p->clarity = 100;
        double *c = render_enc_luma(b, p, &v);
        double ra, rc;
        region_stats(a, SW, 96, SW - 96, 96, SH - 96, NULL, &ra);
        region_stats(c, SW, 96, SW - 96, 96, SH - 96, NULL, &rc);
        taper_gain[k] = rc / ra - 1.0;
        free(a), free(c);
        okp_base_free(b), okp_close(img);
    }
    printf("     Clarity midtone taper (+100 RMS gain): shadow %.3f, midtone %.3f, highlight %.3f\n",
           taper_gain[0], taper_gain[1], taper_gain[2]);
    CHECK(taper_gain[1] > 0.40);
    CHECK(taper_gain[1] > 3.0 * taper_gain[0] + 0.05);
    CHECK(taper_gain[1] > 3.0 * taper_gain[2] + 0.05);

    /* D) Combined texture = -100 & clarity = -100 never phase-inverts medium texture. */
    g_wave_p0 = 0.50, g_wave_amp = 0.05, g_wave_lambda = 10.0;
    b = scene_base(SW, SH, scene_wave, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    double *m0 = render_enc_luma(b, p, &v);
    p->texture = -100, p->clarity = -100;
    double *mb = render_enc_luma(b, p, &v);
    double corr = region_corr(m0, mb, SW, 64, SW - 64, 64, SH - 64);
    CHECK(corr > 0.95);
    free(m0), free(mb);
    okp_base_free(b), okp_close(img);
    free(p);
}

/* ---- 4. Halo measurements on hard step edges (0.5..6 stops) ---- */

/* Fine ridges, uneven larger forms, a cool veil, and dark occluders close
 * enough to spoil a single wide minimum. Exercise quantised output, not just
 * floating-point contrast ratios on isolated waves. */
static void scene_mixed(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    double ridge = sin(0.53 * x + 2.3 * sin(0.11 * y)) * cos(0.31 * y);
    double broad = sin(0.068 * x + 2.0 * sin(0.041 * y)) * cos(0.05 * y);
    double p = 0.40 + 0.16 * broad + 0.085 * ridge + 0.06 * sin(23.0 * v);
    double l = okp__srgb_eotf(p);
    double veil = 0.045 + 0.055 * u;
    if (v < 0.08) {
        l = 0.72;
    } else if ((x + y / 4) % 29 < 4) {
        l = 0.006;
        veil = 0.0;
    }
    rgb[0] = (float)(0.95 * l + veil);
    rgb[1] = (float)(l + veil);
    rgb[2] = (float)(1.08 * l + veil);
}

static void test_mixed_response(void)
{
    const okp_view views[] = {{0, 0, 1, 1, SW / 2, SH / 2, 0, OKP_CS_SRGB},
                              {0.25, 0.25, 0.5, 0.5, SW / 2, SH / 2, 0, OKP_CS_SRGB}};
    const int levels[] = {-100, -50, 10, 50, 100};
    const double minimum[][5] = {{2, 1, 0.3, 3, 5}, {3, 1.5, 0.4, 4, 6}, {15, 8, 0.3, 4, 7}};
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_mixed, &img);
    okp_params *p = new_linear_params();
    float *slider[] = {&p->texture, &p->clarity, &p->dehaze};
    for (int v = 0; v < 2; v++) {
        const size_t n = (size_t)views[v].out_w * views[v].out_h;
        uint8_t *ref = render8(b, p, &views[v]);
        for (int k = 0; k < 3; k++) {
            double mae[5];
            for (int j = 0; j < 5; j++) {
                *slider[k] = (float)levels[j];
                uint8_t *out = render8(b, p, &views[v]);
                double total = 0, signed_sum = 0;
                size_t clipped = 0;
                for (size_t i = 0; i < 4 * n; i += 4) {
                    for (int c = 0; c < 3; c++) {
                        int delta = out[i + c] - ref[i + c];
                        total += abs(delta);
                        signed_sum += delta;
                        clipped += out[i + c] == 0 || out[i + c] == 255;
                    }
                }
                mae[j] = total / (3 * n);
                CHECK(mae[j] > minimum[k][j]);
                CHECK(clipped < n / 1000);
                if (k == 2) CHECK(signed_sum * levels[j] < 0);
                okp_pixels_free(out);
            }
            printf("     mixed %s %s MAE (-100,-50,+10,+50,+100): %.2f %.2f %.2f %.2f %.2f\n",
                   v ? "crop" : "fit", k == 0 ? "texture" : k == 1 ? "clarity" : "dehaze",
                   mae[0], mae[1], mae[2], mae[3], mae[4]);
            CHECK(mae[0] > 1.35 * mae[1] && mae[4] > 1.35 * mae[3]);
            CHECK(mae[2] < 0.25 * mae[3] && mae[2] < 4.0);
            *slider[k] = 0;
        }
        okp_pixels_free(ref);
    }
    free(p);
    okp_base_free(b);
    okp_close(img);
}

/* Off-grid slanted step with modest sensor grain on both sides. */
static void scene_slanted(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    uint32_t h = 1664525u * x + 1013904223u * y;
    h = (h ^ (h >> 16)) * 2246822519u;
    double noise = ((double)(h >> 16) / 65535.0 - 0.5) * 0.024;
    double p = (u + 0.31 * v < 0.66 ? 0.32 : 0.79) + noise;
    rgb[0] = rgb[1] = rgb[2] = (float)okp__srgb_eotf(p);
}

static void test_noisy_edge(void)
{
    const okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_slanted, &img);
    okp_params *p = new_linear_params();
    double *ref = render_enc_luma(b, p, &v), rms0;
    region_stats(ref, SW, 32, 192, 32, SH - 32, NULL, &rms0);
    for (int k = 0; k < 4; k++) {
        p->texture = k < 2 ? (k == 0 ? 100 : -100) : 0;
        p->clarity = k < 2 ? 0 : (k == 2 ? 100 : -100);
        double *out = render_enc_luma(b, p, &v), rms;
        region_stats(out, SW, 32, 192, 32, SH - 32, NULL, &rms);
        double worst = 0;
        for (size_t i = 32 * SW; i < (SH - 32) * SW; i++)
            worst = fmax(worst, fabs(out[i] - ref[i]));
        printf("     noisy step %d RMS ratio %.3f, max delta %.2f codes\n", k, rms / rms0, 255 * worst);
        CHECK(rms < 1.2 * rms0);
        CHECK(worst < 0.03);
        free(out);
    }
    free(ref);
    free(p);
    okp_base_free(b);
    okp_close(img);
}

/* Direct kernel regression for darkening safeguard across display-channel zero crossing. */
static void test_presence_darkening_zero_crossing(void)
{
    const float band[4] = {-0.08f, -0.08f, -0.08f, -0.08f};
    okp__presence pr;
    memset(&pr, 0, sizeof pr);
    pr.flags = OKP__PRESENCE_TEXTURE;
    pr.texture = 1.0f;
    pr.tex_band = band;
    pr.tex_row = 2;
    const float pos[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    /* Saturated ramp in linear sRGB whose minimum channel crosses 0.002 -> 0 -> -0.004. */
    enum { N = 161 };
    float r[N], g[N], b[N], r0[N], g0[N], b0[N];
    const float (*m)[3] = okp__srgb_to_rec2020;
    for (int i = 0; i < N; i++) {
        const float sr = 0.40f, sg = 0.25f;
        const float sb = 0.004f - (float)i * 0.00005f;
        r[i] = r0[i] = m[0][0] * sr + m[0][1] * sg + m[0][2] * sb;
        g[i] = g0[i] = m[1][0] * sr + m[1][1] * sg + m[1][2] * sb;
        b[i] = b0[i] = m[2][0] * sr + m[2][1] * sg + m[2][2] * sb;
    }

    okp__k_presence(&pr, pos, pos, NULL, r, g, b, N);

    /* Away from zero (lo = 0.004), darkening applies cleanly. */
    CHECK(r[0] < 0.70f * r0[0] && g[0] < 0.70f * g0[0]);
    /* Near-zero positive protection (lo = 0.0002, index 76) fades darkening strongly. */
    CHECK(r[76] > 0.95f * r0[76] && g[76] > 0.95f * g0[76]);

    /* Bright channels and applied gain stay continuous across lo = 0 (no contour jump). */
    float worst_dr = 0.0f, worst_dg = 0.0f, worst_gain_step = 0.0f;
    for (int i = 1; i < N; i++) {
        const float dr = fabsf(r[i] - r[i - 1]);
        const float dg = fabsf(g[i] - g[i - 1]);
        const float dgain = fabsf(r[i] / r0[i] - r[i - 1] / r0[i - 1]);
        if (dr > worst_dr) worst_dr = dr;
        if (dg > worst_dg) worst_dg = dg;
        if (dgain > worst_gain_step) worst_gain_step = dgain;
    }
    CHECK(worst_dr < 0.015f);
    CHECK(worst_dg < 0.015f);
    CHECK(worst_gain_step < 0.04f);

    /* At and below zero (indices 80..N-1), darkening stays continuously faded out. */
    CHECK(fabsf(r[80] - r0[80]) < 1e-6f && fabsf(g[80] - g0[80]) < 1e-6f);
    CHECK(fabsf(r[N - 1] - r0[N - 1]) < 1e-6f && fabsf(g[N - 1] - g0[N - 1]) < 1e-6f);

    /* Neutrals remain bit-exact R == G == B across zero, near-zero, and midtone values. */
    static const float neutrals[] = {-0.001f, 0.0f, 1e-5f, 0.0002f, 0.001f, 0.002f, 0.01f, 0.18f};
    enum { NN = (int)(sizeof neutrals / sizeof neutrals[0]) };
    float nr[NN], ng[NN], nb[NN];
    for (int i = 0; i < NN; i++) nr[i] = ng[i] = nb[i] = neutrals[i];
    okp__k_presence(&pr, pos, pos, NULL, nr, ng, nb, NN);
    for (int i = 0; i < NN; i++) {
        CHECK(nr[i] == ng[i] && ng[i] == nb[i]);
    }
    CHECK(nr[0] == neutrals[0] && nr[1] == neutrals[1]);
    CHECK(nr[NN - 1] < 0.70f * neutrals[NN - 1]);
}

static void test_halos(void)
{
    static const double contrasts[] = {0.5, 1.0, 2.0, 4.0, 6.0};
    okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    okp_params *p = new_linear_params();

    printf("     halo at hard step edge, stops of output (Texture +100 / Clarity +100):\n");
    for (size_t c = 0; c < sizeof contrasts / sizeof contrasts[0]; c++) {
        g_step_hi = 0.72;
        g_step_lo = 0.72 / exp2(contrasts[c]);
        okp_image *img = NULL;
        okp_base *b = scene_base(SW, SH, scene_step, &img);

        double worst_tex = 0.0, worst_clar = 0.0;
        for (int which = 0; which < 4; which++) {
            okp_params_init(p);
            p->look = OKP_LOOK_LINEAR;
            if (which == 0) p->texture = 100;
            else if (which == 1) p->texture = -100;
            else if (which == 2) p->clarity = 100;
            else p->clarity = -100;

            double *o = render_lin(b, p, &v);
            const double *row = o + (size_t)(SH / 2) * SW * 3;
            const double flat_l = row[16 * 3], flat_r = row[(SW - 16) * 3];
            double worst = 0.0;
            for (uint32_t x = 0; x < SW; x++) {
                const double ref = x < SW / 2 ? flat_l : flat_r;
                const double d = fabs(log2((row[x * 3] + 1e-6) / (ref + 1e-6)));
                if (d > worst) worst = d;
            }
            if (which < 2 && worst > worst_tex) worst_tex = worst;
            if (which >= 2 && worst > worst_clar) worst_clar = worst;
            free(o);
        }
        printf("       %.1f-stop step: texture %.4f stops, clarity %.4f stops\n", contrasts[c], worst_tex, worst_clar);
        CHECK(worst_tex < 0.16);
        CHECK(worst_clar < 0.25);
        /* On strong hard edges (4..6 stops) guided-filter edge protection keeps halos very tight. */
        if (contrasts[c] >= 4.0) {
            CHECK(worst_tex < 0.10);
            CHECK(worst_clar < 0.16);
        }
        okp_base_free(b), okp_close(img);
    }
    free(p);
}

/* ---- 5. Dehaze: physical spatial selectivity, clear-image veil, protection, zero tint ---- */

static void test_dehaze_physical_spatial_and_sign(void)
{
    okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    okp_params *p = new_linear_params();

    /* A) Split clear (left) / hazy (right) neutral scene with realistic hazy horizon sky. */
    g_haze_colored = 0, g_haze_sky = 1;
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_split_haze, &img);

    double *r0 = render_enc_luma(b, p, &v);
    p->dehaze = 100;
    double *rp = render_enc_luma(b, p, &v);
    p->dehaze = -100;
    double *rn = render_enc_luma(b, p, &v);

    double clear_m0, clear_mp, clear_r0, clear_rp;
    double hazy_m0, hazy_mp, hazy_mn, hazy_r0, hazy_rp, hazy_rn;
    region_stats(r0, SW, 48, SW / 2 - 64, SH / 5, SH - 48, &clear_m0, &clear_r0);
    region_stats(rp, SW, 48, SW / 2 - 64, SH / 5, SH - 48, &clear_mp, &clear_rp);
    region_stats(r0, SW, SW / 2 + 64, SW - 48, SH / 5, SH - 48, &hazy_m0, &hazy_r0);
    region_stats(rp, SW, SW / 2 + 64, SW - 48, SH / 5, SH - 48, &hazy_mp, &hazy_rp);
    region_stats(rn, SW, SW / 2 + 64, SW - 48, SH / 5, SH - 48, &hazy_mn, &hazy_rn);

    printf("     Dehaze split scene (+100): hazy delta_mean %+.3f (rms %.2fx), clear delta_mean %+.3f (rms %.2fx)\n",
           hazy_mp - hazy_m0, hazy_rp / hazy_r0, clear_mp - clear_m0, clear_rp / clear_r0);
    printf("     Dehaze split scene (-100): hazy delta_mean %+.3f (rms %.2fx)\n", hazy_mn - hazy_m0, hazy_rn / hazy_r0);

    /* Spatial selectivity: hazy half changes MUCH more than clear half! */
    CHECK(hazy_mp < hazy_m0 - 0.14);
    CHECK(hazy_rp / hazy_r0 > 1.60);
    CHECK(fabs(hazy_mp - hazy_m0) > 6.0 * fabs(clear_mp - clear_m0));
    /* Negative dehaze lifts floor and softens contrast. */
    CHECK(hazy_mn > hazy_m0 + 0.05);
    CHECK(hazy_rn / hazy_r0 < 0.72);

    /* Monotonic sweep on hazy half and bit-exact neutral (zero tint) across -100..+100. */
    double prev_mean = 1e9;
    for (int sv = -100; sv <= 100; sv += 50) {
        p->dehaze = (float)sv;
        uint16_t *px16 = render16(b, p, &v);
        int neutral = 1;
        for (size_t i = 0; i < (size_t)SW * SH; i++)
            neutral &= px16[i * 3] == px16[i * 3 + 1] && px16[i * 3 + 1] == px16[i * 3 + 2];
        CHECK(neutral);
        okp_pixels_free((uint8_t *)px16);

        double *rs = render_enc_luma(b, p, &v);
        double cur_mean;
        region_stats(rs, SW, SW / 2 + 64, SW - 48, SH / 5, SH - 48, &cur_mean, NULL);
        CHECK(cur_mean < prev_mean);
        prev_mean = cur_mean;
        free(rs);
    }
    free(r0), free(rp), free(rn);
    okp_base_free(b), okp_close(img);

    /* A2) Sky-less hazy scene (no horizon patch): still selectively restores hazy side & stays neutral. */
    g_haze_sky = 0;
    b = scene_base(SW, SH, scene_split_haze, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    r0 = render_enc_luma(b, p, &v);
    p->dehaze = 100;
    rp = render_enc_luma(b, p, &v);
    region_stats(r0, SW, 48, SW / 2 - 64, 48, SH - 48, &clear_m0, &clear_r0);
    region_stats(rp, SW, 48, SW / 2 - 64, 48, SH - 48, &clear_mp, &clear_rp);
    region_stats(r0, SW, SW / 2 + 64, SW - 48, 48, SH - 48, &hazy_m0, &hazy_r0);
    region_stats(rp, SW, SW / 2 + 64, SW - 48, 48, SH - 48, &hazy_mp, &hazy_rp);
    CHECK(hazy_mp < hazy_m0 - 0.05 && hazy_rp / hazy_r0 > 2.0);
    CHECK(hazy_rp / hazy_r0 > 1.8 * (clear_rp / clear_r0));
    free(r0), free(rp);
    okp_base_free(b), okp_close(img);

    /* B) Colored hazy scene: restores blue chroma without tinting neutral bottom half. */
    g_haze_colored = 1, g_haze_sky = 1;
    b = scene_base(SW, SH, scene_split_haze, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    double *cl0 = render_lin(b, p, &v);
    p->dehaze = 100;
    double *cl1 = render_lin(b, p, &v);
    uint16_t *c16 = render16(b, p, &v);
    /* Neutral bottom half stays R == G == B bit for bit. */
    int bot_neutral = 1;
    for (uint32_t y = SH / 2 + 16; y < SH - 16; y++)
        for (uint32_t x = 16; x < SW - 16; x++) {
            const uint16_t *q = c16 + ((size_t)y * SW + x) * 3;
            bot_neutral &= q[0] == q[1] && q[1] == q[2];
        }
    CHECK(bot_neutral);
    /* Colored hazy top-right recovers stronger B/R separation. */
    const double *a_col = cl0 + ((size_t)(SH / 4) * SW + SW * 3 / 4) * 3;
    const double *b_col = cl1 + ((size_t)(SH / 4) * SW + SW * 3 / 4) * 3;
    CHECK(b_col[2] / (b_col[0] + 1e-6) > a_col[2] / (a_col[0] + 1e-6) * 1.15);
    okp_pixels_free((uint8_t *)c16);
    free(cl0), free(cl1);
    okp_base_free(b), okp_close(img);

    /* C) Completely clear image under negative Dehaze (-100): adds veil + physical spatial depth. */
    b = scene_base(SW, SH, scene_clear_landscape, &img);
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
    r0 = render_enc_luma(b, p, &v);
    double *lin0 = render_lin(b, p, &v);
    p->dehaze = -100;
    rn = render_enc_luma(b, p, &v);
    double *linn = render_lin(b, p, &v);
    double *ly0 = malloc((size_t)SW * SH * sizeof *ly0);
    double *lyn = malloc((size_t)SW * SH * sizeof *lyn);
    for (size_t i = 0; i < (size_t)SW * SH; i++) {
        ly0[i] = lin0[i * 3 + 1];
        lyn[i] = linn[i * 3 + 1];
    }
    double fg_m0, fg_mn, fg_lr0, fg_lrn, sky_lr0, sky_lrn;
    region_stats(r0, SW, 48, SW - 48, SH / 2 + 48, SH - 48, &fg_m0, NULL);
    region_stats(rn, SW, 48, SW - 48, SH / 2 + 48, SH - 48, &fg_mn, NULL);
    region_stats(ly0, SW, 48, SW - 48, SH / 2 + 48, SH - 48, NULL, &fg_lr0);
    region_stats(lyn, SW, 48, SW - 48, SH / 2 + 48, SH - 48, NULL, &fg_lrn);
    region_stats(ly0, SW, 48, SW - 48, 48, SH / 2 - 48, NULL, &sky_lr0);
    region_stats(lyn, SW, 48, SW - 48, 48, SH / 2 - 48, NULL, &sky_lrn);
    printf("     Dehaze -100 on clear scene: fg veil lift %+.3f sRGB; linear t_eff fg %.2fx vs bright-bg %.2fx\n",
           fg_mn - fg_m0, fg_lrn / fg_lr0, sky_lrn / sky_lr0);
    CHECK(fg_mn > fg_m0 + 0.08 && fg_mn < 0.55);        /* visible veil, not washed out */
    CHECK(sky_lrn / sky_lr0 < fg_lrn / fg_lr0 - 0.15);  /* stronger optical depth in distant/bright region */
    free(ly0), free(lyn), free(lin0), free(linn), free(r0), free(rn);
    okp_base_free(b), okp_close(img);

    /* D) Highlight and shadow protection: pure black stays 0, deep shadow stays > 0, highlight bounded. */
    g_haze_colored = 0, g_haze_sky = 1;
    b = scene_base(256, 192, scene_split_haze, &img);
    /* Paint pure black, deep shadow (0.006), and specular highlight (1.8) patches on hazy side. */
    for (uint32_t y = 20; y < 50; y++)
        for (uint32_t x = 160; x < 185; x++) {
            float *q = b->px + (size_t)y * b->stride + (size_t)x * 3;
            q[0] = q[1] = q[2] = 0.0f;
        }
    for (uint32_t y = 60; y < 90; y++)
        for (uint32_t x = 160; x < 185; x++) {
            float *q = b->px + (size_t)y * b->stride + (size_t)x * 3;
            q[0] = q[1] = q[2] = 0.006f;
        }
    for (uint32_t y = 100; y < 130; y++)
        for (uint32_t x = 160; x < 185; x++) {
            float *q = b->px + (size_t)y * b->stride + (size_t)x * 3;
            q[0] = q[1] = q[2] = 1.8f;
        }
    okp_view vp = {0, 0, 1, 1, 256, 192, 0, OKP_CS_SRGB};
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR, p->dehaze = 100;
    uint16_t *p16 = render16(b, p, &vp);
    /* Pure black stays 0; deep shadow stays > 0 (not crushed to 0). */
    CHECK_EQ_INT(p16[(35 * 256 + 172) * 3], 0);
    CHECK(p16[(75 * 256 + 172) * 3] > 200);
    okp_pixels_free((uint8_t *)p16);
    /* With highlights -100 (pulls 1.8 into display range), specular isn't blown out by dehaze +100. */
    p->highlights = -100, p->whites = -60, p->dehaze = 0;
    double *hl0 = render_lin(b, p, &vp);
    p->dehaze = 100;
    double *hl1 = render_lin(b, p, &vp);
    double v_hl0 = hl0[(115 * 256 + 172) * 3], v_hl1 = hl1[(115 * 256 + 172) * 3];
    CHECK(v_hl0 > 0.4 && v_hl1 < v_hl0 * 1.30); /* highlight protected, not multiplied 3-4x */
    free(hl0), free(hl1);
    okp_base_free(b), okp_close(img);
    free(p);
}

/* ---- 6. Geometry, seams, tiled RAW, export (TIFF16/JPEG CPU vs GPU), threads, SIMD, layers ---- */

typedef struct sink {
    uint8_t *p;
    size_t   n, cap;
} sink;

static int sink_write(void *user, const uint8_t *data, size_t len)
{
    sink *s = user;
    if (s->n + len > s->cap) {
        size_t c = s->cap ? s->cap : 4096;
        while (c < s->n + len) c *= 2;
        s->p = realloc(s->p, c);
        s->cap = c;
    }
    memcpy(s->p + s->n, data, len);
    s->n += len;
    return 0;
}

static uint8_t *make_dng_scene(uint32_t W, uint32_t H, size_t *len)
{
    uint16_t *cfa = malloc((size_t)W * H * sizeof *cfa);
    CHECK(cfa != NULL);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            double u = (double)x / W, v = (double)y / H;
            double tex = 0.5 + 0.5 * sin(2.0 * M_PI * x / 14.0) * sin(2.0 * M_PI * y / 14.0);
            double broad = 0.5 + 0.5 * sin(2.0 * M_PI * x / 60.0 + 1.5 * v);
            double haze = u > 0.5 ? 2400.0 : 400.0;
            double val = 512.0 + haze + (900.0 + 2600.0 * (0.4 * tex + 0.6 * broad));
            int phase = ((y & 1u) << 1) | (x & 1u);
            double gain = (phase == 0) ? 0.52 : (phase == 3) ? 0.64 : 1.0;
            double raw = 512.0 + (val - 512.0) * gain;
            if (raw > 16383.0) raw = 16383.0;
            cfa[(size_t)y * W + x] = (uint16_t)raw;
        }
    }
    bb_opts o = BB_DEFAULTS;
    uint8_t *buf = bb_dng(cfa, W, H, &o, len);
    free(cfa);
    return buf;
}

static void test_geometry_seams_tiles_export_and_layers(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *b = scene_base(384, 256, scene_rich, &img);
    okp_view full = {0, 0, 1, 1, 384, 256, 0, OKP_CS_SRGB};
    okp_params *p = new_linear_params();

    /* A) Viewport, strips, crop invariance, rotate & flip consistency (both + and - sliders). */
    for (int sign = 0; sign < 2; sign++) {
        okp_params_init(p);
        p->look = OKP_LOOK_LINEAR;
        p->texture = sign ? -75.0f : 75.0f;
        p->clarity = sign ? -65.0f : 65.0f;
        p->dehaze = sign ? -60.0f : 60.0f;
        uint16_t *whole = render16(b, p, &full);

        /* Zoomed 1:1 sub-view matches slice of full render. */
        const uint32_t vx = 113, vy = 59, vw = 128, vh = 96;
        okp_view sub = {(double)vx / 384, (double)vy / 256, (double)vw / 384, (double)vh / 256, vw, vh, 0, OKP_CS_SRGB};
        uint16_t *part = render16(b, p, &sub);
        unsigned worst = 0;
        for (uint32_t y = 0; y < vh; y++) {
            unsigned d = max_diff16(part + (size_t)y * vw * 3, whole + ((size_t)(y + vy) * 384 + vx) * 3, vw * 3);
            if (d > worst) worst = d;
        }
        CHECK(worst <= 2);
        okp_pixels_free((uint8_t *)part);

        /* Export-style 16-row strips match whole render. */
        worst = 0;
        for (uint32_t y0 = 0; y0 < 256; y0 += 16) {
            okp_view sv = {0, (double)y0 / 256, 1, 16.0 / 256, 384, 16, 0, OKP_CS_SRGB};
            uint16_t *st = render16(b, p, &sv);
            unsigned d = max_diff16(st, whole + (size_t)y0 * 384 * 3, (size_t)384 * 16 * 3);
            if (d > worst) worst = d;
            okp_pixels_free((uint8_t *)st);
        }
        CHECK(worst <= 2);

        /* Cropped render matches slice of uncropped render (scale anchored to uncropped base). */
        okp_params *cp = calloc(1, sizeof *cp);
        *cp = *p;
        cp->crop_x = 0.25f, cp->crop_y = 0.25f, cp->crop_w = 0.5f, cp->crop_h = 0.5f;
        uint32_t cw, ch;
        CHECK_EQ_INT(okp_render_size(b, cp, 0, &cw, &ch, &err), OKP_OK);
        CHECK_EQ_INT(cw, 192);
        CHECK_EQ_INT(ch, 128);
        okp_view cv = {0, 0, 1, 1, cw, ch, 0, OKP_CS_SRGB};
        uint16_t *cropped = render16(b, cp, &cv);
        worst = 0;
        for (uint32_t y = 0; y < ch; y++) {
            unsigned d = max_diff16(cropped + (size_t)y * cw * 3, whole + ((size_t)(y + 64) * 384 + 96) * 3, cw * 3);
            if (d > worst) worst = d;
        }
        CHECK(worst <= 2);
        okp_pixels_free((uint8_t *)cropped);

        /* Rotate 90 CW matches rotating whole pixels. */
        *cp = *p;
        cp->rotate = 90;
        CHECK_EQ_INT(okp_render_size(b, cp, 0, &cw, &ch, &err), OKP_OK);
        CHECK_EQ_INT(cw, 256);
        CHECK_EQ_INT(ch, 384);
        okp_view rv = {0, 0, 1, 1, cw, ch, 0, OKP_CS_SRGB};
        uint16_t *rot = render16(b, cp, &rv);
        worst = 0;
        for (uint32_t y = 0; y < 256; y++)
            for (uint32_t x = 0; x < 384; x++) {
                const uint16_t *src_p = whole + ((size_t)y * 384 + x) * 3;
                const uint16_t *dst_p = rot + ((size_t)x * 256 + (255 - y)) * 3;
                unsigned d = max_diff16(src_p, dst_p, 3);
                if (d > worst) worst = d;
            }
        CHECK(worst <= 2);
        okp_pixels_free((uint8_t *)rot);
        free(cp);
        okp_pixels_free((uint8_t *)whole);
    }

    /* B) Straighten crop.angle = 12: outside black corners stay strictly (0, 0, 0). */
    for (int sign = 0; sign < 2; sign++) {
        okp_params_init(p);
        p->look = OKP_LOOK_LINEAR;
        p->crop_angle = 12.0f;
        p->texture = sign ? -100.0f : 100.0f;
        p->clarity = sign ? -100.0f : 100.0f;
        p->dehaze = sign ? -100.0f : 100.0f;
        uint8_t *ang = render8(b, p, &full);
        const uint32_t corners[4][2] = {{1, 1}, {382, 1}, {1, 254}, {382, 254}};
        for (int k = 0; k < 4; k++) {
            const uint8_t *q = ang + ((size_t)corners[k][1] * 384 + corners[k][0]) * 4;
            CHECK(q[0] == 0 && q[1] == 0 && q[2] == 0);
        }
        okp_pixels_free(ang);
    }

    /* C) Brush layers with Texture, Clarity and Dehaze (positive & negative). */
    okp_params *p_ref = parse_json("{\"look\":\"linear\"}");
    uint16_t *ref16 = render16(b, p_ref, &full);
    static const char *const layer_docs[] = {
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"texture\":90},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.25,0.5]]}]}]}",
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"clarity\":90},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.25,0.5]]}]}]}",
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"dehaze\":90},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.25,0.5]]}]}]}",
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"dehaze\":-90},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.25,0.5]]}]}]}",
    };
    for (unsigned k = 0; k < sizeof layer_docs / sizeof layer_docs[0]; k++) {
        okp_params *lp = parse_json(layer_docs[k]);
        uint16_t *got = render16(b, lp, &full);
        int changed_in = 0, changed_out = 0;
        /* Dab at (0.25*384, 0.5*256) = (96, 128), radius = 0.175*256 = 44.8 px. */
        for (uint32_t y = 0; y < 256; y++)
            for (uint32_t x = 0; x < 384; x++) {
                double d = hypot((x + 0.5) - 96.0, (y + 0.5) - 128.0);
                int diff = memcmp(got + ((size_t)y * 384 + x) * 3, ref16 + ((size_t)y * 384 + x) * 3, 6) != 0;
                if (d < 40.0 && diff) changed_in++;
                if (d > 46.0 && diff) changed_out++;
            }
        CHECK(changed_in > 3000);
        CHECK_EQ_INT(changed_out, 0);
        okp_pixels_free((uint8_t *)got);
        free(lp);
    }
    okp_pixels_free((uint8_t *)ref16);
    free(p_ref);

    /* Brush layer dehaze:-100 over [0, 0] with crop.angle=15 keeps outside corner pure black. */
    okp_params *ang_l = parse_json(
        "{\"look\":\"linear\",\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":15},"
        "\"layers\":[{\"adjustments\":{\"dehaze\":-100,\"clarity\":80,\"texture\":80},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0,\"points\":[[0,0]]}]}]}");
    uint8_t *ang_px = render8(b, ang_l, &full);
    CHECK(ang_px[(1 * 384 + 1) * 4] == 0 && ang_px[(1 * 384 + 1) * 4 + 1] == 0 &&
          ang_px[(1 * 384 + 1) * 4 + 2] == 0);
    okp_pixels_free(ang_px);
    free(ang_l);

    okp_base_free(b), okp_close(img);

    /* Stacked brush layers on flat grey: Layer 0 (exposure +1) + Layer 1 (clarity +80, texture +80)
     * must not drift or halo on flat pixels! */
    g_flat_v = 0.18;
    b = scene_base(256, 192, scene_flat, &img);
    okp_view vf = {0, 0, 1, 1, 256, 192, 0, OKP_CS_SRGB};
    okp_params *l_exp = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.5,\"feather\":0,\"points\":[[0.4,0.5]]}]}]}");
    okp_params *l_exp_cl = parse_json(
        "{\"look\":\"linear\",\"layers\":["
        "{\"adjustments\":{\"exposure\":1},\"strokes\":[{\"size\":0.5,\"feather\":0,\"points\":[[0.4,0.5]]}]},"
        "{\"adjustments\":{\"clarity\":80,\"texture\":80},\"strokes\":[{\"size\":0.6,\"feather\":0,\"points\":[[0.5,0.5]]}]}"
        "]}");
    uint16_t *e16 = render16(b, l_exp, &vf);
    uint16_t *ec16 = render16(b, l_exp_cl, &vf);
    CHECK(max_diff16(e16, ec16, (size_t)256 * 192 * 3) <= 4);
    okp_pixels_free((uint8_t *)e16), okp_pixels_free((uint8_t *)ec16);
    free(l_exp), free(l_exp_cl);
    okp_base_free(b), okp_close(img);

    /* D) Multi-tile scale-1 RAW DNG (640x576 crosses 512x512 tile boundaries in both X and Y):
     * 1 vs 4 threads, SIMD vs scalar, TIFF16 axis-aligned & affine export, JPEG CPU vs GPU. */
    size_t dng_len = 0;
    uint8_t *dng = make_dng_scene(640, 576, &dng_len);
    okp_params *ep = parse_json(
        "{\"texture\":65,\"clarity\":55,\"dehaze\":45,\"sharpen\":{\"amount\":0,\"radius\":1},"
        "\"layers\":[{\"adjustments\":{\"texture\":-40,\"clarity\":30,\"dehaze\":-35},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0.5,\"points\":[[0.3,0.4],[0.7,0.6]]}]}]}");

    okp_ctx_opts o1 = {1, 0, 0, 0, 0}, o4 = {4, 0, 0, 0, 0}, osc = {1, OKP_CTX_NO_SIMD, 0, 0, 0};
    okp_ctx *c1 = okp_ctx_new(&o1), *c4 = okp_ctx_new(&o4), *csc = okp_ctx_new(&osc);
    okp_ctx *ctxs[3] = {c1, c4, csc};
    uint16_t *outs[3] = {NULL, NULL, NULL};
    uint32_t rw = 0, rh = 0;
    for (int k = 0; k < 3; k++) {
        okp_image *di = NULL;
        okp_base *db = NULL;
        CHECK_EQ_INT(okp_open_mem(ctxs[k], dng, dng_len, &di, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(di, 1, 0, NULL, &db, &err), OKP_OK);
        CHECK(db->tiles != NULL);
        CHECK_EQ_INT(okp_render_size(db, ep, 0, &rw, &rh, &err), OKP_OK);
        okp_view dv = {0, 0, 1, 1, rw, rh, 0, OKP_CS_SRGB};
        outs[k] = render16(db, ep, &dv);
        okp_base_free(db);
        okp_close(di);
    }
    CHECK(memcmp(outs[0], outs[1], (size_t)rw * rh * 6) == 0); /* 1 vs 4 threads bit-identical */
    CHECK(memcmp(outs[0], outs[2], (size_t)rw * rh * 6) == 0); /* SIMD vs scalar bit-identical */

    /* TIFF16 export matches okp_render on tiled scale-1 RAW bit for bit. */
    okp_image *di = NULL;
    CHECK_EQ_INT(okp_open_mem(g_ctx, dng, dng_len, &di, &err), OKP_OK);
    okp_export_opts eopt;
    memset(&eopt, 0, sizeof eopt);
    eopt.format = OKP_EXPORT_TIFF16;
    eopt.flags = OKP_EXPORT_NO_SHARPEN;
    sink stiff = {0};
    CHECK_EQ_INT(okp_export(di, ep, &eopt, sink_write, &stiff, &err), OKP_OK);
    okp_image *ti = NULL;
    CHECK_EQ_INT(okp_open_mem(g_ctx, stiff.p, stiff.n, &ti, &err), OKP_OK);
    okp__tiffrgb tr;
    CHECK_EQ_INT(okp__tiffrgb_open(&tr, ti, &err), OKP_OK);
    CHECK_EQ_INT(tr.width, rw);
    CHECK_EQ_INT(tr.height, rh);
    CHECK_EQ_INT(tr.bits, 16);
    uint8_t *tpx = malloc(tr.row_bytes * tr.height);
    for (uint32_t bi = 0; bi < tr.nbands; bi++)
        CHECK_EQ_INT(okp__tiffrgb_band(&tr, bi, tpx + (size_t)bi * tr.band_h * tr.row_bytes, NULL, &err), OKP_OK);
    CHECK(memcmp(tpx, outs[0], (size_t)rw * rh * 6) == 0);
    free(tpx);
    okp__tiffrgb_free(&tr);
    okp_close(ti);
    free(stiff.p);

    /* JPEG export default vs NO_GPU is byte-identical. */
    sink sj_def = {0}, sj_cpu = {0};
    eopt.format = OKP_EXPORT_JPEG;
    eopt.flags = OKP_EXPORT_NO_SHARPEN;
    CHECK_EQ_INT(okp_export(di, ep, &eopt, sink_write, &sj_def, &err), OKP_OK);
    eopt.flags = OKP_EXPORT_NO_SHARPEN | OKP_EXPORT_NO_GPU;
    CHECK_EQ_INT(okp_export(di, ep, &eopt, sink_write, &sj_cpu, &err), OKP_OK);
    CHECK(sj_def.n > 100 && sj_def.n == sj_cpu.n && memcmp(sj_def.p, sj_cpu.p, sj_def.n) == 0);
    free(sj_def.p), free(sj_cpu.p);

    /* Affine streaming export (cropped + rotated + straightened) matches okp_render. */
    okp_params *aep = calloc(1, sizeof *aep);
    *aep = *ep;
    aep->crop_x = 0.1f, aep->crop_y = 0.1f, aep->crop_w = 0.8f, aep->crop_h = 0.8f;
    aep->crop_angle = 8.0f, aep->rotate = 90;
    okp_base *adb = NULL;
    CHECK_EQ_INT(okp_base_build(di, 1, 0, NULL, &adb, &err), OKP_OK);
    uint32_t arw = 0, arh = 0;
    CHECK_EQ_INT(okp_render_size(adb, aep, 0, &arw, &arh, &err), OKP_OK);
    okp_view adv = {0, 0, 1, 1, arw, arh, 0, OKP_CS_SRGB};
    uint16_t *aref = render16(adb, aep, &adv);
    okp_base_free(adb);
    sink satiff = {0};
    eopt.format = OKP_EXPORT_TIFF16;
    eopt.flags = OKP_EXPORT_NO_SHARPEN;
    CHECK_EQ_INT(okp_export(di, aep, &eopt, sink_write, &satiff, &err), OKP_OK);
    okp_image *ati = NULL;
    CHECK_EQ_INT(okp_open_mem(g_ctx, satiff.p, satiff.n, &ati, &err), OKP_OK);
    okp__tiffrgb atr;
    CHECK_EQ_INT(okp__tiffrgb_open(&atr, ati, &err), OKP_OK);
    CHECK_EQ_INT(atr.width, arw);
    CHECK_EQ_INT(atr.height, arh);
    uint8_t *atpx = malloc(atr.row_bytes * atr.height);
    for (uint32_t bi = 0; bi < atr.nbands; bi++)
        CHECK_EQ_INT(okp__tiffrgb_band(&atr, bi, atpx + (size_t)bi * atr.band_h * atr.row_bytes, NULL, &err), OKP_OK);
    CHECK(max_diff16((const uint16_t *)atpx, aref, (size_t)arw * arh * 3) <= 2);
    free(atpx);
    okp__tiffrgb_free(&atr);
    okp_close(ati);
    free(satiff.p);
    okp_pixels_free((uint8_t *)aref);
    free(aep);

    okp_close(di);
    for (int k = 0; k < 3; k++) okp_pixels_free((uint8_t *)outs[k]);
    okp_ctx_free(c1), okp_ctx_free(c4), okp_ctx_free(csc);
    free(ep);
    free(dng);
    free(p);
}

/* ---- 7. Edit-order invariance (canonical coarse grid) & cooperative cancellation ---- */

static void test_edit_order_invariance(void)
{
    /* Fresh large odd-sized bases (> 1024 long edge so fine_rgb != NULL): Texture first vs
     * Clarity first vs Dehaze first vs combined must produce byte-identical output. */
    const uint32_t W = 1535u, H = 1025u;
    const uint32_t VW = 384u, VH = 256u;
    const okp_view v = {0, 0, 1, 1, VW, VH, 0, OKP_CS_SRGB};
    const size_t nbytes = (size_t)VW * VH * 6u;

    okp_params *p_tex = new_linear_params();
    okp_params *p_clar = new_linear_params();
    okp_params *p_dh = new_linear_params();
    okp_params *p_all = new_linear_params();
    p_tex->texture = 70.0f;
    p_clar->clarity = 65.0f;
    p_dh->dehaze = 55.0f;
    p_all->texture = 70.0f, p_all->clarity = 65.0f, p_all->dehaze = 55.0f;

    /* Baseline: fresh base rendered directly with all three active. */
    okp_image *img0 = NULL;
    okp_base *b0 = scene_base(W, H, scene_rich, &img0);
    uint16_t *ref_all = render16(b0, p_all, &v);
    okp_base_free(b0), okp_close(img0);

    /* Permutations: prime each fresh base with one control first, then render p_all. */
    const okp_params *primers[3] = {p_tex, p_clar, p_dh};
    for (int k = 0; k < 3; k++) {
        okp_image *img = NULL;
        okp_base *b = scene_base(W, H, scene_rich, &img);
        uint16_t *pre = render16(b, primers[k], &v);
        uint16_t *got = render16(b, p_all, &v);
        CHECK(memcmp(ref_all, got, nbytes) == 0);
        okp_pixels_free((uint8_t *)pre);
        okp_pixels_free((uint8_t *)got);
        okp_base_free(b), okp_close(img);
    }

    /* Direct Clarity-only / Dehaze-only vs Texture-first then Clarity-only / Dehaze-only. */
    const okp_params *targets[2] = {p_clar, p_dh};
    for (int k = 0; k < 2; k++) {
        okp_image *ia = NULL, *ib = NULL;
        okp_base *ba = scene_base(W, H, scene_rich, &ia);
        okp_base *bb = scene_base(W, H, scene_rich, &ib);
        uint16_t *direct = render16(ba, targets[k], &v);
        uint16_t *pre_t = render16(bb, p_tex, &v);
        uint16_t *after_t = render16(bb, targets[k], &v);
        CHECK(memcmp(direct, after_t, nbytes) == 0);
        okp_pixels_free((uint8_t *)direct);
        okp_pixels_free((uint8_t *)pre_t);
        okp_pixels_free((uint8_t *)after_t);
        okp_base_free(ba), okp_close(ia);
        okp_base_free(bb), okp_close(ib);
    }

    okp_pixels_free((uint8_t *)ref_all);
    free(p_tex), free(p_clar), free(p_dh), free(p_all);
}

typedef struct cancel_timer {
    okp_cancel *c;
    long        delay_ns;
} cancel_timer;

static void *cancel_after_ns(void *arg)
{
    const cancel_timer *ct = arg;
    struct timespec ts = {0, ct->delay_ns};
    nanosleep(&ts, NULL);
    okp_cancel_request(ct->c);
    return NULL;
}

static void test_presence_cancel(void)
{
    okp_err err;
    /* Single-threaded context on a > 1024 base keeps cold and warm Presence prep long enough
     * for a 1 ms canceller thread to interrupt grid/filter passes reliably. */
    okp_ctx_opts o1 = {1, 0, 0, 0, 0};
    okp_ctx *c1 = okp_ctx_new(&o1);
    CHECK(c1 != NULL);

    const uint32_t W = 2048u, H = 1366u;
    const uint32_t VW = 256u, VH = 171u;
    const okp_view v = {0, 0, 1, 1, VW, VH, 0, OKP_CS_SRGB};
    const size_t nbytes = (size_t)VW * VH * 6u;

    okp_params *p_old = parse_json(
        "{\"look\":\"linear\",\"exposure\":-0.6,\"texture\":70,\"clarity\":65,\"dehaze\":55,"
        "\"layers\":[{\"adjustments\":{\"texture\":-35,\"clarity\":40,\"dehaze\":-45},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0.3,\"points\":[[0.3,0.4],[0.7,0.6]]}]}]}");
    okp_params *p_new = parse_json(
        "{\"look\":\"linear\",\"exposure\":0.7,\"texture\":70,\"clarity\":65,\"dehaze\":55,"
        "\"layers\":[{\"adjustments\":{\"texture\":-35,\"clarity\":40,\"dehaze\":-45},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0.3,\"points\":[[0.3,0.4],[0.7,0.6]]}]}]}");

    /* Build clean references on uncancelled bases. */
    okp_image *img_ref = NULL;
    okp_base *b_ref = NULL;
    CHECK_EQ_INT(okp_open_synthetic(c1, W, H, &img_ref, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img_ref, 1, 0, NULL, &b_ref, &err), OKP_OK);
    uint16_t *ref_old = render16(b_ref, p_old, &v);
    uint16_t *ref_new = render16(b_ref, p_new, &v);
    okp_base_free(b_ref), okp_close(img_ref);

    okp_image *img = NULL;
    okp_base *b = NULL;
    CHECK_EQ_INT(okp_open_synthetic(c1, W, H, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &b, &err), OKP_OK);

    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    okp_cancel *cancel = okp_cancel_new();
    CHECK(plan != NULL && cancel != NULL);

    /* A) Pre-raised cancel returns OKP_E_CANCELLED without allocating presence_cache. */
    okp_cancel_request(cancel);
    CHECK_EQ_INT(okp__plan_build_cancel(plan, b, p_old, cancel, &err), OKP_E_CANCELLED);
    CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
    CHECK(b->presence_cache == NULL);
    okp__plan_free(plan);

    /* B) Cold mid-preparation cancellation during okp__plan_build_cancel (grid + filter passes),
     * followed by a successful render that matches the clean reference byte for byte. */
    okp_cancel_reset(cancel);
    cancel_timer ct = {cancel, 1 * 1000 * 1000};
    pthread_t th;
    double t0 = now_ms();
    CHECK_EQ_INT(pthread_create(&th, NULL, cancel_after_ns, &ct), 0);
    int rc = okp__plan_build_cancel(plan, b, p_old, cancel, &err);
    double dt_cold = now_ms() - t0;
    pthread_join(th, NULL);
    okp__plan_free(plan);
    CHECK_EQ_INT(rc, OKP_E_CANCELLED);
    CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
    CHECK(dt_cold < 250.0);

    /* Next render on the same base succeeds cleanly (no partial cache published). */
    uint16_t *got_old = render16(b, p_old, &v);
    CHECK(memcmp(got_old, ref_old, nbytes) == 0);
    okp_pixels_free((uint8_t *)got_old);

    /* C) Warm-cache rebuild cancellation: upstream change (exposure) forces derived-field rebuild;
     * cancelling midway must not publish stale or partial cache for either p_new or p_old. */
    okp_cancel_reset(cancel);
    t0 = now_ms();
    CHECK_EQ_INT(pthread_create(&th, NULL, cancel_after_ns, &ct), 0);
    rc = okp__plan_build_cancel(plan, b, p_new, cancel, &err);
    double dt_warm = now_ms() - t0;
    pthread_join(th, NULL);
    okp__plan_free(plan);
    CHECK_EQ_INT(rc, OKP_E_CANCELLED);
    CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
    CHECK(dt_warm < 250.0);
    printf("     presence cancel honoured: cold %.1f ms, warm rebuild %.1f ms (flag at 1 ms)\n", dt_cold, dt_warm);

    /* Subsequent renders for both p_new and p_old match clean references byte for byte. */
    uint16_t *got_new = render16(b, p_new, &v);
    CHECK(memcmp(got_new, ref_new, nbytes) == 0);
    okp_pixels_free((uint8_t *)got_new);

    got_old = render16(b, p_old, &v);
    CHECK(memcmp(got_old, ref_old, nbytes) == 0);
    okp_pixels_free((uint8_t *)got_old);

    /* D) Same recovery check through public okp_render with a cancelled cold presence prep. */
    okp_image *img2 = NULL;
    okp_base *b2 = NULL;
    CHECK_EQ_INT(okp_open_synthetic(c1, W, H, &img2, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img2, 1, 0, NULL, &b2, &err), OKP_OK);
    uint16_t *out2 = (uint16_t *)okp_pixels_alloc(nbytes);
    CHECK(out2 != NULL);
    okp_cancel_reset(cancel);
    CHECK_EQ_INT(pthread_create(&th, NULL, cancel_after_ns, &ct), 0);
    rc = okp_render(b2, p_new, &v, OKP_PIX_RGB16, (uint8_t *)out2, (size_t)VW * 6u, cancel, &err);
    pthread_join(th, NULL);
    CHECK_EQ_INT(rc, OKP_E_CANCELLED);
    CHECK_EQ_INT(err.status, OKP_E_CANCELLED);

    okp_cancel_reset(cancel);
    CHECK_EQ_INT(okp_render(b2, p_new, &v, OKP_PIX_RGB16, (uint8_t *)out2, (size_t)VW * 6u, cancel, &err), OKP_OK);
    CHECK(memcmp(out2, ref_new, nbytes) == 0);

    okp_pixels_free((uint8_t *)out2);
    okp_base_free(b2), okp_close(img2);
    okp_cancel_free(cancel);
    okp__aligned_free(plan);
    okp_base_free(b), okp_close(img);
    okp_pixels_free((uint8_t *)ref_old), okp_pixels_free((uint8_t *)ref_new);
    free(p_old), free(p_new);
    okp_ctx_free(c1);
}

/* ---- 8. Rough runtime check on a 2048 px preview of a 47 MP scale-4 base ---- */

static void test_runtime_preview(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 8368, 5584, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 4, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
    okp_view v = {0, 0, 1, 1, 2048, 1366, 0, OKP_CS_SRGB};
    uint8_t *px = okp_pixels_alloc((size_t)2048 * 1366 * 4);
    CHECK(px != NULL);

    static const struct {
        const char *name;
        float       tex, clar, dh;
        int         drag_dh;
    } cases[] = {
        {"baseline (neutral)", 0, 0, 0, 0},
        {"dehaze +60 (drag dehaze)", 0, 0, 60, 1},
        {"clarity +60 (drag clar)", 0, 60, 0, 0},
        {"texture +60 (drag tex)", 60, 0, 0, 0},
        {"all three (drag tex/clar)", 60, 60, 60, 0},
        {"all three (drag dehaze)", 60, 60, 60, 1},
    };
    okp_params *p = new_linear_params();
    p->look = OKP_LOOK_STANDARD;
    printf("     2048x1366 preview runtime (pool, %u threads): cold / warm (slider drag)\n",
           (unsigned)g_ctx->opts.threads);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp_base *fresh = NULL;
        CHECK_EQ_INT(okp_base_build(img, 4, OKP_LENS_ALL, NULL, &fresh, &err), OKP_OK);
        p->texture = cases[i].tex, p->clarity = cases[i].clar, p->dehaze = cases[i].dh;
        double t0 = now_ms();
        CHECK_EQ_INT(okp_render(fresh, p, &v, OKP_PIX_RGBA8, px, (size_t)2048 * 4, NULL, &err), OKP_OK);
        double cold = now_ms() - t0;
        double warm = 1e9;
        for (int rep = 0; rep < 3; rep++) {
            /* Vary slider values to simulate interactive slider drag. */
            if (cases[i].tex != 0) p->texture = cases[i].tex + (float)(rep + 1);
            if (cases[i].clar != 0) p->clarity = cases[i].clar + (float)(rep + 1);
            if (cases[i].drag_dh) p->dehaze = cases[i].dh + (float)(rep + 1);
            t0 = now_ms();
            CHECK_EQ_INT(okp_render(fresh, p, &v, OKP_PIX_RGBA8, px, (size_t)2048 * 4, NULL, &err), OKP_OK);
            double dt = now_ms() - t0;
            if (dt < warm) warm = dt;
        }
        printf("       %-26s cold %6.2f ms   warm %6.2f ms\n", cases[i].name, cold, warm);
        okp_base_free(fresh);
    }
    free(p);
    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
}

int main(void)
{
    g_ctx = okp_ctx_new(NULL);
    CHECK(g_ctx != NULL);
    RUN(test_noop_and_validation);
    RUN(test_texture_selectivity_and_sign);
    RUN(test_clarity_scale_midtone_and_sign);
    RUN(test_mixed_response);
    RUN(test_noisy_edge);
    RUN(test_presence_darkening_zero_crossing);
    RUN(test_halos);
    RUN(test_dehaze_physical_spatial_and_sign);
    RUN(test_geometry_seams_tiles_export_and_layers);
    RUN(test_edit_order_invariance);
    RUN(test_presence_cancel);
    RUN(test_runtime_preview);
    okp_ctx_free(g_ctx);
    return okp_test_finish();
}
