/*
 * test_tone_local.c - stage 9's locally adaptive highlights and shadows (pipeline/tone_local.c,
 * docs/PIPELINE.md 16.3), measured on synthetic scenes painted straight into a base:
 *   - the exact no-op at highlights = shadows = 0 (no grid, the old table, the old bytes);
 *   - a flat area gets the global curve's value (the reach of docs/PARAMS.md);
 *   - halo at step edges of several contrasts; local contrast kept where the global curve
 *     flattened it; monotonic sliders; neutrals and colours keep their hue;
 *   - consistency: a viewport against the crop of the full render, strips against the whole,
 *     and base scales against each other;
 *   - the AVX2 kernel against the scalar one, bit for bit.
 * The numbers it prints are the ones docs/PIPELINE.md quotes.
 */
#include "okp_test.h"

#include "pipeline/stages.h"
#include "simd/okp_simd.h"

#include <stdlib.h>

static okp_ctx *ctx;

typedef void (*scene_fn)(double u, double v, uint32_t x, uint32_t y, float rgb[3]);

/* A base of w x h pixels painted by `fn` (the synthetic image only lends its context). */
static okp_base *scene_base(uint32_t w, uint32_t h, scene_fn fn, okp_image **img)
{
    okp_err err;
    okp_base *b = NULL;
    if (okp_open_synthetic(ctx, w, h, img, &err) != OKP_OK) return NULL;
    if (okp_base_build(*img, 1, 0, NULL, &b, &err) != OKP_OK) return NULL;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) fn((x + 0.5) / w, (y + 0.5) / h, x, y, b->px + (size_t)y * b->stride + (size_t)x * 3);
    return b;
}

static okp_params linear_params(void)
{
    okp_params p;
    okp_params_init(&p);
    p.look = OKP_LOOK_LINEAR;
    return p;
}

/* 1:1 RGB16 render of the view; returns linear luminance-free channels as doubles [h][w][3]. */
static double *render_lin(okp_base *b, const okp_params *p, const okp_view *v)
{
    okp_err err;
    const size_t stride = (size_t)v->out_w * 6;
    uint16_t *px = (uint16_t *)okp_pixels_alloc(stride * v->out_h);
    double *out = malloc((size_t)v->out_w * v->out_h * 3 * sizeof *out);
    CHECK_EQ_INT(okp_render(b, p, v, OKP_PIX_RGB16, (uint8_t *)px, stride, NULL, &err), OKP_OK);
    for (size_t i = 0, n = (size_t)v->out_w * v->out_h * 3; i < n; i++) out[i] = okp__srgb_eotf(px[i] / 65535.0);
    okp_pixels_free((uint8_t *)px);
    return out;
}

static uint16_t *render16(okp_base *b, const okp_params *p, const okp_view *v)
{
    okp_err err;
    const size_t stride = (size_t)v->out_w * 6;
    uint16_t *px = (uint16_t *)okp_pixels_alloc(stride * v->out_h);
    CHECK_EQ_INT(okp_render(b, p, v, OKP_PIX_RGB16, (uint8_t *)px, stride, NULL, &err), OKP_OK);
    return px;
}

#define SW 768u
#define SH 512u

/* ---- scenes ---- */

static double g_hi, g_lo; /* the two sides of the step */
static void scene_step(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)v, (void)x, (void)y;
    rgb[0] = rgb[1] = rgb[2] = (float)(u < 0.5 ? g_hi : g_lo);
}

static double g_mean, g_amp; /* texture: mean level and amplitude in stops, 2 px checker */
static void scene_texture(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    (void)u, (void)v;
    rgb[0] = rgb[1] = rgb[2] = (float)(g_mean * exp2(((x / 2 + y / 2) & 1) ? g_amp : -g_amp));
}

/* An HDR picture: a bright sky gradient with clouds over a dark, textured ground, a hard
 * horizon and a saturated patch. */
static void scene_hdr(double u, double v, uint32_t x, uint32_t y, float rgb[3])
{
    double yv;
    if (v < 0.45) {
        yv = 1.3 * exp2(0.5 * sin(u * 23.0) * cos(v * 31.0) + 0.6 * (0.45 - v));
        rgb[0] = (float)(yv * 0.85), rgb[1] = (float)yv, rgb[2] = (float)(yv * 1.2);
    } else {
        yv = 0.012 * exp2(0.8 * sin(u * 57.0 + v * 13.0) + (((x / 3 + y / 3) & 1) ? 0.3 : -0.3));
        rgb[0] = (float)(yv * 1.1), rgb[1] = (float)yv, rgb[2] = (float)(yv * 0.7);
    }
    if (u > 0.7 && u < 0.8 && v > 0.6 && v < 0.75) rgb[0] = 0.5f, rgb[1] = 0.05f, rgb[2] = 0.03f;
}

