/*
 * colourspace.c - constant colour tables for stages 7-13: the working space and CIE XYZ, Oklab,
 * the HSL band centres and the sRGB transfer curve.
 *
 * Sources:
 *  - ITU-R BT.2020-2, table 3: primaries and white point of the working space.
 *  - IEC 61966-2-1:1999 (sRGB): primaries (the BT.709 set), D65 white, transfer curve.
 *  - Bjorn Ottosson, "A perceptual color space for image processing" (2020),
 *    https://bottosson.github.io/posts/oklab/ : the matrices M1 (XYZ -> LMS) and M2 (LMS' -> Lab).
 *
 * The RGB <-> XYZ matrices are derived here from the chromaticities instead of being typed in,
 * and the inverses are computed, so no table can disagree with its inverse.
 */
#include "pipeline/stages.h"

#include <math.h>
#include <pthread.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void okp__mat3_mul(const double a[3][3], const double b[3][3], double out[3][3])
{
    double t[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) out[i][j] = t[i][j];
}

int okp__mat3_inv(const double m[3][3], double out[3][3])
{
    double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
    double c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
    double c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    double det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!(fabs(det) > 1e-300)) return 0;
    double t[3][3];
    t[0][0] = c00 / det;
    t[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    t[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    t[1][0] = c01 / det;
    t[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    t[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    t[2][0] = c02 / det;
    t[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    t[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) out[i][j] = t[i][j];
    return 1;
}

void okp__mat3_apply(const double m[3][3], const double v[3], double out[3])
{
    double t[3];
    for (int i = 0; i < 3; i++) t[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
    out[0] = t[0];
    out[1] = t[1];
    out[2] = t[2];
}

double okp__srgb_oetf(double v)
{
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

double okp__srgb_eotf(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

/* RGB -> XYZ for a set of primaries and a white point, both as CIE xy, with white at Y = 1. */
static void rgb_to_xyz(const double prim[3][2], const double white[2], double m[3][3])
{
    double p[3][3], pinv[3][3];
    for (int c = 0; c < 3; c++) {
        p[0][c] = prim[c][0] / prim[c][1];
        p[1][c] = 1.0;
        p[2][c] = (1.0 - prim[c][0] - prim[c][1]) / prim[c][1];
    }
    const double w[3] = {white[0] / white[1], 1.0, (1.0 - white[0] - white[1]) / white[1]};
    double s[3];
    okp__mat3_inv(p, pinv);
    okp__mat3_apply(pinv, w, s);
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 3; c++) m[i][c] = p[i][c] * s[c];
}

static okp__cs_tables g_cs;
static pthread_once_t g_cs_once = PTHREAD_ONCE_INIT;

static void cs_init(void)
{
    static const double D65[2] = {0.3127, 0.3290};
    static const double REC2020[3][2] = {{0.708, 0.292}, {0.170, 0.797}, {0.131, 0.046}};
    static const double SRGB[3][2] = {{0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}};
    /* Oklab, Ottosson 2020. */
    static const double M1[3][3] = {{0.8189330101, 0.3618667424, -0.1288597137},
                                    {0.0329845436, 0.9293118715, 0.0361456387},
                                    {0.0482003018, 0.2643662691, 0.6338517070}};
    static const double M2[3][3] = {{0.2104542553, 0.7936177850, -0.0040720468},
                                    {1.9779984951, -2.4285922050, 0.4505937099},
                                    {0.0259040371, 0.7827717662, -0.8086757660}};
    /* The band centres of docs/PARAMS.md section 4, as 8-bit sRGB. */
    static const double BAND_SRGB[OKP_HSL_BANDS][3] = {{255, 0, 0},   {255, 128, 0}, {255, 255, 0}, {0, 255, 0},
                                                       {0, 255, 255}, {0, 0, 255},   {128, 0, 255}, {255, 0, 255}};
    okp__cs_tables *t = &g_cs;

    rgb_to_xyz(REC2020, D65, t->work_to_xyz);
    okp__mat3_inv(t->work_to_xyz, t->xyz_to_work);

    /* Oklab's M1 was fitted for a D65 white rounded differently from BT.2020's, so white would
     * land a hair off L = M = S = 1. Each row is scaled to sum to exactly 1: a neutral pixel then
     * has a = b = 0 to rounding and stays neutral through every chroma operation. */
    okp__mat3_mul(M1, t->work_to_xyz, t->work_to_lms);
    for (int i = 0; i < 3; i++) {
        double sum = t->work_to_lms[i][0] + t->work_to_lms[i][1] + t->work_to_lms[i][2];
        for (int j = 0; j < 3; j++) t->work_to_lms[i][j] /= sum;
    }
    okp__mat3_inv(t->work_to_lms, t->lms_to_work);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t->lms_to_lab[i][j] = M2[i][j];
    /* The rows of M2 sum to 1, 0 and 0 up to the rounding of the published digits (the first to
     * 0.9999999935); make that exact for the same reason. White is then L = 1, a = b = 0, and the
     * first column of the inverse is (1, 1, 1). */
    {
        double sum = t->lms_to_lab[0][0] + t->lms_to_lab[0][1] + t->lms_to_lab[0][2];
        for (int j = 0; j < 3; j++) t->lms_to_lab[0][j] /= sum;
    }
    for (int i = 1; i < 3; i++) {
        double sum = t->lms_to_lab[i][0] + t->lms_to_lab[i][1] + t->lms_to_lab[i][2];
        t->lms_to_lab[i][2] -= sum;
    }
    okp__mat3_inv(t->lms_to_lab, t->lab_to_lms);

    /* HSL band centres: sRGB -> linear -> XYZ -> working space -> Oklab hue. */
    double srgb_to_xyz[3][3], srgb_to_work[3][3];
    rgb_to_xyz(SRGB, D65, srgb_to_xyz);
    okp__mat3_mul(t->xyz_to_work, srgb_to_xyz, srgb_to_work);
    for (int i = 0; i < OKP_HSL_BANDS; i++) {
        double lin[3], work[3], lms[3], lab[3];
        for (int c = 0; c < 3; c++) lin[c] = okp__srgb_eotf(BAND_SRGB[i][c] / 255.0);
        okp__mat3_apply(srgb_to_work, lin, work);
        okp__mat3_apply(t->work_to_lms, work, lms);
        for (int c = 0; c < 3; c++) lms[c] = cbrt(lms[c]);
        okp__mat3_apply(t->lms_to_lab, lms, lab);
        double h = atan2(lab[2], lab[1]);
        if (h < 0.0) h += 2.0 * M_PI;
        t->band_hue[i] = h;
    }

    for (int i = 0; i <= OKP__OETF_LUT_N + 1; i++) {
        double u = (double)(i > OKP__OETF_LUT_N ? OKP__OETF_LUT_N : i) / OKP__OETF_LUT_N;
        t->oetf[i] = (float)okp__srgb_oetf(u * u);
    }
    /* Cube root of x in 0..1 as u^(2/3) over u = sqrt(x). Linear interpolation is exact to
     * better than 1e-7 from x = 1e-4 up; below that the absolute error grows to about 5e-4 in
     * the first table cell (x < 6e-8), where the cube that undoes it shrinks it to nothing. */
    for (int i = 0; i <= OKP__CBRT_LUT_N + 1; i++) {
        double u = (double)(i > OKP__CBRT_LUT_N ? OKP__CBRT_LUT_N : i) / OKP__CBRT_LUT_N;
        t->cbrt[i] = (float)cbrt(u * u);
    }
}

const okp__cs_tables *okp__cs(void)
{
    pthread_once(&g_cs_once, cs_init);
    return &g_cs;
}

void okp__work_to_oklab(const double rgb[3], double lab[3])
{
    const okp__cs_tables *t = okp__cs();
    double lms[3];
    okp__mat3_apply(t->work_to_lms, rgb, lms);
    for (int c = 0; c < 3; c++) lms[c] = cbrt(lms[c]);
    okp__mat3_apply(t->lms_to_lab, lms, lab);
}

void okp__oklab_to_work(const double lab[3], double rgb[3])
{
    const okp__cs_tables *t = okp__cs();
    double lms[3];
    okp__mat3_apply(t->lab_to_lms, lab, lms);
    for (int c = 0; c < 3; c++) lms[c] = lms[c] * lms[c] * lms[c];
    okp__mat3_apply(t->lms_to_work, lms, rgb);
}
