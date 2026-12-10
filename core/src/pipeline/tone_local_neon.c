/*
 * tone_local_neon.c - stage 9, highlights and shadows (tone_local.c) with NEON. The operations
 * of okp__tone_local_gain (pipeline/stages.h) in the same order (simd/okp_neon.h); the tail of
 * a row runs that function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_neon.h"

void okp__k_tone_local_neon(const okp__tone_local *t, const float pos[4], float *restrict r, float *restrict g,
                            float *restrict b, size_t n)
{
    const float32x4_t lr = vdupq_n_f32(OKP__LUMA_R), lg = vdupq_n_f32(OKP__LUMA_G), lb = vdupq_n_f32(OKP__LUMA_B);
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const float32x4_t ymax = vdupq_n_f32(OKP__TONE_Y_MAX), scale = vdupq_n_f32(1.0f / OKP__TONE_Y_MAX);
    const float32x4_t lutn = vdupq_n_f32((float)OKP__TONE_LUT_N);
    const float32x4_t gx0 = vdupq_n_f32(pos[0]), dgx = vdupq_n_f32(pos[1]);
    const float32x4_t gy0 = vdupq_n_f32(pos[2]), dgy = vdupq_n_f32(pos[3]);
    const float32x4_t gxm = vdupq_n_f32(t->gx_max), gym = vdupq_n_f32(t->gy_max);
    /* The grid index iy * row + 2 * ix in float: both products are whole numbers far below
     * 2^24, so it is exact and the cast gives the integer the scalar code computes. */
    const float32x4_t rowf = vdupq_n_f32((float)t->row), two = vdupq_n_f32(2.0f);
    const float32x4_t blo = vdupq_n_f32((float)OKP__TONE_B_LO);
    const float32x4_t bscale = vdupq_n_f32((float)(OKP__TONE_LOCAL_LUT_N / (OKP__TONE_B_HI - OKP__TONE_B_LO)));
    const float32x4_t vmax = vdupq_n_f32((float)OKP__TONE_LOCAL_LUT_N);
    static const float lanes[4] = {0.0f, 1.0f, 2.0f, 3.0f};
    const float32x4_t lane = vld1q_f32(lanes);
    const float *log2y = t->log2y, *ab = t->ab, *abq = t->ab + t->row, *lut = t->lut;
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        float32x4_t lum = vaddq_f32(vaddq_f32(vmulq_f32(lr, x), vmulq_f32(lg, y)), vmulq_f32(lb, z));
        lum = okp__n_lt_sel(okp__n_gt_sel(lum, zero), ymax);
        const float32x4_t u = vmulq_f32(vsqrtq_f32(vsqrtq_f32(vmulq_f32(lum, scale))), lutn);
        const int32x4_t k = vcvtq_s32_f32(u);
        const float32x4_t f = vsubq_f32(u, vcvtq_f32_s32(k));
        float32x4_t l0, l1;
        okp__n_gather2(log2y, k, &l0, &l1);
        const float32x4_t l = vaddq_f32(l0, vmulq_f32(f, vsubq_f32(l1, l0)));
        const float32x4_t fi = vaddq_f32(vdupq_n_f32((float)i), lane);
        float32x4_t gx = vaddq_f32(gx0, vmulq_f32(fi, dgx)), gy = vaddq_f32(gy0, vmulq_f32(fi, dgy));
        gx = okp__n_lt_sel(okp__n_gt_sel(gx, zero), gxm);
        gy = okp__n_lt_sel(okp__n_gt_sel(gy, zero), gym);
        const float32x4_t fix = vcvtq_f32_s32(vcvtq_s32_f32(gx)), fiy = vcvtq_f32_s32(vcvtq_s32_f32(gy));
        const float32x4_t fx = vsubq_f32(gx, fix), fy = vsubq_f32(gy, fiy);
        const int32x4_t idx = vcvtq_s32_f32(vaddq_f32(vmulq_f32(fiy, rowf), vmulq_f32(fix, two)));
        float32x4_t p0, p1, p2, p3, q0, q1, q2, q3;
        okp__n_gather2(ab, idx, &p0, &p1);
        okp__n_gather2(ab + 2, idx, &p2, &p3);
        okp__n_gather2(abq, idx, &q0, &q1);
        okp__n_gather2(abq + 2, idx, &q2, &q3);
        const float32x4_t a0 = vaddq_f32(p0, vmulq_f32(fx, vsubq_f32(p2, p0)));
        const float32x4_t b0 = vaddq_f32(p1, vmulq_f32(fx, vsubq_f32(p3, p1)));
        const float32x4_t a1 = vaddq_f32(q0, vmulq_f32(fx, vsubq_f32(q2, q0)));
        const float32x4_t b1 = vaddq_f32(q1, vmulq_f32(fx, vsubq_f32(q3, q1)));
        const float32x4_t a = vaddq_f32(a0, vmulq_f32(fy, vsubq_f32(a1, a0)));
        const float32x4_t bb = vaddq_f32(b0, vmulq_f32(fy, vsubq_f32(b1, b0)));
        const float32x4_t base = vaddq_f32(vmulq_f32(a, l), bb);
        float32x4_t v = vmulq_f32(vsubq_f32(base, blo), bscale);
        v = okp__n_lt_sel(okp__n_gt_sel(v, zero), vmax);
        const int32x4_t m = vcvtq_s32_f32(v);
        const float32x4_t fm = vsubq_f32(v, vcvtq_f32_s32(m));
        float32x4_t t0, t1;
        okp__n_gather2(lut, m, &t0, &t1);
        const float32x4_t gain = vaddq_f32(t0, vmulq_f32(fm, vsubq_f32(t1, t0)));
        vst1q_f32(r + i, vmulq_f32(x, gain));
        vst1q_f32(g + i, vmulq_f32(y, gain));
        vst1q_f32(b + i, vmulq_f32(z, gain));
    }
    for (; i < n; i++) {
        const float lum = OKP__LUMA_R * r[i] + OKP__LUMA_G * g[i] + OKP__LUMA_B * b[i];
        const float gain = okp__tone_local_gain(t, lum, pos[0] + (float)i * pos[1], pos[2] + (float)i * pos[3]);
        r[i] *= gain;
        g[i] *= gain;
        b[i] *= gain;
    }
}
