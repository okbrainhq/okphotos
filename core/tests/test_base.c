/*
 * test_base.c - the base image of RAW files (WP-A4): stage kernels 2, 3, 4 and 6 against
 * hand-computed values and independent reference formulas, the rectangle driver, the preview
 * scales, the scale-1 tile cache and okp_render / okp_histogram on real (file-backed) bases.
 * Synthetic input only (base_build.h); the sample tests are core/tests/basecheck.
 *
 * The tolerances, stated once:
 *   EXACT      bit-identical: tiles against the whole image, flat fields, neutrals where the
 *              code promises them, renders from tiles against renders from the whole image
 *   REF_TOL    1e-5 absolute (values of order 1): the float32 pipeline against the same
 *              formulas evaluated in double precision by this file
 *   SCALE_TOL  scale 2 against the box-reduced scale 1 on a smooth scene: see
 *              test_scale_consistency
 */
#include "okp_test.h"

#include "base_build.h"

#include "base/base.h"
#include "decode/decode.h"
#include "pipeline/stages.h"
#include "profile/profile.h"

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#define REF_TOL 1e-5
#define RCD_SMOOTH_TOL 5e-4 /* RCD against Malvar-He-Cutler's filters on a smooth scene: test_pipeline_reference */
#define RCD_BORDER_TOL 5e-3 /* the same where the base touches the mirrored edge of the CFA */

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}
static float rndf(void) /* 0 .. 1 */
{
    return (float)(rnd() & 0xFFFFFF) / 16777216.0f;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 2                                                                                   */
/* ---------------------------------------------------------------------------------------- */

static void test_linearize(void)
{
    const uint16_t raw[5] = {512, 1024, 16383, 0, 600};
    float out[5];
    okp__lin_row row = {{512.0f, 256.0f}, {1.0f / 1000.0f, 1.0f / 2000.0f}, 0.0f, NULL, NULL, 0, 0};
    okp__k_linearize(raw, out, 5, &row);
    CHECK(out[0] == 0.0f);
    CHECK_NEAR(out[1], (1024.0 - 256.0) / 2000.0, 1e-7);
    CHECK_NEAR(out[2], (16383.0 - 512.0) / 1000.0, 1e-5);
    CHECK_NEAR(out[3], -256.0 / 2000.0, 1e-7); /* below black stays negative */
    CHECK_NEAR(out[4], 88.0 / 1000.0, 1e-7);
    /* black and scale follow the parity of the STORED column, not of the index. */
    row.x0 = 7;
    okp__k_linearize(raw, out, 5, &row);
    CHECK_NEAR(out[0], (512.0 - 256.0) / 2000.0, 1e-7);
    CHECK_NEAR(out[1], (1024.0 - 512.0) / 1000.0, 1e-7);
    /* An even and an odd count, one element. */
    okp__k_linearize(raw, out, 1, &row);
    CHECK_NEAR(out[0], 256.0 / 2000.0, 1e-7);

    /* LinearizationTable: codes past the end take the last entry (DNG 1.4). */
    const uint16_t table[4] = {0, 100, 400, 900};
    const uint16_t codes[4] = {1, 3, 9, 0};
    okp__lin_row trow = {{0.0f, 0.0f}, {1.0f / 1000.0f, 1.0f / 1000.0f}, 0.0f, NULL, table, 4, 0};
    okp__k_linearize(codes, out, 4, &trow);
    CHECK_NEAR(out[0], 0.1, 1e-7);
    CHECK_NEAR(out[1], 0.9, 1e-7);
    CHECK_NEAR(out[2], 0.9, 1e-7);
    CHECK(out[3] == 0.0f);

    /* BlackLevelDeltaH (per column) and DeltaV (per row) add to the black level. */
    const float dh[3] = {1.0f, 2.0f, 3.0f};
    const uint16_t flat[3] = {110, 110, 110};
    okp__lin_row drow = {{100.0f, 100.0f}, {0.5f, 0.5f}, 5.0f, dh, NULL, 0, 0};
    okp__k_linearize(flat, out, 3, &drow);
    CHECK_NEAR(out[0], (110.0 - 100 - 5 - 1) * 0.5, 1e-6);
    CHECK_NEAR(out[1], (110.0 - 100 - 5 - 2) * 0.5, 1e-6);
    CHECK_NEAR(out[2], (110.0 - 100 - 5 - 3) * 0.5, 1e-6);
}

static void test_mirror_index(void)
{
    CHECK_EQ_INT(okp__mirror_index(-1, 0, 10), 1);
    CHECK_EQ_INT(okp__mirror_index(-3, 0, 10), 3);
    CHECK_EQ_INT(okp__mirror_index(10, 0, 10), 8);
    CHECK_EQ_INT(okp__mirror_index(12, 0, 10), 6);
    CHECK_EQ_INT(okp__mirror_index(5, 0, 10), 5);
    CHECK_EQ_INT(okp__mirror_index(3, 4, 10), 5);
    CHECK_EQ_INT(okp__mirror_index(11, 4, 10), 7);
    CHECK_EQ_INT(okp__mirror_index(-7, 0, 1), 0);
    CHECK_EQ_INT(okp__mirror_index(-1, 0, 2), 1);
    CHECK_EQ_INT(okp__mirror_index(2, 0, 2), 0);
    CHECK_EQ_INT(okp__mirror_index(3, 0, 2), 1);
    /* Inside the range for every size, and the Bayer phase (parity of the distance) is kept. */
    for (int64_t n = 2; n <= 9; n++)
        for (int64_t i = -40; i <= 40; i++) {
            const int64_t m = okp__mirror_index(i, 3, 3 + n);
            CHECK(m >= 3 && m < 3 + n);
            CHECK(((m - i) & 1) == 0);
        }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 3                                                                                   */
/* ---------------------------------------------------------------------------------------- */

static okp__pregain make_pregain(float wr, float wg, float wb, float clip)
{
    okp__pregain pg;
    const float w[3] = {wr, wg, wb};
    pg.white_out = 0.0f;
    for (int c = 0; c < 3; c++) {
        pg.wb[c] = w[c];
        pg.clip[c] = clip;
        pg.knee[c] = OKP__HL_KNEE * clip;
        pg.knee_inv[c] = 1.0f / (pg.clip[c] - pg.knee[c]);
        if (pg.clip[c] * pg.wb[c] > pg.white_out) pg.white_out = pg.clip[c] * pg.wb[c];
    }
    return pg;
}

/* Colour of the site at (x, y) of a row triple, for a row whose red/blue colour is `rc` and
 * whose first site is green or not. Rows above and below have the other colour and phase. */
static int tri_colour(int x, int dy, int first_is_g, int rc)
{
    const int g = ((x & 1) == 0) == (first_is_g != 0);
    if ((dy & 1) == 0) return g ? OKP__CFA_G : rc;
    return g ? (rc == OKP__CFA_R ? OKP__CFA_B : OKP__CFA_R) : OKP__CFA_G;
}

#define TRI_N 12
/* Runs the kernel on a field that is constant per colour: lin[c] in, out[c] out. Two
 * consecutive rows are processed (one holds red, the other blue). All sites of one colour must
 * agree exactly; returns 0 if they do not. */
static int pregain_flat(const okp__pregain *pg, const float lin[3], int first_is_g, int rc, float out[3])
{
    float rows[4][TRI_N + 2], res[TRI_N];
    for (int dy = -1; dy <= 2; dy++)
        for (int x = -1; x <= TRI_N; x++) rows[dy + 1][x + 1] = lin[tri_colour(x, dy, first_is_g, rc)];
    int have[3] = {0, 0, 0}, same = 1;
    for (int row = 0; row < 2; row++) {
        const int fg = row ? !first_is_g : first_is_g;
        const int colour = row ? (rc == OKP__CFA_R ? OKP__CFA_B : OKP__CFA_R) : rc;
        okp__k_pregain(rows[row] + 1, rows[row + 1] + 1, rows[row + 2] + 1, res, TRI_N, fg, colour, pg);
        for (int x = 0; x < TRI_N; x++) {
            const int c = tri_colour(x, row, first_is_g, rc);
            if (have[c] && out[c] != res[x]) same = 0;
            out[c] = res[x];
            have[c] = 1;
        }
    }
    return same && have[0] && have[1] && have[2];
}

static void test_white_balance(void)
{
    /* Below the knee stage 3 is the plain multiply, exactly, for every phase. */
    okp__pregain pg = make_pregain(2.25f, 1.0f, 1.625f, 1.0f);
    for (int phase = 0; phase < 4; phase++) {
        const int first_is_g = phase & 1, rc = phase & 2 ? OKP__CFA_B : OKP__CFA_R;
        float rows[3][34], res[32];
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 34; i++) rows[j][i] = rndf() * 0.9f - 0.02f; /* -0.02 .. 0.88 < knee */
        okp__k_pregain(rows[0] + 1, rows[1] + 1, rows[2] + 1, res, 32, first_is_g, rc, &pg);
        for (int x = 0; x < 32; x++) CHECK(res[x] == rows[1][x + 1] * pg.wb[tri_colour(x, 0, first_is_g, rc)]);
    }
}

/* A neutral subject of white-balanced level n on a sensor whose photosites saturate at `sat`. */
static void neutral_levels(const okp__pregain *pg, double n, double sat, float lin[3])
{
    for (int c = 0; c < 3; c++) {
        double l = n / pg->wb[c];
        lin[c] = (float)(l < sat ? l : sat);
    }
}

static void check_neutral_sweep(const okp__pregain *pg, double sat)
{
    /* The clip points of the three colours after white balance, lowest and highest. */
    double first_clip = 1e9, last_knee = 0.0;
    for (int c = 0; c < 3; c++) {
        if (pg->clip[c] * pg->wb[c] < first_clip) first_clip = pg->clip[c] * pg->wb[c];
        if (pg->knee[c] * pg->wb[c] > last_knee) last_knee = pg->knee[c] * pg->wb[c];
    }
    double prev = 0.0;
    int recovered = 0, blown = 0;
    for (double n = 0.05; n < 8.0; n *= 1.013) {
        for (int phase = 0; phase < 4; phase++) {
            float lin[3], out[3];
            neutral_levels(pg, n, sat, lin);
            CHECK(pregain_flat(pg, lin, phase & 1, phase & 2 ? OKP__CFA_B : OKP__CFA_R, out));
            const double r = out[0], g = out[1], b = out[2];
            /* Neutral within float rounding at every exposure, and never magenta. */
            CHECK_NEAR(r, g, 4e-6 * g);
            CHECK_NEAR(b, g, 4e-6 * g);
            CHECK(g >= (r < b ? r : b) * (1.0 - 4e-6));
            CHECK(g <= pg->white_out);
            if (n <= last_knee) {
                /* While one colour still measures, the level is the true one: also above the
                 * clip point of the others. This is the recovered headroom. */
                CHECK_NEAR(g, n, 4e-6 * n);
                if (n > first_clip * 1.02) recovered++;
            }
            if (n >= pg->white_out) {
                /* Everything clipped: exactly white, bit for bit. */
                CHECK(out[0] == pg->white_out && out[1] == pg->white_out && out[2] == pg->white_out);
                blown++;
            }
            if (phase == 0) {
                CHECK(g >= prev * (1.0 - 1e-6)); /* brighter subject, never a darker picture */
                prev = g;
            }
        }
    }
    CHECK(recovered > 10);
    CHECK(blown > 10);
}

static void test_highlight_neutral(void)
{
    /* Leica Q2 like: clips at the white level. Daylight and tungsten multipliers. */
    okp__pregain q2 = make_pregain(2.093f, 1.0f, 1.772f, 1.0f);
    check_neutral_sweep(&q2, 1.0);
    okp__pregain tung = make_pregain(1.21f, 1.0f, 2.95f, 1.0f);
    check_neutral_sweep(&tung, 1.0);
    /* Sony like: linear_max 15360 of 16383 (clip 0.9355), the photosites really saturate near
     * the white level, and ARW2 values go a little above it. */
    okp__pregain sony = make_pregain(2.503f, 1.0f, 1.562f, (15360.0f - 512.0f) / (16383.0f - 512.0f));
    check_neutral_sweep(&sony, 0.9993);
    check_neutral_sweep(&sony, 1.0154);
    check_neutral_sweep(&sony, (double)sony.clip[0]); /* saturating exactly where the profile says */
    /* A multiplier below 1 (the green one is not the smallest). */
    okp__pregain odd = make_pregain(0.8f, 1.0f, 1.9f, 1.0f);
    check_neutral_sweep(&odd, 1.0);

    /* Without the rule this is what a blown patch would be: the colour of the multipliers. */
    float lin[3] = {1.0f, 1.0f, 1.0f}, out[3];
    CHECK(q2.wb[0] * lin[0] > 1.5f * q2.wb[1] * lin[1]); /* magenta if left alone */
    CHECK(pregain_flat(&q2, lin, 0, OKP__CFA_R, out));
    CHECK(out[0] == out[1] && out[1] == out[2] && out[0] == q2.white_out);
}

static void test_highlight_colour(void)
{
    okp__pregain pg = make_pregain(2.0f, 1.0f, 1.5f, 1.0f);
    float out[3];
    for (int phase = 0; phase < 4; phase++) {
        const int fg = phase & 1, rc = phase & 2 ? OKP__CFA_B : OKP__CFA_R;
        /* A saturated red far above the green clip point, no colour near its own clip level:
         * measured data, returned untouched. */
        const float red[3] = {0.85f, 0.10f, 0.05f};
        CHECK(pregain_flat(&pg, red, fg, rc, out));
        CHECK(out[0] == 0.85f * 2.0f && out[1] == 0.10f && out[2] == 0.05f * 1.5f);
        /* The same red with the red channel clipped: a clipped site is only ever raised, and
         * the dark channels say nothing higher, so it stays where it clipped. */
        const float redclip[3] = {1.0f, 0.10f, 0.05f};
        CHECK(pregain_flat(&pg, redclip, fg, rc, out));
        CHECK(out[0] == 2.0f && out[1] == 0.10f && out[2] == 0.05f * 1.5f);
        /* Green clipped under brighter red and blue (the magenta case): green is rebuilt to
         * the mean of the two unclipped colours. */
        const float mag[3] = {0.45f, 1.0f, 0.8f}; /* white balanced: 0.9, 1.0 (clipped), 1.2 */
        CHECK(pregain_flat(&pg, mag, fg, rc, out));
        CHECK_NEAR(out[1], 0.5 * (0.9 + 1.2), 1e-6);
        CHECK(out[0] == 0.9f && out[2] == 0.8f * 1.5f);
        CHECK(out[1] >= (out[0] < out[2] ? out[0] : out[2]));
        /* A blown sky: green and blue clipped, red still measuring. Green becomes the mean of
         * red and the blue clip level: a lighter blue, not magenta, not cyan. */
        const float sky[3] = {0.5f, 1.0f, 1.0f}; /* 1.0, 1.0 (clipped), 1.5 (clipped) */
        CHECK(pregain_flat(&pg, sky, fg, rc, out));
        CHECK(out[0] == 1.0f && out[1] == 1.25f && out[2] == 1.5f);
        /* A skin tone far into clipping: green and red clipped, blue still measuring. Green
         * is the mean of the red clip level and blue: no pink (green dropping to blue), no
         * yellow (green jumping to red). */
        const float skin[3] = {1.0f, 1.0f, 0.8f}; /* 2.0 (clipped), 1.0 (clipped), 1.2 */
        CHECK(pregain_flat(&pg, skin, fg, rc, out));
        CHECK(out[0] == 2.0f && out[1] == 1.6f && out[2] == 1.2f);
    }
    /* Monotone: a skin-coloured ramp (1 : 0.75 : 0.6) into clipping never gets darker or
     * less green as it gets brighter, through every clip point (this is the ramp of the
     * golden chart; an estimator that drops a channel when it clips shows a pink band). */
    float prev[3] = {0.0f, 0.0f, 0.0f};
    for (double v = 0.1; v < 4.0; v *= 1.01) {
        float lin[3];
        const double level[3] = {v, 0.75 * v, 0.6 * v};
        for (int c = 0; c < 3; c++) lin[c] = (float)(level[c] / pg.wb[c] < 1.0 ? level[c] / pg.wb[c] : 1.0);
        CHECK(pregain_flat(&pg, lin, 0, OKP__CFA_R, out));
        for (int c = 0; c < 3; c++) CHECK(out[c] >= prev[c] * (1.0f - 1e-6f));
        CHECK(out[1] >= (out[0] < out[2] ? out[0] : out[2]) * (1.0f - 1e-6f)); /* never magenta */
        CHECK(out[1] <= (out[0] > out[2] ? out[0] : out[2]) * (1.0f + 1e-6f)); /* never green   */
        memcpy(prev, out, sizeof prev);
    }
    CHECK(prev[0] == pg.white_out && prev[1] == pg.white_out && prev[2] == pg.white_out);
    /* The hand-over is continuous: sweeping green through its knee and clip level moves the
     * output by no more than a small step at a time. */
    float last = -1.0f;
    for (float g = 0.80f; g <= 1.05f; g += 0.0005f) {
        const float lin[3] = {0.6f, g, 0.9f};
        CHECK(pregain_flat(&pg, lin, 0, OKP__CFA_R, out));
        if (last >= 0.0f) CHECK(fabsf(out[1] - last) < 0.004f);
        last = out[1];
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 4                                                                                   */
/* ---------------------------------------------------------------------------------------- */

/* The 5 x 5 filters of Malvar, He and Cutler (2004), figure 2, as printed: integer
 * coefficients over 8. The kernel is coded as "bilinear plus corrections of differences";
 * this table is the independent statement of the same filters. */
static const double MHC_G[5][5] = {{0, 0, -1, 0, 0}, {0, 0, 2, 0, 0}, {-1, 2, 4, 2, -1}, {0, 0, 2, 0, 0}, {0, 0, -1, 0, 0}};
static const double MHC_H[5][5] = {{0, 0, 0.5, 0, 0}, {0, -1, 0, -1, 0}, {-1, 4, 5, 4, -1}, {0, -1, 0, -1, 0}, {0, 0, 0.5, 0, 0}};
static const double MHC_D[5][5] = {{0, 0, -1.5, 0, 0}, {0, 2, 0, 2, 0}, {-1.5, 0, 6, 0, -1.5}, {0, 2, 0, 2, 0}, {0, 0, -1.5, 0, 0}};

typedef double (*site_fn)(void *ctx, int64_t x, int64_t y);

static double mhc_mask(const double k[5][5], int transpose, site_fn at, void *ctx, int64_t x, int64_t y)
{
    double s = 0.0;
    for (int j = -2; j <= 2; j++)
        for (int i = -2; i <= 2; i++) s += (transpose ? k[i + 2][j + 2] : k[j + 2][i + 2]) * at(ctx, x + i, y + j);
    return s / 8.0;
}

/* Reference demosaic of one site. colour(x, y) is the CFA colour; `at` the white-balanced CFA. */
static void mhc_reference(site_fn at, void *ctx, int (*colour)(void *, int64_t, int64_t), int64_t x, int64_t y,
                          double rgb[3])
{
    const int c = colour(ctx, x, y);
    if (c == OKP__CFA_G) {
        const int rc = colour(ctx, x + 1, y); /* the colour to the left and right */
        rgb[1] = at(ctx, x, y);
        rgb[rc] = mhc_mask(MHC_H, 0, at, ctx, x, y);
        rgb[2 - rc] = mhc_mask(MHC_H, 1, at, ctx, x, y);
    } else {
        rgb[c] = at(ctx, x, y);
        rgb[1] = mhc_mask(MHC_G, 0, at, ctx, x, y);
        rgb[2 - c] = mhc_mask(MHC_D, 0, at, ctx, x, y);
    }
}

typedef struct patch {
    float v[5][36];
    int   first_is_g, rc;
} patch;

static double patch_at(void *ctx, int64_t x, int64_t y)
{
    return ((patch *)ctx)->v[y + 2][x + 2];
}
static int patch_colour(void *ctx, int64_t x, int64_t y)
{
    const patch *p = ctx;
    return tri_colour((int)(x & 1), (int)(y & 1), p->first_is_g, p->rc);
}

static void test_mhc_kernel(void)
{
    for (int phase = 0; phase < 4; phase++) {
        patch p;
        p.first_is_g = phase & 1;
        p.rc = phase & 2 ? OKP__CFA_B : OKP__CFA_R;
        float rgb[32 * 3];

        /* Random data against the published filters. */
        for (int j = 0; j < 5; j++)
            for (int i = 0; i < 36; i++) p.v[j][i] = rndf() * 2.0f - 0.25f;
        okp__k_mhc(p.v[0] + 2, p.v[1] + 2, p.v[2] + 2, p.v[3] + 2, p.v[4] + 2, rgb, 32, p.first_is_g, p.rc);
        for (int x = 0; x < 32; x++) {
            double want[3];
            mhc_reference(patch_at, &p, patch_colour, x, 0, want);
            for (int c = 0; c < 3; c++) CHECK_NEAR(rgb[3 * x + c], want[c], 2e-6);
            /* The measured colour of a site passes through untouched. */
            CHECK(rgb[3 * x + tri_colour(x, 0, p.first_is_g, p.rc)] == p.v[2][x + 2]);
        }

        /* A field that is constant per colour stays exactly constant (awkward values on
         * purpose: 5 * v or 12 * v would round). */
        const float flat[3] = {0.1f, 1.0f / 3.0f, 0.7f};
        for (int j = 0; j < 5; j++)
            for (int i = 0; i < 36; i++) p.v[j][i] = flat[tri_colour(i - 2, j - 2, p.first_is_g, p.rc)];
        okp__k_mhc(p.v[0] + 2, p.v[1] + 2, p.v[2] + 2, p.v[3] + 2, p.v[4] + 2, rgb, 32, p.first_is_g, p.rc);
        for (int x = 0; x < 32; x++)
            CHECK(rgb[3 * x] == flat[0] && rgb[3 * x + 1] == flat[1] && rgb[3 * x + 2] == flat[2]);

        /* A neutral linear ramp is reproduced exactly: every filter has unit gain and no
         * first-order error. (Dyadic values, so the arithmetic is exact.) */
        for (int j = 0; j < 5; j++)
            for (int i = 0; i < 36; i++) p.v[j][i] = 0.25f + 0.015625f * (float)i + 0.03125f * (float)j;
        okp__k_mhc(p.v[0] + 2, p.v[1] + 2, p.v[2] + 2, p.v[3] + 2, p.v[4] + 2, rgb, 32, p.first_is_g, p.rc);
        for (int x = 0; x < 32; x++) {
            const float want = 0.25f + 0.015625f * (float)(x + 2) + 0.03125f * 2.0f;
            CHECK(rgb[3 * x] == want && rgb[3 * x + 1] == want && rgb[3 * x + 2] == want);
        }
    }
    /* Odd widths and a width of one. */
    patch p;
    p.first_is_g = 1;
    p.rc = OKP__CFA_R;
    for (int j = 0; j < 5; j++)
        for (int i = 0; i < 36; i++) p.v[j][i] = rndf();
    for (int n = 1; n <= 5; n++) {
        float rgb[5 * 3 + 3];
        rgb[3 * n] = 12345.0f;
        okp__k_mhc(p.v[0] + 2, p.v[1] + 2, p.v[2] + 2, p.v[3] + 2, p.v[4] + 2, rgb, (size_t)n, 1, OKP__CFA_R);
        CHECK(rgb[3 * n] == 12345.0f); /* nothing past n pixels */
        double want[3];
        mhc_reference(patch_at, &p, patch_colour, n - 1, 0, want);
        CHECK_NEAR(rgb[3 * (n - 1) + 1], want[1], 2e-6);
    }
}

static void test_bin_kernels(void)
{
    /* One Bayer quad per output pixel: red 1, greens 2 and 4, blue 8 -> (1, 3, 8), whatever
     * the phase. */
    for (int phase = 0; phase < 4; phase++) {
        const int first_is_g = phase & 1, rc = phase & 2 ? OKP__CFA_B : OKP__CFA_R;
        float row0[16], row1[16], rgb[8 * 3 + 1];
        const float val[3] = {1.0f, 0.0f, 8.0f};
        for (int x = 0; x < 16; x++) {
            const int c0 = tri_colour(x, 0, first_is_g, rc), c1 = tri_colour(x, 1, first_is_g, rc);
            row0[x] = c0 == OKP__CFA_G ? 2.0f : val[c0];
            row1[x] = c1 == OKP__CFA_G ? 4.0f : val[c1];
        }
        rgb[24] = 777.0f;
        okp__k_bin2(row0, row1, rgb, 8, first_is_g, rc);
        for (int j = 0; j < 8; j++) CHECK(rgb[3 * j] == 1.0f && rgb[3 * j + 1] == 3.0f && rgb[3 * j + 2] == 8.0f);
        CHECK(rgb[24] == 777.0f);
        /* Position matters, not just the multiset: a ramp along the row lands in the right quads. */
        for (int x = 0; x < 16; x++) {
            row0[x] = (float)x;
            row1[x] = 100.0f + (float)x;
        }
        okp__k_bin2(row0, row1, rgb, 8, first_is_g, rc);
        for (int j = 0; j < 8; j++) {
            float want[3] = {0, 0, 0};
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    const int c = tri_colour(2 * j + dx, dy, first_is_g, rc);
                    want[c] += (dy ? 100.0f : 0.0f) + (float)(2 * j + dx);
                }
            CHECK(rgb[3 * j] == want[0] && rgb[3 * j + 1] == 0.5f * want[1] && rgb[3 * j + 2] == want[2]);
        }
    }
    /* The box reduction: the mean of each 2 x 2 block of pixels, per channel. */
    float a[10 * 3], b[10 * 3], out[5 * 3 + 1];
    for (int i = 0; i < 30; i++) {
        a[i] = (float)(i * i % 17);
        b[i] = (float)(i * 7 % 13) + 0.5f;
    }
    out[15] = 777.0f;
    okp__k_box2(a, b, out, 5);
    for (int j = 0; j < 5; j++)
        for (int c = 0; c < 3; c++)
            CHECK(out[3 * j + c] == 0.25f * ((a[6 * j + c] + a[6 * j + 3 + c]) + (b[6 * j + c] + b[6 * j + 3 + c])));
    CHECK(out[15] == 777.0f);
    /* Equal values average to exactly themselves, twice over (scale 8), for awkward values. */
    const float v = 2.3409123f;
    for (int i = 0; i < 30; i++) a[i] = b[i] = v;
    okp__k_box2(a, b, out, 5);
    for (int i = 0; i < 15; i++) CHECK(out[i] == v);
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 6                                                                                   */
/* ---------------------------------------------------------------------------------------- */

static void test_cam_to_work_kernel(void)
{
    /* A matrix whose rows sum to 1, in the kernel's form (first and third coefficient). */
    const double full[3][3] = {{1.62, -0.45, -0.17}, {-0.21, 1.39, -0.18}, {0.03, -0.52, 1.49}};
    const float m[3][2] = {{1.62f, -0.17f}, {-0.21f, -0.18f}, {0.03f, 1.49f}};
    float px[64 * 3], in[64 * 3];
    for (int i = 0; i < 64 * 3; i++) in[i] = px[i] = rndf() * 3.0f - 0.5f;
    okp__k_cam_to_work(px, 64, m);
    for (int i = 0; i < 64; i++)
        for (int r = 0; r < 3; r++) {
            const double want = full[r][0] * in[3 * i] + full[r][1] * in[3 * i + 1] + full[r][2] * in[3 * i + 2];
            CHECK_NEAR(px[3 * i + r], want, 2e-6);
        }
    /* Neutrals are returned bit for bit, at any level, negative ones included. */
    const float levels[6] = {0.0f, 1.0f / 3.0f, 0.18f, 1.0f, 2.3456789f, -0.01f};
    float n[6 * 3];
    for (int i = 0; i < 6; i++) n[3 * i] = n[3 * i + 1] = n[3 * i + 2] = levels[i];
    okp__k_cam_to_work(n, 6, m);
    for (int i = 0; i < 6; i++) CHECK(n[3 * i] == levels[i] && n[3 * i + 1] == levels[i] && n[3 * i + 2] == levels[i]);
}

/* ---------------------------------------------------------------------------------------- */
/* Synthetic files                                                                           */
/* ---------------------------------------------------------------------------------------- */

typedef struct tfile {
    uint8_t   *bytes;
    size_t     len;
    okp_ctx   *ctx;
    okp_image *img;
    /* What the file was built from, for the reference formulas. */
    uint16_t  *cfa;
    uint32_t   W, H;
    bb_opts    o;
} tfile;

static int open_cfa(tfile *f, uint16_t *cfa, uint32_t W, uint32_t H, const bb_opts *o, const okp_ctx_opts *copts)
{
    memset(f, 0, sizeof *f);
    f->cfa = cfa;
    f->W = W;
    f->H = H;
    f->o = *o;
    f->bytes = bb_dng(cfa, W, H, o, &f->len);
    f->ctx = okp_ctx_new(copts);
    okp_err err;
    if (!f->bytes || !f->ctx) return -1;
    int rc = okp_open_mem(f->ctx, f->bytes, f->len, &f->img, &err);
    if (rc != OKP_OK) fprintf(stderr, "open: %s\n", err.msg);
    return rc;
}

static void close_file(tfile *f)
{
    okp_close(f->img);
    okp_ctx_free(f->ctx);
    free(f->bytes);
    free(f->cfa);
    memset(f, 0, sizeof *f);
}

/* Geometry of a test file as the DNG tags define it (independent of the container parser):
 * the valid area and the base rectangle in stored raw pixels. */
static void file_geometry(const tfile *f, int64_t area[4], uint32_t rect[4])
{
    area[0] = f->o.has_active ? f->o.active[1] : 0;
    area[1] = f->o.has_active ? f->o.active[0] : 0;
    area[2] = f->o.has_active ? f->o.active[3] : f->W;
    area[3] = f->o.has_active ? f->o.active[2] : f->H;
    rect[0] = (uint32_t)area[0] + (f->o.has_crop ? f->o.crop[0] : 0);
    rect[1] = (uint32_t)area[1] + (f->o.has_crop ? f->o.crop[1] : 0);
    rect[2] = f->o.has_crop ? f->o.crop[2] : (uint32_t)(area[2] - area[0]);
    rect[3] = f->o.has_crop ? f->o.crop[3] : (uint32_t)(area[3] - area[1]);
}

static int file_colour(void *ctx, int64_t x, int64_t y)
{
    const tfile *f = ctx;
    int64_t area[4];
    uint32_t rect[4];
    file_geometry(f, area, rect);
    return f->o.cfa[(((y - area[1]) & 1) << 1) | ((x - area[0]) & 1)];
}

/* A smooth colourful scene, white-balanced level of colour c at raw position (x, y): 0.06 ..
 * 0.62, so no photosite comes near its knee. */
static double scene(int c, double x, double y)
{
    const double u = x / 900.0, v = y / 700.0;
    return 0.34 + 0.18 * sin(6.2831853 * (1.3 * u + 0.7 * v) + 1.7 * c) + 0.10 * cos(6.2831853 * (0.5 * u - 1.9 * v) + 0.9 * c);
}

/* Fills a CFA with the scene for the given options. `gain` scales the scene (above 1 it
 * clips at the white level, like a sensor). Photosites outside the active area get `masked`. */
static uint16_t *scene_cfa(uint32_t W, uint32_t H, const bb_opts *o, double gain, uint16_t masked)
{
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    tfile probe;
    memset(&probe, 0, sizeof probe);
    probe.W = W;
    probe.H = H;
    probe.o = *o;
    int64_t area[4];
    uint32_t rect[4];
    file_geometry(&probe, area, rect);
    const uint32_t top = o->bps >= 16 ? 65535u : (1u << o->bps) - 1;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            if (x < area[0] || x >= area[2] || y < area[1] || y >= area[3]) {
                cfa[(size_t)y * W + x] = masked;
                continue;
            }
            const int c = file_colour(&probe, x, y);
            const int pos = (int)((((y - area[1]) & 1) << 1) | ((x - area[0]) & 1));
            const double neutral = o->has_neutral ? o->neutral[c] / 10000.0 : 1.0;
            double v = o->black[pos] + (o->white - o->black[pos]) * scene(c, x, y) * gain * neutral;
            double lim = o->white < top ? o->white : top;
            if (v > lim) v = lim;
            cfa[(size_t)y * W + x] = (uint16_t)(v + 0.5);
        }
    return cfa;
}

/* The reference pipeline in double precision, from the bytes the file was built from. */
typedef struct refctx {
    const tfile   *f;
    int64_t        area[4];
    uint32_t       rect[4];
    okp__img_color ic;
} refctx;

static double ref_site(void *ctx, int64_t x, int64_t y) /* white-balanced CFA, mirrored borders */
{
    const refctx *r = ctx;
    const tfile *f = r->f;
    /* Mirror about the first / last valid photosite, written out by hand. */
    while (x < r->area[0] || x >= r->area[2]) x = x < r->area[0] ? 2 * r->area[0] - x : 2 * (r->area[2] - 1) - x;
    while (y < r->area[1] || y >= r->area[3]) y = y < r->area[1] ? 2 * r->area[1] - y : 2 * (r->area[3] - 1) - y;
    const int pos = (int)((((y - r->area[1]) & 1) << 1) | ((x - r->area[0]) & 1));
    uint32_t code = f->cfa[(size_t)y * f->W + x];
    if (f->o.lin) code = f->o.lin[code < f->o.lin_n - 1 ? code : f->o.lin_n - 1];
    const double lin = ((double)code - f->o.black[pos]) / ((double)f->o.white - f->o.black[pos]);
    return lin * r->ic.wb_mul[f->o.cfa[pos]];
}

static int ref_colour(void *ctx, int64_t x, int64_t y)
{
    return file_colour((void *)((const refctx *)ctx)->f, x, y);
}

static void ref_init(refctx *r, const tfile *f)
{
    okp_err err;
    r->f = f;
    file_geometry(f, r->area, r->rect);
    CHECK_EQ_INT(okp__img_color_init(&r->ic, f->img, NULL, &err), OKP_OK);
}

static void ref_matrix(const refctx *r, const double cam[3], double out[3])
{
    for (int i = 0; i < 3; i++)
        out[i] = r->ic.cam_to_work[3 * i] * cam[0] + r->ic.cam_to_work[3 * i + 1] * cam[1] + r->ic.cam_to_work[3 * i + 2] * cam[2];
}

/* Base pixel (i, j) at `scale`, by the definitions of base.h. */
static void ref_pixel(refctx *r, uint32_t scale, uint32_t i, uint32_t j, double out[3])
{
    double cam[3] = {0, 0, 0};
    if (scale == 1) {
        mhc_reference(ref_site, r, ref_colour, (int64_t)r->rect[0] + i, (int64_t)r->rect[1] + j, cam);
    } else {
        int count[3] = {0, 0, 0};
        for (uint32_t dy = 0; dy < scale; dy++)
            for (uint32_t dx = 0; dx < scale; dx++) {
                const int64_t x = (int64_t)r->rect[0] + (int64_t)i * scale + dx, y = (int64_t)r->rect[1] + (int64_t)j * scale + dy;
                const int c = ref_colour(r, x, y);
                cam[c] += ref_site(r, x, y);
                count[c]++;
            }
        for (int c = 0; c < 3; c++) cam[c] /= count[c];
    }
    ref_matrix(r, cam, out);
}

static const uint8_t PATTERNS[4][4] = {BB_RGGB, BB_GRBG, BB_GBRG, BB_BGGR};

/* Whole scale-1 image of a file, developed in one rectangle (never through the tile cache). */
static float *develop_whole(const tfile *f, uint32_t scale, uint32_t *w, uint32_t *h, size_t *stride)
{
    okp__develop dv;
    okp_err err;
    if (okp__develop_init(&dv, f->img, 0, &err) != OKP_OK) {
        fprintf(stderr, "develop_init: %s\n", err.msg);
        okp__develop_free(&dv);
        return NULL;
    }
    okp__base_size(f->img->width, f->img->height, scale, w, h);
    *stride = ((size_t)*w * 3 + 15u) & ~(size_t)15u;
    float *px = okp__aligned_alloc(*stride * *h * sizeof(float));
    int rc = okp__develop_rect(&dv, scale, 0, 0, *w, *h, px, *stride, NULL, &err);
    okp__develop_free(&dv);
    if (rc != OKP_OK) {
        fprintf(stderr, "develop_rect: %s\n", err.msg);
        okp__aligned_free(px);
        return NULL;
    }
    return px;
}

static int rows_equal(const float *a, size_t astride, const float *b, size_t bstride, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++)
        if (memcmp(a + (size_t)y * astride, b + (size_t)y * bstride, (size_t)w * 3 * sizeof(float)) != 0) return 0;
    return 1;
}

/* ---------------------------------------------------------------------------------------- */
/* The whole pipeline against the reference, all phases, all scales                          */
/* ---------------------------------------------------------------------------------------- */

static void test_pipeline_reference(void)
{
    /* Four CFA patterns x four geometries: no margins at all (every border is mirrored), an
     * active area with an odd origin (shifts the Bayer phase of the stored image), a default
     * crop with odd offsets inside it, and odd sizes (the preview scales round down). */
    for (int pat = 0; pat < 4; pat++)
        for (int geo = 0; geo < 4; geo++) {
            bb_opts o = BB_DEFAULTS;
            memcpy(o.cfa, PATTERNS[pat], 4);
            o.black[0] = 500;
            o.black[1] = 512;
            o.black[2] = 520;
            o.black[3] = 531;
            uint32_t W = 96, H = 80;
            if (geo >= 1) {
                o.has_active = 1;
                o.active[0] = 3; /* top */
                o.active[1] = 5; /* left */
                o.active[2] = H - 2;
                o.active[3] = W - 4;
            }
            if (geo >= 2) {
                o.has_crop = 1;
                o.crop[0] = 7;
                o.crop[1] = 3;
                o.crop[2] = geo == 3 ? 61 : 64;
                o.crop[3] = geo == 3 ? 43 : 48;
            }
            tfile f;
            CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &o, 1.0, 7), W, H, &o, NULL), OKP_OK);
            refctx ref;
            ref_init(&ref, &f);
            okp_image_info info;
            CHECK_EQ_INT(okp_image_get_info(f.img, &info, NULL), OKP_OK);
            CHECK(info.flags & OKP_IMG_DEVELOPABLE);
            CHECK_EQ_INT(info.width, ref.rect[2]);
            CHECK_EQ_INT(info.height, ref.rect[3]);

            /* Scale 1 twice: Malvar-He-Cutler (the compare path, OKP__DEMOSAIC_MHC) against its
             * printed filters to REF_TOL, and RCD, the default, against the same reference to
             * RCD_SMOOTH_TOL: on this smooth scene (fastest period about 370 photosites) any
             * correct demosaic returns the scene, so the two agree to 2e-4 at worst, borders
             * included, while a wrong Bayer phase, a swapped red and blue or a wrong mirror
             * would be off by 0.1 and more. */
            for (uint32_t pass = 0; pass < 5; pass++) {
                const uint32_t scale = pass == 0 ? 1 : 1u << (pass - 1);
                const int rcd = pass == 1;
                /* Where the base ends at the edge of the valid CFA (geometries 0 and 1) the two
                 * see the mirrored margin differently: 0.0033 at worst in the last rows and columns. */
                const double tol = rcd ? (geo < 2 ? RCD_BORDER_TOL : RCD_SMOOTH_TOL) : REF_TOL;
                okp__demosaic_set_default(rcd || scale > 1 ? OKP__DEMOSAIC_RCD : OKP__DEMOSAIC_MHC);
                uint32_t w, h;
                size_t stride;
                float *px = develop_whole(&f, scale, &w, &h, &stride);
                CHECK(px != NULL);
                if (!px) continue;
                CHECK_EQ_INT(w, ref.rect[2] / scale);
                CHECK_EQ_INT(h, ref.rect[3] / scale);
                if (scale > 1) {
                    /* The preview scales do not know which demosaic scale 1 uses. */
                    uint32_t w2, h2;
                    size_t stride2;
                    okp__demosaic_set_default(OKP__DEMOSAIC_MHC);
                    float *other = develop_whole(&f, scale, &w2, &h2, &stride2);
                    okp__demosaic_set_default(OKP__DEMOSAIC_RCD);
                    CHECK(other && w2 == w && h2 == h && rows_equal(other, stride2, px, stride, w, h));
                    okp__aligned_free(other);
                }
                double worst = 0.0;
                for (uint32_t j = 0; j < h; j++)
                    for (uint32_t i = 0; i < w; i++) {
                        double want[3];
                        ref_pixel(&ref, scale, i, j, want);
                        for (int c = 0; c < 3; c++) {
                            const double d = fabs(px[j * stride + 3 * i + c] - want[c]);
                            if (d > worst) worst = d;
                        }
                    }
                CHECK(worst <= tol);
                if (worst > tol) fprintf(stderr, "pattern %d geometry %d scale %u%s: worst %.3g\n", pat, geo, scale, rcd ? " (RCD)" : "", worst);
                if (rcd) CHECK(worst > 0.0); /* and it is not Malvar-He-Cutler under another name */

                /* The public builder gives the same pixels. */
                okp_base *base = NULL;
                okp_err err;
                CHECK_EQ_INT(okp_base_build(f.img, (int)scale, 0, NULL, &base, &err), OKP_OK);
                if (base) {
                    okp_base_info bi;
                    CHECK_EQ_INT(okp_base_get_info(base, &bi, NULL), OKP_OK);
                    CHECK(bi.width == w && bi.height == h && bi.scale == scale && bi.full_width == ref.rect[2]);
                    float *copy = okp__aligned_alloc(stride * h * sizeof(float));
                    CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, w, h, copy, stride, 4, NULL, &err), OKP_OK);
                    CHECK(rows_equal(copy, stride, px, stride, w, h));
                    CHECK((scale == 1) == (base->px == NULL)); /* scale 1 is tile based, the others whole */
                    okp__aligned_free(copy);
                    okp_base_free(base);
                }
                okp__aligned_free(px);
            }
            okp__demosaic_set_default(OKP__DEMOSAIC_RCD);
            close_file(&f);
        }
}

