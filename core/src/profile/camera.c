/*
 * camera.c - the camera colour model (WP-A3): DNG 1.4 chapter 6, "Mapping Camera Color Space
 * to CIE XYZ Space". Declarations: profile/profile.h.
 *
 * In short. A ColorMatrix maps XYZ to the camera's native RGB for a scene lit by one
 * calibration illuminant. A profile (or a DNG) carries one or two of them; for a scene white
 * of correlated colour temperature T the matrix in force is the mix of the two, weighted
 * linearly in 1 / T. Because the weight depends on the white and the white is what a camera
 * neutral is translated to, neutral -> white is a fixed-point problem; white -> neutral is
 * direct.
 */
#include "profile/profile.h"

#include <math.h>
#include <string.h>

static int finite9(const double m[9])
{
    for (int i = 0; i < 9; i++)
        if (!isfinite(m[i])) return 0;
    return 1;
}

static int usable(const double m[9])
{
    double inv[9];
    return finite9(m) && okp__m3_inv(m, inv) == 0;
}

static void copy_pair(okp__cam_color *c, int dst, const okp__cam_input *in, int src)
{
    c->illuminant[dst] = in->illuminant[src];
    c->temp[dst] = okp__illuminant_temp(in->illuminant[src]);
    memcpy(c->cm[dst], in->cm[src], sizeof c->cm[dst]);
    if (in->has_cc[src] && usable(in->cc[src])) memcpy(c->cc[dst], in->cc[src], sizeof c->cc[dst]);
    else okp__m3_identity(c->cc[dst]);
    if (in->has_fm[src] && usable(in->fm[src])) memcpy(c->fm[dst], in->fm[src], sizeof c->fm[dst]);
    else c->has_fm = 0;
}

int okp__cam_color_init(okp__cam_color *c, const okp__cam_input *in, okp_err *err)
{
    memset(c, 0, sizeof *c);
    int ok[2];
    for (int i = 0; i < 2; i++) ok[i] = in->has_cm[i] && usable(in->cm[i]);
    if (!ok[0] && !ok[1]) return okp__fail(err, OKP_E_FORMAT, "no usable colour matrix (ColorMatrix missing or singular)");

    c->ab[0] = c->ab[1] = c->ab[2] = 1.0;
    if (in->has_ab && in->ab[0] > 0 && in->ab[1] > 0 && in->ab[2] > 0 && isfinite(in->ab[0] + in->ab[1] + in->ab[2]))
        memcpy(c->ab, in->ab, sizeof c->ab);

    c->has_fm = 1; /* cleared by copy_pair when an illuminant in use has none */
    double t0 = ok[0] ? okp__illuminant_temp(in->illuminant[0]) : 0.0;
    double t1 = ok[1] ? okp__illuminant_temp(in->illuminant[1]) : 0.0;
    if (ok[0] && ok[1] && t0 > 0.0 && t1 > 0.0 && t0 != t1) {
        c->n = 2;
        int lo = t0 < t1 ? 0 : 1;
        copy_pair(c, 0, in, lo);
        copy_pair(c, 1, in, 1 - lo);
    } else {
        /* One matrix. With two present but not interpolable (an illuminant this library has
           no chromaticity for, or twice the same one) the second is the daylight calibration by
           DNG convention, unless only the first has a known illuminant. */
        c->n = 1;
        int pick = ok[1] ? 1 : 0;
        if (ok[0] && ok[1] && t0 > 0.0 && !(t1 > 0.0)) pick = 0;
        copy_pair(c, 0, in, pick);
        memcpy(c->cm[1], c->cm[0], sizeof c->cm[1]);
        memcpy(c->cc[1], c->cc[0], sizeof c->cc[1]);
        memcpy(c->fm[1], c->fm[0], sizeof c->fm[1]);
        c->illuminant[1] = c->illuminant[0];
        c->temp[1] = c->temp[0];
    }
    return OKP_OK;
}

double okp__cam_weight(const okp__cam_color *c, double temp)
{
    if (c->n < 2) return 1.0;
    if (!(temp > c->temp[0])) return 1.0; /* also NaN */
    if (temp >= c->temp[1]) return 0.0;
    double g = (1.0 / temp - 1.0 / c->temp[1]) / (1.0 / c->temp[0] - 1.0 / c->temp[1]);
    return g < 0.0 ? 0.0 : (g > 1.0 ? 1.0 : g);
}

static void mix(const double a[9], const double b[9], double g, double out[9])
{
    for (int i = 0; i < 9; i++) out[i] = g * a[i] + (1.0 - g) * b[i];
}

