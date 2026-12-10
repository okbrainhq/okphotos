/*
 * sharpen.c - pipeline stage 14, output sharpening (WP-A8b; docs/PIPELINE.md 19.3).
 *
 * An unsharp mask (the photographic technique, as in every editor) on luma: the picture minus a
 * Gaussian blur of itself is the detail, and `amount` of it is added back. Choices and why:
 *
 *   - After the resize, on output pixels: sharpening is for the medium the file is made for, so
 *     `radius` is in output pixels (docs/PARAMS.md) and a 2048 px export is sharpened at its own
 *     scale, not at the sensor's.
 *   - On sRGB-encoded values: the transfer curve is close to perceptually uniform, so a halo is
 *     about equally visible on dark and light edges (in linear light the same mask makes harsh
 *     dark halos and weak light ones).
 *   - On luma only, with the same change added to R', G' and B': colour edges do not get coloured
 *     fringes, greys stay grey, and chroma noise is not amplified.
 *   - D is computed as weighted differences (sum w_i (y_i - y_centre)), separably: a horizontal
 *     pass of differences, then a vertical pass of those plus a vertical pass of differences of
 *     the luma itself. A flat field therefore gives exactly 0 (not a rounding residue), so flat
 *     areas, black and white are untouched bit for bit.
 *   - Edges repeat the outermost pixel, so a picture's border is not darkened or lightened.
 *   - The overshoot at a step of height h is at most k * h / 2 (the mask of a step never exceeds
 *     half the step), and the result is clamped to 0..1.
 */
#include "encode/okp_export.h"

#include <math.h>
#include <string.h>

int okp__sharpen_init(okp__sharpen *s, double amount, double radius)
{
    memset(s, 0, sizeof *s);
    if (!(amount > 0.0)) return 0;
    if (amount > 150.0) amount = 150.0;
    if (!(radius >= 0.5)) radius = 0.5;
    if (radius > 3.0) radius = 3.0;
    s->k = (float)(amount / 100.0);
    s->taps = (uint32_t)ceil(3.0 * radius);
    double w[32], sum = 0.0;
    for (uint32_t i = 0; i <= s->taps; i++) {
        w[i] = exp(-0.5 * (double)(i * i) / (radius * radius));
        sum += i ? 2.0 * w[i] : w[i];
    }
    for (uint32_t i = 0; i <= s->taps; i++) s->w[i] = (float)(w[i] / sum);
    return 1;
}

void okp__sharpen_luma(const float *restrict rgb, float *restrict y, size_t n)
{
    for (size_t i = 0; i < n; i++, rgb += 3) y[i] = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

void okp__sharpen_hdiff(const okp__sharpen *s, const float *restrict y, float *restrict h, size_t n)
{
    const int64_t last = (int64_t)n - 1, t = (int64_t)s->taps;
    for (int64_t x = 0; x < (int64_t)n; x++) {
        const float c = y[x];
        float d = 0.0f;
        if (x >= t && x + t <= last) {
            for (int64_t i = 1; i <= t; i++) d += s->w[i] * ((y[x - i] - c) + (y[x + i] - c));
        } else {
            for (int64_t i = 1; i <= t; i++) {
                int64_t a = x - i < 0 ? 0 : x - i, b = x + i > last ? last : x + i;
                d += s->w[i] * ((y[a] - c) + (y[b] - c));
            }
        }
        h[x] = d;
    }
}

void okp__sharpen_row(const okp__sharpen *s, const float *const *rows, const float *const *hrows, const float *rgb,
                      float *out, size_t n)
{
    const uint32_t t = s->taps;
    const float *yc = rows[t], *hc = hrows[t];
    const float k = s->k;
    for (size_t x = 0; x < n; x++) {
        /* D = sum_j w_j (h(y+j) + (Y(y+j) - Y(y))): the blur minus the pixel, exactly 0 when flat. */
        const float c = yc[x];
        float d = s->w[0] * hc[x];
        for (uint32_t j = 1; j <= t; j++)
            d += s->w[j] * ((hrows[t - j][x] + hrows[t + j][x]) + ((rows[t - j][x] - c) + (rows[t + j][x] - c)));
        const float delta = -k * d;
        for (int ch = 0; ch < 3; ch++) {
            float v = rgb[3 * x + ch] + delta;
            out[3 * x + ch] = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
        }
    }
}
