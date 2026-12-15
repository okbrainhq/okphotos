/*
 * test_sliders.c - every develop slider, end to end through okp_params_parse and okp_render on
 * the synthetic chart: the documented range is accepted and anything beyond it rejected
 * (docs/PARAMS.md section 2), and across the range the picture responds in one direction only.
 *
 * Patches are read as 16-bit sRGB (no dither) through a small view, so a slider step of one unit
 * is measurable. The maths of each stage is tested in isolation in test_stages.c.
 */
#include "okp_test.h"
#include "pipeline/stages.h"

#include <stddef.h>
#include <stdlib.h>

static okp_ctx *ctx;
static okp_image *img;
static okp_base *base;

/* Where things are on the chart (docs/PIPELINE.md section 9). */
#define V_BARS   0.15
#define V_RAMP   0.36 /* linear value = u      */
#define V_HIRAMP 0.46 /* linear value = 4 u    */
#define V_SWEEP  0.67 /* hue 360 u, saturated  */
#define V_PASTEL 0.77 /* hue 360 u, half saturated */
#define V_PATCH  0.90
#define U_WHITE_BAR 0.0625
#define U_YELLOW    0.1875
#define U_RED       0.6875
#define U_BLACK_BAR 0.9375
#define U_SKIN      (0.5 + 1.5 / 12.0)
#define U_GREY_PATCH (0.5 + 5.5 / 12.0)

/* Mean encoded sRGB (0..1) of the chart around (u, v) for the given params. */
static void patch(const okp_params *p, double u, double v, double rgb[3])
{
    okp_err err;
    uint16_t px[2 * 2 * 3];
    if (u < 0.01) u = 0.01; /* stay clear of the frame */
    if (u > 0.99) u = 0.99;
    okp_view view = {u - 0.004, v - 0.004, 0.008, 0.008, 2, 2, 0, OKP_CS_SRGB};
    int rc = okp_render(base, p, &view, OKP_PIX_RGB16, (uint8_t *)px, 2 * 6, NULL, &err);
    CHECK_EQ_INT(rc, OKP_OK);
    for (int c = 0; c < 3; c++) rgb[c] = rc == OKP_OK ? (px[c] + px[3 + c] + px[6 + c] + px[9 + c]) / (4.0 * 65535.0) : 0.0;
}

/* Metrics of a rendered patch. */
static double m_luma(const double e[3])
{
    return 0.2126 * okp__srgb_eotf(e[0]) + 0.7152 * okp__srgb_eotf(e[1]) + 0.0722 * okp__srgb_eotf(e[2]);
}
static void to_oklab(const double e[3], double lab[3])
{
    double w[3];
    for (int c = 0; c < 3; c++)
        w[c] = okp__srgb_to_rec2020[c][0] * okp__srgb_eotf(e[0]) + okp__srgb_to_rec2020[c][1] * okp__srgb_eotf(e[1]) +
               okp__srgb_to_rec2020[c][2] * okp__srgb_eotf(e[2]);
    okp__work_to_oklab(w, lab);
}
static double m_chroma(const double e[3])
{
    double lab[3];
    to_oklab(e, lab);
    return hypot(lab[1], lab[2]);
}
static double m_lightness(const double e[3])
{
    double lab[3];
    to_oklab(e, lab);
    return lab[0];
}
static double m_hue_deg(const double e[3])
{
    double lab[3];
    to_oklab(e, lab);
    return atan2(lab[2], lab[1]) * 180.0 / 3.14159265358979323846;
}
static double m_warmth(const double e[3]) /* red against blue */
{
    return log((okp__srgb_eotf(e[0]) + 1e-6) / (okp__srgb_eotf(e[2]) + 1e-6));
}
static double m_magenta(const double e[3]) /* red and blue against green */
{
    return log(sqrt((okp__srgb_eotf(e[0]) + 1e-6) * (okp__srgb_eotf(e[2]) + 1e-6)) / (okp__srgb_eotf(e[1]) + 1e-6));
}

typedef double (*metric_fn)(const double e[3]);

/*
 * Sweeps the float field at `field` of a copy of `start` from lo to hi in `steps` steps, reads
 * the patch at (u, v) each time and checks that `metric` never moves against `direction`
 * (+1 rising, -1 falling). Returns metric(hi) - metric(lo).
 */
static double sweep(const okp_params *start, size_t field, double lo, double hi, int steps, double u, double v,
                    metric_fn metric, int direction, const char *what)
{
    okp_params p = *start;
    double first = 0, prev = 0, worst = 0;
    for (int i = 0; i <= steps; i++) {
        double rgb[3];
        float value = (float)(lo + (hi - lo) * i / steps);
        memcpy((char *)&p + field, &value, sizeof value);
        patch(&p, u, v, rgb);
        double m = metric(rgb);
        if (i == 0) first = m;
        else if ((m - prev) * direction < worst) worst = (m - prev) * direction;
        prev = m;
    }
    okp_test_checks++;
    /* One 16-bit step of slack: the patch is quantised. */
    if (worst < -4e-5) {
        okp_test_failures++;
        fprintf(stderr, "%s: not monotonic at (%.3f, %.3f): steps back by %g\n", what, u, v, -worst);
    }
    return prev - first;
}

#define F(name) offsetof(okp_params, name)

/* A grey patch of the given linear value: the black bar, the linear ramp, or (for white) the
 * clipped part of the highlight ramp. */
static void grey(const okp_params *p, double linear, double rgb[3])
{
    if (linear < 0.01) patch(p, U_BLACK_BAR, 0.2, rgb);
    else if (linear > 0.99) patch(p, 0.9, V_HIRAMP, rgb);
    else patch(p, linear, V_RAMP, rgb);
}

static okp_params look_params(uint32_t look)
{
    okp_params p;
    okp_params_init(&p);
    p.look = look;
    return p;
}

/* ---- ranges ---- */

static void expect_parse(const char *json, int want_status, const char *want_field)
{
    okp_params p;
    okp_err err;
    int rc = okp_params_parse(json, strlen(json), &p, &err);
    okp_test_checks++;
    if (rc != want_status || (want_status != OKP_OK && strcmp(err.field, want_field) != 0)) {
        okp_test_failures++;
        fprintf(stderr, "parse %s: status %s field \"%s\", want %s field \"%s\"\n", json, okp_status_name(rc),
                rc == OKP_OK ? "" : err.field, okp_status_name(want_status), want_field);
        return;
    }
    if (rc == OKP_OK) {
        /* Every accepted value renders. */
        uint8_t px[4 * 4 * 4];
        okp_view view = {0, 0, 1, 1, 4, 4, 0, OKP_CS_SRGB};
        CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, px, 16, NULL, &err), OKP_OK);
    }
}

