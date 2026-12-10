/*
 * output.c - stage 13: gamut map -> sRGB -> transfer curve -> dither -> integers.
 *
 * 13a, to_display. The row arrives display-referred in linear Rec.2020, 0..1 after stage 10 but
 * possibly outside it again after stage 11. It is converted to linear sRGB with the ITU-R BT.2087
 * matrix. A colour inside the sRGB gamut (all three values in 0..1) passes through untouched.
 * Any other colour is mapped by the one affine function of the pixel that sends its smallest
 * channel to clamp(min) and its largest to clamp(max):
 *
 *     out_c = lo' + (c - lo) * (hi' - lo') / (hi - lo),    lo' = clamp01(lo),  hi' = clamp01(hi)
 *
 * This is a hue-preserving clip in the hexcone (HSV) sense of the output primaries, the same
 * rule stage 10 uses in the working space:
 *   - a negative channel means "more saturated than the display can show": the smallest channel
 *     is raised to 0 with the largest held, the middle one keeping its relative position, so
 *     saturation is clipped at the gamut surface with hue and brightness (value) kept;
 *   - a channel above 1 means "brighter than the display can show at this saturation": the
 *     largest channel is lowered to 1 with the smallest held.
 * It is closed form and branch free in a SIMD version, continuous, never amplifies a small
 * excursion into a large change (each channel moves by no more than the excursion), and is the
 * identity inside the gamut: legal sRGB colours are never dulled, which a soft "gamut
 * compression" knee would do, and hues do not twist the way a per-channel clip twists them.
 * A perceptual (Oklab) chroma reduction is a possible later refinement behind the same kernel.
 *
 * 13b, encode. The sRGB transfer curve of IEC 61966-2-1 from a table over sqrt(linear) (accurate
 * to better than 1e-7, so one table serves 8 and 16 bit). 8-bit output is dithered:
 *
 *     code = floor(encoded * 255 + d),   d = okp__dither(ox, oy) in [1/64, 63/64)
 *
 * d has mean 1/2, so on average this is round(encoded * 255) and smooth gradients do not band.
 * The same d is used for the three channels (a grey stays grey), and because d keeps 1/64 away
 * from 0 and 1 a value that already sits on a code, such as black, white or a flat patch, is
 * never disturbed by rounding noise. 16-bit output is round(encoded * 65535); it has no visible
 * steps to hide.
 */
#include "pipeline/stages.h"

#include <math.h>
#include <string.h>

static inline float clamp01f(float v)
{
    /* Written so that NaN gives 0. */
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

void okp__k_to_display(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float (*m)[3] = okp__rec2020_to_srgb;
    for (size_t i = 0; i < n; i++) {
        float x = r[i], y = g[i], z = b[i];
        /* The rows of the matrix sum to 1 (to the last digit BT.2087 prints), so each product is
         * written as "x plus differences": r == g == b in gives r == g == b out, exactly. */
        float dy = y - x, dz = z - x;
        float sr = x + m[0][1] * dy + m[0][2] * dz;
        float sg = x + m[1][1] * dy + m[1][2] * dz;
        float sb = x + m[2][1] * dy + m[2][2] * dz;
        float lo = sr < sg ? sr : sg, hi = sr > sg ? sr : sg;
        if (sb < lo) lo = sb;
        if (sb > hi) hi = sb;
        /* All three are tested (not lo and hi) so that a NaN, which the comparisons above skip,
         * cannot pass as "inside the gamut". */
        if (!(sr >= 0.0f && sr <= 1.0f && sg >= 0.0f && sg <= 1.0f && sb >= 0.0f && sb <= 1.0f)) {
            float tlo = clamp01f(lo), thi = clamp01f(hi);
            float d = hi - lo;
            float k = d > 1e-20f ? (thi - tlo) / d : 0.0f;
            /* The final clamp removes rounding, and turns the NaN a NaN or Inf input leaves into 0. */
            sr = clamp01f(tlo + (sr - lo) * k);
            sg = clamp01f(tlo + (sg - lo) * k);
            sb = clamp01f(tlo + (sb - lo) * k);
        }
        r[i] = sr;
        g[i] = sg;
        b[i] = sb;
    }
}

/* sRGB-encoded value of a linear value; input outside 0..1 (and NaN) is clamped. */
static inline float encode(const float *restrict lut, float x)
{
    float u = sqrtf(clamp01f(x)) * (float)OKP__OETF_LUT_N;
    int k = (int)u;
    float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

void okp__k_encode8(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                    uint32_t ox, uint32_t oy, int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    for (size_t i = 0; i < n; i++) {
        float d = okp__dither(ox + (uint32_t)i, oy);
        /* encoded <= 1 and d < 1, so the sum stays below 256. */
        dst[0] = (uint8_t)(int)(encode(lut, r[i]) * 255.0f + d);
        dst[1] = (uint8_t)(int)(encode(lut, g[i]) * 255.0f + d);
        dst[2] = (uint8_t)(int)(encode(lut, b[i]) * 255.0f + d);
        if (channels == 4) dst[3] = 255;
        dst += channels;
    }
}

void okp__k_encode16(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                     int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    for (size_t i = 0; i < n; i++) {
        uint16_t px[4];
        px[0] = (uint16_t)(int)(encode(lut, r[i]) * 65535.0f + 0.5f);
        px[1] = (uint16_t)(int)(encode(lut, g[i]) * 65535.0f + 0.5f);
        px[2] = (uint16_t)(int)(encode(lut, b[i]) * 65535.0f + 0.5f);
        px[3] = 65535;
        memcpy(dst, px, (size_t)channels * 2); /* dst may be unaligned */
        dst += (size_t)channels * 2;
    }
}
