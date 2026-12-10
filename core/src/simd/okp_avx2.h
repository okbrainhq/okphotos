/*
 * okp_avx2.h - inline helpers for the AVX2 kernel files (*_avx2.c, WP-A6). Include it only
 * from a file that core/core.mk compiles with -mavx2 -mfma -ffp-contract=off.
 *
 * EXACTNESS. Every AVX2 kernel of WP-A6 computes exactly what its scalar reference computes,
 * bit for bit, for every input: it performs the same IEEE single-precision operations in the
 * same order (no fused multiply-add, no reciprocal estimates, no reassociation). The tools for
 * that are below:
 *   - vmaxps / vminps are not "max" and "min": they are exactly the C expressions
 *     `a > b ? a : b` and `a < b ? a : b`, including what they return for NaN (b) and for
 *     zeros of either sign (b). The helpers are named after the C expression they implement,
 *     and the kernels keep the operand order of the scalar code.
 *   - vsqrtps and vdivps are correctly rounded, like sqrtf and '/'.
 *   - vcvttps2dq truncates like a cast to int (the kernels only cast values they clamped).
 *   - gathers read the same table entries the scalar code indexes.
 * So the SIMD == scalar tests (core/tests/test_simd.c) compare bits, and a row's tail, done by
 * the scalar function, cannot differ from its vector body.
 */
#ifndef OKP_AVX2_H
#define OKP_AVX2_H

#include <immintrin.h>
#include <stdint.h>

#define OKP__V8 8u /* floats per vector */

/* `a > b ? a : b` */
static inline __m256 okp__v_gt_sel(__m256 a, __m256 b)
{
    return _mm256_max_ps(a, b);
}

/* `a < b ? a : b` */
static inline __m256 okp__v_lt_sel(__m256 a, __m256 b)
{
    return _mm256_min_ps(a, b);
}

/* `v > 0 ? (v < 1 ? v : 1) : 0`: 0..1, NaN -> 0 (the scalar clamp01f). */
static inline __m256 okp__v_clamp01(__m256 v)
{
    return _mm256_min_ps(_mm256_max_ps(v, _mm256_setzero_ps()), _mm256_set1_ps(1.0f));
}

/* Lanes where `m` is set take `a`, the others `b`. */
static inline __m256 okp__v_blend(__m256 m, __m256 a, __m256 b)
{
    return _mm256_blendv_ps(b, a, m);
}

/* `lut[k] + f * (lut[k + 1] - lut[k])` with u = sqrt(clamp01(x)) * n, k = (int)u, f = u - k:
 * the "index = sqrt(x) * N, linear interpolation" tables of pipeline/stages.h. */
static inline __m256 okp__v_lut_sqrt(const float *lut, __m256 x, float n)
{
    const __m256 u = _mm256_mul_ps(_mm256_sqrt_ps(okp__v_clamp01(x)), _mm256_set1_ps(n));
    const __m256i k = _mm256_cvttps_epi32(u);
    const __m256 f = _mm256_sub_ps(u, _mm256_cvtepi32_ps(k));
    const __m256 a = _mm256_i32gather_ps(lut, k, 4);
    const __m256 b = _mm256_i32gather_ps(lut + 1, k, 4);
    return _mm256_add_ps(a, _mm256_mul_ps(f, _mm256_sub_ps(b, a)));
}

