/*
 * test_demosaic.c - the quality of the scale-1 demosaic, measured (wave 5).
 *
 * Known linear RGB pictures are rendered to a Bayer mosaic, demosaiced by RCD (base/rcd.c, the
 * default) and by Malvar-He-Cutler (the compare path) and compared with the picture they came
 * from. The pictures are the cases a demosaic is judged by:
 *
 *   zone plate      grey rings of rising frequency up to Nyquist: aliasing and false colour
 *   slanted edges   grey steps at seven angles: edge sharpness, zipper along edges
 *   diagonal lines  grey lines 1.2 photosites wide at four angles: false colour on fine detail
 *   colour chart    saturated patches with soft borders: real colour edges (no grey guide)
 *   noise           a smooth colourful scene plus Gaussian noise of sigma 0.5 %, 2 % and 5 %
 *                   of white, compared with the scene WITHOUT the noise; and a dark flat
 *                   field under noise as large as itself (is the mean kept?)
 *
 * and each is run in all four Bayer phases. Numbers per picture (the mean over the phases):
 *
 *   PSNR            of the three channels, peak 1.0, in dB (higher is better)
 *   dE              mean CIE 1976 colour difference, the linear RGB read as linear sRGB
 *   false colour    mean of |(R - G) error| + |(B - G) error|, x 1000: colour that is not in
 *                   the picture (on the grey pictures: any colour at all)
 *   zipper          mean |second difference of the green error| along rows and columns,
 *                   x 1000: error that alternates from one photosite to the next
 *
 * The checks: RCD is clearly better than Malvar-He-Cutler where aliasing and false colour
 * decide (zone plate, edges, lines), not worse on colour edges, and not worse on noise. The
 * margins asserted are well inside the measured ones (printed by the test; docs/PIPELINE.md
 * 21 has the table).
 *
 * The mosaic is given true photosites in its margin (the picture is rendered 10 photosites
 * wider than what is compared), so the numbers are about interpolation, not about borders;
 * borders, tiles and the pipeline around the kernels are core/tests/test_base.c. This file
 * also checks, on every picture, that the driver gives the same bits with the scalar and the
 * SIMD kernels and for a sub-rectangle as for the whole.
 */
#include "okp_test.h"

#include "base/base.h"
#include "base/base_simd.h"
#include "simd/okp_simd.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define W   320
#define H   256
#define M   OKP__RCD_MARGIN
#define PW  (W + 2 * M)
#define PH  (H + 2 * M)
#define PI  3.14159265358979323846

/* What is asserted (the measured figures are printed and are in docs/PIPELINE.md 21). */
#define ZONE_PSNR_GAIN   5.0  /* dB RCD must gain over Malvar-He-Cutler, zone plate below half of Nyquist (measured 7.6) */
#define ZONE_FC_RATIO    0.7  /* its false colour there, as a fraction of Malvar-He-Cutler's (0.54) */
#define ZONE_MID_PSNR_GAIN 1.0
#define ZONE_MID_FC_RATIO  0.75
#define ZONE_TOP_PSNR_LOSS 3.5
#define EDGE_PSNR_GAIN   10.0
#define EDGE_FC_RATIO    0.2
#define LINE_PSNR_GAIN   4.0
#define LINE_FC_RATIO    0.65
#define CHART_PSNR_GAIN  3.0
#define NOISE_PSNR_SLACK 0.3  /* dB RCD may lose on the noisy scene */
#define NOISE_DE_SLACK   1.05

static const uint8_t PHASES[4][4] = {
    {OKP__CFA_R, OKP__CFA_G, OKP__CFA_G, OKP__CFA_B},
    {OKP__CFA_G, OKP__CFA_R, OKP__CFA_B, OKP__CFA_G},
    {OKP__CFA_G, OKP__CFA_B, OKP__CFA_R, OKP__CFA_G},
    {OKP__CFA_B, OKP__CFA_G, OKP__CFA_G, OKP__CFA_R},
};

static uint64_t g_seed = 0x9E3779B97F4A7C15ull;
static double rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return (double)(g_seed >> 11) / 9007199254740992.0;
}
static double gauss(void)
{
    double u = rnd(), v = rnd();
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2.0 * log(u)) * cos(2.0 * PI * v);
}

