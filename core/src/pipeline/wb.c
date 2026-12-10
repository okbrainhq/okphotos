/*
 * wb.c - stage 7: the white-balance delta.
 *
 * The base image is already balanced for the as-shot light (stage 3). The user's choice is
 * therefore a relative change: a chromatic adaptation, in the working space, from the as-shot
 * white to the white the params name. This file is the provisional, profile-free version of that
 * maths; WP-A3 replaces the three functions declared in stages.h with the dual-illuminant
 * version and nothing else in the renderer changes.
 *
 * Method and sources:
 *  - temp -> chromaticity: Planck's law integrated against the CIE 1931 colour matching
 *    functions, using the analytic fit of Wyman, Sloan and Shirley, "Simple Analytic
 *    Approximations to the CIE XYZ Color Matching Functions", JCGT 2(2), 2013 (the multi-lobe
 *    fit, their equation 4). An integral, not a polynomial in T, so it covers 2000..50000 K.
 *  - tint: an offset at a right angle to the Planckian locus in CIE 1960 uv (the space in which
 *    correlated colour temperature is defined, CIE 15:2004), 3000 tint units per unit of uv, the
 *    scale DNG-style temperature/tint pairs use.
 *  - adaptation: linear Bradford transform (Lam 1985; ICC.1:2010 annex E).
 */
#include "pipeline/stages.h"

#include <math.h>

/* The least z = 1 - x - y a light on the temp/tint scales may have: see okp__wb_illuminant_xy. */
#define OKP__WB_MIN_Z 0.02

/* Asymmetric Gaussian lobe of the Wyman-Sloan-Shirley fit. */
static double lobe(double lambda, double mu, double s1, double s2)
{
    double t = (lambda - mu) / (lambda < mu ? s1 : s2);
    return exp(-0.5 * t * t);
}

/* CIE 1960 uv of a black body at T kelvin. */
static void planck_uv(double T, double *u, double *v)
{
    const double c2 = 1.438776877e-2; /* second radiation constant, m K (CODATA 2018) */
    double X = 0.0, Y = 0.0, Z = 0.0;
    for (int nm = 360; nm <= 830; nm += 5) {
        double l = (double)nm;
        double lm = l * 1e-9;
        /* Spectral radiance up to a constant factor; scaled by 1e-30 to keep the numbers tame. */
        double e = 1e-30 / (lm * lm * lm * lm * lm * expm1(c2 / (lm * T)));
        X += e * (1.056 * lobe(l, 599.8, 37.9, 31.0) + 0.362 * lobe(l, 442.0, 16.0, 26.7) -
                  0.065 * lobe(l, 501.1, 20.4, 26.2));
        Y += e * (0.821 * lobe(l, 568.8, 46.9, 40.5) + 0.286 * lobe(l, 530.9, 16.3, 31.1));
        Z += e * (1.217 * lobe(l, 437.0, 11.8, 36.0) + 0.681 * lobe(l, 459.0, 26.0, 13.8));
    }
    double d = X + 15.0 * Y + 3.0 * Z;
    *u = 4.0 * X / d;
    *v = 6.0 * Y / d;
}

void okp__wb_illuminant_xy(double temp, double tint, double xy[2])
{
    if (!(temp >= 1000.0)) temp = 1000.0;
    if (temp > 100000.0) temp = 100000.0;
    double u, v, u2, v2;
    planck_uv(temp, &u, &v);
    if (tint != 0.0) {
        /* Tangent of the locus towards higher temperature; u falls as T rises, so the normal
         * (dv, -du) has a positive v component: it points above the locus, towards green. */
        planck_uv(temp * 1.002, &u2, &v2);
        double du = u2 - u, dv = v2 - v;
        double len = sqrt(du * du + dv * dv);
        if (len > 0.0) {
            double nu = dv / len, nv = -du / len;
            double s = tint / 3000.0;
            /*
             * Below about 4000 K the locus runs close to the edge of the chromaticity diagram
             * (z = 1 - x - y is 0.06 at 2000 K), and a large tint towards green would step over
             * it: a light with no blue at all, or a negative amount, whose adaptation is a
             * blue gain without bound and then a sign change. z is a ratio of two functions
             * linear in the offset, so the offset at which it reaches OKP__WB_MIN_Z has a
             * closed form; the tint is the plain offset up to half of that and approaches it
             * exponentially beyond (C1, strictly increasing, so the slider stays monotone).
             */
            double den = (nu + 10.0 * nv) + OKP__WB_MIN_Z * (2.0 * nu - 8.0 * nv);
            if (s > 0.0 && den > 0.0) {
                double lim = ((4.0 - u - 10.0 * v) - OKP__WB_MIN_Z * (2.0 * u - 8.0 * v + 4.0)) / den;
                if (lim <= 0.0) {
                    s = 0.0;
                } else if (s > 0.5 * lim) {
                    double knee = 0.5 * lim;
                    s = knee + (lim - knee) * -expm1(-(s - knee) / (lim - knee));
                }
            }
            u += s * nu;
            v += s * nv;
        }
    }
    double d = 2.0 * u - 8.0 * v + 4.0;
    xy[0] = 3.0 * u / d;
    xy[1] = 2.0 * v / d;
}

void okp__wb_as_shot(const okp_image *img, double *temp, double *tint)
{
    /* WP-A3 reads this from the file (DNG AsShotNeutral, Sony maker data). Until then every
     * image, the synthetic chart included, counts as shot at the generic default. */
    (void)img;
    *temp = 5500.0;
    *tint = 0.0;
}