/* Real photosites in the margin are used, not mirrored ones: changing a masked-but-valid
 * column next to the base changes the base's edge. */
static void test_margin_is_read(void)
{
    bb_opts o = BB_DEFAULTS;
    o.has_crop = 1;
    o.crop[0] = 4;
    o.crop[1] = 4;
    o.crop[2] = 40;
    o.crop[3] = 32;
    const uint32_t W = 48, H = 40;
    float *px[2];
    uint32_t w = 0, h = 0;
    size_t stride = 0;
    for (int k = 0; k < 2; k++) {
        uint16_t *cfa = scene_cfa(W, H, &o, 1.0, 0);
        if (k) cfa[10 * W + 3] += 2000; /* one photosite, one column left of the base */
        tfile f;
        CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, NULL), OKP_OK);
        px[k] = develop_whole(&f, 1, &w, &h, &stride);
        close_file(&f);
    }
    CHECK(px[0] && px[1]);
    if (px[0] && px[1]) {
        CHECK(px[0][6 * stride] != px[1][6 * stride]);              /* base pixel (0, 6): its neighbour changed */
        /* OKP__RCD_MARGIN (10) and the highlight rule's one: the photosite is read by the
         * base pixels up to 10 columns in, and by none further. */
        uint32_t furthest = 0;
        for (uint32_t j = 0; j < h; j++)
            for (uint32_t i = 0; i < 11; i++)
                if (i > furthest && memcmp(px[0] + j * stride + 3 * i, px[1] + j * stride + 3 * i, 3 * sizeof(float)) != 0) furthest = i;
        CHECK(furthest >= 5); /* wider than the 5 x 5 filter it replaced (which reached base column 1) */
        printf("     a photosite one column left of the base changes base columns up to %u\n", furthest);
        CHECK(rows_equal(px[0] + 3 * 11, stride, px[1] + 3 * 11, stride, w - 11, h)); /* eleven pixels in: no effect */
    }
    okp__aligned_free(px[0]);
    okp__aligned_free(px[1]);
}