static double weight_for_white(const okp__cam_color *c, const double white_xy[2])
{
    if (c->n < 2) return 1.0;
    double temp, tint;
    okp__cct_from_xy(white_xy, &temp, &tint);
    return okp__cam_weight(c, temp);
}

/* AnalogBalance * CameraCalibration for weight g: reference camera -> this camera. */
static void ab_cc(const okp__cam_color *c, double g, double out[9])
{
    double cc[9];
    mix(c->cc[0], c->cc[1], g, cc);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) out[i * 3 + j] = c->ab[i] * cc[i * 3 + j];
}

static void xyz_to_camera(const okp__cam_color *c, double g, double m[9])
{
    double cm[9], abcc[9];
    mix(c->cm[0], c->cm[1], g, cm);
    ab_cc(c, g, abcc);
    okp__m3_mul(abcc, cm, m);
}

void okp__cam_xyz_to_camera(const okp__cam_color *c, const double white_xy[2], double m[9])
{
    xyz_to_camera(c, weight_for_white(c, white_xy), m);
}

static int neutral_ok(const double n[3])
{
    for (int i = 0; i < 3; i++)
        if (!(n[i] > 1e-6 && n[i] < 1e6)) return 0;
    return 1;
}

int okp__cam_xy_to_neutral(const okp__cam_color *c, const double white_xy[2], double neutral[3])
{
    double m[9], xyz[3], cam[3];
    okp__cam_xyz_to_camera(c, white_xy, m);
    okp__xy_to_xyz(white_xy, xyz);
    okp__m3_vec(m, xyz, cam);
    if (!(cam[0] > 0.0 && cam[1] > 0.0 && cam[2] > 0.0) || !isfinite(cam[0] + cam[1] + cam[2])) {
        neutral[0] = neutral[1] = neutral[2] = 1.0;
        return -1;
    }
    neutral[0] = cam[0] / cam[1];
    neutral[1] = 1.0;
    neutral[2] = cam[2] / cam[1];
    return neutral_ok(neutral) ? 0 : -1;
}

int okp__cam_neutral_to_xy(const okp__cam_color *c, const double neutral[3], double xy[2])
{
    xy[0] = okp__xy_d50[0];
    xy[1] = okp__xy_d50[1];
    if (!neutral_ok(neutral)) return -1;
    /*
     * xy <- chromaticity of inverse(XYZ -> camera at xy) * neutral. One step is exact for a
     * single matrix. With two, the map is a contraction for real profiles (the matrix moves
     * slowly with the white); from pass 24 on each step is averaged with the previous point,
     * which also settles a white that sits on the kink of the weight at a calibration
     * illuminant.
     */
    for (int pass = 0; pass < 96; pass++) {
        double m[9], inv[9], xyz[3], next[2];
        okp__cam_xyz_to_camera(c, xy, m);
        if (okp__m3_inv(m, inv) != 0) return -1;
        okp__m3_vec(inv, neutral, xyz);
        if (okp__xyz_to_xy(xyz, next) != 0) {
            xy[0] = okp__xy_d50[0];
            xy[1] = okp__xy_d50[1];
            return -1;
        }
        double delta = fabs(next[0] - xy[0]) + fabs(next[1] - xy[1]);
        if (pass >= 24) {
            next[0] = 0.5 * (next[0] + xy[0]);
            next[1] = 0.5 * (next[1] + xy[1]);
        }
        xy[0] = next[0];
        xy[1] = next[1];
        if (delta < 1e-13 || c->n < 2) break;
    }
    return 0;
}

int okp__cam_white_usable(const double neutral[3], const double white_xy[2])
{
    double hi = fmax(neutral[0], fmax(neutral[1], neutral[2])), lo = fmin(neutral[0], fmin(neutral[1], neutral[2]));
    return isfinite(hi) && lo > 0.0 && lo >= OKP__WHITE_FLOOR * hi && okp__white_adaptable(white_xy);
}

/* The white and neutral of the light (temp, tint) when it is usable; else -1. */
static int white_at(const okp__cam_color *c, double temp, double tint, double xy[2], double neutral[3])
{
    okp__cct_to_xy(temp, tint, xy);
    neutral[0] = neutral[1] = neutral[2] = 1.0;
    if (c) {
        double m[9], xyz[3], cam[3];
        okp__cam_xyz_to_camera(c, xy, m);
        okp__xy_to_xyz(xy, xyz);
        okp__m3_vec(m, xyz, cam);
        if (!(cam[1] > 0.0) || !isfinite(cam[0] + cam[1] + cam[2])) return -1;
        neutral[0] = cam[0] / cam[1];
        neutral[2] = cam[2] / cam[1];
    }
    return okp__cam_white_usable(neutral, xy) ? 0 : -1;
}

