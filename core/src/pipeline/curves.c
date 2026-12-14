/*
 * curves.c - stage 10: the look's base curve, contrast and the user curves.
 *
 * The master curve T is a function of one variable, baked into one table:
 *
 *   scene-linear x
 *     -> look curve            scene-linear in, display-linear out
 *     -> clamp to 0..1         from here on the value is display-referred
 *     -> sRGB encode           contrast and curves work on encoded values, the axis a histogram
 *     -> contrast                and a curve editor show (docs/PARAMS.md: "display-referred")
 *     -> curve.rgb
 *     -> sRGB decode           display-linear 0..1
 *
 * How T meets a pixel. Applying a tone curve to R, G and B separately changes their ratios, so
 * hues drift (a saturated green turns yellow, a blue sky turns cyan where it clips). Instead T is
 * evaluated for the smallest and the largest channel only, and the pixel is mapped by the one
 * affine function that sends min -> T(min) and max -> T(max):
 *
 *     out_c = T(min) + (c - min) * (T(max) - T(min)) / (max - min)
 *
 * The middle channel keeps its relative position between the other two, which is exactly
 * "constant hue" in the hexcone (HSV) sense for the working primaries, while saturation still
 * follows the curve the way it does for a per-channel curve (more contrast, more saturation).
 * Neutral pixels (min == max) get T directly. This is the hue-stable way of applying an RGB tone
 * curve that raw converters commonly use; it also needs two table lookups per pixel, not three.
 *
 * The clamp is part of the stage for every look, "linear" included: a curve "continues flat
 * outside its first and last point", so the identity curve already means "clip to 0..1", and
 * making the clamp unconditional keeps the result continuous when contrast or a curve moves
 * away from neutral. With T = clamp the formula above is a hue-preserving clip: an overexposed
 * colour fades towards white without changing hue and a negative channel is brought to zero by
 * reducing chroma. Scene values above 1 that should stay visible are brought down before this
 * stage by exposure, highlights and whites.
 *
 * curve.r, curve.g and curve.b are meant to change colour, so they are plain per-channel tables
 * applied afterwards, and only when one of them is set. Their channels are the red, green and
 * blue of the sRGB primaries, not of the working space: those are the channels the histogram
 * shows and a curve editor draws over, so "pull the red curve down" lowers the red histogram and
 * nothing else. (In Rec.2020 channels the same curve would move all three sRGB channels and send
 * a grey out of the sRGB gamut.) The driver converts to linear sRGB with the stage 13 gamut map,
 * applies the tables and converts back, so the meaning of an edit does not depend on which
 * output colour space is asked for later.
 *
 * Look curves. A normalised Naka-Rushton (Michaelis-Menten) sigmoid, the classic model of a
 * photographic / photoreceptor response in log exposure (Naka and Rushton 1966):
 *
 *     y = (1 + s) * x^n / (x^n + s),     s = p * (1 - g) / (g - p),  p = g^n,  g = 0.18
 *
 * s is solved so that middle grey maps to itself; y(0) = 0 and y(1) = 1 by construction. n is
 * the toe contrast; the log-log slope at middle grey is n * (1 - g / (1 + s)) and falls to
 * n * s / (1 + s) at white, which is the shoulder. standard: n = 1.4 (slope 1.26 at grey);
 * neutral: n = 1.15 (slope 1.09); linear: the identity. Because grey and white are fixed points
 * of every look, switching looks changes contrast and not exposure.
 */
#include "pipeline/stages.h"

#include <math.h>

static double clamp01d(double v)
{
    return v > 0.0 ? (v < 1.0 ? v : 1.0) : 0.0;
}

static double sigmoid(double x, double n)
{
    const double g = OKP__MID_GREY;
    double p = pow(g, n);
    double s = p * (1.0 - g) / (g - p);
    double xn = pow(x, n);
    return (1.0 + s) * xn / (xn + s);
}

double okp__look_curve(uint32_t look, double x)
{
    if (!(x > 0.0)) return 0.0;
    switch (look) {
    case OKP_LOOK_STANDARD: return sigmoid(x, 1.4);
    case OKP_LOOK_NEUTRAL:  return sigmoid(x, 1.15);
    default:                return x;
    }
}

/*
 * Contrast: a power curve on each side of encoded middle grey p,
 *     e < p:  p * (e / p)^k            e >= p:  1 - (1 - p) * ((1 - e) / (1 - p))^k
 * with k = 2^(0.8 * contrast / 100), i.e. 0.57..1.74. Black, grey and white are fixed, the slope
 * at grey is k from both sides, and the curve is increasing for every k.
 */
