/*
 * fdct_avx2.c - 8x8 forward DCT and quantisation with AVX2 (WP-A8a).
 *
 * Same integer arithmetic as the scalar reference in fdct.c (see okp_simd.h), so the output is
 * bit-identical. Both passes are matrix products done with vpmaddwd: each 32-bit lane holds a
 * pair of int16 factors and the instruction sums the two products exactly in int32.
 *
 *   pass 1, row y: lane u gets sum over pairs p of (f[y][2p], f[y][2p+1]) . (B[u][2p], B[u][2p+1])
 *   pass 2, row v: lane u gets sum over pairs q of (R[2q][u], R[2q+1][u]) . (B[v][2q], B[v][2q+1])
 *
 * Compiled only on x86-64, with -mavx2 -mfma (core/core.mk); called only when okp__simd_isa()
 * reports AVX2.
 */
#include "simd/okp_simd.h"

#include <immintrin.h>
#include <string.h>

/* (B[u][2p], B[u][2p+1]) packed into one int32 lane: kpairs[p][u]. The constants are the
 * entries of okp__fdct_basis (c_k = round(2^14 cos(k pi / 16) / 2), c4 = round(2^14 / sqrt 8));
 * the SIMD == scalar test catches any typing slip. */
enum { C1 = 8035, C2 = 7568, C3 = 6811, C4 = 5793, C5 = 4551, C6 = 3135, C7 = 1598 };
#define PR(a, b) ((int32_t)((uint32_t)(uint16_t)(int16_t)(a) | ((uint32_t)(uint16_t)(int16_t)(b) << 16)))
static const int32_t kpairs[4][8] __attribute__((aligned(32))) = {
    {PR(C4, C4), PR(C1, C3), PR(C2, C6), PR(C3, -C7), PR(C4, -C4), PR(C5, -C1), PR(C6, -C2), PR(C7, -C5)},
    {PR(C4, C4), PR(C5, C7), PR(-C6, -C2), PR(-C1, -C5), PR(-C4, C4), PR(C7, C3), PR(C2, -C6), PR(C3, -C1)},
    {PR(C4, C4), PR(-C7, -C5), PR(-C2, -C6), PR(C5, C1), PR(C4, -C4), PR(-C3, -C7), PR(-C6, C2), PR(C1, -C3)},
    {PR(C4, C4), PR(-C3, -C1), PR(C6, C2), PR(C7, -C3), PR(-C4, C4), PR(C1, -C5), PR(-C2, C6), PR(C5, -C7)},
};
#undef PR

void okp__fdct_quant_avx2(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64])
{
    const __m256i k0 = _mm256_load_si256((const __m256i *)kpairs[0]);
    const __m256i k1 = _mm256_load_si256((const __m256i *)kpairs[1]);
    const __m256i k2 = _mm256_load_si256((const __m256i *)kpairs[2]);
    const __m256i k3 = _mm256_load_si256((const __m256i *)kpairs[3]);
    const __m256i round1 = _mm256_set1_epi32(1 << 8);
    const __m256i round2 = _mm256_set1_epi32(1 << 15);
    const __m256i lo16 = _mm256_set1_epi32(0xFFFF);

    /* Pass 1: R[y] as 8 int32 lanes (u = 0..7). */
    __m256i r[8];
    for (int y = 0; y < 8; y++) {
        const int16_t *row = in + (size_t)y * stride;
        int32_t w[4];
        memcpy(w, row, sizeof w);
        __m256i s = _mm256_madd_epi16(_mm256_set1_epi32(w[0]), k0);
        s = _mm256_add_epi32(s, _mm256_madd_epi16(_mm256_set1_epi32(w[1]), k1));
        s = _mm256_add_epi32(s, _mm256_madd_epi16(_mm256_set1_epi32(w[2]), k2));
        s = _mm256_add_epi32(s, _mm256_madd_epi16(_mm256_set1_epi32(w[3]), k3));
        r[y] = _mm256_srai_epi32(_mm256_add_epi32(s, round1), 9); /* fits int16 */
    }
    /* (R[2q][u], R[2q+1][u]) as int16 pairs in lane u. */
    __m256i rp[4];
    for (int qq = 0; qq < 4; qq++)
        rp[qq] = _mm256_or_si256(_mm256_and_si256(r[2 * qq], lo16), _mm256_slli_epi32(r[2 * qq + 1], 16));

    /* Pass 2 and quantisation, two output rows at a time so they pack into one store. */
    for (int v = 0; v < 8; v += 2) {
        __m256i res[2];
        for (int h = 0; h < 2; h++) {
            /* Row v of the basis read as four int32: the pairs (B[v][2q], B[v][2q+1]). */
            int32_t b[4];
            memcpy(b, okp__fdct_basis[v + h], sizeof b);
            __m256i s = _mm256_madd_epi16(rp[0], _mm256_set1_epi32(b[0]));
            s = _mm256_add_epi32(s, _mm256_madd_epi16(rp[1], _mm256_set1_epi32(b[1])));
            s = _mm256_add_epi32(s, _mm256_madd_epi16(rp[2], _mm256_set1_epi32(b[2])));
            s = _mm256_add_epi32(s, _mm256_madd_epi16(rp[3], _mm256_set1_epi32(b[3])));
            __m256i g = _mm256_srai_epi32(_mm256_add_epi32(s, round2), 16);
            int i = (v + h) * 8;
            __m256i n = _mm256_add_epi32(_mm256_abs_epi32(g),
                                         _mm256_loadu_si256((const __m256i *)(q->bias + i)));
            __m256i m = _mm256_mullo_epi32(n, _mm256_loadu_si256((const __m256i *)(q->mul + i)));
            m = _mm256_srlv_epi32(m, _mm256_loadu_si256((const __m256i *)(q->shift + i)));
            res[h] = _mm256_sign_epi32(m, g);
        }
        /* packs works per 128-bit half: [v0..3, v+1 0..3 | v4..7, v+1 4..7] -> reorder. */
        __m256i packed = _mm256_packs_epi32(res[0], res[1]);
        packed = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
        _mm256_storeu_si256((__m256i *)(out + v * 8), packed);
    }
}