/* ---- the pictures: linear RGB at the centre of photosite (x, y) of the padded plane ---- */

static double smoothstep(double t)
{
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return t * t * (3 - 2 * t);
}

static void pic_zone(double x, double y, double rgb[3])
{
    const double dx = x - PW / 2.0, dy = y - PH / 2.0, r2 = dx * dx + dy * dy;
    /* Phase pi r^2 / (2 R): the local frequency reaches Nyquist (0.5 cycles per photosite) at r = R. */
    const double R = PW / 2.0;
    const double v = 0.45 + 0.35 * cos(PI * r2 / (2.0 * R));
    rgb[0] = rgb[1] = rgb[2] = v;
}

static void pic_edges(double x, double y, double rgb[3])
{
    /* Seven bands, each a grey step at its own angle, one photosite of blur. */
    static const double angle[7] = {4, 11, 27, 45, 63, 79, 86};
    const int band = (int)(x * 7 / PW) > 6 ? 6 : (int)(x * 7 / PW);
    const double cx = (band + 0.5) * PW / 7.0, a = angle[band] * PI / 180.0;
    const double d = (x - cx) * cos(a) + (y - PH / 2.0) * sin(a);
    const double v = 0.12 + 0.68 * smoothstep(d / 1.2 + 0.5);
    rgb[0] = rgb[1] = rgb[2] = v;
}

static void pic_lines(double x, double y, double rgb[3])
{
    /* Four quadrants of fine lines (Gaussian profile, sigma 0.6: about 1.2 photosites wide),
     * pitch 5.3 photosites, at 14, 37, 58 and 131 degrees. */
    static const double angle[4] = {14, 37, 58, 131};
    const int q = (x >= PW / 2.0) + 2 * (y >= PH / 2.0);
    const double a = angle[q] * PI / 180.0, pitch = 5.3;
    double d = fmod(x * cos(a) + y * sin(a), pitch);
    if (d < 0) d += pitch;
    d -= pitch / 2;
    const double v = 0.10 + 0.75 * exp(-d * d / (2 * 0.6 * 0.6));
    rgb[0] = rgb[1] = rgb[2] = v;
}

static void pic_chart(double x, double y, double rgb[3])
{
    /* 6 x 5 patches of saturated and pastel colours; the borders are 1.5 photosites soft and
     * slightly rotated so that they cross the photosite grid. */
    static const double col[10][3] = {
        {0.80, 0.10, 0.08}, {0.08, 0.62, 0.12}, {0.07, 0.12, 0.75}, {0.80, 0.72, 0.06}, {0.70, 0.10, 0.65},
        {0.06, 0.65, 0.70}, {0.85, 0.45, 0.30}, {0.30, 0.35, 0.60}, {0.55, 0.55, 0.55}, {0.15, 0.15, 0.15},
    };
    const double a = 3.0 * PI / 180.0;
    const double u = (x * cos(a) + y * sin(a)) / 46.0, v = (-x * sin(a) + y * cos(a)) / 46.0;
    const double fu = floor(u), fv = floor(v), tu = smoothstep((u - fu - 0.5) * 46.0 / 1.5 + 0.5),
                 tv = smoothstep((v - fv - 0.5) * 46.0 / 1.5 + 0.5);
    /* The patch borders are at u, v = k + 0.5; a site belongs to the four patches around its border corner. */
    for (int c = 0; c < 3; c++) {
        double acc = 0;
        for (int j = 0; j < 2; j++)
            for (int i = 0; i < 2; i++) {
                const int id = (((int)fu + i) * 3 + ((int)fv + j) * 7 + 100) % 10;
                acc += col[id][c] * (i ? tu : 1 - tu) * (j ? tv : 1 - tv);
            }
        rgb[c] = acc;
    }
}

static void pic_smooth(double x, double y, double rgb[3])
{
    for (int c = 0; c < 3; c++)
        rgb[c] = 0.36 + 0.20 * sin(2 * PI * (x / 190.0 + y / 310.0) + 1.9 * c) + 0.10 * cos(2 * PI * (x / 97.0 - y / 143.0) + 0.7 * c);
}

/* ---- demosaicing a plane ---- */