/* Checks that lo and hi are accepted and one step outside is rejected. The document is
 * `before` + number + `after`. */
static void check_range(const char *before, const char *after, const char *field, double lo, double hi, double step)
{
    char json[256];
    const double values[4] = {lo, hi, lo - step, hi + step};
    for (int i = 0; i < 4; i++) {
        snprintf(json, sizeof json, "%s%.9g%s", before, values[i], after);
        expect_parse(json, i < 2 ? OKP_OK : OKP_E_PARAMS, field);
    }
}

static void test_ranges(void)
{
    static const char *const sliders[8] = {"exposure", "contrast", "highlights", "shadows", "whites", "blacks", "vibrance", "saturation"};
    for (int i = 0; i < 8; i++) {
        char before[32];
        snprintf(before, sizeof before, "{\"%s\":", sliders[i]);
        check_range(before, "}", sliders[i], i == 0 ? -5 : -100, i == 0 ? 5 : 100, 0.01);
    }
    check_range("{\"wb\":{\"mode\":\"custom\",\"temp\":", "}}", "wb.temp", 2000, 50000, 1);
    check_range("{\"wb\":{\"mode\":\"custom\",\"tint\":", "}}", "wb.tint", -150, 150, 0.01);
    static const char *const groups[3] = {"h", "s", "l"};
    for (int g = 0; g < 3; g++) {
        for (int band = 0; band < OKP_HSL_BANDS; band++) {
            char before[64], after[64], field[32];
            int n = snprintf(before, sizeof before, "{\"hsl\":{\"%s\":[", groups[g]);
            for (int k = 0; k < band; k++) n += snprintf(before + n, sizeof before - (size_t)n, "0,");
            n = 0;
            after[0] = 0;
            for (int k = band + 1; k < OKP_HSL_BANDS; k++) n += snprintf(after + n, sizeof after - (size_t)n, ",0");
            snprintf(after + n, sizeof after - (size_t)n, "]}}");
            snprintf(field, sizeof field, "hsl.%s[%d]", groups[g], band);
            check_range(before, after, field, -100, 100, 0.01);
        }
    }
    /* Every white balance mode renders. */
    static const char *const modes[9] = {"as_shot", "auto", "custom", "daylight", "cloudy", "shade", "tungsten", "fluorescent", "flash"};
    for (int i = 0; i < 9; i++) {
        char json[64];
        snprintf(json, sizeof json, "{\"wb\":{\"mode\":\"%s\"}}", modes[i]);
        expect_parse(json, OKP_OK, "");
    }
    expect_parse("{\"wb\":{\"mode\":\"sunny\"}}", OKP_E_PARAMS, "wb.mode");
    expect_parse("{\"look\":\"vivid\"}", OKP_E_PARAMS, "look");
}

/* ---- stage 8 ---- */

static void test_exposure(void)
{
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    static const double us[4] = {0.02, 0.18, 0.5, 0.9};
    for (int l = 0; l < 2; l++) {
        okp_params p = look_params(looks[l]);
        for (int i = 0; i < 4; i++) CHECK(sweep(&p, F(exposure), -5, 5, 40, us[i], V_RAMP, m_luma, +1, "exposure") > 0.5);
        /* The highlight ramp (scene values up to 4) comes back into range when exposure drops. */
        CHECK(sweep(&p, F(exposure), -5, 5, 40, 0.75, V_HIRAMP, m_luma, +1, "exposure") > 0.9);
    }
    /* Look linear: exactly 2^EV on linear light. */
    okp_params p = look_params(OKP_LOOK_LINEAR);
    double at0[3], rgb[3];
    patch(&p, 0.2, V_RAMP, at0);
    p.exposure = 1;
    patch(&p, 0.2, V_RAMP, rgb);
    CHECK_NEAR(m_luma(rgb), 2 * m_luma(at0), 2e-4);
    p.exposure = -2.5f;
    patch(&p, 0.2, V_RAMP, rgb);
    CHECK_NEAR(m_luma(rgb), m_luma(at0) * pow(2, -2.5), 2e-4);
    /* Exposure does not tint: the 75 % white bar stays neutral at every setting. */
    for (int ev = -5; ev <= 5; ev++) {
        p.exposure = (float)ev;
        patch(&p, U_WHITE_BAR, V_BARS, rgb);
        CHECK(fabs(rgb[0] - rgb[1]) < 2e-5 && fabs(rgb[1] - rgb[2]) < 2e-5);
    }
}

/* ---- stage 9 ---- */

