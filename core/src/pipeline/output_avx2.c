/*
 * output_avx2.c - stage 13 with AVX2 (WP-A6): the gamut map to linear sRGB, and the transfer
 * curve, dither and packing into 8- and 16-bit pixels. Bit-identical to okp__k_to_display,
 * okp__k_encode8 and okp__k_encode16 in output.c (simd/okp_avx2.h); the tail of a row is the
 * scalar function itself. Also the AVX2 kernel set of the renderer.
 */
#include "pipeline/stages.h"
#include "simd/okp_avx2.h"

#include <string.h>

void okp__k_to_display_avx2(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float (*m)[3] = okp__rec2020_to_srgb;
    const __m256 m01 = _mm256_set1_ps(m[0][1]), m02 = _mm256_set1_ps(m[0][2]);
    const __m256 m11 = _mm256_set1_ps(m[1][1]), m12 = _mm256_set1_ps(m[1][2]);
    const __m256 m21 = _mm256_set1_ps(m[2][1]), m22 = _mm256_set1_ps(m[2][2]);
    const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1.0f), tiny = _mm256_set1_ps(1e-20f);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        const __m256 dy = _mm256_sub_ps(y, x), dz = _mm256_sub_ps(z, x);
        const __m256 sr = _mm256_add_ps(_mm256_add_ps(x, _mm256_mul_ps(m01, dy)), _mm256_mul_ps(m02, dz));
        const __m256 sg = _mm256_add_ps(_mm256_add_ps(x, _mm256_mul_ps(m11, dy)), _mm256_mul_ps(m12, dz));
        const __m256 sb = _mm256_add_ps(_mm256_add_ps(x, _mm256_mul_ps(m21, dy)), _mm256_mul_ps(m22, dz));
        const __m256 in = _mm256_and_ps(
            _mm256_and_ps(_mm256_and_ps(_mm256_cmp_ps(sr, zero, _CMP_GE_OQ), _mm256_cmp_ps(sr, one, _CMP_LE_OQ)),
                          _mm256_and_ps(_mm256_cmp_ps(sg, zero, _CMP_GE_OQ), _mm256_cmp_ps(sg, one, _CMP_LE_OQ))),
            _mm256_and_ps(_mm256_cmp_ps(sb, zero, _CMP_GE_OQ), _mm256_cmp_ps(sb, one, _CMP_LE_OQ)));
        if (_mm256_movemask_ps(in) == 0xff) {
            _mm256_storeu_ps(r + i, sr);
            _mm256_storeu_ps(g + i, sg);
            _mm256_storeu_ps(b + i, sb);
            continue;
        }
        /* lo = sr < sg ? sr : sg; if (sb < lo) lo = sb; and the same for hi. */
        const __m256 lo = okp__v_lt_sel(sb, okp__v_lt_sel(sr, sg));
        const __m256 hi = okp__v_gt_sel(sb, okp__v_gt_sel(sr, sg));
        const __m256 tlo = okp__v_clamp01(lo), thi = okp__v_clamp01(hi);
        const __m256 d = _mm256_sub_ps(hi, lo);
        const __m256 k = _mm256_and_ps(_mm256_cmp_ps(d, tiny, _CMP_GT_OQ), _mm256_div_ps(_mm256_sub_ps(thi, tlo), d));
        const __m256 or_ = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(sr, lo), k)));
        const __m256 og = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(sg, lo), k)));
        const __m256 ob = okp__v_clamp01(_mm256_add_ps(tlo, _mm256_mul_ps(_mm256_sub_ps(sb, lo), k)));
        _mm256_storeu_ps(r + i, okp__v_blend(in, sr, or_));
        _mm256_storeu_ps(g + i, okp__v_blend(in, sg, og));
        _mm256_storeu_ps(b + i, okp__v_blend(in, sb, ob));
    }
    if (i < n) okp__k_to_display(r + i, g + i, b + i, n - i);
}