typedef struct planes {
    float *truth; /* PW x PH x 3 */
    float *cfa;   /* PW x PH, stride PS */
    float *scratch;
    float *out[3]; /* W x H x 3: RCD, MHC, spare */
} planes;
#define PS ((size_t)((PW + 15) & ~15))

static void render(planes *p, void (*pic)(double, double, double[3]), const uint8_t cfa[4], double sigma)
{
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++) {
            double rgb[3];
            pic(x, y, rgb);
            for (int c = 0; c < 3; c++) p->truth[((size_t)y * PW + x) * 3 + c] = (float)rgb[c];
            const int c = cfa[(x & 1) + 2 * (y & 1)];
            p->cfa[(size_t)y * PS + x] = (float)(rgb[c] + (sigma > 0 ? sigma * gauss() : 0.0));
        }
}

/* The rectangle x, y, w, h of the picture (coordinates without the padding). */
static void demosaic_rect(const planes *p, const okp__base_kernels *k, int kind, const uint8_t cfa[4], int x, int y, int w,
                          int h, float *dst)
{
    if (kind == OKP__DEMOSAIC_RCD) {
        okp_err err;
        const size_t vh = (size_t)h + 2 * M;
        CHECK_EQ_INT(okp__rcd_rows(cfa, k, p->cfa + (size_t)y * PS + x, PS, vh, x, y, (size_t)w, (size_t)h, p->scratch, dst,
                                   (size_t)w * 3, NULL, &err), OKP_OK);
        return;
    }
    for (int j = 0; j < h; j++) {
        const int yy = y + j + M, xx = x + M;
        const float *c0 = p->cfa + (size_t)yy * PS + xx;
        const int first_is_g = cfa[(xx & 1) + 2 * (yy & 1)] == OKP__CFA_G;
        const int rc = first_is_g ? cfa[((xx + 1) & 1) + 2 * (yy & 1)] : cfa[(xx & 1) + 2 * (yy & 1)];
        k->mhc(c0 - 2 * PS, c0 - PS, c0, c0 + PS, c0 + 2 * PS, dst + (size_t)j * w * 3, (size_t)w, first_is_g, rc);
    }
}

/* ---- metrics ---- */

typedef struct metrics {
    double psnr, de, false_colour, zipper;
} metrics;

static void to_lab(const float *rgb, double lab[3])
{
    double c[3];
    for (int i = 0; i < 3; i++) c[i] = rgb[i] < 0 ? 0 : rgb[i];
    const double X = (0.4124564 * c[0] + 0.3575761 * c[1] + 0.1804375 * c[2]) / 0.95047;
    const double Y = 0.2126729 * c[0] + 0.7151522 * c[1] + 0.0721750 * c[2];
    const double Z = (0.0193339 * c[0] + 0.1191920 * c[1] + 0.9503041 * c[2]) / 1.08883;
    const double v[3] = {X, Y, Z};
    double f[3];
    for (int i = 0; i < 3; i++) f[i] = v[i] > 216.0 / 24389.0 ? cbrt(v[i]) : (24389.0 / 27.0 * v[i] + 16.0) / 116.0;
    lab[0] = 116.0 * f[1] - 16.0;
    lab[1] = 500.0 * (f[0] - f[1]);
    lab[2] = 200.0 * (f[1] - f[2]);
}

/* Only the pixels whose distance from the centre, as a fraction of the zone plate's Nyquist
 * radius, is in [g_band[0], g_band[1]) are measured (everything by default). */
static double g_band[2] = {0.0, 1e9};

