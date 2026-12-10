/*
 * idct_avx2.c - scaled inverse DCT (4 and 8 samples per axis) and Y'CbCr to R'G'B' rows of the
 * JPEG decoder with AVX2.
 *
 * Same integer arithmetic as the scalar reference in idct.c (see okp_simd.h), so the output is
 * bit-identical. Both IDCT passes are matrix products done with vpmaddwd, as in fdct_avx2.c:
 * each 32-bit lane holds a pair of int16 factors and the instruction sums the two products
 * exactly in int32. A 4-point axis uses the zero-padded 4-point basis, so one code path
 * serves 8x8, 4x4, 8x4 and 4x8.
 *
 * Compiled only on x86-64, with -mavx2 -mfma (core/core.mk); called only when okp__simd_isa()
 * reports AVX2.
 */
#include "simd/okp_simd.h"

#include <immintrin.h>
#include <string.h>

/* Lane x = the int16 pair (r0[x], r1[x]). */
static inline __m256i pair_rows(const int16_t *r0, const int16_t *r1)
{
    __m256i a = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)r0));
    __m256i b = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)r1));
    return _mm256_or_si256(a, _mm256_slli_epi32(b, 16));
}

static inline int32_t pair_i16(int16_t a, int16_t b)
{
    return (int32_t)((uint32_t)(uint16_t)a | ((uint32_t)(uint16_t)b << 16));
}

void okp__idct_avx2(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv)
{
    if (nh < 4 || nv < 4) {
        okp__idct_scalar(coef, out, stride, nh, nv);
        return;
    }
    const int16_t (*mh)[8] = okp__idct_basis[nh == 8 ? 3 : 2];
    const int16_t (*mv)[8] = okp__idct_basis[nv == 8 ? 3 : 2];
    const int ph = nh / 2, pv = nv / 2;
    const __m256i round1 = _mm256_set1_epi32(1 << 10);
    const __m256i round2 = _mm256_set1_epi32(1 << 16);
    const __m256i lo16 = _mm256_set1_epi32(0xFFFF);
    const __m256i smin = _mm256_set1_epi32(-32768), smax = _mm256_set1_epi32(32767);

    __m256i kh[4];
    for (int p = 0; p < ph; p++) kh[p] = pair_rows(mh[2 * p], mh[2 * p + 1]);

    /* Pass 1: T[v] as 8 int32 lanes (x = 0..7), saturated to int16. */
    __m256i t[8];
    for (int v = 0; v < nv; v++) {
        int32_t w[4];
        memcpy(w, coef + v * 8, sizeof w);
        __m256i s = _mm256_madd_epi16(_mm256_set1_epi32(w[0]), kh[0]);
        for (int p = 1; p < ph; p++) s = _mm256_add_epi32(s, _mm256_madd_epi16(_mm256_set1_epi32(w[p]), kh[p]));
        s = _mm256_srai_epi32(_mm256_add_epi32(s, round1), 11);
        t[v] = _mm256_min_epi32(_mm256_max_epi32(s, smin), smax);
    }
    /* (T[2q][x], T[2q+1][x]) as int16 pairs in lane x. */
    __m256i tp[4];
    for (int q = 0; q < pv; q++)
        tp[q] = _mm256_or_si256(_mm256_and_si256(t[2 * q], lo16), _mm256_slli_epi32(t[2 * q + 1], 16));

    /* Pass 2, level shift, saturate to bytes. */
    for (int y = 0; y < nv; y++) {
        __m256i s = _mm256_madd_epi16(tp[0], _mm256_set1_epi32(pair_i16(mv[0][y], mv[1][y])));
        for (int q = 1; q < pv; q++)
            s = _mm256_add_epi32(
                s, _mm256_madd_epi16(tp[q], _mm256_set1_epi32(pair_i16(mv[2 * q][y], mv[2 * q + 1][y]))));
        s = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(s, round2), 17), _mm256_set1_epi32(128));
        __m128i p16 = _mm_packs_epi32(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1));
        __m128i p8 = _mm_packus_epi16(p16, p16);
        uint8_t *o = out + (size_t)y * stride;
        if (nh == 8) {
            _mm_storel_epi64((__m128i *)o, p8);
        } else {
            int32_t four = _mm_cvtsi128_si32(p8);
            memcpy(o, &four, 4);
        }
    }
}

void okp__ycc_rgb_avx2(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp)
{
    const __m256i c128 = _mm256_set1_epi32(128), zero = _mm256_setzero_si256(), c255 = _mm256_set1_epi32(255);
    const __m256i alpha = _mm256_set1_epi32((int32_t)0xFF000000u);
    /* RGBx RGBx RGBx RGBx -> RGBRGBRGBRGB in each 128-bit half */
    const __m256i pack3 = _mm256_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1, 0, 1, 2, 4, 5, 6,
                                           8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256i yy = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(y + i)));
        __m256i u = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(cb + i))), c128);
        __m256i v = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(cr + i))), c128);
        yy = _mm256_add_epi32(_mm256_slli_epi32(yy, 16), _mm256_set1_epi32(32768));
        __m256i r = _mm256_srai_epi32(_mm256_add_epi32(yy, _mm256_mullo_epi32(v, _mm256_set1_epi32(91881))), 16);
        __m256i g = _mm256_srai_epi32(
            _mm256_sub_epi32(_mm256_sub_epi32(yy, _mm256_mullo_epi32(u, _mm256_set1_epi32(22554))),
                             _mm256_mullo_epi32(v, _mm256_set1_epi32(46802))),
            16);
        __m256i b = _mm256_srai_epi32(_mm256_add_epi32(yy, _mm256_mullo_epi32(u, _mm256_set1_epi32(116130))), 16);
        r = _mm256_min_epi32(_mm256_max_epi32(r, zero), c255);
        g = _mm256_min_epi32(_mm256_max_epi32(g, zero), c255);
        b = _mm256_min_epi32(_mm256_max_epi32(b, zero), c255);
        __m256i px = _mm256_or_si256(_mm256_or_si256(r, _mm256_slli_epi32(g, 8)),
                                     _mm256_or_si256(_mm256_slli_epi32(b, 16), alpha));
        if (bpp == 4) {
            _mm256_storeu_si256((__m256i *)(dst + 4 * i), px);
        } else {
            uint8_t tmp[32];
            _mm256_storeu_si256((__m256i *)tmp, _mm256_shuffle_epi8(px, pack3));
            memcpy(dst + 3 * i, tmp, 12);
            memcpy(dst + 3 * i + 12, tmp + 16, 12);
        }
    }
    if (i < n) okp__ycc_rgb_scalar(y + i, cb + i, cr + i, dst + (size_t)bpp * i, n - i, bpp);
}
