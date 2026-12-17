/*
 * test_stages.c - the maths of pipeline stages 7-13, one stage at a time, through the internal
 * interface of core/src/pipeline/stages.h (tables, builders and scalar kernels).
 * The sliders are tested end to end in test_sliders.c, the public entry points in test_render.c.
 */
#include "okp_test.h"
#include "tiff_build.h"
#include "pipeline/stages.h"

#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double deg(double rad)
{
    return rad * 180.0 / M_PI;
}

/* ---- colour tables ---- */

static void test_matrices(void)
{
    const okp__cs_tables *t = okp__cs();
    /* Rec.2020 -> XYZ: white is D65 (x 0.3127, y 0.3290) at Y = 1, and the Y row is the BT.2020
     * luminance equation. */
    double white[3] = {1, 1, 1}, xyz[3];
    okp__mat3_apply(t->work_to_xyz, white, xyz);
    CHECK_NEAR(xyz[1], 1.0, 1e-12);
    CHECK_NEAR(xyz[0] / (xyz[0] + xyz[1] + xyz[2]), 0.3127, 1e-9);
    CHECK_NEAR(xyz[1] / (xyz[0] + xyz[1] + xyz[2]), 0.3290, 1e-9);
    CHECK_NEAR(t->work_to_xyz[1][0], OKP__LUMA_R, 5e-5);
    CHECK_NEAR(t->work_to_xyz[1][1], OKP__LUMA_G, 5e-5);
    CHECK_NEAR(t->work_to_xyz[1][2], OKP__LUMA_B, 5e-5);
    /* Inverses really are inverses. */
    double id[3][3];
    okp__mat3_mul(t->work_to_xyz, t->xyz_to_work, id);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) CHECK_NEAR(id[i][j], i == j ? 1.0 : 0.0, 1e-12);
    okp__mat3_mul(t->work_to_lms, t->lms_to_work, id);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) CHECK_NEAR(id[i][j], i == j ? 1.0 : 0.0, 1e-12);
    /* The working space -> LMS matrix has no negative entry (the colour kernel relies on it). */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) CHECK(t->work_to_lms[i][j] > 0.0);
    /* What keeps a grey exactly grey in the colour kernel: row sums of 1, 1, 0, 0 and a first
     * column of ones in the inverse of M2. */
    for (int i = 0; i < 3; i++) {
        CHECK_NEAR(t->work_to_lms[i][0] + t->work_to_lms[i][1] + t->work_to_lms[i][2], 1.0, 1e-15);
        CHECK_NEAR(t->lms_to_work[i][0] + t->lms_to_work[i][1] + t->lms_to_work[i][2], 1.0, 1e-13);
        CHECK_NEAR(t->lms_to_lab[i][0] + t->lms_to_lab[i][1] + t->lms_to_lab[i][2], i == 0 ? 1.0 : 0.0, 1e-15);
        CHECK_NEAR(t->lab_to_lms[i][0], 1.0, 1e-13);
    }
    double singular[3][3] = {{1, 2, 3}, {2, 4, 6}, {0, 0, 1}}, out[3][3];
    CHECK_EQ_INT(okp__mat3_inv(singular, out), 0);
    /* The derived Rec.2020 <-> sRGB path agrees with the BT.2087 constants used for output. */
    CHECK_NEAR(okp__rec2020_to_srgb[0][0], 1.660491, 1e-6);
}

static void test_srgb_transfer(void)
{
    CHECK_NEAR(okp__srgb_oetf(0.0), 0.0, 0);
    CHECK_NEAR(okp__srgb_oetf(1.0), 1.0, 1e-12);
    CHECK_NEAR(okp__srgb_oetf(0.18), 0.46135612950044164, 1e-12);
    CHECK_NEAR(okp__srgb_oetf(0.0031308), 0.0031308 * 12.92, 1e-9); /* the two branches meet */
    for (int i = 0; i <= 1000; i++) {
        double v = i / 1000.0;
        CHECK_NEAR(okp__srgb_eotf(okp__srgb_oetf(v)), v, 1e-12);
    }
    /* The table the encoder uses is accurate far below one 16-bit step (1.5e-5): it is limited
     * by float32 itself. */
    const float *lut = okp__cs()->oetf;
    double worst = 0;
    for (int i = 0; i <= 100000; i++) {
        double v = i / 100000.0;
        double u = sqrt(v) * OKP__OETF_LUT_N;
        int k = (int)u;
        double got = lut[k] + (u - k) * (lut[k + 1] - lut[k]);
        double e = fabs(got - okp__srgb_oetf(v));
        if (e > worst) worst = e;
    }
    CHECK(worst < 1e-6);
}

/* The reference values Ottosson gives with the definition of Oklab (XYZ D65 -> Lab). */
static void test_oklab(void)
{
    static const double pairs[4][6] = {{0.950, 1.000, 1.089, 1.000, 0.000, 0.000},
                                       {1.000, 0.000, 0.000, 0.450, 1.236, -0.019},
                                       {0.000, 1.000, 0.000, 0.922, -0.671, 0.263},
                                       {0.000, 0.000, 1.000, 0.153, -1.415, -0.449}};
    const okp__cs_tables *t = okp__cs();
    for (int i = 0; i < 4; i++) {
        double rgb[3], lab[3], back[3];
        okp__mat3_apply(t->xyz_to_work, pairs[i], rgb);
        okp__work_to_oklab(rgb, lab);
        /* Three published decimals; our white is BT.2020's D65, a hair from his. */
        for (int c = 0; c < 3; c++) CHECK_NEAR(lab[c], pairs[i][3 + c], 2e-3);
        okp__oklab_to_work(lab, back);
        for (int c = 0; c < 3; c++) CHECK_NEAR(back[c], rgb[c], 1e-9);
    }
    /* Neutral in, exactly neutral out: a = b = 0 for every grey. */
    for (int i = 0; i <= 10; i++) {
        double g = i / 10.0, rgb[3] = {g, g, g}, lab[3];
        okp__work_to_oklab(rgb, lab);
        CHECK_NEAR(lab[1], 0.0, 1e-14);
        CHECK_NEAR(lab[2], 0.0, 1e-14);
        CHECK_NEAR(lab[0], cbrt(g), 1e-12);
    }
}

static void test_hsl_bands(void)
{
    const okp__cs_tables *t = okp__cs();
    /* The band centres recorded in docs/PIPELINE.md section 16 (degrees of Oklch hue). */
    static const double want[OKP_HSL_BANDS] = {29.23, 52.98, 109.77, 142.50, 194.77, 264.05, 293.94, 328.36};
    printf("     HSL band hues:");
    for (int i = 0; i < OKP_HSL_BANDS; i++) printf(" %.2f", deg(t->band_hue[i]));
    printf("\n");
    for (int i = 0; i < OKP_HSL_BANDS; i++) {
        CHECK_NEAR(deg(t->band_hue[i]), want[i], 0.01);
        if (i) CHECK(t->band_hue[i] > t->band_hue[i - 1]);
        /* Weight 1 at the band's own centre, 0 for every other band there. */
        double w[OKP_HSL_BANDS];
        okp__hsl_band_weights(t->band_hue[i], w);
        for (int k = 0; k < OKP_HSL_BANDS; k++) CHECK_NEAR(w[k], k == i ? 1.0 : 0.0, 1e-12);
    }
    /* Everywhere: weights are in 0..1, at most two neighbours are active, the sum is 1, and the
     * weights change smoothly (no step larger than the slope of a smoothstep allows). */
    double prev[OKP_HSL_BANDS];
    okp__hsl_band_weights(0.0, prev);
    for (int i = 1; i <= 7200; i++) {
        double w[OKP_HSL_BANDS], sum = 0;
        int active = 0;
        okp__hsl_band_weights(i * (2.0 * M_PI / 7200.0), w);
        for (int k = 0; k < OKP_HSL_BANDS; k++) {
            CHECK(w[k] >= 0.0 && w[k] <= 1.0);
            sum += w[k];
            active += w[k] > 0.0;
            CHECK(fabs(w[k] - prev[k]) < 0.01);
            prev[k] = w[k];
        }
        CHECK_NEAR(sum, 1.0, 1e-12);
        CHECK(active <= 2);
    }
    /* Any angle is accepted. */
    double a[OKP_HSL_BANDS], b[OKP_HSL_BANDS];
    okp__hsl_band_weights(1.0, a);
    okp__hsl_band_weights(1.0 - 4.0 * M_PI, b);
    for (int k = 0; k < OKP_HSL_BANDS; k++) CHECK_NEAR(a[k], b[k], 1e-9);

    /* The trigonometry-free hue index is the inverse of okp__hue_of_index. */
    for (int i = 0; i < OKP__HUE_LUT_N; i += 7) {
        double h = okp__hue_of_index(i);
        float idx = okp__hue_index((float)(0.2 * cos(h)), (float)(0.2 * sin(h)));
        double d = fabs(idx - i);
        if (d > OKP__HUE_LUT_N / 2) d = OKP__HUE_LUT_N - d;
        CHECK(d < 1e-2);
    }
    CHECK_NEAR(okp__hue_index(0.0f, 0.0f), 0.0, 0);
    CHECK(okp__hue_of_index(0) == 0.0);
    CHECK_NEAR(okp__hue_of_index(OKP__HUE_LUT_N / 4), M_PI / 2, 1e-12);
    CHECK_NEAR(okp__hue_of_index(OKP__HUE_LUT_N / 2), M_PI, 1e-12);
}

