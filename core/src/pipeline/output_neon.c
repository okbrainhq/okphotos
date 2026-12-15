/*
 * output_neon.c - stage 13 with NEON (WP-A6): the gamut map to linear sRGB, and the transfer
 * curve, dither and packing into 8- and 16-bit pixels. Same operations as okp__k_to_display,
 * okp__k_encode8 and okp__k_encode16 in output.c (simd/okp_neon.h); the tail of a row is the
 * scalar function itself. Also the NEON kernel set of the renderer.
 */
#include "pipeline/stages.h"
#include "simd/okp_neon.h"

static inline uint32x4_t in01(float32x4_t v)
{
    return vandq_u32(vcgeq_f32(v, vdupq_n_f32(0.0f)), vcleq_f32(v, vdupq_n_f32(1.0f)));
}

void okp__k_to_display_neon(float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float (*m)[3] = okp__rec2020_to_srgb;
    const float32x4_t m01 = vdupq_n_f32(m[0][1]), m02 = vdupq_n_f32(m[0][2]);
    const float32x4_t m11 = vdupq_n_f32(m[1][1]), m12 = vdupq_n_f32(m[1][2]);
    const float32x4_t m21 = vdupq_n_f32(m[2][1]), m22 = vdupq_n_f32(m[2][2]);
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        const float32x4_t dy = vsubq_f32(y, x), dz = vsubq_f32(z, x);
        const float32x4_t sr = vaddq_f32(vaddq_f32(x, vmulq_f32(m01, dy)), vmulq_f32(m02, dz));
        const float32x4_t sg = vaddq_f32(vaddq_f32(x, vmulq_f32(m11, dy)), vmulq_f32(m12, dz));
        const float32x4_t sb = vaddq_f32(vaddq_f32(x, vmulq_f32(m21, dy)), vmulq_f32(m22, dz));
        const uint32x4_t in = vandq_u32(vandq_u32(in01(sr), in01(sg)), in01(sb));
        if (okp__n_all(in)) {
            vst1q_f32(r + i, sr);
            vst1q_f32(g + i, sg);
            vst1q_f32(b + i, sb);
            continue;
        }
        const float32x4_t lo = okp__n_lt_sel(sb, okp__n_lt_sel(sr, sg));
        const float32x4_t hi = okp__n_gt_sel(sb, okp__n_gt_sel(sr, sg));
        const float32x4_t tlo = okp__n_clamp01(lo), thi = okp__n_clamp01(hi);
        const float32x4_t d = vsubq_f32(hi, lo);
        const float32x4_t k = okp__n_and(vcgtq_f32(d, vdupq_n_f32(1e-20f)), vdivq_f32(vsubq_f32(thi, tlo), d));
        const float32x4_t or_ = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(sr, lo), k)));
        const float32x4_t og = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(sg, lo), k)));
        const float32x4_t ob = okp__n_clamp01(vaddq_f32(tlo, vmulq_f32(vsubq_f32(sb, lo), k)));
        vst1q_f32(r + i, okp__n_blend(in, sr, or_));
        vst1q_f32(g + i, okp__n_blend(in, sg, og));
        vst1q_f32(b + i, okp__n_blend(in, sb, ob));
    }
    if (i < n) okp__k_to_display(r + i, g + i, b + i, n - i);
}

/* okp__dither (stages.h) for the four output columns ox .. ox + 3 of row oy. */
static inline float32x4_t dither4(uint32_t ox, uint32_t oy)
{
    static const uint32_t lane[4] = {0, 1, 2, 3};
    const uint32x4_t col = vaddq_u32(vdupq_n_u32(ox), vld1q_u32(lane));
    const uint32x4_t h = vaddq_u32(vmulq_n_u32(col, 3242174889u), vdupq_n_u32(oy * 2447445413u));
    const float32x4_t q = vcvtq_f32_u32(vshrq_n_u32(h, 8));
    return vaddq_f32(vdupq_n_f32(0.015625f), vmulq_f32(q, vdupq_n_f32(0.96875f / 16777216.0f)));
}