static metrics measure(const planes *p, const float *out)
{
    double se = 0, de = 0, fc = 0, zip = 0;
    size_t nz = 0, np = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const double rr = hypot(x + M - PW / 2.0, y + M - PH / 2.0) / (PW / 2.0);
            if (rr < g_band[0] || rr >= g_band[1]) continue;
            np++;
            const float *o = out + ((size_t)y * W + x) * 3, *t = p->truth + ((size_t)(y + M) * PW + x + M) * 3;
            double la[3], lb[3];
            for (int c = 0; c < 3; c++) se += ((double)o[c] - t[c]) * ((double)o[c] - t[c]);
            to_lab(o, la);
            to_lab(t, lb);
            de += sqrt((la[0] - lb[0]) * (la[0] - lb[0]) + (la[1] - lb[1]) * (la[1] - lb[1]) + (la[2] - lb[2]) * (la[2] - lb[2]));
            fc += fabs(((double)o[0] - o[1]) - ((double)t[0] - t[1])) + fabs(((double)o[2] - o[1]) - ((double)t[2] - t[1]));
            if (x > 0 && x < W - 1 && y > 0 && y < H - 1) {
#define GERR(dx, dy) ((double)o[1 + 3 * (dx) + 3 * W * (dy)] - t[1 + 3 * (dx) + 3 * PW * (dy)])
                zip += fabs(GERR(-1, 0) - 2 * GERR(0, 0) + GERR(1, 0)) + fabs(GERR(0, -1) - 2 * GERR(0, 0) + GERR(0, 1));
#undef GERR
                nz++;
            }
        }
    const double n = (double)(np ? np : 1);
    if (!nz) nz = 1;
    metrics m;
    m.psnr = 10.0 * log10(1.0 / (se / (3 * n) + 1e-30));
    m.de = de / n;
    m.false_colour = 1000.0 * fc / n;
    m.zipper = 1000.0 * zip / (double)nz;
    return m;
}

static int same_bits(const float *a, const float *b, size_t n)
{
    return memcmp(a, b, n * sizeof(float)) == 0;
}

/* One picture, all four phases: the mean metrics of both demosaics, and the bit-equality
 * checks of the driver. */
static void run_picture(planes *p, const char *name, void (*pic)(double, double, double[3]), double sigma, metrics *rcd,
                        metrics *mhc)
{
    const okp__base_kernels *best = okp__base_kernels_for(NULL), *scalar = &okp__base_kernels_scalar;
    metrics acc[2];
    memset(acc, 0, sizeof acc);
    for (int ph = 0; ph < 4; ph++) {
        render(p, pic, PHASES[ph], sigma);
        for (int kind = 0; kind < 2; kind++) {
            demosaic_rect(p, best, kind, PHASES[ph], 0, 0, W, H, p->out[kind]);
            const metrics m = measure(p, p->out[kind]);
            acc[kind].psnr += m.psnr / 4, acc[kind].de += m.de / 4;
            acc[kind].false_colour += m.false_colour / 4, acc[kind].zipper += m.zipper / 4;
        }
        /* Scalar kernels: the same bits. */
        if (best != scalar) {
            demosaic_rect(p, scalar, OKP__DEMOSAIC_RCD, PHASES[ph], 0, 0, W, H, p->out[2]);
            CHECK(same_bits(p->out[2], p->out[0], (size_t)W * H * 3));
        }
        /* A rectangle with odd corners and sizes (another vector / tail split, another phase
         * at its first photosite): the same bits as that part of the whole. */
        const int rx = 37, ry = 21, rw = 101, rh = 67;
        demosaic_rect(p, best, OKP__DEMOSAIC_RCD, PHASES[ph], rx, ry, rw, rh, p->out[2]);
        int same = 1;
        for (int j = 0; j < rh; j++)
            same &= same_bits(p->out[2] + (size_t)j * rw * 3, p->out[0] + ((size_t)(ry + j) * W + rx) * 3, (size_t)rw * 3);
        CHECK(same);
    }
    printf("     %-16s RCD  PSNR %6.2f dB  dE %6.3f  false colour %7.3f  zipper %7.3f\n", name, acc[0].psnr, acc[0].de,
           acc[0].false_colour, acc[0].zipper);
    printf("     %-16s MHC  PSNR %6.2f dB  dE %6.3f  false colour %7.3f  zipper %7.3f\n", "", acc[1].psnr, acc[1].de,
           acc[1].false_colour, acc[1].zipper);
    *rcd = acc[0];
    *mhc = acc[1];
}

static planes g_p;