/* ---- stage 7 ---- */

static void test_white_balance(void)
{
    /* The Planckian locus against published chromaticities (CIE 15: illuminant A is a 2856 K
     * black body; the others are the tabulated locus). The analytic colour matching functions
     * are good to about 0.002. */
    static const double locus[5][3] = {{2856, 0.4476, 0.4074},
                                       {4000, 0.3805, 0.3768},
                                       {5000, 0.3451, 0.3516},
                                       {6500, 0.3135, 0.3237},
                                       {10000, 0.2807, 0.2884}};
    for (int i = 0; i < 5; i++) {
        double xy[2];
        okp__wb_illuminant_xy(locus[i][0], 0, xy);
        CHECK_NEAR(xy[0], locus[i][1], 0.003);
        CHECK_NEAR(xy[1], locus[i][2], 0.003);
    }
    /* The whole range of the params is usable, x falls as the temperature rises, and a positive
     * tint is a greener light (larger y at about the same x). */
    double last_x = 1.0;
    for (double temp = 2000; temp <= 50000; temp *= 1.05) {
        double xy[2], green[2], magenta[2];
        okp__wb_illuminant_xy(temp, 0, xy);
        okp__wb_illuminant_xy(temp, 150, green);
        okp__wb_illuminant_xy(temp, -150, magenta);
        CHECK(xy[0] > 0.2 && xy[0] < 0.6 && xy[1] > 0.2 && xy[1] < 0.5);
        CHECK(xy[0] < last_x);
        last_x = xy[0];
        CHECK(green[1] > xy[1] && magenta[1] < xy[1]);
        CHECK(magenta[0] > 0.0 && magenta[1] > 0.0 && green[0] > 0.0);
    }

    okp_image img = {0};
    okp_base base = {0};
    base.img = &img;
    okp_params p;
    double m[3][3];
    okp_params_init(&p);
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 1); /* as shot */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) CHECK(m[i][j] == (i == j ? 1.0 : 0.0));
    /* Every temp/tint pair the params allow is a light with some blue in it, and gives positive,
     * bounded gains on a neutral that grow more magenta as the tint rises. Below 4000 K the
     * locus is near the edge of the diagram: a plain +150 offset would leave it. */
    p.wb_mode = OKP_WB_CUSTOM;
    for (double temp = 2000; temp <= 50000; temp *= 1.07) {
        double prev = 0.0;
        for (double tint = -150; tint <= 150; tint += 2.5) {
            double xy[2];
            okp__wb_illuminant_xy(temp, tint, xy);
            CHECK(xy[0] > 0.0 && xy[1] > 0.0 && 1.0 - xy[0] - xy[1] > 0.019);
            p.wb_temp = (float)temp;
            p.wb_tint = (float)tint;
            okp__wb_matrix(&base, &p, m);
            double n[3];
            for (int i = 0; i < 3; i++) n[i] = m[i][0] + m[i][1] + m[i][2];
            CHECK(n[0] > 0.05 && n[1] > 0.05 && n[2] > 0.05);
            CHECK(n[0] < 64.0 && n[1] < 64.0 && n[2] < 64.0);
            double mag = (n[0] + n[2]) / (2.0 * n[1]);
            CHECK(mag > prev);
            prev = mag;
        }
    }
    okp_params_init(&p);
    /* Custom at the as-shot values is the identity too. */
    double t0, tint0;
    okp__wb_as_shot(&img, &t0, &tint0);
    p.wb_mode = OKP_WB_CUSTOM;
    p.wb_temp = (float)t0;
    p.wb_tint = (float)tint0;
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 1);
    /* A higher temperature renders a neutral warmer: red up, blue down, luminance about kept. */
    p.wb_temp = 8000;
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 0);
    double r = m[0][0] + m[0][1] + m[0][2], g = m[1][0] + m[1][1] + m[1][2], b = m[2][0] + m[2][1] + m[2][2];
    CHECK(r > 1.02 && b < 0.9 && r > g && g > b);
    CHECK_NEAR(OKP__LUMA_R * r + OKP__LUMA_G * g + OKP__LUMA_B * b, 1.0, 0.02);
    /* A positive tint renders it more magenta: green down against red and blue. */
    p.wb_temp = (float)t0;
    p.wb_tint = 60;
    okp__wb_matrix(&base, &p, m);
    r = m[0][0] + m[0][1] + m[0][2], g = m[1][0] + m[1][1] + m[1][2], b = m[2][0] + m[2][1] + m[2][2];
    CHECK(g < r && g < b && g < 1.0);
    /* The presets are temp/tint pairs: flash equals the as-shot values of the chart. */
    p.wb_mode = OKP_WB_FLASH;
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 1);
    p.wb_mode = OKP_WB_TUNGSTEN; /* claims a much redder light: a much bluer picture */
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 0);
    CHECK(m[2][0] + m[2][1] + m[2][2] > 1.5 * (m[0][0] + m[0][1] + m[0][2]));
    /* Auto on a base without pixels is the identity; with pixels it removes a cast. */
    p.wb_mode = OKP_WB_AUTO;
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 1);
    float px[64 * 3 + 16];
    for (int i = 0; i < 64; i++) {
        px[i * 3 + 0] = 0.30f + 0.001f * (float)i;
        px[i * 3 + 1] = 0.20f + 0.001f * (float)i;
        px[i * 3 + 2] = 0.10f + 0.001f * (float)i;
    }
    base.width = 8;
    base.height = 8;
    base.stride = 24;
    base.px = px;
    CHECK_EQ_INT(okp__wb_matrix(&base, &p, m), 0);
    double mean[3] = {0.3315, 0.2315, 0.1315};
    CHECK_NEAR(m[0][0] * mean[0], m[1][1] * mean[1], 1e-6);
    CHECK_NEAR(m[1][1] * mean[1], m[2][2] * mean[2], 1e-6);
    CHECK(m[0][1] == 0.0 && m[1][0] == 0.0);
}

/* ---- stages 7 + 8 kernel ---- */

static void test_matrix_kernel(void)
{
    const float m[3][3] = {{2, 0, 0}, {0.5f, 1, 0}, {0, 0, -1}};
    float r[5] = {1, 0, 0.25f, -1, 4}, g[5] = {0, 1, 0.5f, 2, 4}, b[5] = {0, 0, 1, 3, 4};
    okp__k_matrix(m, r, g, b, 5);
    CHECK_NEAR(r[0], 2, 0);
    CHECK_NEAR(g[0], 0.5, 0);
    CHECK_NEAR(g[1], 1, 0);
    CHECK_NEAR(r[2], 0.5, 0);
    CHECK_NEAR(g[2], 0.625, 0);
    CHECK_NEAR(b[2], -1, 0);
    CHECK_NEAR(g[3], 1.5, 0);
    CHECK_NEAR(b[4], -4, 0);
}

/* ---- stage 9 ---- */

static double tone_y(double y, double hl, double sh, double wh, double bl)
{
    double off, gain = okp__tone_eval(y, hl, sh, wh, bl, &off);
    return y * gain + off;
}