static void test_tone_sliders(void)
{
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    static const double us[8] = {0.005, 0.02, 0.06, 0.18, 0.35, 0.6, 0.85, 0.97};
    static const size_t fields[4] = {F(highlights), F(shadows), F(whites), F(blacks)};
    static const char *const names[4] = {"highlights", "shadows", "whites", "blacks"};
    for (int l = 0; l < 2; l++) {
        okp_params p = look_params(looks[l]);
        /* Every tone slider is monotonic at every brightness, in range and above it, and on a
         * colour as well as on grey. */
        for (int s = 0; s < 4; s++) {
            for (int i = 0; i < 8; i++) sweep(&p, fields[s], -100, 100, 40, us[i], V_RAMP, m_luma, +1, names[s]);
            sweep(&p, fields[s], -100, 100, 40, 0.3, V_HIRAMP, m_luma, +1, names[s]);
            sweep(&p, fields[s], -100, 100, 40, U_SKIN, V_PATCH, m_luma, +1, names[s]);
            sweep(&p, fields[s], -100, 100, 40, 0.1, V_SWEEP, m_luma, +1, names[s]);
        }
        /* Each one moves the part of the tone scale it is named after... */
        CHECK(sweep(&p, F(highlights), -100, 100, 20, 0.85, V_RAMP, m_luma, +1, "highlights") > 0.2);
        CHECK(sweep(&p, F(shadows), -100, 100, 20, 0.02, V_RAMP, m_luma, +1, "shadows") > 0.02);
        CHECK(sweep(&p, F(whites), -100, 100, 20, 0.97, V_RAMP, m_luma, +1, "whites") > 0.2);
        CHECK(sweep(&p, F(blacks), -100, 100, 20, 0.005, V_RAMP, m_luma, +1, "blacks") > 0.01);
        /* ...and leaves the far end alone. */
        CHECK(fabs(sweep(&p, F(highlights), -100, 100, 4, 0.02, V_RAMP, m_luma, +1, "highlights")) < 1e-4);
        CHECK(fabs(sweep(&p, F(whites), -100, 100, 4, 0.02, V_RAMP, m_luma, +1, "whites")) < 1e-4);
        CHECK(fabs(sweep(&p, F(shadows), -100, 100, 4, 0.9, V_RAMP, m_luma, +1, "shadows")) < 1e-4);
        CHECK(fabs(sweep(&p, F(blacks), -100, 0, 4, 0.9, V_RAMP, m_luma, +1, "blacks")) < 1e-4);
    }
    okp_params p = look_params(OKP_LOOK_LINEAR);
    double rgb[3];
    /* Highlight recovery: at u = 0.45 the highlight ramp holds 1.8, clipped by default. */
    patch(&p, 0.45, V_HIRAMP, rgb);
    CHECK(rgb[0] == 1.0);
    p.highlights = -100;
    patch(&p, 0.45, V_HIRAMP, rgb);
    CHECK(rgb[0] < 0.99 && rgb[0] > 0.8);
    CHECK(fabs(rgb[0] - rgb[1]) < 2e-5 && fabs(rgb[1] - rgb[2]) < 2e-5);
    /* Blacks +100 lifts the black bar off zero; -100 keeps it at zero. */
    p = look_params(OKP_LOOK_LINEAR);
    p.blacks = 100;
    patch(&p, U_BLACK_BAR, 0.2, rgb);
    CHECK_NEAR(okp__srgb_eotf(rgb[0]), 0.02, 1e-3);
    p.blacks = -100;
    patch(&p, U_BLACK_BAR, 0.2, rgb);
    CHECK(rgb[0] == 0.0 && rgb[1] == 0.0 && rgb[2] == 0.0);
    /* Tone sliders do not tint a grey. */
    p.highlights = -70, p.shadows = 80, p.whites = 40, p.blacks = 30;
    for (int i = 0; i < 8; i++) {
        patch(&p, us[i], V_RAMP, rgb);
        CHECK(fabs(rgb[0] - rgb[1]) < 2e-5 && fabs(rgb[1] - rgb[2]) < 2e-5);
    }
}

/* ---- stage 10 ---- */

static void test_contrast(void)
{
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    for (int l = 0; l < 2; l++) {
        okp_params p = look_params(looks[l]);
        /* Above middle grey contrast brightens, below it darkens; grey itself stays. */
        CHECK(sweep(&p, F(contrast), -100, 100, 40, 0.30, V_RAMP, m_luma, +1, "contrast") > 0.03);
        CHECK(sweep(&p, F(contrast), -100, 100, 40, 0.60, V_RAMP, m_luma, +1, "contrast") > 0.1);
        CHECK(sweep(&p, F(contrast), -100, 100, 40, 0.90, V_RAMP, m_luma, +1, "contrast") > 0.02);
        CHECK(sweep(&p, F(contrast), -100, 100, 40, 0.10, V_RAMP, m_luma, -1, "contrast") < -0.03);
        CHECK(sweep(&p, F(contrast), -100, 100, 40, 0.02, V_RAMP, m_luma, -1, "contrast") < -0.01);
        CHECK(fabs(sweep(&p, F(contrast), -100, 100, 8, 0.18, V_RAMP, m_luma, +1, "contrast")) < 0.01);
        /* Black and white are fixed points. */
        double rgb[3];
        p.contrast = 100;
        patch(&p, U_BLACK_BAR, 0.2, rgb);
        CHECK(rgb[0] == 0.0);
        patch(&p, 0.9, V_HIRAMP, rgb);
        CHECK(rgb[0] == 1.0);
        p.contrast = -100;
        patch(&p, U_BLACK_BAR, 0.2, rgb);
        CHECK(rgb[0] == 0.0);
        patch(&p, 0.9, V_HIRAMP, rgb);
        CHECK(rgb[0] == 1.0);
    }
    /* More contrast, more saturation, same hue (the curve is applied hue-preserving). */
    okp_params p = look_params(OKP_LOOK_LINEAR);
    CHECK(sweep(&p, F(contrast), -100, 100, 20, U_SKIN, V_PATCH, m_chroma, +1, "contrast") > 0.02);
    double a[3], b[3];
    patch(&p, U_SKIN, V_PATCH, a);
    p.contrast = 60;
    patch(&p, U_SKIN, V_PATCH, b);
    CHECK_NEAR(m_hue_deg(b), m_hue_deg(a), 2.5);
}

static void test_looks(void)
{
    double lin[3], neu[3], std[3];
    okp_params p = look_params(OKP_LOOK_LINEAR);
    /* Black, middle grey and white are the same in every look; in between the looks are an S. */
    static const double fixed[3] = {0.0, 0.18, 1.0};
    for (int i = 0; i < 3; i++) {
        p.look = OKP_LOOK_LINEAR, grey(&p, fixed[i], lin);
        p.look = OKP_LOOK_NEUTRAL, grey(&p, fixed[i], neu);
        p.look = OKP_LOOK_STANDARD, grey(&p, fixed[i], std);
        CHECK_NEAR(neu[0], lin[0], 4e-3);
        CHECK_NEAR(std[0], lin[0], 4e-3);
    }
    p.look = OKP_LOOK_LINEAR, patch(&p, 0.05, V_RAMP, lin);
    p.look = OKP_LOOK_NEUTRAL, patch(&p, 0.05, V_RAMP, neu);
    p.look = OKP_LOOK_STANDARD, patch(&p, 0.05, V_RAMP, std);
    CHECK(std[0] < neu[0] - 0.01 && neu[0] < lin[0] - 0.005);
    p.look = OKP_LOOK_LINEAR, patch(&p, 0.5, V_RAMP, lin);
    p.look = OKP_LOOK_NEUTRAL, patch(&p, 0.5, V_RAMP, neu);
    p.look = OKP_LOOK_STANDARD, patch(&p, 0.5, V_RAMP, std);
    CHECK(std[0] > neu[0] + 0.01 && neu[0] > lin[0] + 0.005);
    /* Look linear with neutral params is the identity up to the output transform: the ramp
     * holds linear u, so the encoded value is the sRGB curve of u. */
    p = look_params(OKP_LOOK_LINEAR);
    for (int i = 1; i < 20; i++) {
        patch(&p, i / 20.0, V_RAMP, lin);
        CHECK_NEAR(lin[0], okp__srgb_oetf(i / 20.0), 1e-4);
    }
    /* A look does not change the hue of a colour, and a pure primary stays pure. */
    static const double hues[6] = {0.05, 0.2, 0.4, 0.55, 0.7, 0.9};
    for (int i = 0; i < 6; i++) {
        p.look = OKP_LOOK_LINEAR, patch(&p, hues[i], V_PASTEL, lin);
        p.look = OKP_LOOK_STANDARD, patch(&p, hues[i], V_PASTEL, std);
        double d = m_hue_deg(std) - m_hue_deg(lin);
        d -= 360.0 * floor((d + 180.0) / 360.0);
        CHECK(fabs(d) < 3.0);
    }
    /* In the midtones the S adds saturation, as contrast does (the memory colour patches). */
    for (int i = 0; i < 4; i++) {
        double u = 0.5 + (i + 0.5) / 12.0;
        p.look = OKP_LOOK_LINEAR, patch(&p, u, V_PATCH, lin);
        p.look = OKP_LOOK_STANDARD, patch(&p, u, V_PATCH, std);
        CHECK(m_chroma(std) > m_chroma(lin));
    }
    p.look = OKP_LOOK_STANDARD;
    patch(&p, U_RED, V_BARS, std);
    CHECK(std[0] > 0.85 && std[1] == 0.0 && std[2] < 2e-3);
}