int okp__cam_white(const okp__cam_color *c, double temp, double tint, double xy[2], double neutral[3],
                   double *tint_used)
{
    if (tint_used) *tint_used = tint;
    if (white_at(c, temp, tint, xy, neutral) == 0) return 0;
    if (white_at(c, temp, 0.0, xy, neutral) != 0) {
        xy[0] = okp__xy_d50[0];
        xy[1] = okp__xy_d50[1];
        neutral[0] = neutral[1] = neutral[2] = 1.0;
        if (tint_used) *tint_used = 0.0;
        return -1;
    }
    /*
     * The matrix depends on the temperature only, and along an isotherm the white moves on a
     * straight line in uv. Every condition of "usable" is a linear inequality in XYZ up to a
     * positive common factor, hence linear in the tint: the usable tints form one interval
     * around 0. Bisect for its end.
     */
    double ok = 0.0, bad = tint;
    for (int i = 0; i < 64; i++) {
        double mid = 0.5 * (ok + bad);
        if (white_at(c, temp, mid, xy, neutral) == 0) ok = mid;
        else bad = mid;
    }
    white_at(c, temp, ok, xy, neutral);
    if (tint_used) *tint_used = ok;
    return 1;
}

int okp__cam_to_xyz_d50(const okp__cam_color *c, const double neutral[3], const double white_xy[2], double m[9])
{
    okp__m3_identity(m);
    if (!neutral_ok(neutral)) return -1;
    double g = weight_for_white(c, white_xy), d50[3];
    okp__xy_to_xyz(okp__xy_d50, d50);

    if (c->has_fm) {
        /* FM * inverse(diag(reference neutral)) * inverse(AB * CC) * diag(neutral). */
        double fm[9], abcc[9], ref[9], rn[3], one[3] = {1.0, 1.0, 1.0}, w[3], inv_rn[3];
        mix(c->fm[0], c->fm[1], g, fm);
        /* A ForwardMatrix sends the white-balanced camera white to D50 by definition; files
           carry it rounded to four places, so restore the property exactly. */
        okp__m3_vec(fm, one, w);
        if (!(w[0] > 0.0 && w[1] > 0.0 && w[2] > 0.0)) return -1;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) fm[i * 3 + j] *= d50[i] / w[i];
        ab_cc(c, g, abcc);
        if (okp__m3_inv(abcc, ref) != 0) return -1;
        okp__m3_vec(ref, neutral, rn);
        if (!neutral_ok(rn)) return -1;
        for (int i = 0; i < 3; i++) inv_rn[i] = 1.0 / rn[i];
        okp__m3_scale_cols(fm, inv_rn, m);  /* FM * diag(1 / rn)   */
        okp__m3_mul(m, ref, m);             /* ... * inverse(AB CC) */
        okp__m3_scale_cols(m, neutral, m);  /* ... * diag(neutral)  */
        return 0;
    }

    /* Bradford(white -> D50) * inverse(AB * CC * CM) * diag(neutral), then Y(white) = 1. */
    double x2c[9], c2x[9], ca[9], one[3] = {1.0, 1.0, 1.0}, w[3];
    xyz_to_camera(c, g, x2c);
    if (okp__m3_inv(x2c, c2x) != 0) return -1;
    okp__bradford(white_xy, okp__xy_d50, ca);
    okp__m3_mul(ca, c2x, m);
    okp__m3_scale_cols(m, neutral, m);
    okp__m3_vec(m, one, w);
    if (!(w[1] > 0.0) || !isfinite(w[1])) {
        okp__m3_identity(m);
        return -1;
    }
    for (int i = 0; i < 9; i++) m[i] /= w[1];
    return 0;
}

int okp__cam_to_work(const okp__cam_color *c, const double neutral[3], const double white_xy[2], double m[9])
{
    double x[9], w[9];
    if (okp__cam_to_xyz_d50(c, neutral, white_xy, x) != 0) {
        okp__m3_identity(m);
        return -1;
    }
    okp__xyz_d50_to_work(w);
    okp__m3_mul(w, x, m);
    /*
     * (1,1,1) now maps to (1,1,1) up to the error of the white that came with the neutral
     * (1e-13 from the fixed point, the four-place rounding of D50 nowhere: both paths meet the
     * same D50). Make it exact: divide each row by its sum. A row sum far from 1 means the
     * white does not belong to the neutral, which is a caller's bug; leave such a matrix alone.
     */
    for (int i = 0; i < 3; i++) {
        double s = m[i * 3] + m[i * 3 + 1] + m[i * 3 + 2];
        if (fabs(s - 1.0) < 1e-6)
            for (int j = 0; j < 3; j++) m[i * 3 + j] /= s;
    }
    return 0;
}
