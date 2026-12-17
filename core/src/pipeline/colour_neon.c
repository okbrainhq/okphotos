/*
 * colour_neon.c - stage 11 (HSL bands, vibrance, saturation in Oklab) with NEON (WP-A6). Same
 * operations as okp__k_colour in colour.c (simd/okp_neon.h); the tail of a row is the scalar
 * function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_neon.h"

static inline float32x4_t dot_diff(float32x4_t t0, float32x4_t t1, float32x4_t d1, float32x4_t t2, float32x4_t d2)
{
    return vaddq_f32(vaddq_f32(t0, vmulq_f32(t1, d1)), vmulq_f32(t2, d2));
}

/* `v < 0 ? -v : v` */
static inline float32x4_t abs_sel(float32x4_t v)
{
    return okp__n_blend(vcltq_f32(v, vdupq_n_f32(0.0f)), vnegq_f32(v), v);
}

/* okp__hue_index (stages.h) on four lanes. */
static inline float32x4_t hue_index(float32x4_t a, float32x4_t b)
{
    const float32x4_t d = vaddq_f32(abs_sel(a), abs_sel(b));
    const uint32x4_t ok = vcgtq_f32(d, vdupq_n_f32(1e-20f));
    const float32x4_t q = vdivq_f32(a, d);
    const uint32x4_t up = vcgeq_f32(b, vdupq_n_f32(0.0f));
    const float32x4_t p = okp__n_blend(up, vsubq_f32(vdupq_n_f32(1.0f), q), vaddq_f32(vdupq_n_f32(3.0f), q));
    return okp__n_and(ok, vmulq_f32(p, vdupq_n_f32((float)(OKP__HUE_LUT_N / 4))));
}