static void test_tone(void)
{
    /* Neutral sliders: gain 1, offset 0, everywhere. */
    for (double y = 0; y < 20; y += 0.37) {
        double off, gain = okp__tone_eval(y, 0, 0, 0, 0, &off);
        CHECK(gain == 1.0 && off == 0.0);
    }
    /* What each slider reaches. */
    CHECK_NEAR(tone_y(2.0, -100, 0, 0, 0), 1.0, 0.01);   /* highlights -100: one stop above white is recovered */
    CHECK_NEAR(tone_y(4.0, -100, 0, -100, 0), 1.0, 0.01); /* with whites -100: two stops */
    CHECK_NEAR(tone_y(1.0, 0, 0, 100, 0), 2.0, 1e-9);     /* whites +100: white moves up a stop */
    CHECK_NEAR(tone_y(1.0, 0, 0, -100, 0), 0.5, 1e-9);
    CHECK_NEAR(tone_y(0.002, 0, 100, 0, 0), 0.008, 1e-9); /* shadows +100: two stops in the deep shadows */
    CHECK_NEAR(tone_y(0.0, 0, 0, 0, 100), 0.02, 1e-12);   /* blacks +100 lifts black */
    CHECK(tone_y(0.0, 0, 0, 0, -100) == 0.0);
    CHECK(tone_y(0.01, 0, 0, 0, -100) < 0.0025);          /* blacks -100: a toe */
    CHECK_NEAR(tone_y(1.0, 0, 0, 0, -100), 1.0, 1e-9);    /* which leaves white alone */
    /* Middle grey is the pivot of highlights, shadows and whites. */
    CHECK_NEAR(tone_y(0.18, 100, 0, 0, 0), 0.18, 1e-9);
    CHECK_NEAR(tone_y(0.18, 0, 0, -100, 0), 0.18, 1e-9);
    CHECK_NEAR(tone_y(0.18, 0, 100, 0, 0), 0.18, 0.18 * 0.04);
    /* Highlights leave the shadows alone and the other way round. */
    CHECK_NEAR(tone_y(0.05, -100, 0, 0, 0), 0.05, 0);
    CHECK_NEAR(tone_y(0.9, 0, 100, 0, 0), 0.9, 0);

    /* For every combination of extreme slider values the map is increasing in luminance: tones
     * can never invert. Checked on a grid that is dense in the shadows. */
    static const double ext[3] = {-100, 0, 100};
    for (int a = 0; a < 3; a++)
        for (int b = 0; b < 3; b++)
            for (int c = 0; c < 3; c++)
                for (int d = 0; d < 3; d++) {
                    double prev = tone_y(0.0, ext[a], ext[b], ext[c], ext[d]);
                    int ok = prev >= 0.0;
                    for (int i = 1; i <= 4000; i++) {
                        double u = i / 4000.0, y = 16.0 * u * u * u * u;
                        double v = tone_y(y, ext[a], ext[b], ext[c], ext[d]);
                        if (!(v > prev)) ok = 0;
                        prev = v;
                    }
                    CHECK(ok);
                }
    /* And every slider is increasing in its own value, at every luminance. */
    for (int which = 0; which < 4; which++) {
        int ok = 1;
        for (double y = 0.0; y <= 8.0; y = y * 1.3 + 0.0005) {
            double prev = -1;
            for (int s = -100; s <= 100; s += 5) {
                double v = tone_y(y, which == 0 ? s : 0, which == 1 ? s : 0, which == 2 ? s : 0, which == 3 ? s : 0);
                if (v < prev - 1e-15) ok = 0;
                prev = v;
            }
        }
        CHECK(ok);
    }

    /* The table and the kernel reproduce the function. */
    okp__tone *t = malloc(sizeof *t);
    okp__tone_build(t, -60, 45, 30, -20);
    double worst = 0;
    for (int i = 0; i < 4000; i++) {
        double y = 20.0 * i / 4000.0; /* beyond OKP__TONE_Y_MAX the last gain continues */
        float r = (float)y, g = (float)y, b = (float)y;
        okp__k_tone(t, &r, &g, &b, 1);
        double want = tone_y(y > 16 ? 16 : y, -60, 45, 30, -20) * (y > 16 ? y / 16 : 1);
        double e = fabs(r - want) / (want > 0.01 ? want : 0.01);
        if (e > worst) worst = e;
        CHECK(r == g && g == b);
    }
    CHECK(worst < 2e-4);
    /* Colour: the three channels get the same gain, so their ratios are kept. */
    float r = 0.4f, g = 0.2f, b = 0.1f;
    okp__k_tone(t, &r, &g, &b, 1);
    CHECK_NEAR(r / g, 2.0, 1e-5);
    CHECK_NEAR(g / b, 2.0, 1e-5);
    /* Hostile input does not trap and black stays finite. */
    float xr[4] = {NAN, INFINITY, -5.0f, 0.0f}, xg[4] = {0, 1, -5.0f, 0.0f}, xb[4] = {0, 1, -5.0f, 0.0f};
    okp__k_tone(t, xr, xg, xb, 4);
    CHECK(xr[3] == 0.0f);
    free(t);
}

/* ---- stage 10 ---- */

static void test_look_curves(void)
{
    static const uint32_t looks[3] = {OKP_LOOK_STANDARD, OKP_LOOK_NEUTRAL, OKP_LOOK_LINEAR};
    double slope[3];
    for (int i = 0; i < 3; i++) {
        /* Black, middle grey and white are fixed points of every look. */
        CHECK(okp__look_curve(looks[i], 0.0) == 0.0);
        CHECK(okp__look_curve(looks[i], -1.0) == 0.0);
        CHECK_NEAR(okp__look_curve(looks[i], 0.18), 0.18, 1e-12);
        CHECK_NEAR(okp__look_curve(looks[i], 1.0), 1.0, 1e-12);
        double prev = 0;
        int ok = 1;
        for (int k = 1; k <= 2000; k++) {
            double v = okp__look_curve(looks[i], k / 1000.0);
            if (!(v > prev)) ok = 0;
            prev = v;
        }
        CHECK(ok);
        slope[i] = log(okp__look_curve(looks[i], 0.181) / okp__look_curve(looks[i], 0.179)) / log(0.181 / 0.179);
    }
    /* Contrast at middle grey: standard > neutral > linear = 1. */
    CHECK_NEAR(slope[0], 1.26, 0.01);
    CHECK_NEAR(slope[1], 1.09, 0.01);
    CHECK_NEAR(slope[2], 1.0, 1e-9);
    CHECK(okp__look_curve(OKP_LOOK_LINEAR, 0.37) == 0.37);
    /* An S: shadows darker, upper midtones brighter than linear. */
    CHECK(okp__look_curve(OKP_LOOK_STANDARD, 0.05) < 0.05);
    CHECK(okp__look_curve(OKP_LOOK_STANDARD, 0.5) > 0.5);
    CHECK(okp__look_curve(OKP_LOOK_NEUTRAL, 0.05) > okp__look_curve(OKP_LOOK_STANDARD, 0.05));
}

static void test_contrast_curve(void)
{
    const double grey = okp__srgb_oetf(0.18);
    for (int c = -100; c <= 100; c += 10) {
        CHECK_NEAR(okp__contrast_curve(c, 0.0), 0.0, 1e-12);
        CHECK_NEAR(okp__contrast_curve(c, 1.0), 1.0, 1e-12);
        CHECK_NEAR(okp__contrast_curve(c, grey), grey, 1e-12);
        double prev = -1;
        int ok = 1;
        for (int k = 0; k <= 1000; k++) {
            double v = okp__contrast_curve(c, k / 1000.0);
            if (!(v >= prev) || v < 0 || v > 1) ok = 0;
            prev = v;
        }
        CHECK(ok);
    }
    CHECK(okp__contrast_curve(0, 0.3) == 0.3);
    /* More contrast pushes values away from grey, less pulls them towards it. */
    CHECK(okp__contrast_curve(50, 0.8) > 0.8 && okp__contrast_curve(50, 0.2) < 0.2);
    CHECK(okp__contrast_curve(-50, 0.8) < 0.8 && okp__contrast_curve(-50, 0.2) > 0.2);
    /* Slope at grey: 2^(0.8 * c / 100). */
    double s = (okp__contrast_curve(100, grey + 1e-4) - okp__contrast_curve(100, grey - 1e-4)) / 2e-4;
    CHECK_NEAR(s, pow(2.0, 0.8), 1e-3);
}

static void test_spline(void)
{
    okp__spline s;
    okp_curve c = {0};
    okp__spline_init(&s, &c);
    CHECK_EQ_INT(s.n, 0);
    CHECK(okp__spline_eval(&s, 0.3) == 0.3);

    /* Two points: a straight line, flat outside. */
    c.n = 2;
    c.pt[0][0] = 0.2f, c.pt[0][1] = 0.1f, c.pt[1][0] = 0.8f, c.pt[1][1] = 0.9f;
    okp__spline_init(&s, &c);
    CHECK_NEAR(okp__spline_eval(&s, 0.0), 0.1, 1e-7);
    CHECK_NEAR(okp__spline_eval(&s, 0.2), 0.1, 1e-7);
    CHECK_NEAR(okp__spline_eval(&s, 0.5), 0.5, 1e-7);
    CHECK_NEAR(okp__spline_eval(&s, 0.8), 0.9, 1e-7);
    CHECK_NEAR(okp__spline_eval(&s, 1.0), 0.9, 1e-7);

    /* Monotone data with a very uneven step: passes through the points, never overshoots, and
     * is monotone in between (a plain cubic spline rings here). */
    static const float pts[6][2] = {{0, 0}, {0.1f, 0.02f}, {0.12f, 0.5f}, {0.5f, 0.52f}, {0.9f, 0.98f}, {1, 1}};
    c.n = 6;
    for (int i = 0; i < 6; i++) c.pt[i][0] = pts[i][0], c.pt[i][1] = pts[i][1];
    okp__spline_init(&s, &c);
    for (int i = 0; i < 6; i++) CHECK_NEAR(okp__spline_eval(&s, pts[i][0]), pts[i][1], 1e-7);
    double prev = -1;
    int ok = 1;
    for (int k = 0; k <= 10000; k++) {
        double v = okp__spline_eval(&s, k / 10000.0);
        if (v < prev || v < 0 || v > 1) ok = 0;
        prev = v;
    }
    CHECK(ok);

    /* Data that turns: each segment stays between its two end points. */
    static const float wave[5][2] = {{0, 0.2f}, {0.25f, 0.9f}, {0.5f, 0.1f}, {0.75f, 0.8f}, {1, 0.3f}};
    c.n = 5;
    for (int i = 0; i < 5; i++) c.pt[i][0] = wave[i][0], c.pt[i][1] = wave[i][1];
    okp__spline_init(&s, &c);
    ok = 1;
    for (int k = 0; k <= 10000; k++) {
        double x = k / 10000.0, v = okp__spline_eval(&s, x);
        int seg = (int)(x * 4);
        if (seg > 3) seg = 3;
        double lo = wave[seg][1] < wave[seg + 1][1] ? wave[seg][1] : wave[seg + 1][1];
        double hi = wave[seg][1] < wave[seg + 1][1] ? wave[seg + 1][1] : wave[seg][1];
        if (v < lo - 1e-9 || v > hi + 1e-9) ok = 0;
    }
    CHECK(ok);
    /* Sixteen points, the maximum. */
    c.n = OKP_CURVE_MAX_POINTS;
    for (int i = 0; i < OKP_CURVE_MAX_POINTS; i++) c.pt[i][0] = (float)i / 15.0f, c.pt[i][1] = (float)(i * i) / 225.0f;
    okp__spline_init(&s, &c);
    CHECK_NEAR(okp__spline_eval(&s, 0.5), 0.25, 2e-3);
}