double okp__contrast_curve(double contrast, double e)
{
    static const double p = 0.46135612950044164; /* okp__srgb_oetf(0.18) */
    if (contrast == 0.0) return e;
    double k = exp2(0.8 * contrast / 100.0);
    e = clamp01d(e);
    if (e < p) return p * pow(e / p, k);
    return 1.0 - (1.0 - p) * pow((1.0 - e) / (1.0 - p), k);
}

/*
 * Monotone piecewise cubic Hermite interpolation. Tangents follow F. N. Fritsch and
 * R. E. Carlson, "Monotone Piecewise Cubic Interpolation", SIAM J. Numer. Anal. 17(2), 1980, in
 * the weighted-harmonic-mean form of Fritsch and Butland (1984): zero where the data turns,
 * otherwise a harmonic mean of the two neighbouring slopes, which can never overshoot.
 */
static double end_tangent(double h0, double h1, double d0, double d1)
{
    double m = ((2.0 * h0 + h1) * d0 - h0 * d1) / (h0 + h1);
    if ((m > 0.0) != (d0 > 0.0) || d0 == 0.0) return 0.0;
    if ((d0 > 0.0) != (d1 > 0.0) && fabs(m) > 3.0 * fabs(d0)) return 3.0 * d0;
    return m;
}

void okp__spline_init(okp__spline *s, const okp_curve *curve)
{
    uint32_t n = curve->n;
    if (n < 2 || n > OKP_CURVE_MAX_POINTS) {
        s->n = 0;
        return;
    }
    s->n = n;
    for (uint32_t i = 0; i < n; i++) {
        s->x[i] = curve->pt[i][0];
        s->y[i] = curve->pt[i][1];
    }
    double h[OKP_CURVE_MAX_POINTS], d[OKP_CURVE_MAX_POINTS];
    for (uint32_t i = 0; i + 1 < n; i++) {
        h[i] = s->x[i + 1] - s->x[i];
        /* The parser guarantees strictly increasing x; the guard keeps a hand-built struct from
         * dividing by zero. */
        if (!(h[i] > 1e-12)) h[i] = 1e-12;
        d[i] = (s->y[i + 1] - s->y[i]) / h[i];
    }
    if (n == 2) {
        s->m[0] = s->m[1] = d[0];
        return;
    }
    for (uint32_t i = 1; i + 1 < n; i++) {
        if (d[i - 1] * d[i] <= 0.0) {
            s->m[i] = 0.0;
        } else {
            double w1 = 2.0 * h[i] + h[i - 1], w2 = h[i] + 2.0 * h[i - 1];
            s->m[i] = (w1 + w2) / (w1 / d[i - 1] + w2 / d[i]);
        }
    }
    s->m[0] = end_tangent(h[0], h[1], d[0], d[1]);
    s->m[n - 1] = end_tangent(h[n - 2], h[n - 3], d[n - 2], d[n - 3]);
}

double okp__spline_eval(const okp__spline *s, double x)
{
    if (s->n < 2) return x;
    if (!(x > s->x[0])) return s->y[0];
    if (x >= s->x[s->n - 1]) return s->y[s->n - 1];
    uint32_t i = 0;
    while (i + 2 < s->n && x >= s->x[i + 1]) i++;
    double h = s->x[i + 1] - s->x[i];
    if (!(h > 1e-12)) return s->y[i];
    double t = (x - s->x[i]) / h, t2 = t * t, t3 = t2 * t;
    double v = (2.0 * t3 - 3.0 * t2 + 1.0) * s->y[i] + (t3 - 2.0 * t2 + t) * h * s->m[i] +
               (-2.0 * t3 + 3.0 * t2) * s->y[i + 1] + (t3 - t2) * h * s->m[i + 1];
    /* Monotone tangents keep v between the two end values; the clamp removes rounding only. */
    double lo = s->y[i] < s->y[i + 1] ? s->y[i] : s->y[i + 1];
    double hi = s->y[i] < s->y[i + 1] ? s->y[i + 1] : s->y[i];
    return v < lo ? lo : (v > hi ? hi : v);
}