/* A field that is constant per colour stays flat to the last pixel of every border: the
 * mirrored margin keeps the Bayer phase. */
static void test_flat_field_borders(void)
{
    for (int pat = 0; pat < 4; pat++) {
        bb_opts o = BB_DEFAULTS;
        memcpy(o.cfa, PATTERNS[pat], 4);
        o.has_neutral = 0; /* multipliers of 1: the levels below come out as they go in */
        const uint32_t W = 37, H = 29; /* odd on purpose */
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        const uint16_t level[3] = {512 + 2000, 512 + 5000, 512 + 9000};
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) cfa[y * W + x] = level[o.cfa[((y & 1) << 1) | (x & 1)]];
        tfile f;
        CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, NULL), OKP_OK);
        for (uint32_t scale = 1; scale <= 4; scale *= 2) {
            uint32_t w, h;
            size_t stride;
            float *px = develop_whole(&f, scale, &w, &h, &stride);
            CHECK(px != NULL);
            if (!px) continue;
            int flat = 1;
            for (uint32_t j = 0; j < h; j++)
                for (uint32_t i = 0; i < w; i++) flat &= memcmp(px + j * stride + 3 * i, px, 3 * sizeof(float)) == 0;
            CHECK(flat);
            okp__aligned_free(px);
        }
        close_file(&f);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Tiles                                                                                     */