static void test_curve_kernels(void)
{
    okp_params p;
    okp__curve *c = malloc(sizeof *c);
    okp__channel_curves *cc = malloc(sizeof *cc);
    okp_params_init(&p);
    p.look = OKP_LOOK_LINEAR;
    CHECK_EQ_INT(okp__curve_build(c, &p), 1); /* nothing to do but clamp */
    CHECK_EQ_INT(okp__channel_curves_build(cc, &p), 1);

    /* clamp01: bit-exact inside the range. */
    float r[6] = {0.25f, 1.0f, 0.0f, 0.123456f, 0.5f, 0.999f}, g[6] = {0.5f, 1.0f, 0.0f, 0.654321f, 0.5f, 0.001f},
          b[6] = {0.75f, 1.0f, 0.0f, 0.111111f, 0.5f, 0.5f};
    float r0[6], g0[6], b0[6];
    memcpy(r0, r, sizeof r), memcpy(g0, g, sizeof g), memcpy(b0, b, sizeof b);
    okp__k_clamp01(r, g, b, 6);
    CHECK(memcmp(r, r0, sizeof r) == 0 && memcmp(g, g0, sizeof g) == 0 && memcmp(b, b0, sizeof b) == 0);
    /* Outside it: every value ends in 0..1, grey stays grey, and the middle channel keeps its
     * relative position between the smallest and the largest (constant hue). */
    float xr[6] = {2.0f, 3.0f, -0.5f, 0.2f, NAN, INFINITY}, xg[6] = {1.0f, 3.0f, -0.5f, -0.2f, 0.5f, 0.5f},
          xb[6] = {0.5f, 3.0f, -0.5f, 0.8f, 0.5f, 0.5f};
    okp__k_clamp01(xr, xg, xb, 6);
    CHECK_NEAR(xr[0], 1.0, 0);
    CHECK_NEAR(xb[0], 0.5, 0);
    CHECK_NEAR((xg[0] - xb[0]) / (xr[0] - xb[0]), (1.0 - 0.5) / (2.0 - 0.5), 1e-6);
    CHECK(xr[1] == 1.0f && xg[1] == 1.0f && xb[1] == 1.0f);
    CHECK(xr[2] == 0.0f && xg[2] == 0.0f && xb[2] == 0.0f);
    CHECK_NEAR(xg[3], 0.0, 0);
    CHECK_NEAR(xb[3], 0.8, 1e-6);
    CHECK_NEAR(xr[3] / xb[3], (0.2 + 0.2) / (0.8 + 0.2), 1e-6);
    for (int i = 0; i < 6; i++) CHECK(xr[i] >= 0 && xr[i] <= 1 && xg[i] >= 0 && xg[i] <= 1 && xb[i] >= 0 && xb[i] <= 1);

    /* The master curve table reproduces look -> encode -> contrast -> curve -> decode. */
    p.look = OKP_LOOK_STANDARD;
    p.contrast = 35;
    p.curve_rgb.n = 3;
    p.curve_rgb.pt[0][0] = 0, p.curve_rgb.pt[0][1] = 0.05f;
    p.curve_rgb.pt[1][0] = 0.5f, p.curve_rgb.pt[1][1] = 0.6f;
    p.curve_rgb.pt[2][0] = 1, p.curve_rgb.pt[2][1] = 0.95f;
    CHECK_EQ_INT(okp__curve_build(c, &p), 0);
    okp__spline s;
    okp__spline_init(&s, &p.curve_rgb);
    double worst = 0;
    for (int i = 0; i <= 2000; i++) {
        double x = i / 2000.0;
        float v = (float)x, v2 = v, v3 = v;
        okp__k_curve(c, &v, &v2, &v3, 1);
        double e = okp__contrast_curve(35, okp__srgb_oetf(okp__look_curve(OKP_LOOK_STANDARD, x)));
        double want = okp__srgb_eotf(okp__spline_eval(&s, e));
        if (fabs(v - want) > worst) worst = fabs(v - want);
        CHECK(v == v2 && v2 == v3); /* a grey stays grey */
    }
    CHECK(worst < 2e-5);
    /* Colour: min and max take the curve, the middle channel keeps its place, so hue is kept. */
    float cr = 0.8f, cg = 0.35f, cb = 0.1f;
    okp__k_curve(c, &cr, &cg, &cb, 1);
    float lo = 0.1f, hi = 0.8f, z = 0;
    okp__k_curve(c, &lo, &lo, &lo, 1);
    okp__k_curve(c, &hi, &hi, &hi, 1);
    (void)z;
    CHECK_NEAR(cr, hi, 1e-6);
    CHECK_NEAR(cb, lo, 1e-6);
    CHECK_NEAR((cg - cb) / (cr - cb), (0.35 - 0.1) / (0.8 - 0.1), 1e-5);
    /* Above 1 the curve is flat: clipped highlights are white. */
    float big = 7.0f, big2 = 7.0f, big3 = 7.0f, one = 1.0f, one2 = 1.0f, one3 = 1.0f;
    okp__k_curve(c, &big, &big2, &big3, 1);
    okp__k_curve(c, &one, &one2, &one3, 1);
    CHECK(big == one);
    float nr = NAN, ng = -3.0f, nb = INFINITY;
    okp__k_curve(c, &nr, &ng, &nb, 1);
    CHECK(nr >= 0 && nr <= 1 && ng >= 0 && ng <= 1 && nb >= 0 && nb <= 1);

    /* Channel curves act on one channel each; a channel without a curve is untouched. */
    okp_params_init(&p);
    p.curve_r.n = 2;
    p.curve_r.pt[0][0] = 0, p.curve_r.pt[0][1] = 0;
    p.curve_r.pt[1][0] = 1, p.curve_r.pt[1][1] = 0.5f;
    CHECK_EQ_INT(okp__channel_curves_build(cc, &p), 0);
    float qr = 0.6f, qg = 0.6f, qb = 0.6f;
    okp__k_channel_curves(cc, &qr, &qg, &qb, 1);
    CHECK_NEAR(qr, okp__srgb_eotf(0.5 * okp__srgb_oetf(0.6)), 1e-5);
    CHECK_NEAR(qg, 0.6, 1e-6);
    CHECK_NEAR(qb, 0.6, 1e-6);
    free(c);
    free(cc);
}

/* ---- stage 11 ---- */

static void to_lab(float r, float g, float b, double lab[3])
{
    double rgb[3] = {r, g, b};
    okp__work_to_oklab(rgb, lab);
}

/* A colour with the Oklch hue of HSL band `band`, lightness 0.7 and chroma `chroma`. */
static void band_colour(int band, double chroma, float rgb[3])
{
    double h = okp__cs()->band_hue[band];
    double lab[3] = {0.7, chroma * cos(h), chroma * sin(h)}, out[3];
    okp__oklab_to_work(lab, out);
    for (int c = 0; c < 3; c++) rgb[c] = (float)out[c];
}