static void set_curve(okp_curve *c, int n, const float pts[][2])
{
    c->n = (uint32_t)n;
    for (int i = 0; i < n; i++) c->pt[i][0] = pts[i][0], c->pt[i][1] = pts[i][1];
}

static void test_curves(void)
{
    okp_params p = look_params(OKP_LOOK_LINEAR);
    okp_err err;
    double rgb[3], ref[3];
    /* The curve works on sRGB-encoded values: the ramp at linear 0.2140 is encoded 0.5. */
    const double u_half = okp__srgb_eotf(0.5);
    static const float bend[3][2] = {{0, 0}, {0.5f, 0.25f}, {1, 1}};
    set_curve(&p.curve_rgb, 3, bend);
    patch(&p, u_half, V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.25, 2e-3);
    CHECK(fabs(rgb[0] - rgb[1]) < 2e-5 && fabs(rgb[1] - rgb[2]) < 2e-5);
    grey(&p, 0.0, rgb);
    CHECK(rgb[0] == 0.0);
    grey(&p, 1.0, rgb);
    CHECK(rgb[0] == 1.0);
    /* It passes through every control point and is monotone between monotone points. */
    static const float five[5][2] = {{0, 0.1f}, {0.2f, 0.15f}, {0.5f, 0.6f}, {0.8f, 0.85f}, {1, 0.9f}};
    set_curve(&p.curve_rgb, 5, five);
    for (int i = 0; i < 5; i++) {
        grey(&p, okp__srgb_eotf(five[i][0]), rgb);
        CHECK_NEAR(rgb[0], five[i][1], 3e-3);
    }
    double prev = -1;
    int ok = 1;
    for (int i = 1; i < 100; i++) {
        patch(&p, i / 100.0, V_RAMP, rgb);
        if (rgb[0] < prev - 2e-5) ok = 0;
        prev = rgb[0];
    }
    CHECK(ok);
    /* Outside the first and last point the curve continues flat. */
    static const float inner[2][2] = {{0.3f, 0.2f}, {0.7f, 0.8f}};
    set_curve(&p.curve_rgb, 2, inner);
    patch(&p, okp__srgb_eotf(0.1), V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.2, 1e-4);
    patch(&p, U_BLACK_BAR, 0.2, rgb);
    CHECK_NEAR(rgb[0], 0.2, 1e-4);
    patch(&p, okp__srgb_eotf(0.9), V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.8, 1e-4);
    patch(&p, okp__srgb_eotf(0.5), V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.5, 2e-3);
    /* A falling curve is a negative. */
    static const float invert[2][2] = {{0, 1}, {1, 0}};
    set_curve(&p.curve_rgb, 2, invert);
    patch(&p, okp__srgb_eotf(0.25), V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.75, 2e-3);
    patch(&p, U_BLACK_BAR, 0.2, rgb);
    CHECK(rgb[0] == 1.0);
    /* The identity written as points is the identity (the parser folds it to "no curve"). */
    const char *json = "{\"look\":\"linear\",\"curve\":{\"rgb\":[[0,0],[1,1]],\"r\":null,\"g\":null,\"b\":null}}";
    CHECK_EQ_INT(okp_params_parse(json, strlen(json), &p, &err), OKP_OK);
    CHECK_EQ_INT(p.curve_rgb.n, 0);

    /* Channel curves: one channel moves, the others stay; applied after curve.rgb. */
    p = look_params(OKP_LOOK_LINEAR);
    patch(&p, 0.4, V_RAMP, ref);
    static const float halve[2][2] = {{0, 0}, {1, 0.5f}};
    static const size_t chan[3] = {F(curve_r), F(curve_g), F(curve_b)};
    for (int c = 0; c < 3; c++) {
        p = look_params(OKP_LOOK_LINEAR);
        set_curve((okp_curve *)(void *)((char *)&p + chan[c]), 2, halve);
        patch(&p, 0.4, V_RAMP, rgb);
        for (int k = 0; k < 3; k++) CHECK_NEAR(rgb[k], k == c ? ref[k] / 2 : ref[k], 2e-4);
    }
    p = look_params(OKP_LOOK_LINEAR);
    set_curve(&p.curve_rgb, 3, bend);
    set_curve(&p.curve_b, 2, halve);
    patch(&p, u_half, V_RAMP, rgb);
    CHECK_NEAR(rgb[0], 0.25, 2e-3);
    CHECK_NEAR(rgb[2], 0.125, 2e-3);
    /* The same through JSON. */
    json = "{\"look\":\"linear\",\"curve\":{\"rgb\":[[0,0],[0.5,0.25],[1,1]],\"r\":null,\"g\":null,\"b\":[[0,0],[1,0.5]]}}";
    CHECK_EQ_INT(okp_params_parse(json, strlen(json), &p, &err), OKP_OK);
    patch(&p, u_half, V_RAMP, ref);
    CHECK(ref[0] == rgb[0] && ref[2] == rgb[2]);
}

/* ---- stage 7 ---- */