/* ---------------------------------------------------------------------------------------- */

/* A scene with blown areas (gain 2.6 clips about a third of the photosites), so the highlight
 * rule is active across tile borders too. */
static int open_blown(tfile *f, uint32_t W, uint32_t H, int pat, const okp_ctx_opts *copts)
{
    bb_opts o = BB_DEFAULTS;
    memcpy(o.cfa, PATTERNS[pat], 4);
    o.has_crop = 1;
    o.crop[0] = 5;
    o.crop[1] = 3;
    o.crop[2] = W - 9;
    o.crop[3] = H - 8;
    return open_cfa(f, scene_cfa(W, H, &o, 2.6, 0), W, H, &o, copts);
}

static void test_tiles_equal_whole(void)
{
    for (int pat = 0; pat < 4; pat++) {
        tfile f;
        /* 3 x 3 tiles with ragged last ones; odd tile-relative phases come from the crop. */
        CHECK_EQ_INT(open_blown(&f, 600, 560, pat, NULL), OKP_OK);
        uint32_t w, h;
        size_t stride;
        float *whole = develop_whole(&f, 1, &w, &h, &stride);
        CHECK(whole != NULL);
        okp_base *base = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &base, &err), OKP_OK);
        if (!whole || !base) {
            close_file(&f);
            continue;
        }
        CHECK(base->px == NULL && base->tiles != NULL);
        okp__tile_stats st;
        okp__tiles_stats(base->tiles, &st);
        CHECK_EQ_INT(st.builds, 0); /* nothing is decoded by okp_base_build at scale 1 */
        CHECK_EQ_INT(st.tiles_x, 3);
        CHECK_EQ_INT(st.tiles_y, 3);

        /* Every tile, pinned and compared in place. */
        for (uint32_t ty = 0; ty < st.tiles_y; ty++)
            for (uint32_t tx = 0; tx < st.tiles_x; tx++) {
                const float *px;
                size_t ts;
                uint32_t tw, th;
                CHECK_EQ_INT(okp__tiles_acquire(base->tiles, tx, ty, NULL, &px, &ts, &tw, &th, &err), OKP_OK);
                CHECK(tw == (tx == 2 ? w - 512 : 256) && th == (ty == 2 ? h - 512 : 256));
                CHECK(rows_equal(px, ts, whole + (size_t)ty * 256 * stride + (size_t)tx * 256 * 3, stride, tw, th));
                okp__tiles_release(base->tiles, tx, ty);
            }
        okp__tiles_stats(base->tiles, &st);
        CHECK_EQ_INT(st.builds, 9);

        /* Rectangles through the reader, across tile borders, on several threads. */
        float *buf = okp__aligned_alloc(stride * h * sizeof(float));
        const uint32_t rects[6][4] = {{0, 0, w, h}, {250, 250, 12, 12}, {255, 0, 2, h}, {0, 511, w, 2}, {w - 1, h - 1, 1, 1}, {100, 300, 333, 77}};
        for (int k = 0; k < 6; k++) {
            const uint32_t *r = rects[k];
            CHECK_EQ_INT(okp__base_read_rect(base, r[0], r[1], r[2], r[3], buf, stride, 4, NULL, &err), OKP_OK);
            CHECK(rows_equal(buf, stride, whole + (size_t)r[1] * stride + (size_t)r[0] * 3, stride, r[2], r[3]));
        }
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, w + 1, h, buf, stride + 16, 1, NULL, &err), OKP_E_INVALID);
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, 0, 1, buf, stride, 1, NULL, &err), OKP_E_INVALID);
        okp__tiles_stats(base->tiles, &st);
        CHECK_EQ_INT(st.builds, 9); /* all of that came from the cache */
        CHECK(st.hits > 9);

        /* Any rectangle developed on its own equals the same pixels of the whole image, at
         * every scale: nothing depends on where a rectangle starts. */
        okp__develop *dv = okp__base_develop(base);
        CHECK(dv != NULL);
        for (int k = 0; dv && k < 12; k++) {
            const uint32_t scale = 1u << (k % 4);
            uint32_t sw, sh;
            size_t ss;
            float *ref = scale == 1 ? whole : develop_whole(&f, scale, &sw, &sh, &ss);
            if (scale == 1) {
                sw = w;
                sh = h;
                ss = stride;
            }
            const uint32_t rw = 1 + rnd() % (sw < 90 ? sw : 90), rh = 1 + rnd() % (sh < 70 ? sh : 70);
            const uint32_t rx = rnd() % (sw - rw + 1), ry = rnd() % (sh - rh + 1);
            CHECK_EQ_INT(okp__develop_rect(dv, scale, rx, ry, rw, rh, buf, stride, NULL, &err), OKP_OK);
            CHECK(rows_equal(buf, stride, ref + (size_t)ry * ss + (size_t)rx * 3, ss, rw, rh));
            if (scale != 1) okp__aligned_free(ref);
        }
        CHECK_EQ_INT(okp__develop_rect(dv, 1, w, 0, 1, 1, buf, stride, NULL, &err), OKP_E_INVALID);
        CHECK_EQ_INT(okp__develop_rect(dv, 3, 0, 0, 1, 1, buf, stride, NULL, &err), OKP_E_INVALID);

        okp__aligned_free(buf);
        okp_base_free(base);
        okp__aligned_free(whole);
        close_file(&f);
    }
}

/* The thread count changes nothing: preview bands and tiles are independent pieces. */
static void test_threads_do_not_matter(void)
{
    float *px[2] = {NULL, NULL};
    size_t bytes = 0;
    for (int k = 0; k < 2; k++) {
        okp_ctx_opts co = {0};
        co.threads = k ? 7 : 1;
        tfile f;
        CHECK_EQ_INT(open_blown(&f, 700, 300, 2, &co), OKP_OK);
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(f.img, 2, 0, NULL, &base, NULL), OKP_OK);
        if (base) {
            bytes = base->stride * base->height * sizeof(float);
            px[k] = malloc(bytes);
            /* Row padding is not written: compare pixels only. */
            for (uint32_t y = 0; y < base->height; y++)
                memcpy(px[k] + (size_t)y * base->width * 3, base->px + (size_t)y * base->stride, (size_t)base->width * 3 * sizeof(float));
            bytes = (size_t)base->width * base->height * 3 * sizeof(float);
        }
        okp_base_free(base);
        close_file(&f);
    }
    CHECK(px[0] && px[1] && memcmp(px[0], px[1], bytes) == 0);
    free(px[0]);
    free(px[1]);
}

/* ---------------------------------------------------------------------------------------- */
/* Scales                                                                                    */
/* ---------------------------------------------------------------------------------------- */

