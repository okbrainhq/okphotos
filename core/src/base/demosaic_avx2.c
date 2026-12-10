/*
 * demosaic_avx2.c - stage 4 with AVX2 (WP-A6): Malvar-He-Cutler (scale 1), 2 x 2 binning
 * (scale 2) and the 2 x 2 box reduction (scales 4, 8). Bit-identical to okp__k_mhc,
 * okp__k_bin2 and okp__k_box2 in demosaic.c (base/base_simd.h, simd/okp_avx2.h).
 */
#include "base/base_simd.h"
#include "simd/okp_avx2.h"

/*
 * MHC on eight consecutive sites. Both filters are evaluated for every lane and the lane's
 * kind of site picks one, with the scalar expressions unchanged: at a green site
 *   H = 0.5 (c0[i-1] + c0[i+1]) + 0.125 ((diag + along) - 0.5 across)    (the row's colour)
 *   V = 0.5 (m1[i] + p1[i])     + 0.125 ((diag + across) - 0.5 along)    (the other colour)
 * and at a red or blue site, with lap = along + across (the scalar `lap` is that sum, term
 * for term)
 *   G = 0.25 ((c0[i-1] + c0[i+1]) + (m1[i] + p1[i])) + 0.125 lap
 *   D = 0.25 ((m1[i-1] + m1[i+1]) + (p1[i-1] + p1[i+1])) + 0.1875 lap
 */
void okp__k_mhc_avx2(const float *restrict m2, const float *restrict m1, const float *restrict c0,
                     const float *restrict p1, const float *restrict p2, float *restrict rgb, size_t n, int first_is_g,
                     int row_colour)
{
    const int x_is_red = row_colour == OKP__CFA_R;
    const __m256 green = _mm256_castsi256_ps(first_is_g ? _mm256_setr_epi32(-1, 0, -1, 0, -1, 0, -1, 0)
                                                        : _mm256_setr_epi32(0, -1, 0, -1, 0, -1, 0, -1));
    const __m256 half = _mm256_set1_ps(0.5f), eighth = _mm256_set1_ps(0.125f), quarter = _mm256_set1_ps(0.25f);
    const __m256 k3_16 = _mm256_set1_ps(0.1875f);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 c = _mm256_loadu_ps(c0 + i);
        const __m256 cl = _mm256_loadu_ps(c0 + i - 1), cr = _mm256_loadu_ps(c0 + i + 1);
        const __m256 cll = _mm256_loadu_ps(c0 + i - 2), crr = _mm256_loadu_ps(c0 + i + 2);
        const __m256 uc = _mm256_loadu_ps(m1 + i), ul = _mm256_loadu_ps(m1 + i - 1), ur = _mm256_loadu_ps(m1 + i + 1);
        const __m256 dc = _mm256_loadu_ps(p1 + i), dl = _mm256_loadu_ps(p1 + i - 1), dr = _mm256_loadu_ps(p1 + i + 1);
        const __m256 uu = _mm256_loadu_ps(m2 + i), dd = _mm256_loadu_ps(p2 + i);

        const __m256 along = _mm256_add_ps(_mm256_sub_ps(c, cll), _mm256_sub_ps(c, crr));
        const __m256 across = _mm256_add_ps(_mm256_sub_ps(c, uu), _mm256_sub_ps(c, dd));
        /* Green sites. */
        const __m256 diag = _mm256_add_ps(_mm256_add_ps(_mm256_sub_ps(c, ul), _mm256_sub_ps(c, ur)),
                                          _mm256_add_ps(_mm256_sub_ps(c, dl), _mm256_sub_ps(c, dr)));
        const __m256 hsum = _mm256_add_ps(cl, cr), vsum = _mm256_add_ps(uc, dc);
        const __m256 h = _mm256_add_ps(_mm256_mul_ps(half, hsum),
                                       _mm256_mul_ps(eighth, _mm256_sub_ps(_mm256_add_ps(diag, along), _mm256_mul_ps(half, across))));
        const __m256 v = _mm256_add_ps(_mm256_mul_ps(half, vsum),
                                       _mm256_mul_ps(eighth, _mm256_sub_ps(_mm256_add_ps(diag, across), _mm256_mul_ps(half, along))));
        /* Red and blue sites. */
        const __m256 lap = _mm256_add_ps(along, across);
        const __m256 gest = _mm256_add_ps(_mm256_mul_ps(quarter, _mm256_add_ps(hsum, vsum)), _mm256_mul_ps(eighth, lap));
        const __m256 dsum = _mm256_add_ps(_mm256_add_ps(ul, ur), _mm256_add_ps(dl, dr));
        const __m256 dest = _mm256_add_ps(_mm256_mul_ps(quarter, dsum), _mm256_mul_ps(k3_16, lap));

        const __m256 own = okp__v_blend(green, h, c);    /* the row's colour */
        const __m256 g = okp__v_blend(green, c, gest);    /* green            */
        const __m256 other = okp__v_blend(green, v, dest); /* the other colour */
        okp__v_store_rgb8(rgb + 3 * i, x_is_red ? own : other, g, x_is_red ? other : own);
    }
    if (i < n)
        okp__k_mhc(m2 + i, m1 + i, c0 + i, p1 + i, p2 + i, rgb + 3 * i, n - i, first_is_g ^ (int)(i & 1u), row_colour);
}

