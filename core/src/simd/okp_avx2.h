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

#endif /* OKP_AVX2_H */