static void test_scale_consistency(void)
{
    bb_opts o = BB_DEFAULTS;
    const uint32_t W = 640, H = 480;
    tfile f;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &o, 1.0, 0), W, H, &o, NULL), OKP_OK);
    uint32_t w[4], h[4];
    size_t stride[4];
    float *px[4];
    for (int k = 0; k < 4; k++) px[k] = develop_whole(&f, 1u << k, &w[k], &h[k], &stride[k]);
    CHECK(px[0] && px[1] && px[2] && px[3]);

    /* Scale 4 and scale 8 ARE box reductions of scale 2 in camera space, and stage 6 is
     * linear, so they match a 2 x 2 (4 x 4) average of the scale-2 base to float rounding. */
    for (int k = 2; k < 4 && px[1] && px[k]; k++) {
        const uint32_t n = 1u << (k - 1);
        double worst = 0.0;
        for (uint32_t j = 0; j < h[k]; j++)
            for (uint32_t i = 0; i < w[k]; i++)
                for (int c = 0; c < 3; c++) {
                    double s = 0.0;
                    for (uint32_t dy = 0; dy < n; dy++)
                        for (uint32_t dx = 0; dx < n; dx++) s += px[1][(j * n + dy) * stride[1] + 3 * (i * n + dx) + c];
                    const double d = fabs(s / (n * n) - px[k][j * stride[k] + 3 * i + c]);
                    if (d > worst) worst = d;
                }
        CHECK(worst <= 2e-6);
    }
    /*
     * SCALE_TOL. Scale 2 (binning: each colour from its own photosites of the quad) against
     * the 2 x 2 box reduction of scale 1 (RCD since wave 5: worst 0.0033, mean 0.0007; with
     * Malvar-He-Cutler it was within 0.003). They are different estimates of
     * the same block: binning samples red and blue at one corner of the quad, the reduction
     * averages interpolated values over all of it. On this scene, whose fastest component
     * has a period of about 370 photosites, the two agree within 0.003 at worst and 0.0008 on
     * average (values 0.06 .. 0.62; a wrong Bayer phase or a wrong scale would be off by 0.1
     * and more). The bound is for smooth content; fine detail differs by design.
     */
    if (px[0] && px[1]) {
        double worst = 0.0, sum = 0.0;
        size_t count = 0;
        for (uint32_t j = 0; j < h[1]; j++)
            for (uint32_t i = 0; i < w[1]; i++)
                for (int c = 0; c < 3; c++) {
                    const float *a = px[0] + (size_t)(2 * j) * stride[0] + 3 * (2 * i) + c;
                    const double box = 0.25 * ((double)a[0] + a[3] + a[stride[0]] + a[stride[0] + 3]);
                    const double d = fabs(box - px[1][j * stride[1] + 3 * i + c]);
                    if (d > worst) worst = d;
                    sum += d;
                    count++;
                }
        CHECK(worst <= 0.004);
        CHECK(sum / (double)count <= 0.0008);
        printf("     scale 2 against box-reduced scale 1: worst %.5f, mean %.5f\n", worst, sum / (double)count);
    }
    for (int k = 0; k < 4; k++) okp__aligned_free(px[k]);
    close_file(&f);

    /* Images smaller than one pixel of the scale still give a 1 x 1 base. */
    bb_opts small = BB_DEFAULTS;
    tfile g;
    CHECK_EQ_INT(open_cfa(&g, scene_cfa(6, 5, &small, 1.0, 0), 6, 5, &small, NULL), OKP_OK);
    for (int scale = 1; scale <= 8; scale *= 2) {
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(g.img, scale, 0, NULL, &base, NULL), OKP_OK);
        if (!base) continue;
        CHECK_EQ_INT(base->width, 6 / scale ? 6 / scale : 1);
        CHECK_EQ_INT(base->height, 5 / scale ? 5 / scale : 1);
        float one[3 * 6 * 5];
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, base->width, base->height, one, 3 * (size_t)base->width, 1, NULL, NULL), OKP_OK);
        for (uint32_t i = 0; i < 3 * base->width * base->height; i++) CHECK(one[i] > 0.0f && one[i] < 1.0f);
        okp_base_free(base);
    }
    close_file(&g);
}

/* ---------------------------------------------------------------------------------------- */
/* Neutrals through stages 2-6, for every profile                                            */
/* ---------------------------------------------------------------------------------------- */

/* A neutral ramp across the image: exposure 0.02 at the left edge to `top` at the right, as a
 * sensor records it under the light the file names (AsShotNeutral), clipping at `sat`. */
static uint16_t *neutral_ramp_cfa(uint32_t W, uint32_t H, const bb_opts *o, double top, double sat)
{
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const int pos = (int)(((y & 1) << 1) | (x & 1));
            /* Steps of 32 columns, so that every step holds whole stencils at every scale. */
            const double n = 0.02 + (top - 0.02) * (double)(x / 32) / (double)(W / 32 - 1);
            double v = o->black[pos] + (o->white - o->black[pos]) * n * (o->neutral[o->cfa[pos]] / 10000.0);
            if (v > sat) v = sat;
            cfa[y * W + x] = (uint16_t)(v + 0.5);
        }
    return cfa;
}

static void test_neutral_every_profile(void)
{
    CHECK(okp__profile_table_n >= 4);
    for (uint32_t p = 0; p < okp__profile_table_n; p++) {
        const okp__profile *prof = &okp__profile_table[p];
        bb_opts o = BB_DEFAULTS;
        o.model = prof->models[0];
        o.black[0] = o.black[1] = o.black[2] = o.black[3] = (uint16_t)prof->black[0];
        o.white = (uint32_t)prof->white;
        /* Daylight on these sensors: red and blue respond at about half of green. */
        o.neutral[0] = 4400;
        o.neutral[1] = 10000;
        o.neutral[2] = 6100;
        const uint32_t W = 1024, H = 32;
        /* Up to 6 x white: the right half of the ramp is clipped in one, two or all colours.
         * The photosites saturate where the profile says they may (linear_max), or, in the
         * second pass, at the white level itself as the Sony samples do. */
        for (int pass = 0; pass < 2; pass++) {
            double sat = prof->white;
            if (pass == 0 && prof->linear_max[0] > 0) sat = prof->linear_max[0];
            tfile f;
            CHECK_EQ_INT(open_cfa(&f, neutral_ramp_cfa(W, H, &o, 6.0, sat), W, H, &o, NULL), OKP_OK);
            okp_buf meta = OKP_BUF_INIT;
            CHECK_EQ_INT(okp_meta_json(f.img, &meta, NULL), OKP_OK);
            CHECK(meta.data && strstr((const char *)meta.data, prof->id) != NULL); /* this profile is in use */
            okp_buf_free(&meta);
            for (uint32_t scale = 1; scale <= 8; scale *= 2) {
                uint32_t w, h;
                size_t stride;
                float *px = develop_whole(&f, scale, &w, &h, &stride);
                CHECK(px != NULL);
                if (!px) continue;
                /*
                 * Tolerance: the CFA codes are whole numbers, so a level is off by up to half
                 * a code of about 15871, times a multiplier of up to 2.3, times matrix
                 * coefficients of up to 2: 3e-4 at most, less after binning. A step edge of
                 * the ramp is not neutral in the demosaiced image (colour fringes belong to
                 * edges), so only the flat middle of each 32-column step is checked.
                 */
                double worst = 0.0, top = 0.0;
                int exact_white = 0;
                for (uint32_t j = h / 4; j < h - h / 4; j++)
                    for (uint32_t i = 0; i < w; i++) {
                        const uint32_t in_step = (i * scale) % 32;
                        if (in_step < 8 || in_step + scale > 24) continue;
                        const float *q = px + j * stride + 3 * i;
                        const double d = fabs(q[0] - q[1]) > fabs(q[2] - q[1]) ? fabs(q[0] - q[1]) : fabs(q[2] - q[1]);
                        if (d > worst) worst = d;
                        if (q[1] > top) top = q[1];
                        CHECK(q[1] >= (q[0] < q[2] ? q[0] : q[2]) - 4e-4); /* never magenta */
                        if (i * scale >= W - 32) exact_white += q[0] == q[1] && q[1] == q[2];
                    }
                CHECK(worst <= 4e-4);
                CHECK(exact_white > 0);  /* the blown end is white bit for bit */
                CHECK(top > 1.5);        /* and holds headroom well above 1.0 */
                if (worst > 4e-4) fprintf(stderr, "profile %s scale %u pass %d: worst %.3g\n", prof->id, scale, pass, worst);
                okp__aligned_free(px);
            }
            close_file(&f);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Rendering from real bases                                                                 */
/* ---------------------------------------------------------------------------------------- */

static void test_overexposed_renders_white(void)
{
    /* A neutral patch at 3 x white, shot in daylight on a Q2-like sensor, rendered with the
     * default params: pure white, and the histogram's top bin holds everything. */
    bb_opts o = BB_DEFAULTS;
    o.neutral[0] = 4780;
    o.neutral[2] = 5640;
    const uint32_t W = 96, H = 64;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t i = 0; i < W * H; i++) cfa[i] = 16383;
    tfile f;
    CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, NULL), OKP_OK);
    okp_params params;
    okp_params_init(&params);
    for (int scale = 1; scale <= 8; scale *= 2) {
        okp_base *base = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &base, &err), OKP_OK);
        if (!base) continue;
        uint32_t w, h;
        CHECK_EQ_INT(okp_render_size(base, &params, 0, &w, &h, &err), OKP_OK);
        CHECK(w == W / (uint32_t)scale && h == H / (uint32_t)scale);
        uint8_t *out = okp_pixels_alloc((size_t)w * h * 4);
        okp_view view = {0, 0, 1, 1, w, h, 0, OKP_CS_SRGB};
        CHECK_EQ_INT(okp_render(base, &params, &view, OKP_PIX_RGBA8, out, (size_t)w * 4, NULL, &err), OKP_OK);
        int white = 1;
        for (uint32_t i = 0; i < w * h; i++) white &= out[4 * i] == 255 && out[4 * i + 1] == 255 && out[4 * i + 2] == 255;
        CHECK(white);
        /* Pulled down two stops the patch is a neutral grey, not a tinted one. */
        okp_params dark = params;
        dark.exposure = -2.0f;
        CHECK_EQ_INT(okp_render(base, &dark, &view, OKP_PIX_RGBA8, out, (size_t)w * 4, NULL, &err), OKP_OK);
        int grey = 1;
        for (uint32_t i = 0; i < w * h; i++) grey &= out[4 * i] == out[4 * i + 1] && out[4 * i + 1] == out[4 * i + 2] && out[4 * i] < 250;
        CHECK(grey);
        uint32_t hist[4][256];
        CHECK_EQ_INT(okp_histogram(base, &params, hist, &err), OKP_OK);
        CHECK(hist[0][255] == w * h && hist[1][255] == w * h && hist[2][255] == w * h && hist[3][255] == w * h);
        okp_pixels_free(out);
        okp_base_free(base);
    }
    close_file(&f);
}

/* The white-balance picker (okp_base_wb_pick, docs/PIPELINE.md 16.10) reads a scale-1 base
 * through its tiles: the same answer as on the preview base of the same flat patch, also where
 * the 5 x 5 window lies across four tiles, and "clipped" where the sensor was blown. */
static void test_wb_pick_on_tiles(void)
{
    bb_opts o = BB_DEFAULTS;
    o.neutral[0] = 4780;
    o.neutral[2] = 5640;
    const uint32_t W = 576, H = 320, edge = 384;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const int pos = (int)(((y & 1) << 1) | (x & 1));
            /* Left of `edge`: a grey card at 0.3 under the light the file names, with a cast
             * (red 10 % up) so that the picked light is not simply the as-shot one. */
            double v = o.black[pos] + (o.white - o.black[pos]) * 0.3 * (o.neutral[o.cfa[pos]] / 10000.0);
            if (o.cfa[pos] == 0) v *= 1.1;
            cfa[y * W + x] = x < edge ? (uint16_t)(v + 0.5) : 16383;
        }
    okp_ctx_opts copts = {0};
    copts.threads = 1;
    copts.tile_cache_bytes = (uint64_t)OKP__TILE * OKP__TILE * 3 * sizeof(float); /* one tile */
    tfile f;
    CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, &copts), OKP_OK);
    okp_params params;
    okp_params_init(&params);
    okp_base *b1 = NULL, *b2 = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &b1, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f.img, 2, 0, NULL, &b2, &err), OKP_OK);
    if (b1 && b2) {
        CHECK(b1->px == NULL && b1->tiles != NULL);
        /* Base pixel (255, 256): the window 253..257 x 254..258 has a part in each of the
         * tiles (0,0), (1,0), (0,1) and (1,1). Then the middle of a tile, and a corner. */
        const double pts[3][2] = {{255.5 / W, 256.5 / H}, {100.5 / W, 100.5 / H}, {0.0, 1.0}};
        for (int i = 0; i < 3; i++) {
            okp_wb_pick p1 = {99, 0, 0}, p2 = {99, 0, 0};
            CHECK_EQ_INT(okp_base_wb_pick(b1, &params, pts[i][0], pts[i][1], 0, &p1, &err), OKP_OK);
            CHECK_EQ_INT(okp_base_wb_pick(b2, &params, pts[i][0], pts[i][1], 0, &p2, &err), OKP_OK);
            CHECK_EQ_INT((int)p1.status, OKP_WB_PICK_OK);
            CHECK_EQ_INT((int)p2.status, OKP_WB_PICK_OK);
            /* A flat field is exactly flat at both scales, so the two samples are equal. */
            CHECK(p1.temp == p2.temp && p1.tint == p2.tint);
            CHECK(p1.temp > 2000.0f && p1.temp < 50000.0f);
            /* Rendered with the picked light, the patch is neutral. */
            okp_params q = params;
            q.wb_mode = OKP_WB_CUSTOM;
            q.wb_temp = p1.temp;
            q.wb_tint = p1.tint;
            uint16_t px[4];
            const double u = pts[i][0] < 0.01 ? 0.01 : pts[i][0], v = pts[i][1] > 0.99 ? 0.99 : pts[i][1];
            okp_view view = {u, v, 1.0 / W, 1.0 / H, 1, 1, 0, OKP_CS_SRGB};
            CHECK_EQ_INT(okp_render(b1, &q, &view, OKP_PIX_RGBA16, (uint8_t *)px, sizeof px, NULL, &err), OKP_OK);
            CHECK(abs((int)px[0] - (int)px[1]) <= 24 && abs((int)px[2] - (int)px[1]) <= 24);
            /* ... and with the as-shot light it is not (the cast is there to be picked). */
            CHECK_EQ_INT(okp_render(b1, &params, &view, OKP_PIX_RGBA16, (uint8_t *)px, sizeof px, NULL, &err), OKP_OK);
            CHECK((int)px[0] - (int)px[1] > 500);
        }
        /* In the blown part every channel is at the clip level. */
        okp_wb_pick p1 = {99, 0, 0}, p2 = {99, 0, 0};
        CHECK_EQ_INT(okp_base_wb_pick(b1, &params, 500.5 / W, 256.5 / H, 0, &p1, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_wb_pick(b2, &params, 500.5 / W, 256.5 / H, 0, &p2, &err), OKP_OK);
        CHECK_EQ_INT((int)p1.status, OKP_WB_PICK_CLIPPED);
        CHECK_EQ_INT((int)p2.status, OKP_WB_PICK_CLIPPED);
        /* The one-tile cache was enough: the bound held while four tiles were read in turn. */
        okp__tile_stats st;
        okp__tiles_stats(b1->tiles, &st);
        CHECK(st.peak <= st.limit && st.builds >= 4);
    }
    okp_base_free(b1);
    okp_base_free(b2);
    close_file(&f);
}

