/*
 * tone_local_avx2.c - stage 9, highlights and shadows (tone_local.c) with AVX2. Bit-identical
 * to okp__k_tone_local: the operations of okp__tone_local_gain (pipeline/stages.h) in the same
 * order (simd/okp_avx2.h says how); the tail of a row runs that function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_avx2.h"

void okp__k_tone_local_avx2(const okp__tone_local *t, const float pos[4], float *restrict r, float *restrict g,
                            float *restrict b, size_t n)
{
    const __m256 lr = _mm256_set1_ps(OKP__LUMA_R), lg = _mm256_set1_ps(OKP__LUMA_G), lb = _mm256_set1_ps(OKP__LUMA_B);
    const __m256 zero = _mm256_setzero_ps();
    const __m256 ymax = _mm256_set1_ps(OKP__TONE_Y_MAX), scale = _mm256_set1_ps(1.0f / OKP__TONE_Y_MAX);
    const __m256 lutn = _mm256_set1_ps((float)OKP__TONE_LUT_N);
    const __m256 gx0 = _mm256_set1_ps(pos[0]), dgx = _mm256_set1_ps(pos[1]);
    const __m256 gy0 = _mm256_set1_ps(pos[2]), dgy = _mm256_set1_ps(pos[3]);
    const __m256 gxm = _mm256_set1_ps(t->gx_max), gym = _mm256_set1_ps(t->gy_max);
    const __m256i row = _mm256_set1_epi32((int)t->row);
    const __m256 blo = _mm256_set1_ps((float)OKP__TONE_B_LO);
    const __m256 bscale = _mm256_set1_ps((float)(OKP__TONE_LOCAL_LUT_N / (OKP__TONE_B_HI - OKP__TONE_B_LO)));
    const __m256 vmax = _mm256_set1_ps((float)OKP__TONE_LOCAL_LUT_N);
    const __m256 lane = _mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7);
    const float *log2y = t->log2y, *ab = t->ab, *abq = t->ab + t->row, *lut = t->lut;
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        __m256 lum = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(lr, x), _mm256_mul_ps(lg, y)), _mm256_mul_ps(lb, z));
        lum = okp__v_lt_sel(okp__v_gt_sel(lum, zero), ymax);
        const __m256 u = _mm256_mul_ps(_mm256_sqrt_ps(_mm256_sqrt_ps(_mm256_mul_ps(lum, scale))), lutn);
        const __m256i k = _mm256_cvttps_epi32(u);
        const __m256 f = _mm256_sub_ps(u, _mm256_cvtepi32_ps(k));
        const __m256 l0 = _mm256_i32gather_ps(log2y, k, 4), l1 = _mm256_i32gather_ps(log2y + 1, k, 4);
        const __m256 l = _mm256_add_ps(l0, _mm256_mul_ps(f, _mm256_sub_ps(l1, l0)));
        /* (float)i is exact: a row is far shorter than 2^24 pixels. */
        const __m256 fi = _mm256_add_ps(_mm256_set1_ps((float)i), lane);
        __m256 gx = _mm256_add_ps(gx0, _mm256_mul_ps(fi, dgx)), gy = _mm256_add_ps(gy0, _mm256_mul_ps(fi, dgy));
        gx = okp__v_lt_sel(okp__v_gt_sel(gx, zero), gxm);
        gy = okp__v_lt_sel(okp__v_gt_sel(gy, zero), gym);
        const __m256i ix = _mm256_cvttps_epi32(gx), iy = _mm256_cvttps_epi32(gy);
        const __m256 fx = _mm256_sub_ps(gx, _mm256_cvtepi32_ps(ix)), fy = _mm256_sub_ps(gy, _mm256_cvtepi32_ps(iy));
        const __m256i idx = _mm256_add_epi32(_mm256_mullo_epi32(iy, row), _mm256_slli_epi32(ix, 1));
        const __m256 p0 = _mm256_i32gather_ps(ab, idx, 4), p1 = _mm256_i32gather_ps(ab + 1, idx, 4);
        const __m256 p2 = _mm256_i32gather_ps(ab + 2, idx, 4), p3 = _mm256_i32gather_ps(ab + 3, idx, 4);
        const __m256 q0 = _mm256_i32gather_ps(abq, idx, 4), q1 = _mm256_i32gather_ps(abq + 1, idx, 4);
        const __m256 q2 = _mm256_i32gather_ps(abq + 2, idx, 4), q3 = _mm256_i32gather_ps(abq + 3, idx, 4);
        const __m256 a0 = _mm256_add_ps(p0, _mm256_mul_ps(fx, _mm256_sub_ps(p2, p0)));
        const __m256 b0 = _mm256_add_ps(p1, _mm256_mul_ps(fx, _mm256_sub_ps(p3, p1)));
        const __m256 a1 = _mm256_add_ps(q0, _mm256_mul_ps(fx, _mm256_sub_ps(q2, q0)));
        const __m256 b1 = _mm256_add_ps(q1, _mm256_mul_ps(fx, _mm256_sub_ps(q3, q1)));
        const __m256 a = _mm256_add_ps(a0, _mm256_mul_ps(fy, _mm256_sub_ps(a1, a0)));
        const __m256 bb = _mm256_add_ps(b0, _mm256_mul_ps(fy, _mm256_sub_ps(b1, b0)));
        const __m256 base = _mm256_add_ps(_mm256_mul_ps(a, l), bb);
        __m256 v = _mm256_mul_ps(_mm256_sub_ps(base, blo), bscale);
        v = okp__v_lt_sel(okp__v_gt_sel(v, zero), vmax);
        const __m256i m = _mm256_cvttps_epi32(v);
        const __m256 fm = _mm256_sub_ps(v, _mm256_cvtepi32_ps(m));
        const __m256 t0 = _mm256_i32gather_ps(lut, m, 4), t1 = _mm256_i32gather_ps(lut + 1, m, 4);
        const __m256 gain = _mm256_add_ps(t0, _mm256_mul_ps(fm, _mm256_sub_ps(t1, t0)));
        _mm256_storeu_ps(r + i, _mm256_mul_ps(x, gain));
        _mm256_storeu_ps(g + i, _mm256_mul_ps(y, gain));
        _mm256_storeu_ps(b + i, _mm256_mul_ps(z, gain));
    }
    for (; i < n; i++) {
        const float lum = OKP__LUMA_R * r[i] + OKP__LUMA_G * g[i] + OKP__LUMA_B * b[i];
        const float gain = okp__tone_local_gain(t, lum, pos[0] + (float)i * pos[1], pos[2] + (float)i * pos[3]);
        r[i] *= gain;
        g[i] *= gain;
        b[i] *= gain;
    }
}
