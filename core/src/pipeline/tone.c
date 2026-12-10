/*
 * tone.c - stages 7 + 8 (the matrix kernel) and stage 9: highlights, shadows, whites, blacks.
 *
 * Stage 9 is global and luminance based (docs/PIPELINE.md section 3). A pixel's Rec.2020
 * luminance Y selects a gain and an offset, and all three channels get the same pair:
 *
 *     rgb' = rgb * gain(Y) + offset(Y)
 *
 * so hue and (linear) saturation are kept, apart from the grey veil a positive `blacks` adds on
 * purpose. The map of Y itself is four maps applied one after the other:
 *
 *     highlights   Y * 2^(a * 1.0 * mH)   mH = smoothstep of stops from 0 to 3.5 above 18 % grey
 *     shadows      Y * 2^(a * 2.0 * mS)   mS = 1 - smoothstep from -5 to 0.5 stops
 *     whites       Y * 2^(a * 1.0 * mW)   mW = smoothstep from 0 stops to scene white (2.47 stops)
 *     blacks < 0   Y * (1 - exp(-Y / t))  t = 0.04 * -a : a soft toe, white stays where it is
 *     blacks > 0   Y + b * exp(-Y / 0.25) b = 0.02 * a  : lifts black, fades out towards white
 *
 * with a = slider / 100. Each of the four is increasing in Y for every slider value (the
 * steepest mask slope times the range in stops stays below 1 stop per stop), and each is
 * increasing in its slider for every Y. A composition of increasing maps is increasing, so the
 * whole stage can never invert tones, whatever the combination of sliders, and every slider is
 * monotonic on its own.
 *
 * Reach: highlights -100 brings scene value 2.0 (one stop above sensor white) down to 1.0, and
 * whites -100 one more stop, so together they show the chart's whole 0..4 highlight ramp.
 * Middle grey moves by less than 0.05 stops for any single slider except blacks.
 */
#include "pipeline/stages.h"

#include <math.h>

void okp__k_matrix(const float m[3][3], float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float m00 = m[0][0], m01 = m[0][1], m02 = m[0][2];
    const float m10 = m[1][0], m11 = m[1][1], m12 = m[1][2];
    const float m20 = m[2][0], m21 = m[2][1], m22 = m[2][2];
    for (size_t i = 0; i < n; i++) {
        float x = r[i], y = g[i], z = b[i];
        r[i] = m00 * x + m01 * y + m02 * z;
        g[i] = m10 * x + m11 * y + m12 * z;
        b[i] = m20 * x + m21 * y + m22 * z;
    }
}

static double smoothstep(double e0, double e1, double x)
{
    double t = (x - e0) / (e1 - e0);
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

/* Stops above middle grey; a large negative number for black. */
static double stops(double y)
{
    return y > 1e-12 ? log2(y / OKP__MID_GREY) : -40.0;
}

double okp__tone_eval(double y, double highlights, double shadows, double whites, double blacks,
                      double *offset)
{
    const double white_stops = 2.4739311883324122; /* log2(1 / 0.18) */
    double gain = 1.0, off = 0.0;
    if (!(y > 0.0)) y = 0.0;

    if (highlights != 0.0) {
        double k = exp2(highlights / 100.0 * 1.0 * smoothstep(0.0, 3.5, stops(y)));
        gain *= k;
        y *= k;
    }
    if (shadows != 0.0) {
        double k = exp2(shadows / 100.0 * 2.0 * (1.0 - smoothstep(-5.0, 0.5, stops(y))));
        gain *= k;
        y *= k;
    }
    if (whites != 0.0) {
        double k = exp2(whites / 100.0 * 1.0 * smoothstep(0.0, white_stops, stops(y)));
        gain *= k;
        y *= k;
    }
    if (blacks < 0.0) {
        double t = 0.04 * (-blacks / 100.0);
        gain *= -expm1(-y / t);
    } else if (blacks > 0.0) {
        off = 0.02 * (blacks / 100.0) * exp(-y / 0.25);
    }
    if (offset) *offset = off;
    return gain;
}

void okp__tone_build(okp__tone *t, double highlights, double shadows, double whites, double blacks)
{
    for (int i = 0; i <= OKP__TONE_LUT_N + 1; i++) {
        double u = (double)(i > OKP__TONE_LUT_N ? OKP__TONE_LUT_N : i) / OKP__TONE_LUT_N;
        double y = (double)OKP__TONE_Y_MAX * u * u * u * u;
        double off;
        t->lut[i][0] = (float)okp__tone_eval(y, highlights, shadows, whites, blacks, &off);
        t->lut[i][1] = (float)off;
    }
}

void okp__k_tone(const okp__tone *t, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float scale = 1.0f / OKP__TONE_Y_MAX;
    for (size_t i = 0; i < n; i++) {
        float y = OKP__LUMA_R * r[i] + OKP__LUMA_G * g[i] + OKP__LUMA_B * b[i];
        /* Written so that NaN and negative luminance select the first entry. */
        y = y > 0.0f ? (y < OKP__TONE_Y_MAX ? y : OKP__TONE_Y_MAX) : 0.0f;
        float u = sqrtf(sqrtf(y * scale)) * (float)OKP__TONE_LUT_N;
        int k = (int)u;
        float f = u - (float)k;
        float gain = t->lut[k][0] + f * (t->lut[k + 1][0] - t->lut[k][0]);
        float off = t->lut[k][1] + f * (t->lut[k + 1][1] - t->lut[k][1]);
        r[i] = r[i] * gain + off;
        g[i] = g[i] * gain + off;
        b[i] = b[i] * gain + off;
    }
}
