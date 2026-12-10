/*
 * tone_neon.c - stages 7 + 8 (matrix) and 9 (tone) with NEON (WP-A6). Same operations as
 * okp__k_matrix and okp__k_tone in tone.c (simd/okp_neon.h); the tail of a row is the scalar
 * function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_neon.h"

void okp__k_matrix_neon(const float m[3][3], float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float32x4_t m00 = vdupq_n_f32(m[0][0]), m01 = vdupq_n_f32(m[0][1]), m02 = vdupq_n_f32(m[0][2]);
    const float32x4_t m10 = vdupq_n_f32(m[1][0]), m11 = vdupq_n_f32(m[1][1]), m12 = vdupq_n_f32(m[1][2]);
    const float32x4_t m20 = vdupq_n_f32(m[2][0]), m21 = vdupq_n_f32(m[2][1]), m22 = vdupq_n_f32(m[2][2]);
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        vst1q_f32(r + i, vaddq_f32(vaddq_f32(vmulq_f32(m00, x), vmulq_f32(m01, y)), vmulq_f32(m02, z)));
        vst1q_f32(g + i, vaddq_f32(vaddq_f32(vmulq_f32(m10, x), vmulq_f32(m11, y)), vmulq_f32(m12, z)));
        vst1q_f32(b + i, vaddq_f32(vaddq_f32(vmulq_f32(m20, x), vmulq_f32(m21, y)), vmulq_f32(m22, z)));
    }
    if (i < n) okp__k_matrix(m, r + i, g + i, b + i, n - i);
}

void okp__k_tone_neon(const okp__tone *t, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float32x4_t lr = vdupq_n_f32(OKP__LUMA_R), lg = vdupq_n_f32(OKP__LUMA_G), lb = vdupq_n_f32(OKP__LUMA_B);
    const float32x4_t ymax = vdupq_n_f32(OKP__TONE_Y_MAX), scale = vdupq_n_f32(1.0f / OKP__TONE_Y_MAX);
    const float32x4_t lutn = vdupq_n_f32((float)OKP__TONE_LUT_N);
    const float *lut = &t->lut[0][0];
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        float32x4_t lum = vaddq_f32(vaddq_f32(vmulq_f32(lr, x), vmulq_f32(lg, y)), vmulq_f32(lb, z));
        lum = okp__n_lt_sel(okp__n_gt_sel(lum, vdupq_n_f32(0.0f)), ymax);
        const float32x4_t u = vmulq_f32(vsqrtq_f32(vsqrtq_f32(vmulq_f32(lum, scale))), lutn);
        const int32x4_t k = vcvtq_s32_f32(u);
        const float32x4_t f = vsubq_f32(u, vcvtq_f32_s32(k));
        const int32x4_t k2 = vshlq_n_s32(k, 1); /* lut[k][0] is lut[2 k] */
        float32x4_t g0, o0, g1, o1;
        okp__n_gather2(lut, k2, &g0, &o0);     /* gain and offset of entry k     */
        okp__n_gather2(lut + 2, k2, &g1, &o1); /* and of entry k + 1             */
        const float32x4_t gain = vaddq_f32(g0, vmulq_f32(f, vsubq_f32(g1, g0)));
        const float32x4_t off = vaddq_f32(o0, vmulq_f32(f, vsubq_f32(o1, o0)));
        vst1q_f32(r + i, vaddq_f32(vmulq_f32(x, gain), off));
        vst1q_f32(g + i, vaddq_f32(vmulq_f32(y, gain), off));
        vst1q_f32(b + i, vaddq_f32(vmulq_f32(z, gain), off));
    }
    if (i < n) okp__k_tone(t, r + i, g + i, b + i, n - i);
}