static void test_colour(void)
{
    okp_params p;
    okp__colour *c = malloc(sizeof *c);
    okp_params_init(&p);
    CHECK_EQ_INT(okp__colour_build(c, &p), 1);

    /* Saturation: chroma scales by 1 + s / 100 with L and hue fixed; -100 is monochrome. */
    float in[3];
    band_colour(1, 0.08, in);
    static const int sats[5] = {-100, -50, 25, 50, 100};
    for (int i = 0; i < 5; i++) {
        okp_params_init(&p);
        p.saturation = (float)sats[i];
        CHECK_EQ_INT(okp__colour_build(c, &p), 0);
        float r = in[0], g = in[1], b = in[2];
        double lab[3];
        okp__k_colour(c, &r, &g, &b, 1);
        to_lab(r, g, b, lab);
        CHECK_NEAR(lab[0], 0.7, 1e-5);
        CHECK_NEAR(hypot(lab[1], lab[2]), 0.08 * (1 + sats[i] / 100.0), 2e-5);
        if (sats[i] == -100) CHECK(r == g && g == b);
        else CHECK_NEAR(deg(atan2(lab[2], lab[1])), deg(okp__cs()->band_hue[1]), 0.02);
    }
    /* A grey is untouched by every colour slider at once. */
    okp_params_init(&p);
    p.saturation = 100, p.vibrance = 100;
    for (int i = 0; i < OKP_HSL_BANDS; i++) p.hsl_h[i] = 100, p.hsl_s[i] = 100, p.hsl_l[i] = 100;
    okp__colour_build(c, &p);
    for (int i = 0; i <= 20; i++) {
        float v = (float)i / 20.0f, r = v, g = v, b = v;
        okp__k_colour(c, &r, &g, &b, 1);
        CHECK_NEAR(r, v, 1e-6);
        CHECK(r == g && g == b); /* exactly neutral, not just close */
    }

    /* Vibrance: muted colours move more than saturated ones, and the order of chromas is kept. */
    static const int vibs[2] = {100, -100};
    for (int k = 0; k < 2; k++) {
        okp_params_init(&p);
        p.vibrance = (float)vibs[k];
        okp__colour_build(c, &p);
        double prev = -1, first_ratio = 0, last_ratio = 0, reached = 0;
        int ok = 1;
        for (int i = 1; i <= 24; i++) {
            double chroma = i * 0.01, lab[3];
            band_colour(5, chroma, in);
            float r = in[0], g = in[1], b = in[2];
            if (r < 0 || g < 0 || b < 0 || r > 1 || g > 1 || b > 1) break; /* left the kernel's 0..1 domain */
            okp__k_colour(c, &r, &g, &b, 1);
            to_lab(r, g, b, lab);
            double out = hypot(lab[1], lab[2]);
            if (!(out >= prev)) ok = 0;
            prev = out;
            if (i == 1) first_ratio = out / chroma;
            last_ratio = out / chroma;
            reached = chroma;
            CHECK_NEAR(out, chroma * (1 + vibs[k] / 100.0 * 0.01 / (0.01 + chroma * chroma)), 3e-5);
        }
        CHECK(ok);
        CHECK(reached > 0.15); /* the sweep got well into saturated colours */
        if (vibs[k] > 0) CHECK(first_ratio > 1.9 && last_ratio < first_ratio && last_ratio > 1.0);
        else CHECK(first_ratio < 0.1 && last_ratio > first_ratio && last_ratio < 1.0);
    }

    /* HSL, one band at a time, on a colour at that band's centre. */
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        double base_h = deg(okp__cs()->band_hue[band]), lab[3];
        band_colour(band, 0.07, in);
        static const int steps[4] = {-100, -50, 50, 100};
        for (int i = 0; i < 4; i++) {
            float r, g, b;
            /* Hue: +-100 is +-30 degrees, chroma and lightness unchanged. */
            okp_params_init(&p);
            p.hsl_h[band] = (float)steps[i];
            okp__colour_build(c, &p);
            r = in[0], g = in[1], b = in[2];
            okp__k_colour(c, &r, &g, &b, 1);
            to_lab(r, g, b, lab);
            double dh = deg(atan2(lab[2], lab[1])) - base_h;
            dh -= 360.0 * floor((dh + 180.0) / 360.0);
            CHECK_NEAR(dh, 30.0 * steps[i] / 100.0, 0.05);
            CHECK_NEAR(hypot(lab[1], lab[2]), 0.07, 3e-5);
            CHECK_NEAR(lab[0], 0.7, 1e-5);
            /* Saturation: chroma * (1 + s / 100). */
            okp_params_init(&p);
            p.hsl_s[band] = (float)steps[i];
            okp__colour_build(c, &p);
            r = in[0], g = in[1], b = in[2];
            okp__k_colour(c, &r, &g, &b, 1);
            to_lab(r, g, b, lab);
            CHECK_NEAR(hypot(lab[1], lab[2]), 0.07 * (1 + steps[i] / 100.0), 3e-5);
            CHECK_NEAR(lab[0], 0.7, 1e-5);
            /* Lightness: L * (1 + 0.4 * l / 100 * C^2 / (C^2 + 0.04^2)). */
            okp_params_init(&p);
            p.hsl_l[band] = (float)steps[i];
            okp__colour_build(c, &p);
            r = in[0], g = in[1], b = in[2];
            okp__k_colour(c, &r, &g, &b, 1);
            to_lab(r, g, b, lab);
            CHECK_NEAR(lab[0], 0.7 * (1 + 0.4 * steps[i] / 100.0 * 0.0049 / (0.0049 + 0.0016)), 3e-5);
            CHECK_NEAR(hypot(lab[1], lab[2]), 0.07, 3e-5);
        }
        /* The band does nothing at the centre of any other band. */
        okp_params_init(&p);
        p.hsl_h[band] = 100, p.hsl_s[band] = -100, p.hsl_l[band] = 100;
        okp__colour_build(c, &p);
        for (int other = 0; other < OKP_HSL_BANDS; other++) {
            if (other == band) continue;
            float o[3];
            band_colour(other, 0.07, o);
            float r = o[0], g = o[1], b = o[2];
            okp__k_colour(c, &r, &g, &b, 1);
            /* Exactly zero weight in the maths; the hue table interpolates across the centre. */
            CHECK_NEAR(r, o[0], 1e-4);
            CHECK_NEAR(g, o[1], 1e-4);
            CHECK_NEAR(b, o[2], 1e-4);
        }
    }
    /* With saturation at -100 the band lightness sliders still act: a black-and-white mixer. */
    okp_params_init(&p);
    p.saturation = -100;
    p.hsl_l[3] = 100;
    okp__colour_build(c, &p);
    band_colour(3, 0.1, in);
    float r = in[0], g = in[1], b = in[2];
    okp__k_colour(c, &r, &g, &b, 1);
    double lab[3];
    to_lab(r, g, b, lab);
    CHECK(r == g && g == b);
    CHECK(lab[0] > 0.9);
    free(c);
}

static void test_q2_look(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    okp__colour *c = calloc(1, sizeof *c);
    okp_params p;
    okp_params_init(&p);
    okp_err err;

    /* Activation gating: OKP__COLOUR_Q2_LOOK activates ONLY for profile "leica-q2-color" on a
       Leica Q2 RAW base, never on auto/leica_q2, camera-JPEG bases, Sony, or generic images. */
    okp_image img_gen = {0};
    okp_base base = {0};
    base.img = &img_gen;
    snprintf(p.profile, sizeof p.profile, "%s", "leica-q2-color");
    /* Generic (no camera container): inactive. */
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 1);
    CHECK_EQ_INT(c->flags, 0);

    /* Non-Q2 camera (Sony ARW) with leica-q2-color: inactive. */
    tb_fixture *fx = calloc(1, sizeof *fx);
    size_t arw_len = 0;
    uint8_t *arw_buf = tb_make_arw(fx, 0, &arw_len);
    (void)tb_make_tiff;
    okp_image *arw_img = NULL;
    CHECK_EQ_INT(okp_open_mem(ctx, arw_buf, arw_len, &arw_img, &err), OKP_OK);
    base.img = arw_img;
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 1);
    CHECK_EQ_INT(c->flags, 0);
    okp_close(arw_img);
    free(arw_buf);

    /* Leica Q2 RAW DNG: active ONLY for "leica-q2-color" on a RAW base. */
    memset(fx, 0, sizeof *fx);
    size_t dng_len = 0;
    uint8_t *dng_buf = tb_make_dng(fx, 0, &dng_len);
    free(fx);
    okp_image *q2_img = NULL;
    CHECK_EQ_INT(okp_open_mem(ctx, dng_buf, dng_len, &q2_img, &err), OKP_OK);
    base.img = q2_img;
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 0);
    CHECK_EQ_INT(c->flags, OKP__COLOUR_Q2_LOOK);
    /* Camera-JPEG base of a Q2 DNG (leica-original path): inactive. */
    base.lens = OKP_BASE_CAMERA_JPEG;
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 1);
    CHECK_EQ_INT(c->flags, 0);
    base.lens = 0;
    /* Other profiles on a Q2 RAW base: inactive. */
    snprintf(p.profile, sizeof p.profile, "%s", "auto");
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 1);
    snprintf(p.profile, sizeof p.profile, "%s", "leica_q2");
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 1);
    /* Switch back to Leica Q2 Color for maths checks. */
    snprintf(p.profile, sizeof p.profile, "%s", "leica-q2-color");
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 0);
    CHECK_EQ_INT(c->flags, OKP__COLOUR_Q2_LOOK);

    /* Exact bit-for-bit neutrality across the tone range. */
    for (int i = 0; i <= 40; i++) {
        float v = (float)i / 40.0f, r = v, g = v, b = v;
        okp__k_colour(c, &r, &g, &b, 1);
        CHECK(r == g && g == b);
        CHECK_NEAR(r, v, 1e-6);
    }

    /* Hue monotonicity around the full 360-degree wheel at low, mid, and high chroma. */
    static const double chromas[3] = {0.06, 0.14, 0.22};
    for (int ci = 0; ci < 3; ci++) {
        double prev_h = 0.0, min_slope = 1e9;
        int have_prev = 0;
        for (int deg_i = 0; deg_i <= 360; deg_i++) {
            double h = deg_i * (M_PI / 180.0);
            double lab[3] = {0.55, chromas[ci] * cos(h), chromas[ci] * sin(h)}, w[3];
            okp__oklab_to_work(lab, w);
            float r = (float)w[0], g = (float)w[1], b = (float)w[2];
            if (r < 0 || g < 0 || b < 0 || r > 1 || g > 1 || b > 1) {
                have_prev = 0;
                continue;
            }
            okp__k_colour(c, &r, &g, &b, 1);
            double olab[3];
            to_lab(r, g, b, olab);
            double oh = deg(atan2(olab[2], olab[1]));
            if (oh < 0.0) oh += 360.0;
            if (have_prev) {
                double step = oh - prev_h;
                if (step < -180.0) step += 360.0;
                if (step > 180.0) step -= 360.0;
                if (step < min_slope) min_slope = step;
            }
            prev_h = oh;
            have_prev = 1;
        }
        CHECK(min_slope > 0.35);
    }

    /* Chroma-weighted red hue correction: muted reds and magenta stay close to input hue,
       while vivid magenta-skewed reds (h ~ 10 deg, C ~ 0.22) rotate positively toward true red. */
    {
        double h_red = 10.0 * (M_PI / 180.0);
        double lab_lo[3] = {0.55, 0.05 * cos(h_red), 0.05 * sin(h_red)}, w_lo[3];
        double lab_hi[3] = {0.55, 0.22 * cos(h_red), 0.22 * sin(h_red)}, w_hi[3];
        okp__oklab_to_work(lab_lo, w_lo);
        okp__oklab_to_work(lab_hi, w_hi);
        float rl = (float)w_lo[0], gl = (float)w_lo[1], bl = (float)w_lo[2];
        float rh = (float)w_hi[0], gh = (float)w_hi[1], bh = (float)w_hi[2];
        okp__k_colour(c, &rl, &gl, &bl, 1);
        okp__k_colour(c, &rh, &gh, &bh, 1);
        double ol[3], oh[3];
        to_lab(rl, gl, bl, ol);
        to_lab(rh, gh, bh, oh);
        double dh_lo = deg(atan2(ol[2], ol[1])) - 10.0;
        double dh_hi = deg(atan2(oh[2], oh[1])) - 10.0;
        CHECK(fabs(dh_lo) < 3.0);
        CHECK(dh_hi > 10.0 && dh_hi < 22.0);
        /* Magenta (band 7, ~328 deg) is NOT rotated into red. */
        float mag[3];
        band_colour(7, 0.12, mag);
        float rm = mag[0], gm = mag[1], bm = mag[2];
        okp__k_colour(c, &rm, &gm, &bm, 1);
        double om[3];
        to_lab(rm, gm, bm, om);
        double dhm = deg(atan2(om[2], om[1])) - deg(okp__cs()->band_hue[7]);
        dhm -= 360.0 * floor((dhm + 180.0) / 360.0);
        CHECK(fabs(dhm) < 5.0);
    }

    /* User saturation = -100 on top of OKP__COLOUR_Q2_LOOK still produces bit-exact neutral. */
    p.saturation = -100.0f;
    CHECK_EQ_INT(okp__colour_build_for_base(c, &base, &p), 0);
    CHECK((c->flags & (OKP__COLOUR_Q2_LOOK | OKP__COLOUR_SATURATION)) ==
          (OKP__COLOUR_Q2_LOOK | OKP__COLOUR_SATURATION));
    float red[3];
    band_colour(0, 0.15, red);
    okp__k_colour(c, &red[0], &red[1], &red[2], 1);
    CHECK(red[0] == red[1] && red[1] == red[2]);

    /* Hostile inputs stay finite and do not trap. */
    float xr[4] = {NAN, INFINITY, -0.5f, 2.0f}, xg[4] = {0.2f, 0.5f, -0.5f, 1.5f}, xb[4] = {0.3f, -INFINITY, 0.1f, 0.2f};
    okp__k_colour(c, xr, xg, xb, 4);
    CHECK(xr[2] == xr[2] && xr[3] == xr[3]);

    okp_close(q2_img);
    free(dng_buf);
    free(c);
    okp_ctx_free(ctx);
}