static void test_aliasing(void)
{
    metrics r, m;
    /* The zone plate by band of spatial frequency (the radius as a fraction of the one where
     * the rings reach Nyquist, 0.5 cycles per photosite). Up to 0.8 of Nyquist the picture
     * can be recovered and RCD must do it better. From there on a Bayer mosaic does not hold
     * the picture any more (red and blue are sampled at half that rate): both demosaics
     * return patterns that are not in the scene, the linear filter a low-contrast one, a
     * directional method a higher-contrast one, so RCD's error is LARGER there. That band is
     * measured and printed, and bounded so that it cannot get worse unseen. */
    g_band[0] = 0.0, g_band[1] = 0.5;
    run_picture(&g_p, "zone < 0.5 Nyq", pic_zone, 0, &r, &m);
    CHECK(r.psnr >= m.psnr + ZONE_PSNR_GAIN);
    CHECK(r.false_colour <= ZONE_FC_RATIO * m.false_colour);
    g_band[0] = 0.5, g_band[1] = 0.8;
    run_picture(&g_p, "zone 0.5 - 0.8", pic_zone, 0, &r, &m);
    CHECK(r.psnr >= m.psnr + ZONE_MID_PSNR_GAIN);
    CHECK(r.false_colour <= ZONE_MID_FC_RATIO * m.false_colour);
    g_band[0] = 0.8, g_band[1] = 1e9;
    run_picture(&g_p, "zone > 0.8 Nyq", pic_zone, 0, &r, &m);
    CHECK(r.psnr >= m.psnr - ZONE_TOP_PSNR_LOSS);
    g_band[0] = 0.0, g_band[1] = 1e9;
    run_picture(&g_p, "slanted edges", pic_edges, 0, &r, &m);
    CHECK(r.psnr >= m.psnr + EDGE_PSNR_GAIN);
    CHECK(r.false_colour <= EDGE_FC_RATIO * m.false_colour);
    CHECK(r.zipper <= m.zipper);
    run_picture(&g_p, "diagonal lines", pic_lines, 0, &r, &m);
    CHECK(r.psnr >= m.psnr + LINE_PSNR_GAIN);
    CHECK(r.false_colour <= LINE_FC_RATIO * m.false_colour);
    CHECK(r.de <= m.de);
}

static void test_colour_edges(void)
{
    metrics r, m;
    run_picture(&g_p, "colour chart", pic_chart, 0, &r, &m);
    CHECK(r.psnr >= m.psnr + CHART_PSNR_GAIN);
    CHECK(r.de <= m.de * 1.02);
}

static void test_noise(void)
{
    static const double sigma[4] = {0.0, 0.005, 0.02, 0.05};
    for (int i = 0; i < 4; i++) {
        char name[32];
        snprintf(name, sizeof name, "noise %.1f %%", 100 * sigma[i]);
        metrics r, m;
        run_picture(&g_p, name, pic_smooth, sigma[i], &r, &m);
        if (sigma[i] == 0.0) {
            /* Without noise both return the smooth scene to better than 8-bit precision. */
            CHECK(r.psnr >= 65.0 && m.psnr >= 65.0);
            continue;
        }
        /* Not worse than the linear filter at any level (measured: 0.5 dB better). */
        CHECK(r.psnr >= m.psnr - NOISE_PSNR_SLACK);
        CHECK(r.de <= m.de * NOISE_DE_SLACK);
    }
}

/* Deep shadows of a high-ISO frame: a flat, dark, coloured field whose noise is as large as
 * the signal and larger (so that many photosites are below zero after the black subtraction).
 * The ratio correction is not linear, and a demosaic that is not linear could move the MEAN of
 * such a field, which would tint the shadows and mislead the white-balance picker. It does
 * not: the mean of each channel stays where the linear filter leaves it, within the sampling
 * error of the mean, and the noise that comes out is not larger. */