/* okp__dither (stages.h) for the eight output columns ox .. ox + 7 of row oy. */
static inline __m256 dither8(uint32_t ox, uint32_t oy)
{
    const __m256i col = _mm256_add_epi32(_mm256_set1_epi32((int32_t)ox), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    const __m256i h = _mm256_add_epi32(_mm256_mullo_epi32(col, _mm256_set1_epi32((int32_t)3242174889u)),
                                       _mm256_set1_epi32((int32_t)(oy * 2447445413u)));
    const __m256 q = _mm256_cvtepi32_ps(_mm256_srli_epi32(h, 8));
    return _mm256_add_ps(_mm256_set1_ps(0.015625f), _mm256_mul_ps(q, _mm256_set1_ps(0.96875f / 16777216.0f)));
}

void okp__k_encode8_avx2(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                         uint32_t ox, uint32_t oy, int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    const __m256 k255 = _mm256_set1_ps(255.0f);
    const __m256i alpha = _mm256_set1_epi32((int32_t)0xff000000u);
    /* RGBA -> RGB within each 128-bit lane: 16 bytes of four pixels to the first 12. */
    const __m256i rgb_pick = _mm256_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1, 0, 1, 2, 4, 5, 6,
                                              8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 d = dither8(ox + (uint32_t)i, oy);
        const __m256 er = okp__v_lut_sqrt(lut, _mm256_loadu_ps(r + i), (float)OKP__OETF_LUT_N);
        const __m256 eg = okp__v_lut_sqrt(lut, _mm256_loadu_ps(g + i), (float)OKP__OETF_LUT_N);
        const __m256 eb = okp__v_lut_sqrt(lut, _mm256_loadu_ps(b + i), (float)OKP__OETF_LUT_N);
        /* encoded <= 1 and d < 1: every code is 0..255, so the bytes can be ORed together. */
        const __m256i cr = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(er, k255), d));
        const __m256i cg = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(eg, k255), d));
        const __m256i cb = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(eb, k255), d));
        const __m256i px = _mm256_or_si256(_mm256_or_si256(cr, _mm256_slli_epi32(cg, 8)),
                                           _mm256_or_si256(_mm256_slli_epi32(cb, 16), alpha));
        if (channels == 4) {
            _mm256_storeu_si256((__m256i *)(void *)dst, px);
            dst += 32;
        } else {
            const __m256i packed = _mm256_shuffle_epi8(px, rgb_pick);
            uint8_t tmp[32];
            _mm256_storeu_si256((__m256i *)(void *)tmp, packed);
            memcpy(dst, tmp, 12);
            memcpy(dst + 12, tmp + 16, 12);
            dst += 24;
        }
    }
    if (i < n) okp__k_encode8(r + i, g + i, b + i, n - i, ox + (uint32_t)i, oy, channels, dst);
}

void okp__k_encode16_avx2(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                          int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    const __m256 k65535 = _mm256_set1_ps(65535.0f), half = _mm256_set1_ps(0.5f);
    const __m256i alpha = _mm256_set1_epi32((int32_t)0xffff0000u);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 er = okp__v_lut_sqrt(lut, _mm256_loadu_ps(r + i), (float)OKP__OETF_LUT_N);
        const __m256 eg = okp__v_lut_sqrt(lut, _mm256_loadu_ps(g + i), (float)OKP__OETF_LUT_N);
        const __m256 eb = okp__v_lut_sqrt(lut, _mm256_loadu_ps(b + i), (float)OKP__OETF_LUT_N);
        const __m256i cr = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(er, k65535), half));
        const __m256i cg = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(eg, k65535), half));
        const __m256i cb = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(eb, k65535), half));
        /* Per pixel two 32-bit words, R | G << 16 and B | A << 16 (native byte order: little
         * endian on every AVX2 machine), interleaved and put back in pixel order. */
        const __m256i rg = _mm256_or_si256(cr, _mm256_slli_epi32(cg, 16));
        const __m256i ba = _mm256_or_si256(cb, alpha);
        const __m256i lo = _mm256_unpacklo_epi32(rg, ba); /* pixels 0 1 | 4 5 */
        const __m256i hi = _mm256_unpackhi_epi32(rg, ba); /* pixels 2 3 | 6 7 */
        const __m256i p0 = _mm256_permute2x128_si256(lo, hi, 0x20); /* pixels 0 1 2 3 */
        const __m256i p1 = _mm256_permute2x128_si256(lo, hi, 0x31); /* pixels 4 5 6 7 */
        if (channels == 4) {
            _mm256_storeu_si256((__m256i *)(void *)dst, p0);
            _mm256_storeu_si256((__m256i *)(void *)(dst + 32), p1);
            dst += 64;
        } else {
            uint8_t tmp[64];
            _mm256_storeu_si256((__m256i *)(void *)tmp, p0);
            _mm256_storeu_si256((__m256i *)(void *)(tmp + 32), p1);
            for (int k = 0; k < 8; k++) memcpy(dst + 6 * k, tmp + 8 * k, 6);
            dst += 48;
        }
    }
    if (i < n) okp__k_encode16(r + i, g + i, b + i, n - i, channels, dst);
}

const okp__kernels okp__kernels_avx2 = {
    okp__k_resample,            okp__k_matrix_avx2, okp__k_tone_avx2,       okp__k_curve_avx2,   okp__k_clamp01_avx2,
    okp__k_channel_curves_avx2, okp__k_colour_avx2, okp__k_to_display_avx2, okp__k_encode8_avx2, okp__k_encode16_avx2,
    okp__k_tone_local_avx2,     okp__k_dehaze,      okp__k_presence,
};