/* ---- stage 13 ---- */

static void test_to_display(void)
{
    /* In-gamut colours are converted by the matrix and nothing else. */
    static const float srgb[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.2f, 0.5f, 0.8f}, {1, 1, 1}, {0, 0, 0}};
    for (int i = 0; i < 6; i++) {
        float w[3];
        for (int c = 0; c < 3; c++)
            w[c] = okp__srgb_to_rec2020[c][0] * srgb[i][0] + okp__srgb_to_rec2020[c][1] * srgb[i][1] +
                   okp__srgb_to_rec2020[c][2] * srgb[i][2];
        okp__k_to_display(&w[0], &w[1], &w[2], 1);
        for (int c = 0; c < 3; c++) CHECK_NEAR(w[c], srgb[i][c], 3e-6);
    }
    /* The Rec.2020 primaries are far outside sRGB: they map to a fully saturated sRGB colour at
     * full value with the hue kept. Rec.2020 red is a slightly bluer red than sRGB's, Rec.2020
     * green (about 532 nm) sits towards cyan from sRGB's green. */
    float r = 1, g = 0, b = 0;
    okp__k_to_display(&r, &g, &b, 1);
    CHECK(r == 1.0f && g == 0.0f && b > 0.0f && b < 0.1f);
    r = 0, g = 1, b = 0;
    okp__k_to_display(&r, &g, &b, 1);
    CHECK(g == 1.0f && r == 0.0f && b > 0.2f && b < 0.35f);
    /* Whatever comes in, the result is inside 0..1 and the order of the channels is kept. */
    unsigned seed = 12345;
    int ok = 1;
    for (int i = 0; i < 20000; i++) {
        float v[3], s[3];
        for (int c = 0; c < 3; c++) {
            seed = seed * 1664525u + 1013904223u;
            v[c] = (float)(seed >> 8) / 16777216.0f * 3.0f - 1.0f; /* -1..2 */
        }
        for (int c = 0; c < 3; c++)
            s[c] = okp__rec2020_to_srgb[c][0] * v[0] + okp__rec2020_to_srgb[c][1] * v[1] + okp__rec2020_to_srgb[c][2] * v[2];
        okp__k_to_display(&v[0], &v[1], &v[2], 1);
        for (int c = 0; c < 3; c++)
            if (!(v[c] >= 0.0f && v[c] <= 1.0f)) ok = 0;
        for (int c = 0; c < 3; c++) {
            int d = (c + 1) % 3;
            if (s[c] > s[d] + 1e-4f && v[c] < v[d] - 1e-5f) ok = 0;
        }
    }
    CHECK(ok);
    /* A small excursion is a small change (no amplification). */
    float a[3] = {0.0f, 0.0f, 0.9f}, e[3] = {0.0f, 0.0f, 0.9f};
    for (int c = 0; c < 3; c++)
        a[c] = okp__srgb_to_rec2020[c][0] * -0.01f + okp__srgb_to_rec2020[c][1] * -0.01f + okp__srgb_to_rec2020[c][2] * 1.02f;
    okp__k_to_display(&a[0], &a[1], &a[2], 1);
    CHECK(a[0] == 0.0f && a[1] < 1e-5f && a[2] == 1.0f);
    (void)e;
    float n[3] = {NAN, INFINITY, -INFINITY};
    okp__k_to_display(&n[0], &n[1], &n[2], 1);
    for (int c = 0; c < 3; c++) CHECK(n[c] >= 0.0f && n[c] <= 1.0f);
}

static void test_encode(void)
{
    /* Dither: inside [1/64, 63/64), mean 1/2, no row or column pattern. */
    double sum = 0, lo = 1, hi = 0;
    for (uint32_t y = 0; y < 256; y++) {
        for (uint32_t x = 0; x < 256; x++) {
            double d = okp__dither(x, y);
            sum += d;
            if (d < lo) lo = d;
            if (d > hi) hi = d;
        }
    }
    CHECK(lo >= 1.0 / 64 && hi < 63.0 / 64);
    CHECK_NEAR(sum / 65536, 0.5, 2e-3);
    CHECK(okp__dither(17, 5) != okp__dither(18, 5) && okp__dither(17, 5) != okp__dither(17, 6));
    CHECK(okp__dither(0xffffffffu, 0xffffffffu) < 1.0f);

    /* A value that sits on a code is never disturbed; values in between are spread so that the
     * mean is the value (no banding), and never by more than one code. */
    enum { N = 4096 };
    static float r[N], g[N], b[N];
    static uint8_t out[N * 4];
    for (int code = 0; code <= 255; code += 5) {
        float lin = (float)okp__srgb_eotf(code / 255.0);
        for (int i = 0; i < N; i++) r[i] = g[i] = b[i] = lin;
        okp__k_encode8(r, g, b, N, 0, 7, 3, out);
        int same = 1;
        for (int i = 0; i < N * 3; i++) same &= out[i] == code;
        CHECK(same);
    }
    for (int k = 0; k < 4; k++) {
        double target = 100.0 + 0.25 * k + 0.125;
        float lin = (float)okp__srgb_eotf(target / 255.0);
        for (int i = 0; i < N; i++) r[i] = g[i] = b[i] = lin;
        okp__k_encode8(r, g, b, N, 3, 11, 4, out);
        double mean = 0;
        int ok = 1;
        for (int i = 0; i < N; i++) {
            mean += out[i * 4];
            if (out[i * 4] != 100 && out[i * 4] != 101) ok = 0;
            if (out[i * 4] != out[i * 4 + 1] || out[i * 4] != out[i * 4 + 2] || out[i * 4 + 3] != 255) ok = 0;
        }
        CHECK(ok);
        CHECK_NEAR(mean / N, target, 0.03);
    }
    /* Out-of-range and non-finite input is clamped, in both depths. */
    float xr[4] = {-1.0f, 2.0f, NAN, INFINITY};
    uint8_t o8[12];
    uint16_t o16[16];
    okp__k_encode8(xr, xr, xr, 4, 0, 0, 3, o8);
    CHECK(o8[0] == 0 && o8[3] == 255 && o8[6] == 0 && o8[9] == 255);
    okp__k_encode16(xr, xr, xr, 4, 4, (uint8_t *)o16);
    CHECK(o16[0] == 0 && o16[4] == 65535 && o16[8] == 0 && o16[12] == 65535 && o16[3] == 65535);
    /* 16 bit: round(encoded * 65535), no dither. */
    for (int code = 0; code <= 65535; code += 257) {
        float lin = (float)okp__srgb_eotf(code / 65535.0);
        uint16_t px[3];
        okp__k_encode16(&lin, &lin, &lin, 1, 3, (uint8_t *)px);
        CHECK(abs((int)px[0] - code) <= 1 && px[0] == px[1] && px[1] == px[2]);
    }
}