static double luma(const double *p)
{
    return 0.2627 * p[0] + 0.6780 * p[1] + 0.0593 * p[2];
}

/* ---- tests ---- */

static void test_noop(void)
{
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_hdr, &img);
    okp_err err;
    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    okp__tone *want = okp__aligned_alloc(sizeof *want);
    okp_params p = linear_params();
    p.whites = -35, p.blacks = 20, p.exposure = 0.4f;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    /* No local stage, the table the global stage always had, and no grid was built. */
    CHECK((plan->stages & OKP__ST_TONE_LOCAL) == 0 && (plan->stages & OKP__ST_TONE) != 0);
    okp__tone_build(want, 0.0, 0.0, -35.0, 20.0);
    CHECK(memcmp(&plan->tone, want, sizeof *want) == 0);
    okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    uint16_t *a = render16(b, &p, &v);
    CHECK(b->tone_grid == NULL);
    /* The same bytes as the kernels run by hand in the old order (matrix, tone, clamp, out). */
    float *r = okp__aligned_alloc(4 * (SW + 32)), *g = okp__aligned_alloc(4 * (SW + 32)), *bl = okp__aligned_alloc(4 * (SW + 32));
    uint16_t row[SW * 3];
    int same = 1;
    for (uint32_t y = 0; y < SH; y += 37) {
        for (uint32_t x = 0; x < SW; x++) {
            const float *s = b->px + (size_t)y * b->stride + (size_t)x * 3;
            r[x] = s[0], g[x] = s[1], bl[x] = s[2];
        }
        okp__k_matrix((const float (*)[3])plan->matrix, r, g, bl, SW);
        okp__k_tone(want, r, g, bl, SW);
        okp__k_clamp01(r, g, bl, SW);
        okp__k_to_display(r, g, bl, SW);
        okp__k_encode16(r, g, bl, SW, 3, (uint8_t *)row);
        same &= memcmp(row, a + (size_t)y * SW * 3, sizeof row) == 0;
    }
    CHECK(same);
    /* Minus zero is zero too. */
    p.highlights = -0.0f, p.shadows = -0.0f;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    CHECK((plan->stages & OKP__ST_TONE_LOCAL) == 0 && b->tone_grid == NULL);
    /* And the first non-zero value builds the grid, once. */
    p.highlights = -1;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    CHECK((plan->stages & OKP__ST_TONE_LOCAL) != 0 && b->tone_grid != NULL);
    const void *grid = b->tone_grid;
    const float *ab = plan->tone_local.ab;
    p.highlights = -60, p.shadows = 30, p.contrast = 10;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    CHECK(b->tone_grid == grid && plan->tone_local.ab == ab);
    okp_pixels_free((uint8_t *)a);
    okp__aligned_free(r), okp__aligned_free(g), okp__aligned_free(bl);
    okp__aligned_free(plan), okp__aligned_free(want);
    okp_base_free(b);
    okp_close(img);
}

/* A flat area is mapped exactly as the global curve mapped it: the reach of the sliders. */
static void test_flat_is_global(void)
{
    static const double levels[] = {0.002, 0.01, 0.05, 0.18, 0.6, 1.0, 1.5, 2.0};
    static const double hs[][2] = {{-100, 0}, {100, 0}, {0, 100}, {0, -100}, {-70, 55}};
    double worst = 0;
    for (size_t l = 0; l < sizeof levels / sizeof levels[0]; l++) {
        g_hi = g_lo = levels[l];
        okp_image *img = NULL;
        okp_base *b = scene_base(96, 64, scene_step, &img);
        for (size_t k = 0; k < sizeof hs / sizeof hs[0]; k++) {
            okp_params p = linear_params();
            p.highlights = (float)hs[k][0], p.shadows = (float)hs[k][1];
            p.whites = -100; /* keeps 2.0 * gain inside the clip, and checks the order of the maps */
            okp_view v = {0, 0, 1, 1, 96, 64, 0, OKP_CS_SRGB};
            double *o = render_lin(b, &p, &v);
            double want = levels[l] * okp__tone_eval(levels[l], hs[k][0], hs[k][1], -100, 0, NULL);
            if (want > 1) want = 1;
            const double d = fabs(o[(32 * 96 + 48) * 3] - want) / (want + 1e-3);
            if (d > worst) worst = d;
            free(o);
        }
        okp_base_free(b);
        okp_close(img);
    }
    printf("     flat area against the global curve: worst relative difference %.2e\n", worst);
    CHECK(worst < 2e-3);
    /* docs/PARAMS.md: highlights -100 brings one stop above sensor white (2.0) down to 1.0. */
    g_hi = g_lo = 2.0;
    okp_image *img = NULL;
    okp_base *b = scene_base(96, 64, scene_step, &img);
    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    okp_params p = linear_params();
    okp_err err;
    p.highlights = -100;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    float pos[4] = {40, 1, 30, 0}, r = 2.0f, g = 2.0f, bl = 2.0f;
    okp__k_tone_local(&plan->tone_local, pos, &r, &g, &bl, 1);
    CHECK_NEAR(r, 1.0, 2e-3);
    CHECK(r == g && g == bl);
    okp__aligned_free(plan);
    okp_base_free(b);
    okp_close(img);
}