/* The picker's "clipped" against stage 3 (docs/PIPELINE.md 16.10 and 17.3), for every profile:
 * a neutral patch whose green photosites are below the knee of the highlight rule is measured
 * light and is picked; from the knee on the rule may have rebuilt them, and the patch is
 * refused, as it is at the clip level. The clip level is the profile's linear_max, which lies
 * below the white level on the Sony bodies: 0.94 of it is 0.88 of the white level there. */
static void test_wb_pick_knee(void)
{
    for (uint32_t p = 0; p < okp__profile_table_n; p++) {
        const okp__profile *prof = &okp__profile_table[p];
        bb_opts o = BB_DEFAULTS;
        o.model = prof->models[0];
        o.black[0] = o.black[1] = o.black[2] = o.black[3] = (uint16_t)prof->black[0];
        o.white = (uint32_t)prof->white;
        o.neutral[0] = 4400;
        o.neutral[1] = 10000;
        o.neutral[2] = 6100;
        const double clip = prof->linear_max[0] > 0 ? prof->linear_max[0] : prof->white;
        static const double level[3] = {0.86, 0.94, 1.0}; /* green, as a fraction of the clip level */
        const uint32_t W = 96, H = 64;
        for (int k = 0; k < 3; k++) {
            uint16_t *cfa = malloc(sizeof *cfa * W * H);
            for (uint32_t y = 0; y < H; y++)
                for (uint32_t x = 0; x < W; x++) {
                    const int pos = (int)(((y & 1) << 1) | (x & 1));
                    cfa[y * W + x] = (uint16_t)(o.black[pos] + level[k] * (clip - o.black[pos]) * (o.neutral[o.cfa[pos]] / 10000.0) + 0.5);
                }
            tfile f;
            CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, NULL), OKP_OK);
            okp_params params;
            okp_params_init(&params);
            for (int scale = 1; scale <= 2; scale++) {
                okp_base *b = NULL;
                okp_err err;
                CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &b, &err), OKP_OK);
                okp_wb_pick pk = {99, 0, 0};
                CHECK_EQ_INT(okp_base_wb_pick(b, &params, 0.5, 0.5, 0, &pk, &err), OKP_OK);
                CHECK_EQ_INT((int)pk.status, k == 0 ? OKP_WB_PICK_OK : OKP_WB_PICK_CLIPPED);
                if ((int)pk.status != (k == 0 ? OKP_WB_PICK_OK : OKP_WB_PICK_CLIPPED))
                    fprintf(stderr, "profile %s, green at %.2f of the clip level, scale %d\n", prof->id, level[k], scale);
                okp_base_free(b);
            }
            close_file(&f);
        }
    }
}

/* A render from tiles is bit-identical to the render from the same pixels held whole. */
static void test_render_tiled_equals_whole(void)
{
    okp_ctx_opts co = {0};
    co.threads = 4;
    tfile f;
    CHECK_EQ_INT(open_blown(&f, 700, 610, 1, &co), OKP_OK);
    okp_base *tiled = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &tiled, &err), OKP_OK);
    okp_base whole;
    memset(&whole, 0, sizeof whole);
    whole.img = f.img;
    whole.scale = 1;
    whole.px = develop_whole(&f, 1, &whole.width, &whole.height, &whole.stride);
    CHECK(tiled && whole.px);
    if (!tiled || !whole.px) {
        okp_base_free(tiled);
        close_file(&f);
        return;
    }
    static const struct {
        const char *params;
        okp_view    view;
        okp_pixfmt  fmt;
    } cases[] = {
        {"{}", {0, 0, 1, 1, 691, 602, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},                         /* 1:1, whole image         */
        {"{}", {0.31, 0.27, 0.4, 0.5, 276, 301, 0, OKP_CS_SRGB}, OKP_PIX_RGB8},                /* 1:1 window               */
        {"{}", {0.2, 0.2, 0.25, 0.25, 400, 350, 0, OKP_CS_SRGB}, OKP_PIX_RGB16},               /* enlarged (bilinear)      */
        {"{}", {0, 0, 1, 1, 230, 200, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},                         /* reduced 3 x (box taps)   */
        {"{}", {0, 0, 1, 1, 40, 35, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},                           /* beyond the tap limit     */
        {"{\"rotate\":90}", {0, 0, 1, 1, 602, 691, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},            /* transposed sampling      */
        {"{\"rotate\":270,\"flip_h\":true}", {0.1, 0.2, 0.6, 0.5, 200, 190, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},
        {"{\"rotate\":180,\"exposure\":-1.5,\"highlights\":-80}", {0, 0, 1, 1, 345, 301, 0, OKP_CS_SRGB}, OKP_PIX_RGBA16},
        {"{\"crop\":{\"x\":0.1,\"y\":0.1,\"w\":0.8,\"h\":0.8,\"angle\":11.5}}", {0, 0, 1, 1, 553, 482, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8}, /* affine */
        {"{\"crop\":{\"x\":0.05,\"y\":0.1,\"w\":0.9,\"h\":0.8,\"angle\":-33},\"rotate\":90}", {0, 0, 1, 1, 150, 190, 0, OKP_CS_SRGB}, OKP_PIX_RGB8},
        {"{\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":45}}", {0, 0, 1, 1, 60, 52, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8}, /* corners outside */
        {"{\"wb\":{\"mode\":\"auto\"}}", {0, 0, 1, 1, 345, 301, 0, OKP_CS_SRGB}, OKP_PIX_RGBA8},
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        okp_params params;
        CHECK_EQ_INT(okp_params_parse(cases[k].params, strlen(cases[k].params), &params, &err), OKP_OK);
        const okp_view *view = &cases[k].view;
        const size_t stride = (size_t)view->out_w * okp_pixfmt_bytes(cases[k].fmt), bytes = stride * view->out_h;
        uint8_t *a = okp_pixels_alloc(bytes), *b = okp_pixels_alloc(bytes);
        memset(a, 0x5A, bytes);
        memset(b, 0xA5, bytes);
        CHECK_EQ_INT(okp_render(tiled, &params, view, cases[k].fmt, a, stride, NULL, &err), OKP_OK);
        if (params.wb_mode == OKP_WB_AUTO) {
            /* The tile-based base estimates "auto" from its scale-8 overview: compare with a
             * render of the whole base under the gains of that overview. */
            const okp_base *overview = okp__base_overview(tiled);
            CHECK(overview && overview->px && overview->scale == 8);
            /* The overview is memory the base holds: it is counted in the budget of the tile
             * cache, so the base as a whole stays inside okp_ctx_opts.tile_cache_bytes (what
             * internal/imaging accounts a scale-1 base at). */
            if (overview && overview->px) {
                const uint64_t held = (uint64_t)overview->stride * overview->height * sizeof(float);
                okp__tile_stats st0;
                okp__tiles_stats(tiled->tiles, &st0);
                CHECK(st0.bytes >= held);
                CHECK(st0.bytes <= st0.limit && st0.peak <= st0.limit);
                /* A second "auto" render does not build or charge it again. */
                CHECK_EQ_INT(okp_render(tiled, &params, view, cases[k].fmt, a, stride, NULL, &err), OKP_OK);
                okp__tile_stats st1;
                okp__tiles_stats(tiled->tiles, &st1);
                CHECK(okp__base_overview(tiled) == overview);
                CHECK(st1.bytes == st0.bytes);
                /* A preview base holds stride * height floats, rows padded to 16 floats. */
                CHECK(overview->stride == (((size_t)overview->width * 3 + 15u) & ~(size_t)15u));
            }
            okp__plan *pa = malloc(sizeof *pa), *pb = malloc(sizeof *pb);
            CHECK_EQ_INT(okp__plan_build(pa, tiled, &params, &err), OKP_OK);
            CHECK_EQ_INT(okp__plan_build(pb, overview, &params, &err), OKP_OK);
            CHECK(memcmp(pa->matrix, pb->matrix, sizeof pa->matrix) == 0);
            CHECK((pa->stages & OKP__ST_MATRIX) != 0); /* the estimate is not the identity here */
            free(pa);
            free(pb);
        } else if (params.highlights != 0.0f || params.shadows != 0.0f) {
            /* Stage 9's grid comes from the scale-8 overview of the tile-based base and from
             * the pixels themselves for the base held whole (pipeline/tone_local.c): the same
             * picture reduced two ways, so the renders agree closely, not bit for bit. */
            CHECK_EQ_INT(okp_render(&whole, &params, view, cases[k].fmt, b, stride, NULL, &err), OKP_OK);
            CHECK(cases[k].fmt == OKP_PIX_RGBA16);
            unsigned worst = 0;
            for (size_t i = 0; i < bytes / 2; i++) {
                uint16_t x, y;
                memcpy(&x, a + i * 2, 2), memcpy(&y, b + i * 2, 2);
                const unsigned d = x > y ? (unsigned)(x - y) : (unsigned)(y - x);
                if (d > worst) worst = d;
            }
            printf("     tiles (grid from the overview) against the whole base, highlights -80: %u of 65535\n", worst);
            CHECK(worst <= 400); /* 0.6 % of the range; measured 118 */
        } else {
            CHECK_EQ_INT(okp_render(&whole, &params, view, cases[k].fmt, b, stride, NULL, &err), OKP_OK);
            CHECK(memcmp(a, b, bytes) == 0);
            if (memcmp(a, b, bytes) != 0) fprintf(stderr, "case %zu (%s) differs\n", k, cases[k].params);
        }
        okp_pixels_free(a);
        okp_pixels_free(b);
    }
    /* The histogram goes through the same path (a reduction far beyond the tap limit). */
    okp_params params;
    okp_params_init(&params);
    uint32_t ha[4][256], hb[4][256];
    CHECK_EQ_INT(okp_histogram(tiled, &params, ha, &err), OKP_OK);
    CHECK_EQ_INT(okp_histogram(&whole, &params, hb, &err), OKP_OK);
    CHECK(memcmp(ha, hb, sizeof ha) == 0);

    okp__tone_grid_free(whole.tone_grid); /* stage 9's grid of the hand-made base */
    okp__aligned_free(whole.px);
    okp_base_free(tiled);
    close_file(&f);
}

/* ---------------------------------------------------------------------------------------- */
/* The tile cache: bound, eviction, concurrent readers                                       */
/* ---------------------------------------------------------------------------------------- */

typedef struct reader {
    const okp_base *base;
    const float    *whole;
    size_t          stride;
    uint64_t        seed;
    int             bad;
} reader;

static void *reader_main(void *arg)
{
    reader *r = arg;
    const okp_base *b = r->base;
    float *buf = okp__aligned_alloc((size_t)400 * 3 * 300 * sizeof(float));
    for (int k = 0; k < 40; k++) {
        r->seed = r->seed * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t w = 1 + (uint32_t)(r->seed >> 33) % 400, h = 1 + (uint32_t)(r->seed >> 13) % 300;
        r->seed = r->seed * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t x = (uint32_t)(r->seed >> 33) % (b->width - w + 1), y = (uint32_t)(r->seed >> 11) % (b->height - h + 1);
        if (okp__base_read_rect(b, x, y, w, h, buf, (size_t)400 * 3, 1, NULL, NULL) != OKP_OK ||
            !rows_equal(buf, (size_t)400 * 3, r->whole + (size_t)y * r->stride + (size_t)x * 3, r->stride, w, h))
            r->bad++;
    }
    okp__aligned_free(buf);
    return NULL;
}

static void test_tile_cache_bound(void)
{
    /*
     * The contract: "a 47 MP float image is never held whole in memory" (docs/PIPELINE.md 5).
     * In numbers: the Leica Q2 base is 8368 x 5584 x 12 bytes = 561 MB, the default cache
     * bound is 512 MiB, so even the default cannot hold it; and whatever the bound is, the
     * cache stays inside it. Shown here on a 30-tile image with a bound of 6 tiles, the same
     * ratio of "image far larger than the bound" at a size a unit test can afford.
     */
    CHECK((uint64_t)8368 * 5584 * 12 > ((uint64_t)512 << 20));

    const uint32_t W = 1536 + 9, H = 1280 + 8; /* a 1536 x 1280 base: 6 x 5 full tiles */
    const uint64_t tile = (uint64_t)256 * 256 * 3 * sizeof(float);
    okp_ctx_opts co = {0};
    co.threads = 4;
    co.tile_cache_bytes = 6 * tile;
    tfile f;
    CHECK_EQ_INT(open_blown(&f, W, H, 0, &co), OKP_OK);
    uint32_t w, h;
    size_t stride;
    float *whole = develop_whole(&f, 1, &w, &h, &stride);
    okp_base *base = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &base, &err), OKP_OK);
    CHECK(whole && base);
    if (!whole || !base) {
        okp_base_free(base);
        okp__aligned_free(whole);
        close_file(&f);
        return;
    }
    okp__tile_stats st;
    okp__tiles_stats(base->tiles, &st);
    CHECK_EQ_INT(st.limit, 6 * tile);
    CHECK_EQ_INT(st.tile_bytes, tile);
    CHECK(st.tiles_x == 6 && st.tiles_y == 5);
    const uint64_t image_bytes = (uint64_t)st.tiles_x * st.tiles_y * tile;
    CHECK(image_bytes == 5 * st.limit); /* the image is five times the bound */

    /* Walk the whole image in strips, as an export does, twice. One reader at a time. */
    float *strip = okp__aligned_alloc(stride * 100 * sizeof(float));
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t y = 0; y < h; y += 100) {
            const uint32_t rows = h - y < 100 ? h - y : 100;
            CHECK_EQ_INT(okp__base_read_rect(base, 0, y, w, rows, strip, stride, 1, NULL, &err), OKP_OK);
            CHECK(rows_equal(strip, stride, whole + (size_t)y * stride, stride, w, rows));
        }
    okp__tiles_stats(base->tiles, &st);
    CHECK(st.peak <= st.limit);          /* THE BOUND */
    CHECK(st.bytes <= st.limit);
    CHECK(st.builds >= 60);              /* every tile was developed in each pass ... */
    CHECK(st.evictions >= st.builds - 6); /* ... and dropped again to make room */
    printf("     cache bound %llu bytes, peak %llu, image %llu; %llu builds, %llu evictions\n", (unsigned long long)st.limit,
           (unsigned long long)st.peak, (unsigned long long)image_bytes, (unsigned long long)st.builds,
           (unsigned long long)st.evictions);

    /* The same strips with parallel tile development: up to 4 tiles are in the making at
     * once, still inside the bound of 6. */
    for (uint32_t y = 0; y < h; y += 100) {
        const uint32_t rows = h - y < 100 ? h - y : 100;
        CHECK_EQ_INT(okp__base_read_rect(base, 0, y, w, rows, strip, stride, 4, NULL, &err), OKP_OK);
        CHECK(rows_equal(strip, stride, whole + (size_t)y * stride, stride, w, rows));
    }
    /* Four concurrent readers of random rectangles. */
    pthread_t tid[4];
    reader rd[4];
    for (int i = 0; i < 4; i++) {
        rd[i].base = base;
        rd[i].whole = whole;
        rd[i].stride = stride;
        rd[i].seed = 0x1234567 + (uint64_t)i * 977;
        rd[i].bad = 0;
        pthread_create(&tid[i], NULL, reader_main, &rd[i]);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(tid[i], NULL);
        CHECK_EQ_INT(rd[i].bad, 0);
    }
    okp__tiles_stats(base->tiles, &st);
    CHECK(st.peak <= st.limit);
    CHECK(st.bytes <= st.limit);

    /* A render of the whole image through the small cache is still the right picture. */
    okp_params params;
    okp_params_init(&params);
    okp_base fake;
    memset(&fake, 0, sizeof fake);
    fake.img = f.img;
    fake.scale = 1;
    fake.width = w;
    fake.height = h;
    fake.stride = stride;
    fake.px = whole;
    okp_view view = {0, 0, 1, 1, w / 2, h / 2, 0, OKP_CS_SRGB};
    const size_t bytes = (size_t)view.out_w * 4 * view.out_h;
    uint8_t *a = okp_pixels_alloc(bytes), *b = okp_pixels_alloc(bytes);
    CHECK_EQ_INT(okp_render(base, &params, &view, OKP_PIX_RGBA8, a, (size_t)view.out_w * 4, NULL, &err), OKP_OK);
    CHECK_EQ_INT(okp_render(&fake, &params, &view, OKP_PIX_RGBA8, b, (size_t)view.out_w * 4, NULL, &err), OKP_OK);
    CHECK(memcmp(a, b, bytes) == 0);
    okp__tiles_stats(base->tiles, &st);
    CHECK(st.peak <= st.limit);
    okp_pixels_free(a);
    okp_pixels_free(b);
    okp__aligned_free(strip);
    okp_base_free(base);
    close_file(&f);

    /* A bound smaller than one tile: one tile at a time is the floor (a reader pins one). */
    co.tile_cache_bytes = 1;
    co.threads = 1;
    CHECK_EQ_INT(open_blown(&f, 600, 560, 0, &co), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &base, &err), OKP_OK);
    if (base) {
        /* 580 x 540: further than the demosaic's reach (11 photosites) from this base's edges. */
        float *buf = okp__aligned_alloc((size_t)580 * 3 * 540 * sizeof(float));
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, 580, 540, buf, (size_t)580 * 3, 1, NULL, &err), OKP_OK);
        CHECK(rows_equal(buf, (size_t)580 * 3, whole, stride, 580, 540)); /* same scene, same top-left */
        okp__tiles_stats(base->tiles, &st);
        CHECK(st.peak <= st.tile_bytes);
        CHECK_EQ_INT(st.bytes, 0); /* nothing is kept once the reader lets go */
        okp__aligned_free(buf);
        okp_base_free(base);
    }
    close_file(&f);
    okp__aligned_free(whole);
}