/* Eight interleaved RGB pixels (24 floats at p, any alignment) to three planes. */
static inline void okp__v_load_rgb8(const float *p, __m256 *r, __m256 *g, __m256 *b)
{
    const __m256 a = _mm256_loadu_ps(p), c = _mm256_loadu_ps(p + 8), d = _mm256_loadu_ps(p + 16);
    /* Lanes {0,3,6} of a hold r0 r1 r2, {1,4,7} of c hold r3 r4 r5, {2,5} of d hold r6 r7;
     * the same rotation holds for g and b. Blend, then put the lanes in order. */
    const __m256 tr = _mm256_blend_ps(_mm256_blend_ps(a, c, 0x92), d, 0x24); /* r0 r3 r6 r1 r4 r7 r2 r5 */
    const __m256 tg = _mm256_blend_ps(_mm256_blend_ps(a, c, 0x24), d, 0x49); /* g5 g0 g3 g6 g1 g4 g7 g2 */
    const __m256 tb = _mm256_blend_ps(_mm256_blend_ps(a, c, 0x49), d, 0x92); /* b2 b5 b0 b3 b6 b1 b4 b7 */
    *r = _mm256_permutevar8x32_ps(tr, _mm256_setr_epi32(0, 3, 6, 1, 4, 7, 2, 5));
    *g = _mm256_permutevar8x32_ps(tg, _mm256_setr_epi32(1, 4, 7, 2, 5, 0, 3, 6));
    *b = _mm256_permutevar8x32_ps(tb, _mm256_setr_epi32(2, 5, 0, 3, 6, 1, 4, 7));
}

/* Three planes of eight pixels to 24 interleaved floats at p (any alignment). */
static inline void okp__v_store_rgb8(float *p, __m256 r, __m256 g, __m256 b)
{
    const __m256 r0 = _mm256_permutevar8x32_ps(r, _mm256_setr_epi32(0, 0, 0, 1, 0, 0, 2, 0));
    const __m256 g0 = _mm256_permutevar8x32_ps(g, _mm256_setr_epi32(0, 0, 0, 0, 1, 0, 0, 2));
    const __m256 b0 = _mm256_permutevar8x32_ps(b, _mm256_setr_epi32(0, 0, 0, 0, 0, 1, 0, 0));
    _mm256_storeu_ps(p, _mm256_blend_ps(_mm256_blend_ps(r0, g0, 0x92), b0, 0x24)); /* r0 g0 b0 r1 g1 b1 r2 g2 */
    const __m256 r1 = _mm256_permutevar8x32_ps(r, _mm256_setr_epi32(0, 3, 0, 0, 4, 0, 0, 5));
    const __m256 g1 = _mm256_permutevar8x32_ps(g, _mm256_setr_epi32(0, 0, 3, 0, 0, 4, 0, 0));
    const __m256 b1 = _mm256_permutevar8x32_ps(b, _mm256_setr_epi32(2, 0, 0, 3, 0, 0, 4, 0));
    _mm256_storeu_ps(p + 8, _mm256_blend_ps(_mm256_blend_ps(b1, r1, 0x92), g1, 0x24)); /* b2 r3 g3 b3 r4 g4 b4 r5 */
    const __m256 r2 = _mm256_permutevar8x32_ps(r, _mm256_setr_epi32(0, 0, 6, 0, 0, 7, 0, 0));
    const __m256 g2 = _mm256_permutevar8x32_ps(g, _mm256_setr_epi32(5, 0, 0, 6, 0, 0, 7, 0));
    const __m256 b2 = _mm256_permutevar8x32_ps(b, _mm256_setr_epi32(0, 5, 0, 0, 6, 0, 0, 7));
    _mm256_storeu_ps(p + 16, _mm256_blend_ps(_mm256_blend_ps(g2, b2, 0x92), r2, 0x24)); /* g5 b5 r6 g6 b6 r7 g7 b7 */
}

/* Sixteen floats (two vectors) split into the even and the odd elements, in order. */
static inline void okp__v_split2(__m256 lo, __m256 hi, __m256 *even, __m256 *odd)
{
    const __m256 e = _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(2, 0, 2, 0)); /* 0 2 8 10 | 4 6 12 14 */
    const __m256 o = _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(3, 1, 3, 1));
    *even = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_castps_pd(e), _MM_SHUFFLE(3, 1, 2, 0)));
    *odd = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_castps_pd(o), _MM_SHUFFLE(3, 1, 2, 0)));
}

#endif /* OKP_AVX2_H */