/* Halo: how far the rendering near a step departs from the rendering of the flat side. */
static void test_halo(void)
{
    static const double contrast[] = {0.5, 1, 2, 4, 6};
    printf("     halo at a step edge, in stops of output (highlights -100 / shadows +100):\n");
    for (int pass = 0; pass < 2; pass++) {
        for (size_t c = 0; c < sizeof contrast / sizeof contrast[0]; c++) {
            okp_params p = linear_params();
            if (pass == 0) g_hi = 1.9, g_lo = 1.9 / exp2(contrast[c]), p.highlights = -100;
            else g_lo = 0.004, g_hi = 0.004 * exp2(contrast[c]), p.shadows = 100;
            okp_image *img = NULL;
            okp_base *b = scene_base(SW, SH, scene_step, &img);
            okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
            double *o = render_lin(b, &p, &v);
            const double *rowp = o + (size_t)(SH / 2) * SW * 3;
            const double flat_l = rowp[8 * 3], flat_r = rowp[(SW - 8) * 3];
            double worst = 0, sign = 0;
            for (uint32_t x = 0; x < SW; x++) {
                const double d = log2((rowp[x * 3] + 1e-9) / ((x < SW / 2 ? flat_l : flat_r) + 1e-9));
                if (fabs(d) > worst) worst = fabs(d), sign = d;
            }
            /* What the slider did to the edge: the change of its height, in stops. */
            const double moved = fabs(log2(flat_l / flat_r) - log2(g_hi / g_lo));
            printf("       %s edge of %.1f stops: %.4f stops (%+.4f), the slider moved the edge by %.3f\n",
                   pass ? "shadow" : "highlight", contrast[c], worst, sign, moved);
            CHECK(worst < 0.15); /* the bound docs/PIPELINE.md 16.3 states; worst at about 2 stops */
            free(o);
            okp_base_free(b);
            okp_close(img);
        }
    }
}

/* Local contrast: the amplitude of a fine texture after the slider, against the global curve. */
static void test_local_contrast(void)
{
    printf("     local contrast kept (output amplitude / input amplitude of a +-0.25 stop texture):\n");
    for (int pass = 0; pass < 2; pass++) {
        okp_params p = linear_params();
        g_amp = 0.25;
        if (pass == 0) g_mean = 1.4, p.highlights = -100;
        else g_mean = 0.02, p.shadows = 100;
        okp_image *img = NULL;
        okp_base *b = scene_base(SW, SH, scene_texture, &img);
        okp_view v = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
        double *o = render_lin(b, &p, &v);
        const double *q = o + ((size_t)(SH / 2) * SW + SW / 2) * 3;
        const double kept = fabs(log2(q[0] / q[2 * 3])) / (2 * g_amp);
        const double hi = g_mean * exp2(g_amp), lo = g_mean * exp2(-g_amp);
        const double gh = okp__tone_eval(hi, p.highlights, p.shadows, 0, 0, NULL);
        const double gl = okp__tone_eval(lo, p.highlights, p.shadows, 0, 0, NULL);
        const double global = log2(hi * gh / (lo * gl)) / (2 * g_amp);
        printf("       %s: locally adaptive %.3f, the old global curve %.3f\n",
               pass ? "shadows +100 at 0.02" : "highlights -100 at 1.4", kept, global);
        CHECK(kept > 0.97 && kept < 1.03);
        CHECK(global < 0.8);
        free(o);
        okp_base_free(b);
        okp_close(img);
    }
}