void okp__k_bin2_avx2(const float *restrict r0, const float *restrict r1, float *restrict rgb, size_t n, int first_is_g,
                      int row_colour)
{
    const int x_is_red = row_colour == OKP__CFA_R;
    const __m256 half = _mm256_set1_ps(0.5f);
    size_t j = 0;
    for (; j + OKP__V8 <= n; j += OKP__V8) {
        __m256 ae, ao, be, bo;
        okp__v_split2(_mm256_loadu_ps(r0 + 2 * j), _mm256_loadu_ps(r0 + 2 * j + 8), &ae, &ao);
        okp__v_split2(_mm256_loadu_ps(r1 + 2 * j), _mm256_loadu_ps(r1 + 2 * j + 8), &be, &bo);
        /* gx = first_is_g ? 0 : 1: a[gx] and b[1 - gx] are green, a[1 - gx] the row's colour,
         * b[gx] the other one. */
        const __m256 ag = first_is_g ? ae : ao, ax = first_is_g ? ao : ae;
        const __m256 bg = first_is_g ? bo : be, by = first_is_g ? be : bo;
        const __m256 g = _mm256_mul_ps(half, _mm256_add_ps(ag, bg));
        okp__v_store_rgb8(rgb + 3 * j, x_is_red ? ax : by, g, x_is_red ? by : ax);
    }
    if (j < n) okp__k_bin2(r0 + 2 * j, r1 + 2 * j, rgb + 3 * j, n - j, first_is_g, row_colour);
}

/* Pairwise sums of sixteen consecutive values (two vectors): s[k] = v[2k] + v[2k + 1]. */
static inline __m256 pair_sums(__m256 lo, __m256 hi)
{
    const __m256 s = _mm256_hadd_ps(lo, hi); /* 0+1 2+3 8+9 10+11 | 4+5 6+7 12+13 14+15 */
    return _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_castps_pd(s), _MM_SHUFFLE(3, 1, 2, 0)));
}

void okp__k_box2_avx2(const float *restrict a, const float *restrict b, float *restrict out, size_t n)
{
    const __m256 quarter = _mm256_set1_ps(0.25f);
    size_t j = 0;
    for (; j + OKP__V8 <= n; j += OKP__V8) {
        __m256 ar0, ag0, ab0, ar1, ag1, ab1, br0, bg0, bb0, br1, bg1, bb1;
        okp__v_load_rgb8(a + 6 * j, &ar0, &ag0, &ab0);
        okp__v_load_rgb8(a + 6 * j + 24, &ar1, &ag1, &ab1);
        okp__v_load_rgb8(b + 6 * j, &br0, &bg0, &bb0);
        okp__v_load_rgb8(b + 6 * j + 24, &br1, &bg1, &bb1);
        /* 0.25 * ((p[c] + p[c + 3]) + (q[c] + q[c + 3])) */
        const __m256 r = _mm256_mul_ps(quarter, _mm256_add_ps(pair_sums(ar0, ar1), pair_sums(br0, br1)));
        const __m256 g = _mm256_mul_ps(quarter, _mm256_add_ps(pair_sums(ag0, ag1), pair_sums(bg0, bg1)));
        const __m256 bl = _mm256_mul_ps(quarter, _mm256_add_ps(pair_sums(ab0, ab1), pair_sums(bb0, bb1)));
        okp__v_store_rgb8(out + 3 * j, r, g, bl);
    }
    if (j < n) okp__k_box2(a + 6 * j, b + 6 * j, out + 3 * j, n - j);
}
