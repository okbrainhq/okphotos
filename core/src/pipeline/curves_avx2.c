/*
 * curves_avx2.c - stage 10 with AVX2 (WP-A6): the hue-preserving master curve, its clamp-only
 * form and the per-channel curves. Bit-identical to okp__k_curve, okp__k_clamp01 and
 * okp__k_channel_curves in curves.c (simd/okp_avx2.h); the tail of a row is the scalar
 * function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_avx2.h"

/* lo, hi of three channels exactly as the scalar code finds them:
 * lo = x < y ? x : y; if (z < lo) lo = z; hi = x > y ? x : y; if (z > hi) hi = z. */
static inline void min_max3(__m256 x, __m256 y, __m256 z, __m256 *lo, __m256 *hi)
{
    *lo = okp__v_lt_sel(z, okp__v_lt_sel(x, y));
    *hi = okp__v_gt_sel(z, okp__v_gt_sel(x, y));
}

/* The affine map of a pixel that sends lo -> tlo and hi -> thi, then clamped:
 * k = d > 1e-20 ? (thi - tlo) / d : 0;  out = clamp01(tlo + (c - lo) * k). */
static inline void map3(__m256 x, __m256 y, __m256 z, __m256 lo, __m256 hi, __m256 tlo, __m256 thi, __m256 *ox,
                        __m256 *oy, __m256 *oz)
{
    const __m256 d = _mm256_sub_ps(hi, lo);
    const __m256 big = _mm256_cmp_ps(d, _mm256_set1_ps(1e-20f), _CMP_GT_OQ);
    const __m256 k = _mm256_and_ps(big, _mm256_div_ps(_mm256_sub_ps(thi, tlo), d));
    *ox = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(x, lo), k)));
    *oy = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(y, lo), k)));
    *oz = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(z, lo), k)));
}

void okp__k_curve_avx2(const okp__curve *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *lut = c->lut;
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        __m256 lo, hi, ox, oy, oz;
        min_max3(x, y, z, &lo, &hi);
        const __m256 tlo = okp__v_lut_sqrt(lut, lo, (float)OKP__CURVE_LUT_N);
        const __m256 thi = okp__v_lut_sqrt(lut, hi, (float)OKP__CURVE_LUT_N);
        map3(x, y, z, lo, hi, tlo, thi, &ox, &oy, &oz);
        _mm256_storeu_ps(r + i, ox);
        _mm256_storeu_ps(g + i, oy);
        _mm256_storeu_ps(b + i, oz);
    }
    if (i < n) okp__k_curve(c, r + i, g + i, b + i, n - i);
}

void okp__k_clamp01_avx2(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1.0f);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        /* x >= 0 && x <= 1 && ... (false for NaN): such a pixel is left exactly as it is. */
        const __m256 in = _mm256_and_ps(
            _mm256_and_ps(_mm256_and_ps(_mm256_cmp_ps(x, zero, _CMP_GE_OQ), _mm256_cmp_ps(x, one, _CMP_LE_OQ)),
                          _mm256_and_ps(_mm256_cmp_ps(y, zero, _CMP_GE_OQ), _mm256_cmp_ps(y, one, _CMP_LE_OQ))),
            _mm256_and_ps(_mm256_cmp_ps(z, zero, _CMP_GE_OQ), _mm256_cmp_ps(z, one, _CMP_LE_OQ)));
        if (_mm256_movemask_ps(in) == 0xff) continue;
        __m256 lo, hi, ox, oy, oz;
        min_max3(x, y, z, &lo, &hi);
        map3(x, y, z, lo, hi, okp__v_clamp01(lo), okp__v_clamp01(hi), &ox, &oy, &oz);
        _mm256_storeu_ps(r + i, okp__v_blend(in, x, ox));
        _mm256_storeu_ps(g + i, okp__v_blend(in, y, oy));
        _mm256_storeu_ps(b + i, okp__v_blend(in, z, oz));
    }
    if (i < n) okp__k_clamp01(r + i, g + i, b + i, n - i);
}

void okp__k_channel_curves_avx2(const okp__channel_curves *c, float *restrict r, float *restrict g, float *restrict b,
                                size_t n)
{
    const size_t n8 = n - n % OKP__V8;
    float *const ch[3] = {r, g, b};
    for (int k = 0; k < 3; k++)
        for (size_t i = 0; i < n8; i += OKP__V8)
            _mm256_storeu_ps(ch[k] + i, okp__v_lut_sqrt(c->lut[k], _mm256_loadu_ps(ch[k] + i), (float)OKP__CURVE_LUT_N));
    if (n8 < n) okp__k_channel_curves(c, r + n8, g + n8, b + n8, n - n8);
}
