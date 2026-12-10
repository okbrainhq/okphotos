/*
 * fdct.c - 8x8 forward DCT and quantisation: the scalar reference (WP-A8a).
 *
 * Definition: ITU-T T.81 (ISO/IEC 10918-1) section A.3.3, equation for the FDCT, and A.3.4 for
 * quantisation. The DCT is evaluated as a separable product with the orthonormal DCT-II basis
 * (the T.81 FDCT is exactly the orthonormal 2-D DCT-II), in fixed point; the arithmetic is spelled
 * out in okp_simd.h and the SIMD versions (fdct_avx2.c, fdct_neon.c) reproduce it bit for bit.
 */
#include "simd/okp_simd.h"

_Static_assert((-1 >> 1) == -1, "the FDCT needs an arithmetic right shift of negative ints");

/* round(2^14 * a(u) * cos((2x + 1) u pi / 16)), a(0) = sqrt(1/8), a(u > 0) = 1/2.
 * Regenerated and compared in core/tests/test_jpeg.c. */
const int16_t okp__fdct_basis[8][8] = {
    {5793, 5793, 5793, 5793, 5793, 5793, 5793, 5793},
    {8035, 6811, 4551, 1598, -1598, -4551, -6811, -8035},
    {7568, 3135, -3135, -7568, -7568, -3135, 3135, 7568},
    {6811, -1598, -8035, -4551, 4551, 8035, 1598, -6811},
    {5793, -5793, -5793, 5793, 5793, -5793, -5793, 5793},
    {4551, -8035, 1598, 6811, -6811, -1598, 8035, -4551},
    {3135, -7568, 7568, -3135, -3135, 7568, -7568, 3135},
    {1598, -4551, 6811, -8035, 8035, -6811, 4551, -1598},
};

/*
 * Division by a constant through multiplication (Granlund and Montgomery, "Division by Invariant
 * Integers using Multiplication", PLDI 1994, section 4): with d = 8 q, l = ceil(log2 d),
 * shift = 15 + l and mul = ceil(2^shift / d), floor(n * mul / 2^shift) == floor(n / d) for every
 * 0 <= n < 2^15, and n * mul < 2^32. The quantiser input n = |G| + 4 q stays below 2^14.
 */
void okp__qtab_init(okp__qtab *t)
{
    for (int i = 0; i < 64; i++) {
        uint32_t q = t->q[i] ? t->q[i] : 1;
        if (q > 255) q = 255;
        t->q[i] = (uint16_t)q;
        uint32_t d = 8 * q, l = 0;
        while ((1u << l) < d) l++;
        uint32_t shift = 15 + l;
        uint64_t mul = (((uint64_t)1 << shift) + d - 1) / d;
        t->bias[i] = (int32_t)(4 * q);
        t->mul[i] = (uint32_t)mul;
        t->shift[i] = shift;
    }
}

void okp__fdct_quant_scalar(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64])
{
    int16_t r[64];
    for (int y = 0; y < 8; y++) {
        const int16_t *row = in + (size_t)y * stride;
        for (int u = 0; u < 8; u++) {
            int32_t s = 0;
            for (int x = 0; x < 8; x++) s += (int32_t)row[x] * okp__fdct_basis[u][x];
            r[y * 8 + u] = (int16_t)((s + (1 << 8)) >> 9);
        }
    }
    for (int v = 0; v < 8; v++) {
        for (int u = 0; u < 8; u++) {
            int32_t s = 0;
            for (int y = 0; y < 8; y++) s += (int32_t)okp__fdct_basis[v][y] * r[y * 8 + u];
            int32_t g = (s + (1 << 15)) >> 16;
            int i = v * 8 + u;
            uint32_t n = (uint32_t)(g < 0 ? -g : g) + (uint32_t)q->bias[i];
            int32_t m = (int32_t)((n * q->mul[i]) >> q->shift[i]);
            out[i] = (int16_t)(g < 0 ? -m : m);
        }
    }
}