/* Eight codes of one channel: floor-by-truncation of e * scale + add, narrowed. */
static inline uint16x8_t codes8(const float *lut, const float *v, float scale, float32x4_t add0, float32x4_t add1)
{
    const float32x4_t e0 = okp__n_lut_sqrt(lut, vld1q_f32(v), (float)OKP__OETF_LUT_N);
    const float32x4_t e1 = okp__n_lut_sqrt(lut, vld1q_f32(v + 4), (float)OKP__OETF_LUT_N);
    const uint32x4_t c0 = vreinterpretq_u32_s32(vcvtq_s32_f32(vaddq_f32(vmulq_f32(e0, vdupq_n_f32(scale)), add0)));
    const uint32x4_t c1 = vreinterpretq_u32_s32(vcvtq_s32_f32(vaddq_f32(vmulq_f32(e1, vdupq_n_f32(scale)), add1)));
    return vcombine_u16(vmovn_u32(c0), vmovn_u32(c1));
}

void okp__k_encode8_neon(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                         uint32_t ox, uint32_t oy, int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const float32x4_t d0 = dither4(ox + (uint32_t)i, oy), d1 = dither4(ox + (uint32_t)i + 4, oy);
        /* Codes are 0..255 (encoded <= 1, d < 1), so narrowing keeps them. */
        const uint8x8_t cr = vmovn_u16(codes8(lut, r + i, 255.0f, d0, d1));
        const uint8x8_t cg = vmovn_u16(codes8(lut, g + i, 255.0f, d0, d1));
        const uint8x8_t cb = vmovn_u16(codes8(lut, b + i, 255.0f, d0, d1));
        if (channels == 4) {
            uint8x8x4_t px = {{cr, cg, cb, vdup_n_u8(255)}};
            vst4_u8(dst, px);
            dst += 32;
        } else {
            uint8x8x3_t px = {{cr, cg, cb}};
            vst3_u8(dst, px);
            dst += 24;
        }
    }
    if (i < n) okp__k_encode8(r + i, g + i, b + i, n - i, ox + (uint32_t)i, oy, channels, dst);
}

void okp__k_encode16_neon(const float *restrict r, const float *restrict g, const float *restrict b, size_t n,
                          int channels, uint8_t *restrict dst)
{
    const float *lut = okp__cs()->oetf;
    const float32x4_t half = vdupq_n_f32(0.5f);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const uint16x8_t cr = codes8(lut, r + i, 65535.0f, half, half);
        const uint16x8_t cg = codes8(lut, g + i, 65535.0f, half, half);
        const uint16x8_t cb = codes8(lut, b + i, 65535.0f, half, half);
        /* vst3q / vst4q store in native byte order, like the scalar memcpy. dst may sit on an
         * odd address, which a uint16_t pointer may not: those rows go through `tmp`. */
        const int odd = ((uintptr_t)dst & 1u) != 0;
        uint16_t tmp[32];
        uint16_t *out = odd ? tmp : (uint16_t *)(void *)dst;
        if (channels == 4) {
            uint16x8x4_t px = {{cr, cg, cb, vdupq_n_u16(65535)}};
            vst4q_u16(out, px);
            if (odd) __builtin_memcpy(dst, tmp, 64);
            dst += 64;
        } else {
            uint16x8x3_t px = {{cr, cg, cb}};
            vst3q_u16(out, px);
            if (odd) __builtin_memcpy(dst, tmp, 48);
            dst += 48;
        }
    }
    if (i < n) okp__k_encode16(r + i, g + i, b + i, n - i, channels, dst);
}

const okp__kernels okp__kernels_neon = {
    okp__k_resample,            okp__k_matrix_neon, okp__k_tone_neon,       okp__k_curve_neon,   okp__k_clamp01_neon,
    okp__k_channel_curves_neon, okp__k_colour_neon, okp__k_to_display_neon, okp__k_encode8_neon, okp__k_encode16_neon,
    okp__k_tone_local_neon,     okp__k_dehaze,      okp__k_presence,
};