/* ---- stage 12 ---- */

/* A hand-made base: pixel (x, y) has r = x, g = y, b = 100 * y + x. */
static okp_base *ramp_base(okp_image *img, uint32_t w, uint32_t h, uint32_t orientation)
{
    okp_base *base = calloc(1, sizeof *base);
    memset(img, 0, sizeof *img);
    img->width = w;
    img->height = h;
    img->orientation = orientation;
    base->img = img;
    base->scale = 1;
    base->width = w;
    base->height = h;
    base->stride = ((size_t)w * 3 + 15u) & ~(size_t)15u;
    base->px = okp__aligned_alloc(base->stride * h * sizeof(float));
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            float *p = base->px + y * base->stride + x * 3;
            p[0] = (float)x;
            p[1] = (float)y;
            p[2] = (float)(100 * y + x);
        }
    return base;
}

static void free_base(okp_base *base)
{
    okp__tone_grid_free(base->tone_grid); /* stage 9's grid, when a render built one */
    okp__aligned_free(base->px);
    free(base);
}

/* Samples the full view (or `view`) of a base into planar rows of out_w * out_h. */
static int resample(const okp_base *base, const okp_params *p, const okp_view *view, float *r, float *g, float *b,
                    okp__sampler *keep)
{
    okp__geom geom;
    okp__sampler s;
    okp_err err;
    if (okp__geom_init(&geom, base->width, base->height, base->img->orientation, p, view->flags, &err) != OKP_OK) return -1;
    if (okp__sampler_init(&s, base, &geom, view, &err) != OKP_OK) return -1;
    float *tmp = okp__aligned_alloc((s.tmp_floats + 1) * sizeof(float));
    for (uint32_t y = 0; y < view->out_h; y++)
        okp__k_resample(&s, y, r + (size_t)y * view->out_w, g + (size_t)y * view->out_w, b + (size_t)y * view->out_w, tmp);
    okp__aligned_free(tmp);
    int mode = s.mode;
    okp__sampler_free(&s);
    if (keep) *keep = s; /* the numbers only: its tables are gone */
    return mode;
}

static void test_resample(void)
{
    okp_image img;
    okp_base *base = ramp_base(&img, 12, 8, 1);
    okp_params p;
    okp__sampler s;
    static float r[4096], g[4096], b[4096];
    okp_params_init(&p);

    /* 1:1: the base itself, exactly, through the plain fetch. */
    okp_view full = {0, 0, 1, 1, 12, 8, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(resample(base, &p, &full, r, g, b, &s), OKP__SAMPLE_AXIS);
    CHECK_EQ_INT(s.nx, 1);
    CHECK_EQ_INT(s.col_exact, 1);
    int ok = 1;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 12; x++) ok &= r[y * 12 + x] == (float)x && g[y * 12 + x] == (float)y && b[y * 12 + x] == (float)(100 * y + x);
    CHECK(ok);

    /* Rotate and flip: the same pixels in another order, still exact. */
    p.rotate = 90; /* developed is 8 x 12; developed (i, j) shows base (j, 7 - i) */
    okp_view rot = {0, 0, 1, 1, 8, 12, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(resample(base, &p, &rot, r, g, b, NULL), OKP__SAMPLE_AXIS_T);
    ok = 1;
    for (int j = 0; j < 12; j++)
        for (int i = 0; i < 8; i++) ok &= r[j * 8 + i] == (float)j && g[j * 8 + i] == (float)(7 - i);
    CHECK(ok);
    p.rotate = 180;
    p.flip_h = 1; /* 180 then mirror = upside down */
    CHECK_EQ_INT(resample(base, &p, &full, r, g, b, NULL), OKP__SAMPLE_AXIS);
    ok = 1;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 12; x++) ok &= r[y * 12 + x] == (float)x && g[y * 12 + x] == (float)(7 - y);
    CHECK(ok);
    p.rotate = 270;
    p.flip_h = 0; /* developed (i, j) shows base (11 - j, i) */
    CHECK_EQ_INT(resample(base, &p, &rot, r, g, b, NULL), OKP__SAMPLE_AXIS_T);
    ok = 1;
    for (int j = 0; j < 12; j++)
        for (int i = 0; i < 8; i++) ok &= r[j * 8 + i] == (float)(11 - j) && g[j * 8 + i] == (float)i;
    CHECK(ok);

    /* Reducing by a whole number is the exact box average. */
    okp_params_init(&p);
    okp_view half = {0, 0, 1, 1, 6, 4, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(resample(base, &p, &half, r, g, b, &s), OKP__SAMPLE_AXIS);
    CHECK_EQ_INT(s.nx, 2);
    CHECK_EQ_INT(s.ny, 2);
    ok = 1;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 6; x++) ok &= r[y * 6 + x] == 2 * x + 0.5f && g[y * 6 + x] == 2 * y + 0.5f;
    CHECK(ok);
    okp_view quarter = {0, 0, 1, 1, 3, 2, 0, OKP_CS_SRGB};
    resample(base, &p, &quarter, r, g, b, &s);
    CHECK_EQ_INT(s.nx, 4);
    CHECK_EQ_INT(s.col_span, 4);
    CHECK_NEAR(r[0], 1.5, 1e-6);
    CHECK_NEAR(r[2], 9.5, 1e-6);
    CHECK_NEAR(g[3], 5.5, 1e-6);
    /* A non-integer reduction of a linear ramp keeps the ramp (the filter is symmetric). */
    okp_view odd = {0, 0, 1, 1, 7, 5, 0, OKP_CS_SRGB};
    resample(base, &p, &odd, r, g, b, &s);
    CHECK_EQ_INT(s.nx, 2);
    CHECK_NEAR(r[3], 5.5, 1e-5); /* the centre column shows the centre of the base */
    CHECK_NEAR(g[2 * 7], 3.5, 1e-5);
    for (int x = 1; x < 6; x++) CHECK_NEAR(r[x] - r[x - 1], 12.0 / 7.0, 0.15);

    /* Enlarging interpolates (the cubic tap of the affine kernel since WP-A7): a linear ramp
     * stays linear up to the last pixel centre, beyond which coordinates clamp. */
    okp_view up = {0, 0, 1, 1, 24, 16, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(resample(base, &p, &up, r, g, b, &s), OKP__SAMPLE_AFFINE);
    CHECK_EQ_INT(s.nx, 1);
    CHECK_NEAR(r[0], 0.0, 0);            /* left of the first pixel centre: clamped */
    CHECK_NEAR(r[1], 0.25, 1e-6);        /* output centre 0.75 in base coordinates */
    CHECK_NEAR(r[2], 0.75, 1e-6);
    CHECK_NEAR(r[23], 11.0, 0);
    CHECK_NEAR(g[5 * 24], 2.25, 1e-6);

    /* A view is a window of the developed image. */
    okp_view win = {0.5, 0.25, 0.25, 0.5, 3, 4, 0, OKP_CS_SRGB};
    resample(base, &p, &win, r, g, b, NULL);
    CHECK(r[0] == 6.0f && r[2] == 8.0f && g[0] == 2.0f && g[3 * 3] == 5.0f);

    /* Crop angle: the affine path. At 0.0001 degrees it must agree with the axis-aligned path. */
    okp_view v9 = {0, 0, 1, 1, 9, 6, 0, OKP_CS_SRGB};
    static float r2[4096], g2[4096], b2[4096];
    resample(base, &p, &v9, r, g, b, NULL);
    p.crop_angle = 0.0001f;
    CHECK_EQ_INT(resample(base, &p, &v9, r2, g2, b2, NULL), OKP__SAMPLE_AFFINE);
    ok = 1;
    for (int i = 0; i < 54; i++) ok &= fabs(r[i] - r2[i]) < 1e-3 && fabs(g[i] - g2[i]) < 1e-3 && fabs(b[i] - b2[i]) < 0.1;
    CHECK(ok);
    /* At 45 degrees the centre is unchanged and the corners of the frame are outside: black. */
    p.crop_angle = 45;
    resample(base, &p, &full, r, g, b, NULL);
    CHECK(r[0] == 0.0f && g[0] == 0.0f && b[0] == 0.0f);
    CHECK(r[11] == 0.0f && r[7 * 12] == 0.0f && r[7 * 12 + 11] == 0.0f);
    CHECK_NEAR((r[3 * 12 + 5] + r[3 * 12 + 6] + r[4 * 12 + 5] + r[4 * 12 + 6]) / 4, 5.5, 1e-4);
    CHECK_NEAR((g[3 * 12 + 5] + g[3 * 12 + 6] + g[4 * 12 + 5] + g[4 * 12 + 6]) / 4, 3.5, 1e-4);
    /* Positive angle turns the picture clockwise: moving right in the frame goes up the base. */
    CHECK(g[3 * 12 + 8] < g[3 * 12 + 4]);
    free_base(base);

    /* EXIF orientation 6 (needs 90 degrees clockwise): the upright image is 8 x 12 and upright
     * (ux, uy) shows base (uy, 7 - ux), docs/PIPELINE.md section 6. */
    base = ramp_base(&img, 12, 8, 6);
    okp_params_init(&p);
    CHECK_EQ_INT(resample(base, &p, &rot, r, g, b, NULL), OKP__SAMPLE_AXIS_T);
    ok = 1;
    for (int j = 0; j < 12; j++)
        for (int i = 0; i < 8; i++) ok &= r[j * 8 + i] == (float)j && g[j * 8 + i] == (float)(7 - i);
    CHECK(ok);
    /* Orientation 3 with a crop of the upright image's top-left quarter: the base's bottom-right. */
    free_base(base);
    base = ramp_base(&img, 12, 8, 3);
    p.crop_w = 0.5f, p.crop_h = 0.5f;
    okp_view q = {0, 0, 1, 1, 6, 4, 0, OKP_CS_SRGB};
    resample(base, &p, &q, r, g, b, NULL);
    CHECK(r[0] == 11.0f && g[0] == 7.0f && r[5] == 6.0f && g[3 * 6] == 4.0f);
    /* OKP_VIEW_NO_CROP ignores the crop. */
    okp_view nc = {0, 0, 1, 1, 12, 8, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
    resample(base, &p, &nc, r, g, b, NULL);
    CHECK(r[0] == 11.0f && r[11] == 0.0f && g[7 * 12] == 0.0f);
    free_base(base);

    /* Reductions beyond the tap limit still work (they undersample), through the general path. */
    base = ramp_base(&img, 64, 64, 1);
    okp_params_init(&p);
    okp_view tiny = {0, 0, 1, 1, 2, 2, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(resample(base, &p, &tiny, r, g, b, &s), OKP__SAMPLE_AFFINE);
    CHECK_EQ_INT(s.nx, OKP__MAX_TAPS);
    CHECK_NEAR(r[0], 15.5, 1e-4);
    CHECK_NEAR(r[1], 47.5, 1e-4);
    /* A base without pixels (scale-1 tiles, WP-A4) is refused, not dereferenced. */
    float *keep = base->px;
    base->px = NULL;
    CHECK_EQ_INT(resample(base, &p, &tiny, r, g, b, NULL), -1);
    base->px = keep;
    free_base(base);
}

/* ---- the plan ---- */

static void test_plan(void)
{
    okp_image img = {0};
    okp_base base = {0};
    base.img = &img;
    okp__plan *plan = malloc(sizeof *plan);
    okp_params p;
    okp_err err;

    /* Generic defaults: only the look curve is active. */
    okp_params_init(&p);
    CHECK_EQ_INT(okp__plan_build(plan, &base, &p, &err), OKP_OK);
    CHECK_EQ_INT(plan->stages, OKP__ST_CURVE);
    /* Look linear and nothing else: no stage is active; the pipeline is the output transform. */
    p.look = OKP_LOOK_LINEAR;
    CHECK_EQ_INT(okp__plan_build(plan, &base, &p, &err), OKP_OK);
    CHECK_EQ_INT(plan->stages, 0);
    /* Each group of params switches on exactly its own stage. */
    p.exposure = 0.5f;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_MATRIX);
    CHECK_NEAR(plan->matrix[0][0], sqrt(2.0), 1e-6);
    CHECK_NEAR(plan->matrix[0][1], 0.0, 0);
    p.exposure = 0;
    p.wb_mode = OKP_WB_SHADE;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_MATRIX);
    p.wb_mode = OKP_WB_AS_SHOT;
    p.blacks = -1;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_TONE);
    p.blacks = 0;
    p.contrast = 1;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_CURVE);
    p.contrast = 0;
    p.curve_b.n = 2;
    p.curve_b.pt[1][0] = 1, p.curve_b.pt[1][1] = 0.9f;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_CHANNEL_CURVES);
    p.curve_b.n = 0;
    p.hsl_l[7] = 3;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, OKP__ST_COLOUR);
    CHECK_EQ_INT(plan->colour.flags, OKP__COLOUR_HSL);
    p.hsl_l[7] = 0;
    /* Params that belong to other stages do not: geometry, lens switches, sharpening. */
    p.rotate = 90, p.flip_h = 1, p.crop_w = 0.5f, p.lens_ca = 0, p.sharpen_amount = 100;
    okp__plan_build(plan, &base, &p, &err);
    CHECK_EQ_INT(plan->stages, 0);
    /* A params struct that did not come from the parser is checked, not trusted. */
    p.look = 7;
    CHECK_EQ_INT(okp__plan_build(plan, &base, &p, &err), OKP_E_INVALID);
    p.look = 0;
    p.wb_mode = 99;
    CHECK_EQ_INT(okp__plan_build(plan, &base, &p, &err), OKP_E_INVALID);
    p.wb_mode = 0;
    p.exposure = INFINITY;
    CHECK_EQ_INT(okp__plan_build(plan, &base, &p, &err), OKP_E_INVALID);
    free(plan);
}