int okp__curve_build_raw(okp__curve *c, uint32_t look, float contrast, const okp_curve *curve_rgb)
{
    if (look == OKP_LOOK_LINEAR && contrast == 0.0f && !curve_rgb->n) return 1;
    okp__spline rgb;
    okp__spline_init(&rgb, curve_rgb);
    const int display_ops = contrast != 0.0f || rgb.n;
    for (int i = 0; i <= OKP__CURVE_LUT_N + 1; i++) {
        double u = (double)(i > OKP__CURVE_LUT_N ? OKP__CURVE_LUT_N : i) / OKP__CURVE_LUT_N;
        double v = clamp01d(okp__look_curve(look, u * u));
        if (display_ops) {
            double e = okp__contrast_curve(contrast, okp__srgb_oetf(v));
            v = okp__srgb_eotf(clamp01d(okp__spline_eval(&rgb, e)));
        }
        c->lut[i] = (float)v;
    }
    return 0;
}

int okp__curve_build(okp__curve *c, const okp_params *p)
{
    return okp__curve_build_raw(c, p->look, p->contrast, &p->curve_rgb);
}

int okp__channel_curves_build_raw(okp__channel_curves *c, const okp_curve *cr, const okp_curve *cg,
                                  const okp_curve *cb)
{
    if (!cr->n && !cg->n && !cb->n) return 1;
    okp__spline ch[3];
    okp__spline_init(&ch[0], cr);
    okp__spline_init(&ch[1], cg);
    okp__spline_init(&ch[2], cb);
    for (int i = 0; i <= OKP__CURVE_LUT_N + 1; i++) {
        double u = (double)(i > OKP__CURVE_LUT_N ? OKP__CURVE_LUT_N : i) / OKP__CURVE_LUT_N;
        double e = okp__srgb_oetf(u * u);
        for (int k = 0; k < 3; k++)
            c->lut[k][i] = ch[k].n ? (float)okp__srgb_eotf(clamp01d(okp__spline_eval(&ch[k], e))) : (float)(u * u);
    }
    return 0;
}

int okp__channel_curves_build(okp__channel_curves *c, const okp_params *p)
{
    return okp__channel_curves_build_raw(c, &p->curve_r, &p->curve_g, &p->curve_b);
}

static inline float clamp01f(float v)
{
    /* Written so that NaN gives 0. */
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

static inline float lut_at(const float *lut, float x)
{
    float u = sqrtf(clamp01f(x)) * (float)OKP__CURVE_LUT_N;
    int k = (int)u;
    float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

void okp__k_curve(const okp__curve *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *lut = c->lut;
    for (size_t i = 0; i < n; i++) {
        float x = r[i], y = g[i], z = b[i];
        float lo = x < y ? x : y, hi = x > y ? x : y;
        if (z < lo) lo = z;
        if (z > hi) hi = z;
        float tlo = lut_at(lut, lo), thi = lut_at(lut, hi);
        float d = hi - lo;
        float k = d > 1e-20f ? (thi - tlo) / d : 0.0f;
        /* The final clamp removes rounding, and turns the NaN a NaN or Inf input leaves into 0. */
        r[i] = clamp01f(tlo + (x - lo) * k);
        g[i] = clamp01f(tlo + (y - lo) * k);
        b[i] = clamp01f(tlo + (z - lo) * k);
    }
}

void okp__k_clamp01(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float x = r[i], y = g[i], z = b[i];
        float lo = x < y ? x : y, hi = x > y ? x : y;
        if (z < lo) lo = z;
        if (z > hi) hi = z;
        /* Inside the range: bit-exact identity. All three are tested (not lo and hi) so that a
         * NaN, which the comparisons above skip, cannot pass as "inside". */
        if (x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f && z >= 0.0f && z <= 1.0f) continue;
        float tlo = clamp01f(lo), thi = clamp01f(hi);
        float d = hi - lo;
        float k = d > 1e-20f ? (thi - tlo) / d : 0.0f;
        r[i] = clamp01f(tlo + (x - lo) * k);
        g[i] = clamp01f(tlo + (y - lo) * k);
        b[i] = clamp01f(tlo + (z - lo) * k);
    }
}

void okp__k_channel_curves(const okp__channel_curves *c, float *restrict r, float *restrict g,
                           float *restrict b, size_t n)
{
    const float *lr = c->lut[0], *lg = c->lut[1], *lb = c->lut[2];
    for (size_t i = 0; i < n; i++) r[i] = lut_at(lr, r[i]);
    for (size_t i = 0; i < n; i++) g[i] = lut_at(lg, g[i]);
    for (size_t i = 0; i < n; i++) b[i] = lut_at(lb, b[i]);
}