/* ---------------------------------------------------------------------------------------- */
/* Cancellation                                                                              */
/* ---------------------------------------------------------------------------------------- */

typedef struct canceller {
    okp_cancel *c;
    double      after, at;
} canceller;

static void *cancel_main(void *arg)
{
    canceller *k = arg;
    struct timespec ts = {0, (long)(k->after * 1e9)};
    nanosleep(&ts, NULL);
    k->at = now();
    okp_cancel_request(k->c);
    return NULL;
}

static void test_cancel(void)
{
    okp_ctx_opts co = {0};
    co.threads = 1; /* one thread: the build is long enough to be interrupted */
    tfile f;
    bb_opts o = BB_DEFAULTS;
    const uint32_t W = 3008, H = 2000;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &o, 1.0, 0), W, H, &o, &co), OKP_OK);
    okp_cancel *c = okp_cancel_new();
    okp_err err;

    /* A flag that is already raised: nothing is built. */
    okp_cancel_request(c);
    for (int scale = 1; scale <= 8; scale *= 2) {
        okp_base *base = (okp_base *)1;
        CHECK_EQ_INT(okp_base_build(f.img, scale, 0, c, &base, &err), OKP_E_CANCELLED);
        CHECK(base == (okp_base *)1); /* out parameters are written only on success */
        CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
    }

    /*
     * Raised while the preview builder runs: it returns promptly, with "cancelled". The flag
     * is raised from a second thread a fraction of the build time after the call started; on a
     * loaded machine that thread can be late and the build finishes first, so the attempt is
     * repeated until one lands inside the call (at most 20 times).
     */
    double uncancelled = 0.0;
    {
        okp_base *base = NULL;
        double t0 = now();
        CHECK_EQ_INT(okp_base_build(f.img, 2, 0, NULL, &base, &err), OKP_OK);
        uncancelled = now() - t0;
        okp_base_free(base);
    }
    int hit = 0;
    for (int attempt = 0; attempt < 20 && !hit; attempt++) {
        okp_cancel_reset(c);
        canceller k = {c, uncancelled * 0.25, 0.0};
        pthread_t tid;
        okp_base *base = NULL;
        pthread_create(&tid, NULL, cancel_main, &k);
        const double t0 = now();
        int rc = okp_base_build(f.img, 2, 0, c, &base, &err);
        const double done = now();
        pthread_join(tid, NULL);
        if (rc == OKP_OK) { /* the build won the race */
            okp_base_free(base);
            continue;
        }
        CHECK_EQ_INT(rc, OKP_E_CANCELLED);
        CHECK(base == NULL);
        if (k.at <= t0) continue; /* raised before the call: the early check, not what is tested here */
        hit = 1;
        /* The contract's target is 10 ms; a band is well under a millisecond of work. The
         * bound here leaves room for a loaded machine and the sanitizer build. */
        CHECK(done - k.at < 0.25);
        printf("     preview build: %.1f ms uncancelled, returned %.2f ms after the cancel request\n", uncancelled * 1e3,
               (done - k.at) * 1e3);
    }
    CHECK(hit);

    /* The tile path: a render of the whole scale-1 image, cancelled before and during. */
    okp_cancel_reset(c);
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_base_build(f.img, 1, 0, c, &base, &err), OKP_OK);
    if (base) {
        okp_params params;
        okp_params_init(&params);
        okp_view view = {0, 0, 1, 1, W, H, 0, OKP_CS_SRGB};
        uint8_t *out = okp_pixels_alloc((size_t)W * 4 * H);
        okp_cancel_request(c);
        CHECK_EQ_INT(okp_render(base, &params, &view, OKP_PIX_RGBA8, out, (size_t)W * 4, c, &err), OKP_E_CANCELLED);
        float px[3];
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, 1, 1, px, 3, 1, c, &err), OKP_E_CANCELLED);
        okp__tile_stats st;
        okp__tiles_stats(base->tiles, &st);
        CHECK_EQ_INT(st.builds, 0);
        CHECK_EQ_INT(st.bytes, 0); /* a cancelled build gives its budget back */

        /* During: some tiles were developed, not all of them, and the call came back fast. */
        okp_cancel_reset(c);
        double t0 = now();
        CHECK_EQ_INT(okp_render(base, &params, &view, OKP_PIX_RGBA8, out, (size_t)W * 4, NULL, &err), OKP_OK);
        const double full = now() - t0;
        hit = 0;
        /* The pool builds tiles in waves of one per worker, so the moment that lands between
         * the first finished tile and the last one moves with the machine's load (and under
         * TSan): the delay adapts - later after a cancel that came too early, earlier after
         * one that came too late. */
        double frac = 0.25;
        for (int attempt = 0; attempt < 20 && !hit; attempt++) {
            okp_base_free(base); /* a fresh, empty cache */
            base = NULL;
            okp_cancel_reset(c);
            CHECK_EQ_INT(okp_base_build(f.img, 1, 0, NULL, &base, &err), OKP_OK);
            if (!base) break;
            canceller k = {c, full * frac, 0.0};
            pthread_t tid;
            pthread_create(&tid, NULL, cancel_main, &k);
            int rc = okp_render(base, &params, &view, OKP_PIX_RGBA8, out, (size_t)W * 4, c, &err);
            const double done = now();
            pthread_join(tid, NULL);
            okp__tiles_stats(base->tiles, &st);
            if (rc == OKP_OK) { /* too late */
                frac *= 0.6;
                continue;
            }
            if (st.builds == 0) { /* too early */
                frac = frac * 1.5 > 0.9 ? 0.9 : frac * 1.5;
                continue;
            }
            hit = 1;
            CHECK_EQ_INT(rc, OKP_E_CANCELLED);
            CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
            CHECK(st.builds < (uint64_t)st.tiles_x * st.tiles_y);
            CHECK(done - k.at < 0.25);
            printf("     scale-1 render: %.1f ms uncancelled, returned %.2f ms after the cancel request (%llu of %u tiles built)\n",
                   full * 1e3, (done - k.at) * 1e3, (unsigned long long)st.builds, st.tiles_x * st.tiles_y);
        }
        CHECK(hit);
        /* The base is still usable afterwards. */
        okp_cancel_reset(c);
        if (base) CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, 1, 1, px, 3, 1, c, &err), OKP_OK);
        okp_pixels_free(out);
        okp_base_free(base);
    }
    okp_cancel_free(c);
    close_file(&f);
}

/* ---------------------------------------------------------------------------------------- */
/* Files that cannot be developed, and the tables of stage 2 through the whole build          */
/* ---------------------------------------------------------------------------------------- */