static void test_monotonic_and_hue(void)
{
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_hdr, &img);
    okp_view v = {0, 0, 1, 1, SW / 2, SH / 2, 0, OKP_CS_SRGB};
    const size_t n = (size_t)(SW / 2) * (SH / 2);
    for (int s = 0; s < 2; s++) {
        double *prev = NULL, back = 0;
        for (int val = -100; val <= 100; val += 20) {
            okp_params p = linear_params();
            p.whites = -100;
            if (s == 0) p.highlights = (float)val;
            else p.shadows = (float)val;
            double *o = render_lin(b, &p, &v);
            if (prev)
                for (size_t i = 0; i < n; i++) {
                    const double d = luma(o + i * 3) - luma(prev + i * 3);
                    if (d < back) back = d;
                }
            free(prev);
            prev = o;
        }
        free(prev);
        CHECK(back > -4e-5); /* every pixel of the picture, one 16-bit step of slack */
    }
    /* Hue: the gain is one number per pixel, so channel ratios stay. */
    okp_params p = linear_params();
    p.whites = -100;
    double *o0 = render_lin(b, &p, &v);
    p.highlights = -100, p.shadows = 100;
    double *o1 = render_lin(b, &p, &v);
    double worst = 0;
    for (size_t i = 0; i < n; i++) {
        const double *x = o0 + i * 3, *y = o1 + i * 3;
        if (x[1] < 0.004 || x[0] > 0.98 || x[1] > 0.98 || x[2] > 0.98 || y[0] > 0.98 || y[1] > 0.98 || y[2] > 0.98) continue;
        const double d0 = fabs(y[0] / y[1] - x[0] / x[1]), d2 = fabs(y[2] / y[1] - x[2] / x[1]);
        if (d0 > worst) worst = d0;
        if (d2 > worst) worst = d2;
    }
    printf("     channel ratios after highlights -100 and shadows +100: worst change %.4f\n", worst);
    CHECK(worst < 0.02); /* 16-bit quantisation of dark pixels */
    free(o0), free(o1);
    /* A neutral picture stays neutral, bit for bit. */
    g_hi = 1.7, g_lo = 0.01;
    okp_image *img2 = NULL;
    okp_base *nb = scene_base(SW, SH, scene_step, &img2);
    okp_view fv = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    uint16_t *px = render16(nb, &p, &fv);
    int neutral = 1;
    for (size_t i = 0; i < (size_t)SW * SH; i++) neutral &= px[i * 3] == px[i * 3 + 1] && px[i * 3 + 1] == px[i * 3 + 2];
    CHECK(neutral);
    okp_pixels_free((uint8_t *)px);
    okp_base_free(nb), okp_close(img2);
    okp_base_free(b), okp_close(img);
}

static unsigned max_diff16(const uint16_t *a, const uint16_t *b, size_t n, double *mean)
{
    unsigned worst = 0;
    double sum = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned d = a[i] > b[i] ? (unsigned)(a[i] - b[i]) : (unsigned)(b[i] - a[i]);
        if (d > worst) worst = d;
        sum += d;
    }
    if (mean) *mean = sum / (double)(n ? n : 1);
    return worst;
}