static void test_dark_noise_is_unbiased(void)
{
    const okp__base_kernels *k = okp__base_kernels_for(NULL);
    static const double level[3] = {0.004, 0.006, 0.003}, gain[3] = {2.0, 1.0, 1.5}; /* noise after white balance */
    static const double sigma[4] = {0.0005, 0.002, 0.004, 0.01};
    for (int t = 0; t < 4; t++) {
        const uint8_t *cfa = PHASES[t];
        for (int y = 0; y < PH; y++)
            for (int x = 0; x < PW; x++) {
                const int c = cfa[(x & 1) + 2 * (y & 1)];
                g_p.cfa[(size_t)y * PS + x] = (float)(level[c] + gain[c] * sigma[t] * gauss());
            }
        double mean[2][3], sd[2][3];
        for (int kind = 0; kind < 2; kind++) {
            demosaic_rect(&g_p, k, kind, cfa, 0, 0, W, H, g_p.out[kind]);
            for (int c = 0; c < 3; c++) {
                double sum = 0, sq = 0;
                for (size_t i = 0; i < (size_t)W * H; i++) sum += g_p.out[kind][3 * i + c];
                mean[kind][c] = sum / ((double)W * H);
                for (size_t i = 0; i < (size_t)W * H; i++) sq += (g_p.out[kind][3 * i + c] - mean[kind][c]) * (g_p.out[kind][3 * i + c] - mean[kind][c]);
                sd[kind][c] = sqrt(sq / ((double)W * H));
            }
        }
        for (int c = 0; c < 3; c++) {
            /* A quarter (green: half) of the W x H pixels are independent measurements. */
            const double se = gain[c] * sigma[t] / sqrt((double)W * H / 4);
            CHECK(fabs(mean[0][c] - level[c]) <= 5 * se);
            CHECK(fabs(mean[1][c] - level[c]) <= 5 * se);
            CHECK(sd[0][c] <= sd[1][c] * 1.02);
        }
        printf("     dark field, sigma %.4f: RCD mean %.5f %.5f %.5f sd %.5f %.5f %.5f | MHC mean %.5f %.5f %.5f sd %.5f %.5f %.5f\n",
               sigma[t], mean[0][0], mean[0][1], mean[0][2], sd[0][0], sd[0][1], sd[0][2], mean[1][0], mean[1][1], mean[1][2],
               sd[1][0], sd[1][1], sd[1][2]);
    }
}

/* Values the published method would have clamped away: a mosaic of noise around zero (deep
 * shadows after the black subtraction) and one with highlight headroom above 1.0 come out
 * finite and bounded by a small multiple of what went in. */
static void test_out_of_range(void)
{
    const okp__base_kernels *k = okp__base_kernels_for(NULL);
    for (int which = 0; which < 2; which++) {
        double lo = 1e9, hi = -1e9;
        for (int y = 0; y < PH; y++)
            for (int x = 0; x < PW; x++) {
                const double v = which == 0 ? 0.002 * gauss() : (rnd() < 0.5 ? 1.9 : 0.4 + 1.6 * rnd());
                g_p.cfa[(size_t)y * PS + x] = (float)v;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
        demosaic_rect(&g_p, k, OKP__DEMOSAIC_RCD, PHASES[which], 0, 0, W, H, g_p.out[0]);
        int finite = 1;
        double omin = 1e9, omax = -1e9;
        for (size_t i = 0; i < (size_t)W * H * 3; i++) {
            const double v = g_p.out[0][i];
            finite &= isfinite(v);
            if (v < omin) omin = v;
            if (v > omax) omax = v;
        }
        CHECK(finite);
        const double span = hi - lo;
        CHECK(omin >= lo - 3 * span && omax <= hi + 3 * span);
        printf("     %s: in %.4f .. %.4f, out %.4f .. %.4f\n", which == 0 ? "noise around zero" : "highlight headroom", lo, hi, omin, omax);
    }
}

int main(void)
{
    g_p.truth = malloc(sizeof(float) * PW * PH * 3);
    g_p.cfa = okp__aligned_alloc(PS * PH * sizeof(float));
    g_p.scratch = okp__aligned_alloc(OKP__RCD_SCRATCH(PS, PH) * sizeof(float));
    for (int i = 0; i < 3; i++) g_p.out[i] = okp__aligned_alloc((size_t)W * H * 3 * sizeof(float));
    printf("     kernels: %s; %d x %d pictures, mean of the four Bayer phases\n", okp__simd_isa_name(okp__simd_isa()), W, H);
    RUN(test_aliasing);
    RUN(test_colour_edges);
    RUN(test_noise);
    RUN(test_dark_noise_is_unbiased);
    RUN(test_out_of_range);
    free(g_p.truth);
    okp__aligned_free(g_p.cfa);
    okp__aligned_free(g_p.scratch);
    for (int i = 0; i < 3; i++) okp__aligned_free(g_p.out[i]);
    return okp_test_finish();
}
