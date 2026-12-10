/*
 * colour6_avx2.c - stage 6 with AVX2 (WP-A6): out_i = g + (m[i][0] (r - g) + m[i][1] (b - g))
 * in place on interleaved pixels. Bit-identical to okp__k_cam_to_work in colour6.c
 * (base/base_simd.h).
 */
#include "base/base_simd.h"
#include "simd/okp_avx2.h"

void okp__k_cam_to_work_avx2(float *restrict rgb, size_t n, const float m[3][2])
{
    const __m256 m00 = _mm256_set1_ps(m[0][0]), m01 = _mm256_set1_ps(m[0][1]);
    const __m256 m10 = _mm256_set1_ps(m[1][0]), m11 = _mm256_set1_ps(m[1][1]);
    const __m256 m20 = _mm256_set1_ps(m[2][0]), m21 = _mm256_set1_ps(m[2][1]);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        __m256 r, g, b;
        okp__v_load_rgb8(rgb + 3 * i, &r, &g, &b);
        const __m256 dr = _mm256_sub_ps(r, g), db = _mm256_sub_ps(b, g);
        const __m256 x = _mm256_add_ps(g, _mm256_add_ps(_mm256_mul_ps(m00, dr), _mm256_mul_ps(m01, db)));
        const __m256 y = _mm256_add_ps(g, _mm256_add_ps(_mm256_mul_ps(m10, dr), _mm256_mul_ps(m11, db)));
        const __m256 z = _mm256_add_ps(g, _mm256_add_ps(_mm256_mul_ps(m20, dr), _mm256_mul_ps(m21, db)));
        okp__v_store_rgb8(rgb + 3 * i, x, y, z);
    }
    if (i < n) okp__k_cam_to_work(rgb + 3 * i, n - i, m);
}
