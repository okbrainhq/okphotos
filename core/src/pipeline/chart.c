/*
 * chart.c - the synthetic test chart (docs/PIPELINE.md, "Synthetic chart").
 *
 * The chart is a pure function of normalised position, so it looks the same at every size and
 * scale. It is defined in linear sRGB and returned in the working space (linear Rec.2020).
 */
#include "okp_internal.h"

#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Linear RGB conversion between BT.709/sRGB and BT.2020 primaries, both D65 (ITU-R BT.2087-0). */
const float okp__srgb_to_rec2020[3][3] = {
    {0.627404f, 0.329283f, 0.043313f},
    {0.069097f, 0.919540f, 0.011362f},
    {0.016391f, 0.088013f, 0.895595f},
};
const float okp__rec2020_to_srgb[3][3] = {
    {1.660491f, -0.587641f, -0.072850f},
    {-0.124550f, 1.132900f, -0.008349f},
    {-0.018151f, -0.100579f, 1.118730f},
};

static double srgb_decode(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static void hsv(double h, double s, double val, double rgb[3])
{
    double hp = fmod(h, 360.0) / 60.0;
    double c = val * s;
    double x = c * (1.0 - fabs(fmod(hp, 2.0) - 1.0));
    double m = val - c;
    double r = 0, g = 0, b = 0;
    switch ((int)hp) {
    case 0: r = c; g = x; break;
    case 1: r = x; g = c; break;
    case 2: g = c; b = x; break;
    case 3: g = x; b = c; break;
    case 4: r = x; b = c; break;
    default: r = c; b = x; break;
    }
    rgb[0] = r + m;
    rgb[1] = g + m;
    rgb[2] = b + m;
}

/* The chart in linear sRGB. */
static void chart_srgb(double u, double v, double rgb[3])
{
    static const double BARS[8][3] = {{.75, .75, .75}, {.75, .75, 0}, {0, .75, .75}, {0, .75, 0},
                                      {.75, 0, .75},   {.75, 0, 0},   {0, 0, .75},   {0, 0, 0}};
    static const double PATCHES[6][3] = {{.44, .22, .14}, {.70, .42, .30}, {.25, .32, .50},
                                         {.30, .36, .14}, {.78, .70, .50}, {.18, .18, .18}};
    const double border = 0.004, marker = 0.05;

    if (u < 0) u = 0;
    if (u > 1) u = 1;
    if (v < 0) v = 0;
    if (v > 1) v = 1;

    /* Frame: 18% grey, so a crop that loses an edge is visible. */
    if (u < border || u > 1.0 - border || v < border || v > 1.0 - border) {
        rgb[0] = rgb[1] = rgb[2] = 0.18;
        return;
    }
    /* Corner markers: TL red, TR green, BL blue, BR white. They identify rotation and flips. */
    int left = u < border + marker, right = u > 1.0 - border - marker;
    int top = v < border + marker, bottom = v > 1.0 - border - marker;
    if ((left || right) && (top || bottom)) {
        rgb[0] = (top && left) || (bottom && right) ? 1.0 : 0.0;
        rgb[1] = (top && right) || (bottom && right) ? 1.0 : 0.0;
        rgb[2] = bottom ? 1.0 : 0.0;
        return;
    }

    if (v < 0.30) { /* colour bars at 75% */
        int i = (int)(u * 8.0);
        if (i > 7) i = 7;
        rgb[0] = BARS[i][0];
        rgb[1] = BARS[i][1];
        rgb[2] = BARS[i][2];
    } else if (v < 0.42) { /* linear ramp 0..1 */
        rgb[0] = rgb[1] = rgb[2] = u;
    } else if (v < 0.50) { /* highlight ramp 0..4: scene values above the white point */
        rgb[0] = rgb[1] = rgb[2] = u * 4.0;
    } else if (v < 0.62) { /* 16 grey steps, evenly spaced in sRGB code values */
        int i = (int)(u * 16.0);
        if (i > 15) i = 15;
        rgb[0] = rgb[1] = rgb[2] = srgb_decode(i / 15.0);
    } else if (v < 0.82) { /* hue sweep: saturated above, half saturated below */
        hsv(u * 360.0, v < 0.72 ? 1.0 : 0.5, 0.8, rgb);
    } else if (u < 0.5) { /* zone plate: resampling and aliasing */
        double du = u - 0.25, dv = v - 0.91;
        double val = 0.5 + 0.5 * cos(M_PI * 3000.0 * (du * du + dv * dv));
        rgb[0] = rgb[1] = rgb[2] = val * 0.8;
    } else { /* memory colours: skin tones, sky, foliage, sand, dark grey */
        int i = (int)((u - 0.5) * 12.0);
        if (i > 5) i = 5;
        rgb[0] = PATCHES[i][0];
        rgb[1] = PATCHES[i][1];
        rgb[2] = PATCHES[i][2];
    }
}

void okp__chart_rgb(double u, double v, float out[3])
{
    double s[3];
    chart_srgb(u, v, s);
    for (int c = 0; c < 3; c++) {
        out[c] = (float)(okp__srgb_to_rec2020[c][0] * s[0] + okp__srgb_to_rec2020[c][1] * s[1] +
                         okp__srgb_to_rec2020[c][2] * s[2]);
    }
}

int okp__chart_fill(okp_base *base, const okp_cancel *cancel, okp_err *err)
{
    for (uint32_t y = 0; y < base->height; y++) {
        if ((y & 63u) == 0 && okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
        float *row = base->px + (size_t)y * base->stride;
        double v = (y + 0.5) / base->height;
        for (uint32_t x = 0; x < base->width; x++) {
            okp__chart_rgb((x + 0.5) / base->width, v, row + (size_t)x * 3);
        }
    }
    return OKP_OK;
}
