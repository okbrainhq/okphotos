/*
 * tone_avx2.c - stages 7 + 8 (matrix) and 9 (tone) with AVX2 (WP-A6). Bit-identical to
 * okp__k_matrix and okp__k_tone in tone.c (simd/okp_avx2.h says how); the tail of a row is
 * the scalar function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_avx2.h"

void okp__k_matrix_avx2(const float m[3][3], float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const __m256 m00 = _mm256_set1_ps(m[0][0]), m01 = _mm256_set1_ps(m[0][1]), m02 = _mm256_set1_ps(m[0][2]);
    const __m256 m10 = _mm256_set1_ps(m[1][0]), m11 = _mm256_set1_ps(m[1][1]), m12 = _mm256_set1_ps(m[1][2]);
    const __m256 m20 = _mm256_set1_ps(m[2][0]), m21 = _mm256_set1_ps(m[2][1]), m22 = _mm256_set1_ps(m[2][2]);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        /* m00 * x + m01 * y + m02 * z, left to right. */
        _mm256_storeu_ps(r + i, _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(m00, x), _mm256_mul_ps(m01, y)), _mm256_mul_ps(m02, z)));
        _mm256_storeu_ps(g + i, _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(m10, x), _mm256_mul_ps(m11, y)), _mm256_mul_ps(m12, z)));
        _mm256_storeu_ps(b + i, _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(m20, x), _mm256_mul_ps(m21, y)), _mm256_mul_ps(m22, z)));
    }
    if (i < n) okp__k_matrix(m, r + i, g + i, b + i, n - i);
}

void okp__k_tone_avx2(const okp__tone *t, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const __m256 lr = _mm256_set1_ps(OKP__LUMA_R), lg = _mm256_set1_ps(OKP__LUMA_G), lb = _mm256_set1_ps(OKP__LUMA_B);
    const __m256 ymax = _mm256_set1_ps(OKP__TONE_Y_MAX), scale = _mm256_set1_ps(1.0f / OKP__TONE_Y_MAX);
    const __m256 lutn = _mm256_set1_ps((float)OKP__TONE_LUT_N);
    const float *lut = &t->lut[0][0];
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        __m256 lum = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(lr, x), _mm256_mul_ps(lg, y)), _mm256_mul_ps(lb, z));
        /* y > 0 ? (y < MAX ? y : MAX) : 0 */
        lum = okp__v_lt_sel(okp__v_gt_sel(lum, _mm256_setzero_ps()), ymax);
        const __m256 u = _mm256_mul_ps(_mm256_sqrt_ps(_mm256_sqrt_ps(_mm256_mul_ps(lum, scale))), lutn);
        const __m256i k = _mm256_cvttps_epi32(u);
        const __m256 f = _mm256_sub_ps(u, _mm256_cvtepi32_ps(k));
        const __m256i k2 = _mm256_slli_epi32(k, 1); /* lut[k][0] is lut[2 k] */
        const __m256 g0 = _mm256_i32gather_ps(lut, k2, 4), g1 = _mm256_i32gather_ps(lut + 2, k2, 4);
        const __m256 o0 = _mm256_i32gather_ps(lut + 1, k2, 4), o1 = _mm256_i32gather_ps(lut + 3, k2, 4);
        const __m256 gain = _mm256_add_ps(g0, _mm256_mul_ps(f, _mm256_sub_ps(g1, g0)));
        const __m256 off = _mm256_add_ps(o0, _mm256_mul_ps(f, _mm256_sub_ps(o1, o0)));
        _mm256_storeu_ps(r + i, _mm256_add_ps(_mm256_mul_ps(x, gain), off));
        _mm256_storeu_ps(g + i, _mm256_add_ps(_mm256_mul_ps(y, gain), off));
        _mm256_storeu_ps(b + i, _mm256_add_ps(_mm256_mul_ps(z, gain), off));
    }
    if (i < n) okp__k_tone(t, r + i, g + i, b + i, n - i);
}
