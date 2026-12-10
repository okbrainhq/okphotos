/*
 * curves_neon.c - stage 10 with NEON (WP-A6): the hue-preserving master curve, its clamp-only
 * form and the per-channel curves. Same operations as okp__k_curve, okp__k_clamp01 and
 * okp__k_channel_curves in curves.c (simd/okp_neon.h); the tail of a row is the scalar
 * function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_neon.h"

static inline void min_max3(float32x4_t x, float32x4_t y, float32x4_t z, float32x4_t *lo, float32x4_t *hi)
{
    *lo = okp__n_lt_sel(z, okp__n_lt_sel(x, y));
    *hi = okp__n_gt_sel(z, okp__n_gt_sel(x, y));
}

static inline void map3(float32x4_t x, float32x4_t y, float32x4_t z, float32x4_t lo, float32x4_t hi, float32x4_t tlo,
                        float32x4_t thi, float32x4_t *ox, float32x4_t *oy, float32x4_t *oz)
{
    const float32x4_t d = vsubq_f32(hi, lo);
    const float32x4_t k = okp__n_and(vcgtq_f32(d, vdupq_n_f32(1e-20f)), vdivq_f32(vsubq_f32(thi, tlo), d));
    *ox = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(x, lo), k)));
    *oy = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(y, lo), k)));
    *oz = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(z, lo), k)));
}

void okp__k_curve_neon(const okp__curve *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *lut = c->lut;
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        float32x4_t lo, hi, ox, oy, oz;
        min_max3(x, y, z, &lo, &hi);
        const float32x4_t tlo = okp__n_lut_sqrt(lut, lo, (float)OKP__CURVE_LUT_N);
        const float32x4_t thi = okp__n_lut_sqrt(lut, hi, (float)OKP__CURVE_LUT_N);
        map3(x, y, z, lo, hi, tlo, thi, &ox, &oy, &oz);
        vst1q_f32(r + i, ox);
        vst1q_f32(g + i, oy);
        vst1q_f32(b + i, oz);
    }
    if (i < n) okp__k_curve(c, r + i, g + i, b + i, n - i);
}

static inline uint32x4_t in01(float32x4_t v)
{
    return vandq_u32(vcgeq_f32(v, vdupq_n_f32(0.0f)), vcleq_f32(v, vdupq_n_f32(1.0f)));
}

void okp__k_clamp01_neon(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        const uint32x4_t in = vandq_u32(vandq_u32(in01(x), in01(y)), in01(z));
        if (okp__n_all(in)) continue;
        float32x4_t lo, hi, ox, oy, oz;
        min_max3(x, y, z, &lo, &hi);
        map3(x, y, z, lo, hi, okp__n_clamp01(lo), okp__n_clamp01(hi), &ox, &oy, &oz);
        vst1q_f32(r + i, okp__n_blend(in, x, ox));
        vst1q_f32(g + i, okp__n_blend(in, y, oy));
        vst1q_f32(b + i, okp__n_blend(in, z, oz));
    }
    if (i < n) okp__k_clamp01(r + i, g + i, b + i, n - i);
}

void okp__k_channel_curves_neon(const okp__channel_curves *c, float *restrict r, float *restrict g, float *restrict b,
                                size_t n)
{
    const size_t n4 = n - n % OKP__V4;
    float *const ch[3] = {r, g, b};
    for (int k = 0; k < 3; k++)
        for (size_t i = 0; i < n4; i += OKP__V4)
            vst1q_f32(ch[k] + i, okp__n_lut_sqrt(c->lut[k], vld1q_f32(ch[k] + i), (float)OKP__CURVE_LUT_N));
    if (n4 < n) okp__k_channel_curves(c, r + n4, g + n4, b + n4, n - n4);
}
