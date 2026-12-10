/*
 * okp_neon.h - inline helpers for the NEON kernel files (*_neon.c, WP-A6). Include it only
 * from a file that core/core.mk compiles for arm64 (with -ffp-contract=off).
 *
 * EXACTNESS, as for AVX2 (simd/okp_avx2.h): the same IEEE operations as the scalar code, in
 * the same order. NEON's FMAX / FMIN return NaN when either input is NaN, unlike C's
 * `a > b ? a : b`, so every such expression is a compare and a bitwise select here, which is
 * exactly the C expression for every input. vsqrtq_f32 and vdivq_f32 are correctly rounded;
 * vcvtq_s32_f32 truncates like a cast to int. NEON has no gather: table entries are loaded
 * lane by lane.
 *
 * These files are freestanding apart from <arm_neon.h> (core-neon-check compiles them for
 * aarch64 on a machine without an aarch64 C library).
 */
#ifndef OKP_NEON_H
#define OKP_NEON_H

#include <arm_neon.h>
#include <stdint.h>

#define OKP__V4 4u /* floats per vector */

/* `a > b ? a : b` */
static inline float32x4_t okp__n_gt_sel(float32x4_t a, float32x4_t b)
{
    return vbslq_f32(vcgtq_f32(a, b), a, b);
}

/* `a < b ? a : b` */
static inline float32x4_t okp__n_lt_sel(float32x4_t a, float32x4_t b)
{
    return vbslq_f32(vcltq_f32(a, b), a, b);
}

/* `v > 0 ? (v < 1 ? v : 1) : 0`: 0..1, NaN -> 0. */
static inline float32x4_t okp__n_clamp01(float32x4_t v)
{
    return okp__n_lt_sel(okp__n_gt_sel(v, vdupq_n_f32(0.0f)), vdupq_n_f32(1.0f));
}

/* Lanes where `m` is set take `a`, the others `b`. */
static inline float32x4_t okp__n_blend(uint32x4_t m, float32x4_t a, float32x4_t b)
{
    return vbslq_f32(m, a, b);
}

/* `m ? v : +0` */
static inline float32x4_t okp__n_and(uint32x4_t m, float32x4_t v)
{
    return vreinterpretq_f32_u32(vandq_u32(m, vreinterpretq_u32_f32(v)));
}

/* 1 when every lane of `m` is set. */
static inline int okp__n_all(uint32x4_t m)
{
    return vminvq_u32(m) == 0xffffffffu;
}

/* base[idx[j]] for the four lanes. */
static inline float32x4_t okp__n_gather(const float *base, int32x4_t idx)
{
    float32x4_t v = vdupq_n_f32(base[vgetq_lane_s32(idx, 0)]);
    v = vsetq_lane_f32(base[vgetq_lane_s32(idx, 1)], v, 1);
    v = vsetq_lane_f32(base[vgetq_lane_s32(idx, 2)], v, 2);
    v = vsetq_lane_f32(base[vgetq_lane_s32(idx, 3)], v, 3);
    return v;
}

/* base[idx[j]] into *a and base[idx[j] + 1] into *b. */
static inline void okp__n_gather2(const float *base, int32x4_t idx, float32x4_t *a, float32x4_t *b)
{
    const float32x2_t p0 = vld1_f32(base + vgetq_lane_s32(idx, 0)), p1 = vld1_f32(base + vgetq_lane_s32(idx, 1));
    const float32x2_t p2 = vld1_f32(base + vgetq_lane_s32(idx, 2)), p3 = vld1_f32(base + vgetq_lane_s32(idx, 3));
    const float32x4_t q01 = vcombine_f32(p0, p1), q23 = vcombine_f32(p2, p3); /* a0 b0 a1 b1 | a2 b2 a3 b3 */
    *a = vuzp1q_f32(q01, q23);
    *b = vuzp2q_f32(q01, q23);
}

/* The "index = sqrt(x) * N, linear interpolation" tables of pipeline/stages.h. */
static inline float32x4_t okp__n_lut_sqrt(const float *lut, float32x4_t x, float n)
{
    const float32x4_t u = vmulq_f32(vsqrtq_f32(okp__n_clamp01(x)), vdupq_n_f32(n));
    const int32x4_t k = vcvtq_s32_f32(u);
    const float32x4_t f = vsubq_f32(u, vcvtq_f32_s32(k));
    float32x4_t a, b;
    okp__n_gather2(lut, k, &a, &b);
    return vaddq_f32(a, vmulq_f32(f, vsubq_f32(b, a)));
}

#endif /* OKP_NEON_H */