static void identity(double m[3][3])
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[i][j] = i == j ? 1.0 : 0.0;
}

/* Bradford adaptation from the white `from` to the white `to` (CIE xy), as a matrix on working
 * space RGB. */
static void adapt(const double from[2], const double to[2], double m[3][3])
{
    static const double BRADFORD[3][3] = {
        {0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}};
    const okp__cs_tables *t = okp__cs();
    double binv[3][3], a[3], b[3], la[3], lb[3], d[3][3] = {{0}};
    okp__mat3_inv(BRADFORD, binv);
    a[0] = from[0] / from[1];
    a[1] = 1.0;
    a[2] = (1.0 - from[0] - from[1]) / from[1];
    b[0] = to[0] / to[1];
    b[1] = 1.0;
    b[2] = (1.0 - to[0] - to[1]) / to[1];
    okp__mat3_apply(BRADFORD, a, la);
    okp__mat3_apply(BRADFORD, b, lb);
    for (int i = 0; i < 3; i++) {
        /* Cone responses of any light on the temp/tint scales are positive; the guard only
         * keeps a division safe. */
        double num = lb[i] > 1e-6 ? lb[i] : 1e-6, den = la[i] > 1e-6 ? la[i] : 1e-6;
        d[i][i] = num / den;
    }
    okp__mat3_mul(d, BRADFORD, m);
    okp__mat3_mul(binv, m, m);
    okp__mat3_mul(m, t->work_to_xyz, m);
    okp__mat3_mul(t->xyz_to_work, m, m);
}

/*
 * wb.mode "auto": a grey-world estimate on a grid of at most 256 x 256 base pixels. Pixels close
 * to clipping or to black say nothing reliable about the light and are left out. The result is a
 * diagonal gain that makes the mean of the rest neutral without changing its luminance.
 */
static int auto_matrix(const okp_base *base, double m[3][3])
{
    identity(m);
    if (!base->px) return 1; /* tile-based base: WP-A4/A3 supply the estimate */
    uint32_t longest = base->width > base->height ? base->width : base->height;
    uint32_t step = (longest + 255u) / 256u;
    if (step == 0) step = 1;
    double sum[3] = {0, 0, 0};
    uint64_t count = 0;
    for (uint32_t y = step / 2; y < base->height; y += step) {
        const float *row = base->px + (size_t)y * base->stride;
        for (uint32_t x = step / 2; x < base->width; x += step) {
            const float *p = row + (size_t)x * 3;
            float lo = p[0] < p[1] ? p[0] : p[1], hi = p[0] > p[1] ? p[0] : p[1];
            if (p[2] < lo) lo = p[2];
            if (p[2] > hi) hi = p[2];
            if (!(lo > 0.002f) || !(hi < 0.98f)) continue;
            sum[0] += p[0];
            sum[1] += p[1];
            sum[2] += p[2];
            count++;
        }
    }
    if (count < 16) return 1;
    double lum = OKP__LUMA_R * sum[0] + OKP__LUMA_G * sum[1] + OKP__LUMA_B * sum[2];
    int same = 1;
    for (int c = 0; c < 3; c++) {
        double g = lum / sum[c];
        if (g < 0.25) g = 0.25;
        if (g > 4.0) g = 4.0;
        m[c][c] = g;
        if (fabs(g - 1.0) > 1e-9) same = 0;
    }
    if (same) identity(m);
    return same;
}

int okp__wb_matrix(const okp_base *base, const okp_params *params, double m[3][3])
{
    double temp, tint;
    switch (params->wb_mode) {
    case OKP_WB_AUTO:        return auto_matrix(base, m);
    case OKP_WB_CUSTOM:      temp = params->wb_temp; tint = params->wb_tint; break;
    /* The presets of docs/PARAMS.md section 3. */
    case OKP_WB_DAYLIGHT:    temp = 5500.0; tint = 10.0; break;
    case OKP_WB_CLOUDY:      temp = 6500.0; tint = 10.0; break;
    case OKP_WB_SHADE:       temp = 7500.0; tint = 10.0; break;
    case OKP_WB_TUNGSTEN:    temp = 2850.0; tint = 0.0;  break;
    case OKP_WB_FLUORESCENT: temp = 3800.0; tint = 21.0; break;
    case OKP_WB_FLASH:       temp = 5500.0; tint = 0.0;  break;
    case OKP_WB_AS_SHOT:
    default:
        identity(m);
        return 1;
    }
    double shot_temp, shot_tint;
    okp__wb_as_shot(base->img, &shot_temp, &shot_tint);
    if (fabs(temp - shot_temp) < 1e-6 && fabs(tint - shot_tint) < 1e-6) {
        identity(m);
        return 1;
    }
    /*
     * The base shows the scene adapted from the as-shot white to the working white. Claiming a
     * different light means adapting from that light instead, which is the as-shot adaptation
     * undone and the new one applied: in cone space a diagonal of (as-shot / claimed). A light
     * claimed bluer than the as-shot one (higher temp) therefore lowers blue: a warmer picture.
     */
    double shot_xy[2], user_xy[2];
    okp__wb_illuminant_xy(shot_temp, shot_tint, shot_xy);
    okp__wb_illuminant_xy(temp, tint, user_xy);
    adapt(user_xy, shot_xy, m);
    return 0;
}
