/*
 * colour.c - colour science with no camera in it (WP-A3): 3 x 3 helpers, chromaticities,
 * standard illuminants, the linear Bradford adaptation and the working-space matrices.
 * Declarations and sources: profile/profile.h.
 */
#include "profile/profile.h"

#include <math.h>
#include <string.h>

/* DNG 1.4 chapter 6 uses D50 as the white of its connection space; CIE 15 chromaticity to four
   places, as in the specification's reference implementation. */
const double okp__xy_d50[2] = {0.3457, 0.3585};
/* Rec. ITU-R BT.2020-2 table 3 (the same D65 as sRGB, IEC 61966-2-1). */
const double okp__xy_d65[2] = {0.3127, 0.3290};

void okp__m3_identity(double m[9])
{
    memset(m, 0, 9 * sizeof m[0]);
    m[0] = m[4] = m[8] = 1.0;
}

void okp__m3_mul(const double a[9], const double b[9], double out[9])
{
    double t[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            t[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
    memcpy(out, t, sizeof t);
}

void okp__m3_vec(const double a[9], const double v[3], double out[3])
{
    double t[3];
    for (int i = 0; i < 3; i++) t[i] = a[i * 3] * v[0] + a[i * 3 + 1] * v[1] + a[i * 3 + 2] * v[2];
    memcpy(out, t, sizeof t);
}

void okp__m3_scale_cols(const double a[9], const double d[3], double out[9])
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) out[i * 3 + j] = a[i * 3 + j] * d[j];
}

int okp__m3_inv(const double a[9], double out[9])
{
    double c[9], scale = 0.0;
    c[0] = a[4] * a[8] - a[5] * a[7];
    c[1] = a[2] * a[7] - a[1] * a[8];
    c[2] = a[1] * a[5] - a[2] * a[4];
    c[3] = a[5] * a[6] - a[3] * a[8];
    c[4] = a[0] * a[8] - a[2] * a[6];
    c[5] = a[2] * a[3] - a[0] * a[5];
    c[6] = a[3] * a[7] - a[4] * a[6];
    c[7] = a[1] * a[6] - a[0] * a[7];
    c[8] = a[0] * a[4] - a[1] * a[3];
    double det = a[0] * c[0] + a[1] * c[3] + a[2] * c[6];
    for (int i = 0; i < 9; i++) scale = fmax(scale, fabs(a[i]));
    /* Relative to the size of the entries: a determinant 12 orders of magnitude below
       scale^3 is rounding noise, not a matrix. NaN and Inf fail the comparison too. */
    if (!(scale > 0.0) || !isfinite(scale) || !(fabs(det) > 1e-12 * scale * scale * scale)) {
        okp__m3_identity(out);
        return -1;
    }
    for (int i = 0; i < 9; i++) out[i] = c[i] / det;
    return 0;
}

void okp__xy_to_xyz(const double xy[2], double xyz[3])
{
    double y = xy[1] > 1e-9 ? xy[1] : 1e-9;
    xyz[0] = xy[0] / y;
    xyz[1] = 1.0;
    xyz[2] = (1.0 - xy[0] - xy[1]) / y;
}

int okp__xyz_to_xy(const double xyz[3], double xy[2])
{
    double s = xyz[0] + xyz[1] + xyz[2];
    if (!(s > 0.0) || !isfinite(s)) {
        xy[0] = okp__xy_d50[0];
        xy[1] = okp__xy_d50[1];
        return -1;
    }
    xy[0] = xyz[0] / s;
    xy[1] = xyz[1] / s;
    return 0;
}

/*
 * CIE 1931 2-degree chromaticities of the CIE standard illuminants (CIE 15:2004, table T.3),
 * keyed by the EXIF LightSource codes that DNG CalibrationIlluminant uses (Exif 2.32, tag
 * 0x9208). Other codes (fluorescent types, "tungsten", "flash", ...) name families of lamps,
 * not one chromaticity, and are not listed: a file calibrated for one is handled as
 * single-illuminant.
 */