void okp__k_colour_neon(const okp__colour *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *cb = okp__cs()->cbrt;
    const float (*tl)[3] = c->to_lms, (*fl)[3] = c->from_lms;
    const float (*ta)[3] = c->to_lab, (*fa)[3] = c->from_lab;
    const int q2_look = (c->flags & OKP__COLOUR_Q2_LOOK) != 0;
    const int hsl = (c->flags & OKP__COLOUR_HSL) != 0;
    const int chroma = (c->flags & (OKP__COLOUR_VIBRANCE | OKP__COLOUR_SATURATION)) != 0;
    const okp__q2_look_tables *q2 = q2_look ? okp__q2_look() : NULL;
    const float vc0f = OKP__VIBRANCE_C0 * OKP__VIBRANCE_C0, lc0f = OKP__HSL_L_C0 * OKP__HSL_L_C0;
    const float q2_c0f = OKP__Q2_LOOK_C0 * OKP__Q2_LOOK_C0, q2_lc0f = OKP__Q2_LOOK_LC0 * OKP__Q2_LOOK_LC0;
    const float32x4_t vib = vdupq_n_f32(c->vibrance), sat = vdupq_n_f32(c->saturation);
    const float32x4_t vc0 = vdupq_n_f32(vc0f), lc0 = vdupq_n_f32(lc0f), one = vdupq_n_f32(1.0f);
    const float32x4_t q2_c0 = vdupq_n_f32(q2_c0f), q2_lc0 = vdupq_n_f32(q2_lc0f), two = vdupq_n_f32(2.0f);
    const float32x4_t tl01 = vdupq_n_f32(tl[0][1]), tl02 = vdupq_n_f32(tl[0][2]);
    const float32x4_t tl11 = vdupq_n_f32(tl[1][1]), tl12 = vdupq_n_f32(tl[1][2]);
    const float32x4_t tl21 = vdupq_n_f32(tl[2][1]), tl22 = vdupq_n_f32(tl[2][2]);
    const float32x4_t ta01 = vdupq_n_f32(ta[0][1]), ta02 = vdupq_n_f32(ta[0][2]);
    const float32x4_t ta11 = vdupq_n_f32(ta[1][1]), ta12 = vdupq_n_f32(ta[1][2]);
    const float32x4_t ta21 = vdupq_n_f32(ta[2][1]), ta22 = vdupq_n_f32(ta[2][2]);
    const float32x4_t fa01 = vdupq_n_f32(fa[0][1]), fa02 = vdupq_n_f32(fa[0][2]);
    const float32x4_t fa11 = vdupq_n_f32(fa[1][1]), fa12 = vdupq_n_f32(fa[1][2]);
    const float32x4_t fa21 = vdupq_n_f32(fa[2][1]), fa22 = vdupq_n_f32(fa[2][2]);
    const float32x4_t fl01 = vdupq_n_f32(fl[0][1]), fl02 = vdupq_n_f32(fl[0][2]);
    const float32x4_t fl11 = vdupq_n_f32(fl[1][1]), fl12 = vdupq_n_f32(fl[1][2]);
    const float32x4_t fl21 = vdupq_n_f32(fl[2][1]), fl22 = vdupq_n_f32(fl[2][2]);
    const float *hue = &c->hue[0][0];

    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t x = vld1q_f32(r + i), y = vld1q_f32(g + i), z = vld1q_f32(b + i);
        const float32x4_t dy = vsubq_f32(y, x), dz = vsubq_f32(z, x);
        float32x4_t l = dot_diff(x, tl01, dy, tl02, dz);
        float32x4_t m = dot_diff(x, tl11, dy, tl12, dz);
        float32x4_t s = dot_diff(x, tl21, dy, tl22, dz);
        l = okp__n_lut_sqrt(cb, l, (float)OKP__CBRT_LUT_N);
        m = okp__n_lut_sqrt(cb, m, (float)OKP__CBRT_LUT_N);
        s = okp__n_lut_sqrt(cb, s, (float)OKP__CBRT_LUT_N);
        float32x4_t dm = vsubq_f32(m, l), ds = vsubq_f32(s, l);
        float32x4_t L = dot_diff(l, ta01, dm, ta02, ds);
        float32x4_t A = vaddq_f32(vmulq_f32(ta11, dm), vmulq_f32(ta12, ds));
        float32x4_t B = vaddq_f32(vmulq_f32(ta21, dm), vmulq_f32(ta22, ds));

        if (q2_look) {
            const float32x4_t c2 = vaddq_f32(vmulq_f32(A, A), vmulq_f32(B, B));
            const float32x4_t u = hue_index(A, B);
            const int32x4_t k = vcvtq_s32_f32(u);
            const float32x4_t f = vsubq_f32(u, vcvtq_f32_s32(k));
            float32x4_t a0, a1;
            okp__n_gather2(q2->t_lo, k, &a0, &a1);
            const float32x4_t t_lo = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            okp__n_gather2(q2->t_hi, k, &a0, &a1);
            const float32x4_t t_hi = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            okp__n_gather2(q2->c_lo, k, &a0, &a1);
            const float32x4_t c_lo = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            okp__n_gather2(q2->c_hi, k, &a0, &a1);
            const float32x4_t c_hi = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            okp__n_gather2(q2->l_lo, k, &a0, &a1);
            const float32x4_t l_lo = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            okp__n_gather2(q2->l_hi, k, &a0, &a1);
            const float32x4_t l_hi = vaddq_f32(a0, vmulq_f32(f, vsubq_f32(a1, a0)));
            const float32x4_t wc = vdivq_f32(c2, vaddq_f32(c2, q2_c0));
            const float32x4_t wlc = vdivq_f32(c2, vaddq_f32(c2, q2_lc0));
            const float32x4_t tu = vaddq_f32(t_lo, vmulq_f32(wc, t_hi));
            const float32x4_t tu2 = vmulq_f32(tu, tu);
            const float32x4_t inv = vdivq_f32(one, vaddq_f32(one, tu2));
            const float32x4_t cs = vmulq_f32(vsubq_f32(one, tu2), inv);
            const float32x4_t sn = vmulq_f32(vmulq_f32(two, tu), inv);
            const float32x4_t sc = vaddq_f32(c_lo, vmulq_f32(wc, c_hi));
            const float32x4_t na = vmulq_f32(vsubq_f32(vmulq_f32(A, cs), vmulq_f32(B, sn)), sc);
            B = vmulq_f32(vaddq_f32(vmulq_f32(A, sn), vmulq_f32(B, cs)), sc);
            A = na;
            L = vmulq_f32(L, vaddq_f32(vaddq_f32(one, vmulq_f32(l_lo, wlc)), vmulq_f32(l_hi, wc)));
        }
        if (hsl) {
            const float32x4_t c2 = vaddq_f32(vmulq_f32(A, A), vmulq_f32(B, B));
            const float32x4_t u = hue_index(A, B);
            const int32x4_t k = vcvtq_s32_f32(u);
            const float32x4_t f = vsubq_f32(u, vcvtq_f32_s32(k));
            const int32x4_t k3 = vmulq_n_s32(k, 3); /* c->hue[k] is hue[3 k] */
            const float32x4_t c0 = okp__n_gather(hue, k3), c1 = okp__n_gather(hue + 3, k3);
            const float32x4_t s0 = okp__n_gather(hue + 1, k3), s1 = okp__n_gather(hue + 4, k3);
            const float32x4_t q0 = okp__n_gather(hue + 2, k3), q1 = okp__n_gather(hue + 5, k3);
            const float32x4_t cs = vaddq_f32(c0, vmulq_f32(f, vsubq_f32(c1, c0)));
            const float32x4_t sn = vaddq_f32(s0, vmulq_f32(f, vsubq_f32(s1, s0)));
            const float32x4_t lc = vaddq_f32(q0, vmulq_f32(f, vsubq_f32(q1, q0)));
            const float32x4_t na = vsubq_f32(vmulq_f32(A, cs), vmulq_f32(B, sn));
            B = vaddq_f32(vmulq_f32(A, sn), vmulq_f32(B, cs));
            A = na;
            L = vmulq_f32(L, vaddq_f32(one, vmulq_f32(lc, vdivq_f32(c2, vaddq_f32(c2, lc0)))));
        }
        if (chroma) {
            const float32x4_t c2 = vaddq_f32(vmulq_f32(A, A), vmulq_f32(B, B));
            const float32x4_t k = vmulq_f32(sat, vaddq_f32(one, vmulq_f32(vib, vdivq_f32(vc0, vaddq_f32(vc0, c2)))));
            A = vmulq_f32(A, k);
            B = vmulq_f32(B, k);
        }

        l = dot_diff(L, fa01, A, fa02, B);
        m = dot_diff(L, fa11, A, fa12, B);
        s = dot_diff(L, fa21, A, fa22, B);
        l = vmulq_f32(vmulq_f32(l, l), l);
        m = vmulq_f32(vmulq_f32(m, m), m);
        s = vmulq_f32(vmulq_f32(s, s), s);
        dm = vsubq_f32(m, l);
        ds = vsubq_f32(s, l);
        vst1q_f32(r + i, dot_diff(l, fl01, dm, fl02, ds));
        vst1q_f32(g + i, dot_diff(l, fl11, dm, fl12, ds));
        vst1q_f32(b + i, dot_diff(l, fl21, dm, fl22, ds));
    }
    if (i < n) okp__k_colour(c, r + i, g + i, b + i, n - i);
}