static void test_white_balance(void)
{
    okp_params p = look_params(OKP_LOOK_LINEAR);
    double rgb[3], ref[3];
    p.wb_mode = OKP_WB_CUSTOM;
    /* Custom at the as-shot values (5500 K, tint 0 for the chart, which has no camera) changes
     * nothing. */
    okp_params neutral = look_params(OKP_LOOK_LINEAR);
    patch(&neutral, 0.4, V_RAMP, ref);
    patch(&p, 0.4, V_RAMP, rgb);
    CHECK(rgb[0] == ref[0] && rgb[1] == ref[1] && rgb[2] == ref[2]);
    /* Temperature: a higher value renders warmer, over the whole range, in every look. The
     * slider is swept in equal ratios; it spans a factor of 25. */
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    for (int l = 0; l < 2; l++) {
        p.look = looks[l];
        double prev = 0, total = 0;
        int ok = 1;
        for (int i = 0; i <= 60; i++) {
            p.wb_temp = (float)(2000.0 * pow(25.0, i / 60.0));
            patch(&p, 0.4, V_RAMP, rgb);
            double m = m_warmth(rgb);
            if (i && m < prev - 1e-4) ok = 0;
            if (i) total += m - prev;
            prev = m;
        }
        CHECK(ok);
        CHECK(total > 2.0);
        p.wb_temp = 5500;
        /* Tint: a higher value renders more magenta. */
        CHECK(sweep(&p, F(wb_tint), -150, 150, 60, 0.4, V_RAMP, m_magenta, +1, "wb.tint") > 0.5);
        CHECK(sweep(&p, F(wb_tint), -150, 150, 60, U_SKIN, V_PATCH, m_magenta, +1, "wb.tint") > 0.5);
        p.wb_tint = 0;
    }
    /* Direction of the ends: 2000 K is blue, 50000 K is orange. */
    p.look = OKP_LOOK_LINEAR;
    p.wb_temp = 2000;
    patch(&p, 0.3, V_RAMP, rgb);
    CHECK(rgb[2] > rgb[1] && rgb[1] > rgb[0]);
    p.wb_temp = 50000;
    patch(&p, 0.3, V_RAMP, rgb);
    CHECK(rgb[0] > rgb[1] && rgb[1] > rgb[2]);
    /* White balance and exposure are one matrix: together they still give the same answer as
     * one after the other would (exposure is a plain gain on top). */
    p.wb_temp = 7000, p.wb_tint = 20;
    patch(&p, 0.2, V_RAMP, ref);
    p.exposure = 1;
    patch(&p, 0.2, V_RAMP, rgb);
    for (int c = 0; c < 3; c++) CHECK_NEAR(okp__srgb_eotf(rgb[c]), 2 * okp__srgb_eotf(ref[c]), 3e-4);
    /* Presets are fixed temp/tint pairs: daylight is custom 5500 / +10. */
    okp_params preset = look_params(OKP_LOOK_LINEAR), custom = look_params(OKP_LOOK_LINEAR);
    preset.wb_mode = OKP_WB_DAYLIGHT;
    custom.wb_mode = OKP_WB_CUSTOM, custom.wb_temp = 5500, custom.wb_tint = 10;
    patch(&preset, 0.4, V_RAMP, ref);
    patch(&custom, 0.4, V_RAMP, rgb);
    CHECK(rgb[0] == ref[0] && rgb[1] == ref[1] && rgb[2] == ref[2]);
    /* Auto is deterministic and keeps the picture in a sane place. */
    okp_params autop = look_params(OKP_LOOK_LINEAR);
    autop.wb_mode = OKP_WB_AUTO;
    patch(&autop, 0.4, V_RAMP, ref);
    patch(&autop, 0.4, V_RAMP, rgb);
    CHECK(rgb[0] == ref[0] && rgb[1] == ref[1] && rgb[2] == ref[2]);
    CHECK(fabs(m_warmth(rgb)) < 0.7 && fabs(m_magenta(rgb)) < 0.7);
}

/* ---- stage 11 ---- */