/* ---- the whole pipeline on a base no decoder should produce ---- */

/* NaN, infinities, negative and huge values in the base must come out as ordinary pixels:
 * "NaN and Inf never leave the library" (docs/PIPELINE.md section 4). Run under ASan + UBSan by
 * `make core-asan`. */
static void test_hostile_base(void)
{
    okp_image img;
    okp_base *base = ramp_base(&img, 16, 12, 1);
    static const float nasty[10] = {NAN, INFINITY, -INFINITY, -1.0f, -1e30f, 1e30f, 3.4e38f, 1e-40f, -0.0f, 65536.0f};
    unsigned seed = 7;
    for (uint32_t y = 0; y < 12; y++)
        for (uint32_t x = 0; x < 16 * 3; x++) {
            seed = seed * 1664525u + 1013904223u;
            base->px[y * base->stride + x] = (seed >> 28) < 10 ? nasty[seed >> 28] : (float)(seed >> 8) / 16777216.0f * 2.0f - 0.25f;
        }
    static const char *const docs[5] = {
        "{}",
        "{\"look\":\"linear\"}",
        ("{\"exposure\":5,\"contrast\":100,\"highlights\":-100,\"shadows\":100,\"whites\":100,\"blacks\":-100,"
        "\"vibrance\":100,\"saturation\":100,\"wb\":{\"mode\":\"custom\",\"temp\":2000,\"tint\":150},"
        "\"hsl\":{\"h\":[100,-100,100,-100,100,-100,100,-100],\"s\":[100,100,100,100,-100,-100,-100,-100],"
        "\"l\":[100,-100,100,-100,100,-100,100,-100]},"
        "\"curve\":{\"rgb\":[[0,1],[0.5,0],[1,1]],\"r\":[[0,0.2],[1,0.3]],\"g\":null,\"b\":[[0.1,0.9],[0.2,0.1]]}}"),
        ("{\"exposure\":-5,\"blacks\":100,\"saturation\":-100,\"wb\":{\"mode\":\"auto\"},"
        "\"crop\":{\"x\":0.1,\"y\":0.1,\"w\":0.5,\"h\":0.5,\"angle\":33},\"rotate\":270,\"flip_h\":true}"),
        "{\"look\":\"neutral\",\"highlights\":100,\"shadows\":-100,\"whites\":-100,\"blacks\":100,\"vibrance\":-100}",
    };
    static const okp_pixfmt fmts[4] = {OKP_PIX_RGBA8, OKP_PIX_RGB8, OKP_PIX_RGBA16, OKP_PIX_RGB16};
    static uint8_t out[40 * 30 * 8];
    for (int d = 0; d < 5; d++) {
        okp_params p;
        okp_err err;
        CHECK_EQ_INT(okp_params_parse(docs[d], strlen(docs[d]), &p, &err), OKP_OK);
        for (int f = 0; f < 4; f++) {
            /* Reduced, 1:1 and enlarged views. */
            static const uint32_t sizes[3][2] = {{5, 4}, {16, 12}, {40, 30}};
            for (int k = 0; k < 3; k++) {
                okp_view view = {0, 0, 1, 1, sizes[k][0], sizes[k][1], 0, OKP_CS_SRGB};
                CHECK_EQ_INT(okp_render(base, &p, &view, fmts[f], out, sizes[k][0] * okp_pixfmt_bytes(fmts[f]), NULL, &err), OKP_OK);
            }
        }
        uint32_t hist[4][256];
        uint64_t sum = 0;
        CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
        for (int i = 0; i < 256; i++) sum += hist[3][i];
        CHECK(sum > 0);
    }
    free_base(base);
}

int main(void)
{
    RUN(test_matrices);
    RUN(test_srgb_transfer);
    RUN(test_oklab);
    RUN(test_hsl_bands);
    RUN(test_white_balance);
    RUN(test_matrix_kernel);
    RUN(test_tone);
    RUN(test_look_curves);
    RUN(test_contrast_curve);
    RUN(test_spline);
    RUN(test_curve_kernels);
    RUN(test_colour);
    RUN(test_q2_look);
    RUN(test_to_display);
    RUN(test_encode);
    RUN(test_resample);
    RUN(test_plan);
    RUN(test_hostile_base);
    return okp_test_finish();
}
