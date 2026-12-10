/*
 * idct.c - scaled inverse DCT of the JPEG decoder: the scalar reference (see okp_simd.h).
 *
 * Two passes of an integer matrix product, the same arithmetic in every implementation:
 * the sums are exact in int32 for any int16 input (the absolute row sums of the basis are
 * below 2^16), so the result does not depend on the order of evaluation, and the two
 * narrowing steps saturate.
 */
#include "simd/okp_simd.h"

/* An arithmetic right shift of a negative int, as in fdct.c. */
_Static_assert((-1 >> 1) == -1, "arithmetic right shift of negative integers is required");

/* [log2 N][u][x] = round(2^14 a(u) cos((2x+1) u pi / (2N))) for u, x < N, else 0;
 * a(0) = sqrt(1/8), a(u) = 1/2: the normalisation of the 8-point DCT for every N, which is
 * what makes the N-point inverse of the first N coefficients the picture at N/8 size. */
const int16_t okp__idct_basis[4][8][8] = {
    {
        {5793, 0, 0, 0, 0, 0, 0, 0},
    },
    {
        {5793, 5793, 0, 0, 0, 0, 0, 0},
        {5793, -5793, 0, 0, 0, 0, 0, 0},
    },
    {
        {5793, 5793, 5793, 5793, 0, 0, 0, 0},
        {7568, 3135, -3135, -7568, 0, 0, 0, 0},
        {5793, -5793, -5793, 5793, 0, 0, 0, 0},
        {3135, -7568, 7568, -3135, 0, 0, 0, 0},
    },
    {
        {5793, 5793, 5793, 5793, 5793, 5793, 5793, 5793},
        {8035, 6811, 4551, 1598, -1598, -4551, -6811, -8035},
        {7568, 3135, -3135, -7568, -7568, -3135, 3135, 7568},
        {6811, -1598, -8035, -4551, 4551, 8035, 1598, -6811},
        {5793, -5793, -5793, 5793, 5793, -5793, -5793, 5793},
        {4551, -8035, 1598, 6811, -6811, -1598, 8035, -4551},
        {3135, -7568, 7568, -3135, -3135, 7568, -7568, 3135},
        {1598, -4551, 6811, -8035, 8035, -6811, 4551, -1598},
    },
};

static inline int lg2(int n)
{
    return n == 8 ? 3 : n == 4 ? 2 : n == 2 ? 1 : 0;
}

static inline int32_t sat16(int32_t v)
{
    return v < -32768 ? -32768 : v > 32767 ? 32767 : v;
}

static inline uint8_t clamp8(int32_t p)
{
    return (uint8_t)(p < 0 ? 0 : p > 255 ? 255 : p);
}

void okp__idct_scalar(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv)
{
    if (nh == 2 && nv == 2) {
        /* The 1/4-size decode of a camera preview spends its IDCT time here: the same two
         * passes written out for the basis {{5793, 5793}, {5793, -5793}}. */
        const int32_t a = coef[0] * 5793, b = coef[1] * 5793, c = coef[8] * 5793, d = coef[9] * 5793;
        const int32_t t00 = sat16((a + b + (1 << 10)) >> 11), t01 = sat16((a - b + (1 << 10)) >> 11);
        const int32_t t10 = sat16((c + d + (1 << 10)) >> 11), t11 = sat16((c - d + (1 << 10)) >> 11);
        out[0] = clamp8(((t00 * 5793 + t10 * 5793 + (1 << 16)) >> 17) + 128);
        out[1] = clamp8(((t01 * 5793 + t11 * 5793 + (1 << 16)) >> 17) + 128);
        out[stride] = clamp8(((t00 * 5793 - t10 * 5793 + (1 << 16)) >> 17) + 128);
        out[stride + 1] = clamp8(((t01 * 5793 - t11 * 5793 + (1 << 16)) >> 17) + 128);
        return;
    }
    const int16_t (*mh)[8] = okp__idct_basis[lg2(nh)];
    const int16_t (*mv)[8] = okp__idct_basis[lg2(nv)];
    int32_t t[8][8];
    /* Pass 1 (along a row of coefficients): t[v][x] = 8 * the row's N-point inverse. */
    for (int v = 0; v < nv; v++) {
        const int16_t *c = coef + v * 8;
        for (int x = 0; x < nh; x++) {
            int32_t s = 0;
            for (int u = 0; u < nh; u++) s += (int32_t)c[u] * mh[u][x];
            t[v][x] = sat16((s + (1 << 10)) >> 11);
        }
    }
    /* Pass 2 (down the columns), level shift and clamp. */
    for (int y = 0; y < nv; y++) {
        uint8_t *o = out + (size_t)y * stride;
        for (int x = 0; x < nh; x++) {
            int32_t s = 0;
            for (int v = 0; v < nv; v++) s += t[v][x] * mv[v][y];
            int32_t p = ((s + (1 << 16)) >> 17) + 128;
            o[x] = (uint8_t)(p < 0 ? 0 : p > 255 ? 255 : p);
        }
    }
}

uint8_t okp__idct_dc(int16_t dc)
{
    int32_t t = sat16(((int32_t)dc * 5793 + (1 << 10)) >> 11);
    int32_t p = ((t * 5793 + (1 << 16)) >> 17) + 128;
    return (uint8_t)(p < 0 ? 0 : p > 255 ? 255 : p);
}

/* Y'CbCr (JFIF, full range) to R'G'B' in 16.16 fixed point, rounded to nearest: the JFIF
 * equations to within the rounding of their coefficients. (Go's color.YCbCrToRGB has the same
 * coefficients but y * 0x10101 in place of the half: it is below the exact value by up to one
 * level in the shadows and above it in the highlights.) */
void okp__ycc_rgb_scalar(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp)
{
    for (size_t i = 0; i < n; i++) {
        int32_t yy = ((int32_t)y[i] << 16) + 32768;
        int32_t u = (int32_t)cb[i] - 128, v = (int32_t)cr[i] - 128;
        int32_t r = (yy + 91881 * v) >> 16;
        int32_t g = (yy - 22554 * u - 46802 * v) >> 16;
        int32_t b = (yy + 116130 * u) >> 16;
        dst[0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
        dst[1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
        dst[2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
        if (bpp == 4) dst[3] = 255;
        dst += bpp;
    }
}