static void test_saturation_vibrance(void)
{
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    for (int l = 0; l < 2; l++) {
        okp_params p = look_params(looks[l]);
        /* Chroma rises with both sliders on muted and on strong colours. Fully saturated chart
         * colours already sit on the gamut surface, where more chroma has nowhere to go: there
         * the result may stay flat but must not fall. */
        for (int i = 0; i < 6; i++) {
            double u = 0.5 + (i + 0.5) / 12.0;
            double d_sat = sweep(&p, F(saturation), -100, 100, 40, u, V_PATCH, m_chroma, +1, "saturation");
            double d_vib = sweep(&p, F(vibrance), -100, 100, 40, u, V_PATCH, m_chroma, +1, "vibrance");
            if (i < 5) CHECK(d_sat > 0.03 && d_vib > 0.02);
            else CHECK(fabs(d_sat) < 1e-4 && fabs(d_vib) < 1e-4); /* the grey patch has no chroma to scale */
        }
        for (int i = 1; i < 10; i++) {
            CHECK(sweep(&p, F(saturation), -100, 100, 20, i / 10.0, V_PASTEL, m_chroma, +1, "saturation") > 0.03);
            CHECK(sweep(&p, F(vibrance), -100, 100, 20, i / 10.0, V_PASTEL, m_chroma, +1, "vibrance") > 0.02);
            sweep(&p, F(saturation), -100, 0, 20, i / 10.0, V_SWEEP, m_chroma, +1, "saturation");
            sweep(&p, F(vibrance), -100, 0, 20, i / 10.0, V_SWEEP, m_chroma, +1, "vibrance");
        }
        /* Saturation -100 is monochrome: every pixel has R == G == B, exactly. */
        double rgb[3];
        p.saturation = -100;
        for (int i = 1; i < 20; i++) {
            patch(&p, i / 20.0, V_SWEEP, rgb);
            CHECK(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
            patch(&p, i / 20.0, V_PASTEL, rgb);
            CHECK(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
        }
    }
    okp_params p = look_params(OKP_LOOK_LINEAR);
    double a[3], b[3];
    /* Vibrance favours muted colours: the pastel sweep gains relatively more than the saturated one. */
    patch(&p, 0.4, V_PASTEL, a);
    double muted0 = m_chroma(a);
    patch(&p, U_SKIN, V_PATCH, a);
    double skin0 = m_chroma(a);
    p.vibrance = 60;
    patch(&p, 0.4, V_PASTEL, b);
    double muted1 = m_chroma(b);
    patch(&p, U_SKIN, V_PATCH, b);
    double skin1 = m_chroma(b);
    CHECK(skin0 < muted0);
    CHECK(skin1 / skin0 > muted1 / muted0 && muted1 / muted0 > 1.05);
    /* Neither slider changes lightness or hue of an in-gamut colour. */
    p = look_params(OKP_LOOK_LINEAR);
    patch(&p, U_SKIN, V_PATCH, a);
    p.saturation = 30, p.vibrance = 20;
    patch(&p, U_SKIN, V_PATCH, b);
    CHECK_NEAR(m_lightness(b), m_lightness(a), 2e-3);
    CHECK_NEAR(m_hue_deg(b), m_hue_deg(a), 0.5);
    /* Greys are untouched. */
    p.saturation = 100, p.vibrance = 100;
    for (int i = 1; i < 10; i++) {
        okp_params n = look_params(OKP_LOOK_LINEAR);
        patch(&n, i / 10.0, V_RAMP, a);
        patch(&p, i / 10.0, V_RAMP, b);
        /* The chart's greys are grey to about 1e-6 (rounded matrix constants), not exactly. */
        CHECK(fabs(a[0] - b[0]) < 4e-5 && fabs(b[0] - b[1]) < 4e-5 && fabs(b[1] - b[2]) < 4e-5);
    }
}

/* The position on the pastel hue sweep whose colour lies closest to the centre of an HSL band. */
static double band_position(int band, double *weight)
{
    double best_u = 0, best_w = -1;
    for (double u = 0.01; u < 0.99; u += 0.0005) {
        float rgb[3];
        double in[3], lab[3], w[OKP_HSL_BANDS];
        okp__chart_rgb(u, V_PASTEL, rgb);
        for (int c = 0; c < 3; c++) in[c] = rgb[c];
        okp__work_to_oklab(in, lab);
        okp__hsl_band_weights(atan2(lab[2], lab[1]), w);
        if (w[band] > best_w) best_w = w[band], best_u = u;
    }
    *weight = best_w;
    return best_u;
}

static double hue_ref;
static double m_hue_from_ref(const double e[3])
{
    double d = m_hue_deg(e) - hue_ref;
    return d - 360.0 * floor((d + 180.0) / 360.0);
}

static void test_hsl(void)
{
    static const char *const names[OKP_HSL_BANDS] = {"red", "orange", "yellow", "green", "aqua", "blue", "purple", "magenta"};
    okp_params p = look_params(OKP_LOOK_LINEAR);
    double us[OKP_HSL_BANDS];
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        double weight;
        us[band] = band_position(band, &weight);
        CHECK(weight > 0.99); /* the sweep passes through every band centre */
    }
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        const double u = us[band];
        double a[3], b[3];
        char what[32];
        patch(&p, u, V_PASTEL, a);
        hue_ref = m_hue_deg(a);

        /* Hue: rises with the slider; the ends are about -30 and +30 degrees. */
        snprintf(what, sizeof what, "hsl.h %s", names[band]);
        double turn = sweep(&p, F(hsl_h) + (size_t)band * sizeof(float), -100, 100, 40, u, V_PASTEL, m_hue_from_ref, +1, what);
        CHECK(turn > 50.0 && turn < 62.0);
        /* Saturation: chroma rises with the slider; -100 takes the colour out of the band. */
        snprintf(what, sizeof what, "hsl.s %s", names[band]);
        CHECK(sweep(&p, F(hsl_s) + (size_t)band * sizeof(float), -100, 100, 40, u, V_PASTEL, m_chroma, +1, what) > 0.08);
        okp_params q = p;
        q.hsl_s[band] = -100;
        patch(&q, u, V_PASTEL, b);
        CHECK(m_chroma(b) < 0.02 * m_chroma(a) + 1e-3);
        /* Lightness: rises with the slider. */
        snprintf(what, sizeof what, "hsl.l %s", names[band]);
        CHECK(sweep(&p, F(hsl_l) + (size_t)band * sizeof(float), -100, 100, 40, u, V_PASTEL, m_lightness, +1, what) > 0.2);

        /* A band leaves the opposite side of the hue circle and every grey alone. */
        q = p;
        q.hsl_h[band] = 100, q.hsl_s[band] = 100, q.hsl_l[band] = 100;
        const double far = us[(band + 4) % OKP_HSL_BANDS];
        patch(&p, far, V_PASTEL, a);
        patch(&q, far, V_PASTEL, b);
        for (int c = 0; c < 3; c++) CHECK_NEAR(b[c], a[c], 5e-4);
        patch(&p, 0.5, V_RAMP, a);
        patch(&q, 0.5, V_RAMP, b);
        for (int c = 0; c < 3; c++) CHECK_NEAR(b[c], a[c], 4e-5);
    }
    /* Between two centres both neighbours act, and the effect is continuous along the sweep. */
    okp_params q = p;
    q.hsl_l[1] = 100;
    double mid = 0.5 * (us[1] + us[2]), a[3], b[3], prev = -1, worst = 0;
    patch(&p, mid, V_PASTEL, a);
    patch(&q, mid, V_PASTEL, b);
    CHECK(m_lightness(b) > m_lightness(a) + 0.02 && m_lightness(b) < m_lightness(a) * 1.4);
    q = p;
    for (int i = 0; i < OKP_HSL_BANDS; i++) q.hsl_h[i] = (float)(i % 2 ? 80 : -80), q.hsl_s[i] = (float)(i % 3 ? 40 : -60), q.hsl_l[i] = (float)(i % 2 ? -50 : 50);
    for (double u = 0.02; u < 0.98; u += 0.002) {
        patch(&q, u, V_PASTEL, b);
        double l = m_lightness(b);
        if (prev >= 0 && fabs(l - prev) > worst) worst = fabs(l - prev);
        prev = l;
    }
    CHECK(worst < 0.03); /* no jumps between neighbouring hues */
}

/*
 * Black-and-white mixer (HSL lightness before saturation -100): every band's lightness slider
 * still drives the brightness of its original hue while producing strictly neutral R == G == B
 * pixels, leaving greys alone, and staying invariant to hsl.h, hsl.s and vibrance.
 */