static void test_errors(void)
{
    const uint32_t W = 64, H = 48;
    okp_err err;
    okp_base *base = NULL;

    /* Truncated: the strip runs past the end of the file. The contract's status at every scale. */
    bb_opts o = BB_DEFAULTS;
    o.len_adjust = 4096;
    tfile f;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &o, 1.0, 0), W, H, &o, NULL), OKP_OK);
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    CHECK((info.flags & OKP_IMG_TRUNCATED) && !(info.flags & OKP_IMG_DEVELOPABLE));
    for (int scale = 1; scale <= 8; scale *= 2) {
        CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &base, &err), OKP_E_TRUNCATED);
        CHECK_EQ_INT(err.status, OKP_E_TRUNCATED);
    }
    close_file(&f);

    /* A camera without a profile. */
    bb_opts q9 = BB_DEFAULTS;
    q9.model = "LEICA Q9";
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &q9, 1.0, 0), W, H, &q9, NULL), OKP_OK);
    for (int scale = 1; scale <= 8; scale *= 2) CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &base, &err), OKP_E_UNSUPPORTED);
    close_file(&f);

    /* Not CFA data. */
    bb_opts lin = BB_DEFAULTS;
    lin.photometric = 34892;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &lin, 1.0, 0), W, H, &lin, NULL), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f.img, 2, 0, NULL, &base, &err), OKP_E_UNSUPPORTED);
    close_file(&f);

    /* A 2 x 2 pattern of three colours that is not a Bayer pattern (two reds): the container
     * calls it developable, the base builder refuses it at every scale, cleanly. */
    bb_opts odd = BB_DEFAULTS;
    odd.cfa[0] = 0;
    odd.cfa[1] = 0;
    odd.cfa[2] = 1;
    odd.cfa[3] = 2;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &odd, 1.0, 0), W, H, &odd, NULL), OKP_OK);
    for (int scale = 1; scale <= 8; scale *= 2) {
        CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &base, &err), OKP_E_UNSUPPORTED);
        CHECK(strstr(err.msg, "Bayer") != NULL);
    }
    close_file(&f);

    /* Levels that make no picture: white at or below black. */
    bb_opts flat = BB_DEFAULTS;
    flat.white = 512;
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &flat, 1.0, 0), W, H, &flat, NULL), OKP_OK);
    for (int scale = 1; scale <= 2; scale++) CHECK_EQ_INT(okp_base_build(f.img, scale, 0, NULL, &base, &err), OKP_E_FORMAT);
    close_file(&f);

    /* Argument checks stay as the contract pins them. */
    CHECK_EQ_INT(open_cfa(&f, scene_cfa(W, H, &q9, 1.0, 0), W, H, &(bb_opts)BB_DEFAULTS, NULL), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f.img, 3, 0, NULL, &base, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_build(f.img, 2, 0x10, NULL, &base, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_LENS_ALL, NULL, &base, &err), OKP_OK); /* flags without data: no-op */
    if (base) {
        okp_base_info bi;
        okp_base_get_info(base, &bi, NULL);
        CHECK_EQ_INT(bi.lens, OKP_LENS_ALL);
        okp_base_free(base);
    }
    close_file(&f);

    /* The synthetic chart still builds at every scale, held whole. */
    okp_ctx *ctx = okp_ctx_new(NULL);
    okp_image *chart = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 320, 200, &chart, &err), OKP_OK);
    for (int scale = 1; scale <= 8; scale *= 2) {
        CHECK_EQ_INT(okp_base_build(chart, scale, 0, NULL, &base, &err), OKP_OK);
        CHECK(base && base->px && !base->tiles);
        CHECK(okp__base_develop(base) == NULL && okp__base_overview(base) == base);
        okp_base_free(base);
    }
    okp_close(chart);
    okp_ctx_free(ctx);
    CHECK(okp_capabilities() & OKP_CAP_BASE);
}

static void test_linearization_table_in_file(void)
{
    /* 8-bit codes through a table that squares them: the base holds the table's values. */
    uint16_t table[256];
    for (int i = 0; i < 256; i++) table[i] = (uint16_t)(i * i / 4);
    bb_opts o = BB_DEFAULTS;
    o.bps = 8;
    o.lin = table;
    o.lin_n = 256;
    o.black[0] = o.black[1] = o.black[2] = o.black[3] = 0;
    o.white = 16256; /* table[255] */
    const uint32_t W = 40, H = 32;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t i = 0; i < W * H; i++) cfa[i] = (uint16_t)(40 + rnd() % 80);
    tfile f;
    CHECK_EQ_INT(open_cfa(&f, cfa, W, H, &o, NULL), OKP_OK);
    refctx ref;
    ref_init(&ref, &f);
    /* Stage 2 is what is tested here: scale 1 against the printed Malvar-He-Cutler filters. */
    okp__demosaic_set_default(OKP__DEMOSAIC_MHC);
    for (uint32_t scale = 1; scale <= 2; scale++) {
        uint32_t w, h;
        size_t stride;
        float *px = develop_whole(&f, scale, &w, &h, &stride);
        CHECK(px != NULL);
        double worst = 0.0;
        for (uint32_t j = 0; px && j < h; j++)
            for (uint32_t i = 0; i < w; i++) {
                double want[3];
                ref_pixel(&ref, scale, i, j, want);
                for (int c = 0; c < 3; c++)
                    if (fabs(px[j * stride + 3 * i + c] - want[c]) > worst) worst = fabs(px[j * stride + 3 * i + c] - want[c]);
            }
        CHECK(worst <= REF_TOL);
        okp__aligned_free(px);
    }
    okp__demosaic_set_default(OKP__DEMOSAIC_RCD);
    close_file(&f);
}

/* Sony ARW2 end to end: the decoder's tone curve, the Sony levels and white-balance tag, a
 * profile without a matrix in the file, and a blown frame. */
static void test_arw2(void)
{
    const uint32_t W = 128, H = 64;
    const int16_t wb[4] = {2560, 1024, 1024, 1600}; /* multipliers 2.5, 1, 1.5625 */
    static const char *const models[3] = {"ILCE-7CM2", "ILCE-7M4", "DSC-RX100M7"};
    for (int m = 0; m < 3; m++)
        for (int blown = 0; blown < 2; blown++) {
            /* A flat neutral frame: each 16-byte block holds 16 photosites of one colour of one
             * row, so a block of equal codes is exact. Codes are picked so that the three
             * colours are (nearly) equal after white balance, or all at the top (blown). */
            uint16_t code[3];
            for (int c = 0; c < 3; c++) {
                /* The code whose value is nearest to a 20 % grey before white balance. */
                const double mul[3] = {2.5, 1.0, 1.5625}, target = 512.0 + 0.2 * (16383.0 - 512.0) / mul[c];
                uint32_t best = 0;
                for (uint32_t k = 1; k < 2048; k++)
                    if (fabs(db_curve_value(db_sony_knots, k) - target) < fabs(db_curve_value(db_sony_knots, best) - target)) best = k;
                code[c] = blown ? 2047 : (uint16_t)best;
            }
            uint8_t *strip = malloc((size_t)W * H);
            for (uint32_t y = 0; y < H; y++)
                for (uint32_t bx = 0; bx < W / 16; bx++) {
                    /* Blocks alternate between the two colours of the row: RGGB. */
                    const int colour = y & 1 ? (bx & 1 ? OKP__CFA_B : OKP__CFA_G) : (bx & 1 ? OKP__CFA_G : OKP__CFA_R);
                    uint16_t codes[16];
                    for (int i = 0; i < 16; i++) codes[i] = code[colour];
                    db_arw2_block(strip + (size_t)y * W + bx * 16, codes, 0, 1);
                }
            size_t len;
            uint8_t *bytes = bb_arw(strip, W, H, models[m], wb, &len);
            free(strip);
            okp_ctx *ctx = okp_ctx_new(NULL);
            okp_image *img = NULL;
            okp_err err;
            CHECK_EQ_INT(okp_open_mem(ctx, bytes, len, &img, &err), OKP_OK);
            if (!img) {
                okp_ctx_free(ctx);
                free(bytes);
                continue;
            }
            okp__img_color ic;
            CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
            /* What the codes mean: the tone curve (decode_build.h states it independently of
             * the decoder), black 512, white 16383. */
            double cam[3], want[3];
            for (int c = 0; c < 3; c++)
                cam[c] = ((double)db_curve_value(db_sony_knots, code[c]) - 512.0) / (16383.0 - 512.0) * ic.wb_mul[c];
            for (int i = 0; i < 3; i++)
                want[i] = ic.cam_to_work[3 * i] * cam[0] + ic.cam_to_work[3 * i + 1] * cam[1] + ic.cam_to_work[3 * i + 2] * cam[2];
            const double white_out = (ic.levels.linear_max - 512.0) / (16383.0 - 512.0) * 2.5;
            for (int scale = 1; scale <= 8; scale *= 2) {
                okp_base *base = NULL;
                CHECK_EQ_INT(okp_base_build(img, scale, 0, NULL, &base, &err), OKP_OK);
                if (!base) continue;
                float *px = malloc((size_t)base->width * 3 * base->height * sizeof(float));
                CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, base->width, base->height, px, (size_t)base->width * 3, 2, NULL, &err), OKP_OK);
                for (uint32_t i = 0; i < base->width * base->height; i++) {
                    if (blown) {
                        /* Codes at the top decode above the white level; the frame is white. */
                        CHECK(px[3 * i] == px[3 * i + 1] && px[3 * i + 1] == px[3 * i + 2]);
                        CHECK_NEAR(px[3 * i], white_out, 1e-5);
                    } else {
                        for (int c = 0; c < 3; c++) CHECK_NEAR(px[3 * i + c], want[c], REF_TOL);
                    }
                }
                free(px);
                okp_base_free(base);
            }
            if (!blown) {
                /* The codes were chosen to make a grey: check that the test means what it says. */
                CHECK_NEAR(cam[0], cam[1], 0.01);
                CHECK_NEAR(cam[2], cam[1], 0.01);
                CHECK(cam[1] > 0.05 && cam[1] < 0.5);
            }
            okp_close(img);
            okp_ctx_free(ctx);
            free(bytes);
        }
}

/*
 * test_base --write-seeds DIR: the seed corpus of core/tests/fuzz_base.c. Small developable
 * files that exercise what the base builder reads from a container: an active area and a
 * default crop with odd offsets, a LinearizationTable, packed 14-bit and 8-bit data, and a
 * Sony ARW2 file. Synthetic, so they can be committed.
 */
static int write_file(const char *dir, const char *name, const uint8_t *p, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fp = fopen(path, "wb");
    if (!fp) return 1;
    const int bad = fwrite(p, 1, n, fp) != n;
    return (fclose(fp) != 0) | bad;
}

static int write_seeds(const char *dir)
{
    int rc = 0;
    size_t len;
    uint8_t *p;
    uint16_t *cfa;
    /* 14-bit packed, GBRG like the Q2, active area and crop with odd offsets, blown areas. */
    bb_opts a = BB_DEFAULTS;
    memcpy(a.cfa, PATTERNS[2], 4);
    a.bps = 14;
    a.has_active = 1;
    a.active[0] = 1;
    a.active[1] = 3;
    a.active[2] = 38;
    a.active[3] = 60;
    a.has_crop = 1;
    a.crop[0] = 3;
    a.crop[1] = 2;
    a.crop[2] = 48;
    a.crop[3] = 32;
    cfa = scene_cfa(64, 40, &a, 2.6, 0);
    p = bb_dng(cfa, 64, 40, &a, &len);
    rc |= !p || write_file(dir, "dng14-crop-blown.bin", p, len);
    free(p);
    free(cfa);
    /* 8-bit with a LinearizationTable. */
    uint16_t table[256];
    for (int i = 0; i < 256; i++) table[i] = (uint16_t)(i * i / 4);
    bb_opts b = BB_DEFAULTS;
    b.bps = 8;
    b.lin = table;
    b.lin_n = 256;
    b.black[0] = b.black[1] = b.black[2] = b.black[3] = 0;
    b.white = 16256;
    cfa = malloc(sizeof *cfa * 40 * 24);
    for (int i = 0; i < 40 * 24; i++) cfa[i] = (uint16_t)(30 + rnd() % 220);
    p = bb_dng(cfa, 40, 24, &b, &len);
    rc |= !p || write_file(dir, "dng8-table.bin", p, len);
    free(p);
    free(cfa);
    /* 16-bit, a Sony model in a DNG container (profile matrices, AsShotNeutral). */
    bb_opts c = BB_DEFAULTS;
    c.model = "ILCE-7M4";
    cfa = scene_cfa(48, 32, &c, 1.0, 0);
    p = bb_dng(cfa, 48, 32, &c, &len);
    rc |= !p || write_file(dir, "dng16-sony-model.bin", p, len);
    free(p);
    free(cfa);
    /* ARW2: random blocks are valid data. */
    uint8_t strip[64 * 16];
    for (size_t i = 0; i < sizeof strip; i++) strip[i] = (uint8_t)rnd();
    const int16_t wb[4] = {2560, 1024, 1024, 1600};
    p = bb_arw(strip, 64, 16, "DSC-RX100M7", wb, &len);
    rc |= !p || write_file(dir, "arw2-rx100.bin", p, len);
    free(p);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) return write_seeds(argv[2]);
    RUN(test_linearize);
    RUN(test_mirror_index);
    RUN(test_white_balance);
    RUN(test_highlight_neutral);
    RUN(test_highlight_colour);
    RUN(test_mhc_kernel);
    RUN(test_bin_kernels);
    RUN(test_cam_to_work_kernel);
    RUN(test_pipeline_reference);
    RUN(test_margin_is_read);
    RUN(test_flat_field_borders);
    RUN(test_tiles_equal_whole);
    RUN(test_threads_do_not_matter);
    RUN(test_scale_consistency);
    RUN(test_neutral_every_profile);
    RUN(test_overexposed_renders_white);
    RUN(test_wb_pick_on_tiles);
    RUN(test_wb_pick_knee);
    RUN(test_render_tiled_equals_whole);
    RUN(test_tile_cache_bound);
    RUN(test_cancel);
    RUN(test_errors);
    RUN(test_linearization_table_in_file);
    RUN(test_arw2);
    return okp_test_finish();
}
