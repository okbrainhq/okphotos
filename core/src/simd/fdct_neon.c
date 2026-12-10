/*
 * fdct_neon.c - 8x8 forward DCT and quantisation with NEON (WP-A8a).
 *
 * Same integer arithmetic as the scalar reference in fdct.c (see okp_simd.h), so the output is
 * bit-identical: products are widened to int32 with vmlal, and vrshrq_n_s32(x, n) is exactly
 * (x + 2^(n-1)) >> n. Compiled only on arm64 (core/core.mk).
 *
 * NOTE: written and syntax-checked on x86-64 (clang --target=aarch64-linux-gnu); it has not yet
 * run on arm64 hardware. test_jpeg.c compares it with the scalar reference on the first arm64
 * build.
 */
#include "simd/okp_simd.h"

#include <arm_neon.h>

void okp__fdct_quant_neon(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64])
{
    /* Basis columns: bc[x] holds B[0..7][x]. */
    int16x8_t bc[8];
    for (int x = 0; x < 8; x++) {
        int16_t col[8];
        for (int u = 0; u < 8; u++) col[u] = okp__fdct_basis[u][x];
        bc[x] = vld1q_s16(col);
    }

    /* Pass 1: R[y][u] for u = 0..7, narrowed to int16 (the values fit). */
    int16x8_t r[8];
    for (int y = 0; y < 8; y++) {
        int16x8_t f = vld1q_s16(in + (size_t)y * stride);
        int16x4_t flo = vget_low_s16(f), fhi = vget_high_s16(f);
        int32x4_t lo = vmull_lane_s16(vget_low_s16(bc[0]), flo, 0);
        int32x4_t hi = vmull_lane_s16(vget_high_s16(bc[0]), flo, 0);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[1]), flo, 1);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[1]), flo, 1);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[2]), flo, 2);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[2]), flo, 2);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[3]), flo, 3);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[3]), flo, 3);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[4]), fhi, 0);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[4]), fhi, 0);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[5]), fhi, 1);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[5]), fhi, 1);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[6]), fhi, 2);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[6]), fhi, 2);
        lo = vmlal_lane_s16(lo, vget_low_s16(bc[7]), fhi, 3);
        hi = vmlal_lane_s16(hi, vget_high_s16(bc[7]), fhi, 3);
        r[y] = vcombine_s16(vmovn_s32(vrshrq_n_s32(lo, 9)), vmovn_s32(vrshrq_n_s32(hi, 9)));
    }

    /* Pass 2 and quantisation, one output row v at a time. */
    for (int v = 0; v < 8; v++) {
        const int16_t *b = okp__fdct_basis[v];
        int32x4_t lo = vmull_n_s16(vget_low_s16(r[0]), b[0]);
        int32x4_t hi = vmull_n_s16(vget_high_s16(r[0]), b[0]);
        for (int y = 1; y < 8; y++) {
            lo = vmlal_n_s16(lo, vget_low_s16(r[y]), b[y]);
            hi = vmlal_n_s16(hi, vget_high_s16(r[y]), b[y]);
        }
        int32x4_t g[2] = {vrshrq_n_s32(lo, 16), vrshrq_n_s32(hi, 16)};
        int16x4_t res[2];
        for (int h = 0; h < 2; h++) {
            int i = v * 8 + h * 4;
            uint32x4_t n = vreinterpretq_u32_s32(vaddq_s32(vabsq_s32(g[h]), vld1q_s32(q->bias + i)));
            uint32x4_t m = vmulq_u32(n, vld1q_u32(q->mul + i));
            int32x4_t sh = vnegq_s32(vreinterpretq_s32_u32(vld1q_u32(q->shift + i)));
            int32x4_t mag = vreinterpretq_s32_u32(vshlq_u32(m, sh));
            int32x4_t sign = vshrq_n_s32(g[h], 31); /* -1 where negative, else 0 */
            res[h] = vmovn_s32(vsubq_s32(veorq_s32(mag, sign), sign));
        }
        vst1q_s16(out + v * 8, vcombine_s16(res[0], res[1]));
    }
}