static void test_bw_mixer(void)
{
    static const uint32_t looks[2] = {OKP_LOOK_LINEAR, OKP_LOOK_STANDARD};
    double us[OKP_HSL_BANDS];
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        double weight;
        us[band] = band_position(band, &weight);
        CHECK(weight > 0.99);
    }

    for (int l = 0; l < 2; l++) {
        okp_params base_bw = look_params(looks[l]);
        base_bw.saturation = -100;

        /* Every band's hsl.l monotonically controls brightness of that band's colour in B&W,
         * stays strictly neutral (R == G == B), and leaves the opposite band and greys alone. */
        for (int band = 0; band < OKP_HSL_BANDS; band++) {
            char what[32];
            snprintf(what, sizeof what, "bw hsl.l[%d]", band);
            double delta = sweep(&base_bw, F(hsl_l) + (size_t)band * sizeof(float), -100, 100, 20, us[band], V_PASTEL,
                                 m_lightness, +1, what);
            CHECK(delta > 0.2);

            okp_params hi = base_bw, lo = base_bw;
            hi.hsl_l[band] = 100;
            lo.hsl_l[band] = -100;
            double r_hi[3], r_lo[3], r_base[3];
            patch(&hi, us[band], V_PASTEL, r_hi);
            patch(&lo, us[band], V_PASTEL, r_lo);
            CHECK(r_hi[0] == r_hi[1] && r_hi[1] == r_hi[2]);
            CHECK(r_lo[0] == r_lo[1] && r_lo[1] == r_lo[2]);
            CHECK(r_hi[0] > r_lo[0] + 0.15);

            /* Opposite band and mid-grey are unaffected. */
            const double far = us[(band + 4) % OKP_HSL_BANDS];
            patch(&base_bw, far, V_PASTEL, r_base);
            patch(&hi, far, V_PASTEL, r_hi);
            CHECK(r_hi[0] == r_hi[1] && r_hi[1] == r_hi[2]);
            CHECK_NEAR(r_hi[0], r_base[0], 5e-4);
            patch(&base_bw, 0.5, V_RAMP, r_base);
            patch(&hi, 0.5, V_RAMP, r_hi);
            CHECK(r_hi[0] == r_hi[1] && r_hi[1] == r_hi[2]);
            CHECK_NEAR(r_hi[0], r_base[0], 4e-5);
        }

        /* With saturation = -100, hsl.h, hsl.s and vibrance must NOT alter the B&W mix or break
         * exact neutrality (hsl.l uses the original hue and chroma before saturation zeroes them). */
        okp_params mix_a = base_bw, mix_b = base_bw;
        for (int b = 0; b < OKP_HSL_BANDS; b++) {
            mix_a.hsl_l[b] = (float)(b % 2 ? 80 : -70);
            mix_b.hsl_l[b] = mix_a.hsl_l[b];
            mix_b.hsl_h[b] = (float)(b % 2 ? -90 : 90);
            mix_b.hsl_s[b] = (float)(b % 2 ? 100 : -100);
        }
        mix_b.vibrance = 100;
        for (int i = 1; i < 20; i++) {
            double a[3], b[3];
            patch(&mix_a, i / 20.0, V_SWEEP, a);
            patch(&mix_b, i / 20.0, V_SWEEP, b);
            CHECK(a[0] == a[1] && a[1] == a[2]);
            CHECK(b[0] == b[1] && b[1] == b[2]);
            CHECK(a[0] == b[0]);
            patch(&mix_a, i / 20.0, V_PASTEL, a);
            patch(&mix_b, i / 20.0, V_PASTEL, b);
            CHECK(a[0] == a[1] && a[1] == a[2]);
            CHECK(b[0] == b[1] && b[1] == b[2]);
            CHECK(a[0] == b[0]);
        }
    }
}

/*
 * HSL hue wrap across the 0 / 2*pi seam (between magenta 328.36 deg and red 29.23 deg) and
 * near-neutral stability: no discontinuity at b = 0, clean hue rotation across 0 deg, and
 * smooth fade-out as chroma approaches zero (with exact neutrals staying bit-exact grey).
 */
static void test_hsl_wrap_and_near_neutrals(void)
{
    okp_params p = look_params(OKP_LOOK_LINEAR);
    okp__colour *c = malloc(sizeof *c);

    /* 1. Direct kernel continuity right across the Oklab 0 / 360 deg seam (a > 0, b crosses 0)
     * with opposing sliders on magenta (band 7) and red (band 0). */
    p.hsl_h[7] = 100, p.hsl_h[0] = -100;
    p.hsl_s[7] = 80, p.hsl_s[0] = -80;
    p.hsl_l[7] = 100, p.hsl_l[0] = -100;
    CHECK_EQ_INT(okp__colour_build(c, &p), 0);

    static const double angles_deg[7] = {-1.0, -0.1, -1e-4, 0.0, 1e-4, 0.1, 1.0};
    double prev_rgb[3] = {0, 0, 0};
    for (int i = 0; i < 7; i++) {
        double h = angles_deg[i] * 3.14159265358979323846 / 180.0;
        double lab[3] = {0.65, 0.08 * cos(h), 0.08 * sin(h)}, work[3];
        okp__oklab_to_work(lab, work);
        float r = (float)work[0], g = (float)work[1], b = (float)work[2];
        okp__k_colour(c, &r, &g, &b, 1);
        if (i > 0) {
            double maxd = fmax(fabs(r - prev_rgb[0]), fmax(fabs(g - prev_rgb[1]), fabs(b - prev_rgb[2])));
            double bound = 0.03 * fabs(angles_deg[i] - angles_deg[i - 1]) + 1e-4;
            CHECK(maxd < bound);
        }
        prev_rgb[0] = r, prev_rgb[1] = g, prev_rgb[2] = b;
    }

    /* 2. Hue rotation wraps cleanly across 0 / 360 deg for both magenta (+100 -> ~358 deg) and
     * red (-100 -> ~359 deg) through full okp_render. */
    double w_red, w_mag;
    double u_red = band_position(0, &w_red), u_mag = band_position(7, &w_mag);
    CHECK(w_red > 0.99 && w_mag > 0.99);
    {
        okp_params base_p = look_params(OKP_LOOK_LINEAR), q;
        double a[3], b[3];
        patch(&base_p, u_mag, V_PASTEL, a);
        q = base_p;
        q.hsl_h[7] = 100;
        patch(&q, u_mag, V_PASTEL, b);
        double dh = m_hue_deg(b) - m_hue_deg(a);
        dh -= 360.0 * floor((dh + 180.0) / 360.0);
        CHECK(dh > 24.0 && dh < 32.0);
        CHECK_NEAR(m_chroma(b), m_chroma(a), 0.02);

        patch(&base_p, u_red, V_PASTEL, a);
        q = base_p;
        q.hsl_h[0] = -100;
        patch(&q, u_red, V_PASTEL, b);
        dh = m_hue_deg(b) - m_hue_deg(a);
        dh -= 360.0 * floor((dh + 180.0) / 360.0);
        CHECK(dh < -24.0 && dh > -32.0);
        CHECK_NEAR(m_chroma(b), m_chroma(a), 0.02);
    }

    /* 3. Near-neutral stability: exact neutral stays bit-exact grey; tiny chromas fade lightness
     * smoothly with C^2 / (C^2 + 0.04^2) and show no discontinuity near C = 0 across any hue. */
    p = look_params(OKP_LOOK_LINEAR);
    p.saturation = 100, p.vibrance = 100;
    for (int k = 0; k < OKP_HSL_BANDS; k++) {
        p.hsl_h[k] = (float)(k % 2 ? 100 : -100);
        p.hsl_s[k] = 100;
        p.hsl_l[k] = (float)(k % 2 ? 100 : -100);
    }
    CHECK_EQ_INT(okp__colour_build(c, &p), 0);
    {
        float g0 = 0.25f, r = g0, g = g0, b = g0;
        okp__k_colour(c, &r, &g, &b, 1);
        CHECK(r == g && g == b);
        CHECK_NEAR(r, g0, 1e-6);

        static const double chromas[5] = {1e-6, 1e-4, 0.002, 0.005, 0.01};
        static const double hues[6] = {0.0, 0.5, 1.5, 3.14159265, 4.7, 6.28};
        for (int ci = 0; ci < 5; ci++) {
            double max_dL = 0, max_out_c = 0;
            for (int hi = 0; hi < 6; hi++) {
                double lab_in[3] = {0.6, chromas[ci] * cos(hues[hi]), chromas[ci] * sin(hues[hi])}, work[3], lab_out[3];
                okp__oklab_to_work(lab_in, work);
                float rr = (float)work[0], gg = (float)work[1], bb = (float)work[2];
                okp__k_colour(c, &rr, &gg, &bb, 1);
                double outw[3] = {rr, gg, bb};
                okp__work_to_oklab(outw, lab_out);
                double dL = fabs(lab_out[0] - 0.6);
                double oc = hypot(lab_out[1], lab_out[2]);
                if (dL > max_dL) max_dL = dL;
                if (oc > max_out_c) max_out_c = oc;
            }
            /* Lightness delta bounded by 0.6 * 0.4 * C^2 / (C^2 + 0.04^2) + float slack. */
            const double c2 = chromas[ci] * chromas[ci];
            const double bound_dL = 0.6 * 0.4 * (c2 / (c2 + 0.04 * 0.04)) + 1e-4;
            CHECK(max_dL <= bound_dL);
            /* Chroma at most 2 (hsl.s +100) * 2 (vib +100) * 2 (sat +100) = 8x input chroma. */
            CHECK(max_out_c <= 8.05 * chromas[ci] + 1e-5);
        }
    }
    free(c);
}