static const struct {
    uint32_t code;
    double   xy[2];
} ILLUMINANTS[] = {
    {17, {0.44757, 0.40745}}, /* standard light A */
    {20, {0.33242, 0.34743}}, /* D55              */
    {21, {0.31271, 0.32902}}, /* D65              */
    {22, {0.29902, 0.31485}}, /* D75              */
    {23, {0.34567, 0.35850}}, /* D50              */
};

int okp__illuminant_xy(uint32_t code, double xy[2])
{
    for (size_t i = 0; i < sizeof ILLUMINANTS / sizeof ILLUMINANTS[0]; i++) {
        if (ILLUMINANTS[i].code == code) {
            xy[0] = ILLUMINANTS[i].xy[0];
            xy[1] = ILLUMINANTS[i].xy[1];
            return 0;
        }
    }
    return -1;
}

double okp__illuminant_temp(uint32_t code)
{
    double xy[2], temp, tint;
    if (okp__illuminant_xy(code, xy) != 0) return 0.0;
    okp__cct_from_xy(xy, &temp, &tint);
    return temp;
}

/* Bradford cone response matrix (Lam 1985; ICC.1:2010 annex E, equation E.1). */
static const double BRADFORD[9] = {0.8951, 0.2664, -0.1614, -0.7502, 1.7135, 0.0367, 0.0389, -0.0685, 1.0296};

int okp__white_adaptable(const double xy[2])
{
    double w[3], d[3];
    if (!(xy[1] > 1e-6) || !isfinite(xy[0]) || !isfinite(xy[1])) return 0;
    okp__xy_to_xyz(xy, w);
    okp__xy_to_xyz(okp__xy_d50, d);
    okp__m3_vec(BRADFORD, w, w);
    okp__m3_vec(BRADFORD, d, d);
    for (int i = 0; i < 3; i++)
        if (!(w[i] >= OKP__WHITE_FLOOR * d[i] && w[i] * OKP__WHITE_FLOOR <= d[i])) return 0;
    return 1;
}

void okp__bradford(const double from_xy[2], const double to_xy[2], double m[9])
{
    double inv[9], a[3], b[3], d[9] = {0};
    okp__m3_inv(BRADFORD, inv); /* a constant, well-conditioned matrix */
    okp__xy_to_xyz(from_xy, a);
    okp__xy_to_xyz(to_xy, b);
    okp__m3_vec(BRADFORD, a, a);
    okp__m3_vec(BRADFORD, b, b);
    for (int i = 0; i < 3; i++) {
        /* Cone responses of any white on the temp / tint scales are positive; the floor only
           keeps the division safe for a nonsense chromaticity. */
        double num = b[i] > 1e-6 ? b[i] : 1e-6, den = a[i] > 1e-6 ? a[i] : 1e-6;
        d[i * 4] = num / den;
    }
    okp__m3_mul(d, BRADFORD, m);
    okp__m3_mul(inv, m, m);
}

/*
 * Linear Rec.2020 -> XYZ from the primaries and white of BT.2020-2 table 3: the columns are the
 * XYZ of the primaries, scaled so that RGB (1,1,1) is the D65 white with Y = 1 (the standard
 * derivation of an RGB space's matrix, e.g. SMPTE RP 177).
 */
void okp__work_to_xyz(double m[9])
{
    static const double PRIM[3][2] = {{0.708, 0.292}, {0.170, 0.797}, {0.131, 0.046}};
    double p[9], pinv[9], w[3], s[3];
    for (int j = 0; j < 3; j++) {
        double xyz[3];
        okp__xy_to_xyz(PRIM[j], xyz);
        for (int i = 0; i < 3; i++) p[i * 3 + j] = xyz[i];
    }
    okp__m3_inv(p, pinv);
    okp__xy_to_xyz(okp__xy_d65, w);
    okp__m3_vec(pinv, w, s);
    okp__m3_scale_cols(p, s, m);
}

void okp__xyz_to_work(double m[9])
{
    double f[9];
    okp__work_to_xyz(f);
    okp__m3_inv(f, m);
}

void okp__xyz_d50_to_work(double m[9])
{
    double a[9], w[9];
    okp__bradford(okp__xy_d50, okp__xy_d65, a);
    okp__xyz_to_work(w);
    okp__m3_mul(w, a, m);
}
