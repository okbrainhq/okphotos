/*
 * idct_neon.c - scaled inverse DCT (4 and 8 samples per axis) and Y'CbCr to R'G'B' rows of the
 * JPEG decoder with NEON.
 *
 * Same integer arithmetic as the scalar reference in idct.c (see okp_simd.h), so the output is
 * bit-identical: products are widened to int32 with vmlal, vrshrq_n_s32(x, n) is exactly
 * (x + 2^(n-1)) >> n, and vqmovn / vqmovun are the saturating narrowing steps. Compiled only
 * on arm64 (core/core.mk).
 *
 * NOTE: written on x86-64; compiled for aarch64 (make core-neon-check) and run through the C
 * model of the intrinsics (make core-neon-emul, core/tests/test_simd.c), not on arm64 hardware.
 */
#include "simd/okp_simd.h"

#include <arm_neon.h>

void okp__idct_neon(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv)
{
    if (nh < 4 || nv < 4) {
        okp__idct_scalar(coef, out, stride, nh, nv);
        return;
    }
    const int16_t (*mh)[8] = okp__idct_basis[nh == 8 ? 3 : 2];
    const int16_t (*mv)[8] = okp__idct_basis[nv == 8 ? 3 : 2];

    /* Basis rows: br[u] holds Mh[u][0..7]. */
    int16x8_t br[8];
    for (int u = 0; u < nh; u++) br[u] = vld1q_s16(mh[u]);

    /* Pass 1: T[v][x] for x = 0..7, saturated to int16. */
    int16x8_t t[8];
    for (int v = 0; v < nv; v++) {
        const int16_t *c = coef + v * 8;
        int32x4_t lo = vdupq_n_s32(0), hi = vdupq_n_s32(0);
        for (int u = 0; u < nh; u++) {
            lo = vmlal_n_s16(lo, vget_low_s16(br[u]), c[u]);
            hi = vmlal_n_s16(hi, vget_high_s16(br[u]), c[u]);
        }
        t[v] = vcombine_s16(vqmovn_s32(vrshrq_n_s32(lo, 11)), vqmovn_s32(vrshrq_n_s32(hi, 11)));
    }

    /* Pass 2, level shift, saturate to bytes. */
    const int32x4_t c128 = vdupq_n_s32(128);
    for (int y = 0; y < nv; y++) {
        int32x4_t lo = vdupq_n_s32(0), hi = vdupq_n_s32(0);
        for (int v = 0; v < nv; v++) {
            lo = vmlal_n_s16(lo, vget_low_s16(t[v]), mv[v][y]);
            hi = vmlal_n_s16(hi, vget_high_s16(t[v]), mv[v][y]);
        }
        lo = vaddq_s32(vrshrq_n_s32(lo, 17), c128);
        hi = vaddq_s32(vrshrq_n_s32(hi, 17), c128);
        const uint8x8_t px = vqmovun_s16(vcombine_s16(vqmovn_s32(lo), vqmovn_s32(hi)));
        uint8_t        *o = out + (size_t)y * stride;
        if (nh == 8) {
            vst1_u8(o, px);
        } else { /* no <string.h> here: the file also builds freestanding (make core-neon-check) */
            uint8_t row[8];
            vst1_u8(row, px);
            for (int x = 0; x < 4; x++) o[x] = row[x];
        }
    }
}

/* One channel of 4 pixels: clamp8((yy + a * u + b * v) >> 16) as uint16 lanes. */
static inline uint16x4_t chan(int32x4_t yy, int32x4_t u, int32_t a, int32x4_t v, int32_t b)
{
    int32x4_t s = vaddq_s32(vaddq_s32(yy, vmulq_n_s32(u, a)), vmulq_n_s32(v, b));
    return vqmovun_s32(vshrq_n_s32(s, 16));
}

void okp__ycc_rgb_neon(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp)
{
    const int32x4_t c128 = vdupq_n_s32(128);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint16x8_t y16 = vmovl_u8(vld1_u8(y + i)), u16 = vmovl_u8(vld1_u8(cb + i)), v16 = vmovl_u8(vld1_u8(cr + i));
        uint16x4_t r[2], g[2], b[2];
        for (int h = 0; h < 2; h++) {
            int32x4_t yy = vreinterpretq_s32_u32(vmovl_u16(h ? vget_high_u16(y16) : vget_low_u16(y16)));
            int32x4_t u = vreinterpretq_s32_u32(vmovl_u16(h ? vget_high_u16(u16) : vget_low_u16(u16)));
            int32x4_t v = vreinterpretq_s32_u32(vmovl_u16(h ? vget_high_u16(v16) : vget_low_u16(v16)));
            yy = vaddq_s32(vshlq_n_s32(yy, 16), vdupq_n_s32(32768));
            u = vsubq_s32(u, c128);
            v = vsubq_s32(v, c128);
            r[h] = chan(yy, u, 0, v, 91881);
            g[h] = chan(yy, u, -22554, v, -46802);
            b[h] = chan(yy, u, 116130, v, 0);
        }
        uint8x8_t r8 = vqmovn_u16(vcombine_u16(r[0], r[1]));
        uint8x8_t g8 = vqmovn_u16(vcombine_u16(g[0], g[1]));
        uint8x8_t b8 = vqmovn_u16(vcombine_u16(b[0], b[1]));
        if (bpp == 4) {
            uint8x8x4_t px = {{r8, g8, b8, vdup_n_u8(255)}};
            vst4_u8(dst + 4 * i, px);
        } else {
            uint8x8x3_t px = {{r8, g8, b8}};
            vst3_u8(dst + 3 * i, px);
        }
    }
    if (i < n) okp__ycc_rgb_scalar(y + i, cb + i, cr + i, dst + (size_t)bpp * i, n - i, bpp);
}