/*
 * Exposure + hue/saturation interactions: in linear look, non-clipping exposure changes preserve
 * Oklab hue across saturation, vibrance and HSL adjustments; exposure remains monotonic with
 * colour sliders active; overexposure + saturation -100 + HSL lightness stays strictly neutral.
 */
static void test_exposure_colour_interactions(void)
{
    double us[OKP_HSL_BANDS];
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        double weight;
        us[band] = band_position(band, &weight);
        CHECK(weight > 0.99);
    }

    /* 1. Non-clipping exposure changes (-2 EV to 0 EV) keep Oklab hue stable with saturation,
     * vibrance and HSL hue/sat active. */
    okp_params p = look_params(OKP_LOOK_LINEAR);
    p.saturation = 30;
    p.vibrance = 40;
    for (int b = 0; b < OKP_HSL_BANDS; b++) {
        p.hsl_h[b] = (float)(b % 2 ? 35 : -35);
        p.hsl_s[b] = (float)(b % 2 ? 20 : -20);
    }
    for (int band = 0; band < OKP_HSL_BANDS; band++) {
        double ref[3], cur[3];
        p.exposure = -1.0f;
        patch(&p, us[band], V_PASTEL, ref);
        const double h0 = m_hue_deg(ref);
        static const float evs[3] = {-2.0f, -1.5f, -0.5f};
        double prev_luma = -1.0;
        for (int ei = 0; ei < 3; ei++) {
            p.exposure = evs[ei];
            patch(&p, us[band], V_PASTEL, cur);
            double dh = m_hue_deg(cur) - h0;
            dh -= 360.0 * floor((dh + 180.0) / 360.0);
            CHECK(fabs(dh) < 0.75);
            double lum = m_luma(cur);
            CHECK(lum > prev_luma);
            prev_luma = lum;
        }
    }

    /* 2. Overexposure (+2.5 EV and +4.0 EV) with saturation -100 + HSL lightness B&W mixer stays
     * strictly neutral (R == G == B) and monotonic with exposure on saturated and HDR patches. */
    p = look_params(OKP_LOOK_LINEAR);
    p.saturation = -100;
    for (int b = 0; b < OKP_HSL_BANDS; b++) p.hsl_l[b] = (float)(b % 2 ? 100 : -100);
    CHECK(sweep(&p, F(exposure), -3, 4, 28, U_SKIN, V_PATCH, m_luma, +1, "exposure+bw") > 0.5);
    static const float hot_ev[2] = {2.5f, 4.0f};
    for (int ei = 0; ei < 2; ei++) {
        p.exposure = hot_ev[ei];
        for (int i = 1; i < 10; i++) {
            double rgb[3];
            patch(&p, i / 10.0, V_SWEEP, rgb);
            CHECK(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
            CHECK(rgb[0] >= 0.0 && rgb[0] <= 1.0);
            patch(&p, i / 10.0, V_HIRAMP, rgb);
            CHECK(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
            CHECK(rgb[0] >= 0.0 && rgb[0] <= 1.0);
        }
    }
}

int main(void)
{
    okp_err err;
    ctx = okp_ctx_new(NULL);
    if (okp_open_synthetic(ctx, 960, 640, &img, &err) != OKP_OK ||
        okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err) != OKP_OK) {
        fprintf(stderr, "cannot build the chart: %s\n", err.msg);
        return 1;
    }
    RUN(test_ranges);
    RUN(test_exposure);
    RUN(test_tone_sliders);
    RUN(test_contrast);
    RUN(test_looks);
    RUN(test_curves);
    RUN(test_white_balance);
    RUN(test_saturation_vibrance);
    RUN(test_hsl);
    RUN(test_bw_mixer);
    RUN(test_hsl_wrap_and_near_neutrals);
    RUN(test_exposure_colour_interactions);
    okp_base_free(base);
    okp_close(img);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