static void test_consistency(void)
{
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_hdr, &img);
    okp_params p = linear_params();
    p.highlights = -100, p.shadows = 100, p.whites = -50;
    okp_view full = {0, 0, 1, 1, SW, SH, 0, OKP_CS_SRGB};
    uint16_t *whole = render16(b, &p, &full);
    /* A viewport at 1:1 against the same pixels of the full render. */
    const uint32_t vx = 301, vy = 97, vw = 200, vh = 150;
    okp_view view = {(double)vx / SW, (double)vy / SH, (double)vw / SW, (double)vh / SH, vw, vh, 0, OKP_CS_SRGB};
    uint16_t *part = render16(b, &p, &view);
    unsigned worst = 0;
    for (uint32_t y = 0; y < vh; y++) {
        const unsigned d = max_diff16(part + (size_t)y * vw * 3, whole + ((size_t)(y + vy) * SW + vx) * 3, vw * 3, NULL);
        if (d > worst) worst = d;
    }
    printf("     viewport against the crop of the full render: %u of 65535\n", worst);
    CHECK(worst <= 2);
    okp_pixels_free((uint8_t *)part);
    /* Strips of 16 rows (what the export renders) against the whole. */
    worst = 0;
    for (uint32_t y0 = 0; y0 < SH; y0 += 16) {
        okp_view sv = {0, (double)y0 / SH, 1, 16.0 / SH, SW, 16, 0, OKP_CS_SRGB};
        uint16_t *strip = render16(b, &p, &sv);
        const unsigned d = max_diff16(strip, whole + (size_t)y0 * SW * 3, (size_t)SW * 16 * 3, NULL);
        if (d > worst) worst = d;
        okp_pixels_free((uint8_t *)strip);
    }
    printf("     strips against the whole: %u of 65535\n", worst);
    CHECK(worst <= 2);
    okp_pixels_free((uint8_t *)whole);
    okp_base_free(b);
    okp_close(img);

    /* Base scales: the chart (with its 0..4 highlight ramp) from the scale 1, 2, 4 and 8 bases
     * to the same 512 px frame, with the sliders and, as the yardstick, without them. */
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 4096, 2736, &img, &err), OKP_OK);
    const okp_view fv = {0, 0, 1, 1, 512, 342, 0, OKP_CS_SRGB};
    uint16_t *ref[2] = {NULL, NULL};
    double off_mean = 0;
    printf("     base scales against scale 1, 512 px frame, of 65535 (max / mean):\n");
    for (int scale = 1; scale <= 8; scale *= 2) {
        okp_base *sb = NULL;
        CHECK_EQ_INT(okp_base_build(img, scale, 0, NULL, &sb, &err), OKP_OK);
        for (int on = 0; on < 2; on++) {
            okp_params q;
            okp_params_init(&q);
            if (on) q.highlights = -100, q.shadows = 100;
            uint16_t *px = render16(sb, &q, &fv);
            if (scale == 1) {
                ref[on] = px;
                continue;
            }
            double mean;
            const unsigned d = max_diff16(px, ref[on], (size_t)512 * 342 * 3, &mean);
            printf("       scale %d, sliders %s: %u / %.2f\n", scale, on ? "on " : "off", d, mean);
            /* The chart is sampled, not reduced, per scale, so its edges differ with the sliders
             * off already: the sliders must not add to that. */
            if (!on) off_mean = mean;
            else CHECK(mean < off_mean * 1.1 + 2.0);
            okp_pixels_free((uint8_t *)px);
        }
        okp_base_free(sb);
    }
    okp_pixels_free((uint8_t *)ref[0]);
    okp_pixels_free((uint8_t *)ref[1]);
    okp_close(img);
}

static void test_simd_equals_scalar(void)
{
    okp_image *img = NULL;
    okp_base *b = scene_base(SW, SH, scene_hdr, &img);
    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    okp_params p = linear_params();
    okp_err err;
    p.highlights = -83, p.shadows = 64;
    CHECK_EQ_INT(okp__plan_build(plan, b, &p, &err), OKP_OK);
    int sets = 0;
    for (int isa = OKP__ISA_SCALAR + 1; isa <= OKP__ISA_SCALAR + 2; isa++) {
        const okp__kernels *k = okp__render_kernels_isa(isa);
        if (!k) continue;
        sets++;
        CHECK(k->tone_local != okp__k_tone_local);
        unsigned seed = 12345;
        float in[3][300], ref[3][300], got[3][300];
        int same = 1;
        for (int trial = 0; trial < 400; trial++) {
            const size_t n = (size_t)(trial % 290);
            for (size_t i = 0; i < n; i++)
                for (int c = 0; c < 3; c++) {
                    seed = seed * 1664525u + 1013904223u;
                    float x = (float)(seed >> 8) / 16777216.0f;
                    x = trial % 7 == 0 ? x * 40.0f - 2.0f : x * x * 3.0f;
                    if (trial % 11 == 0 && i % 13 == 3) x = c == 0 ? NAN : (c == 1 ? INFINITY : -1.0f);
                    in[c][i] = x;
                }
            seed = seed * 1664525u + 1013904223u;
            float pos[4] = {(float)(seed >> 16) / 200.0f - 20.0f, 0.37f, (float)(trial * 3 % 190) - 5.0f, trial % 3 ? 0.0f : -0.21f};
            memcpy(ref, in, sizeof in), memcpy(got, in, sizeof in);
            okp__k_tone_local(&plan->tone_local, pos, ref[0], ref[1], ref[2], n);
            k->tone_local(&plan->tone_local, pos, got[0], got[1], got[2], n);
            same &= memcmp(ref, got, sizeof ref) == 0;
        }
        CHECK(same);
    }
    printf("     SIMD sets compared with the scalar kernel: %d\n", sets);
    okp__aligned_free(plan);
    okp_base_free(b);
    okp_close(img);
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    RUN(test_noop);
    RUN(test_flat_is_global);
    RUN(test_halo);
    RUN(test_local_contrast);
    RUN(test_monotonic_and_hue);
    RUN(test_consistency);
    RUN(test_simd_equals_scalar);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
