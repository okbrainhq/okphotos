/*
 * pregain_neon.c - stage 3 (white balance and the highlight rule) with NEON (WP-A6). Same
 * operations as okp__k_pregain in pregain.c; the layout is that of pregain_avx2.c with four
 * lanes (base/base_simd.h, simd/okp_neon.h).
 */
#include "base/base_simd.h"
#include "simd/okp_neon.h"

static inline float32x4_t smooth(float32x4_t x, float32x4_t lo, float32x4_t inv)
{
    float32x4_t t = vmulq_f32(vsubq_f32(x, lo), inv);
    t = okp__n_gt_sel(vdupq_n_f32(0.0f), okp__n_lt_sel(vdupq_n_f32(1.0f), t));
    return vmulq_f32(vmulq_f32(t, t), vsubq_f32(vdupq_n_f32(3.0f), vmulq_f32(vdupq_n_f32(2.0f), t)));
}

static inline float32x4_t mix(float32x4_t x, float32x4_t y, float32x4_t t)
{
    return vaddq_f32(vmulq_f32(vsubq_f32(vdupq_n_f32(1.0f), t), x), vmulq_f32(t, y));
}

static inline float32x4_t alt(float even, float odd)
{
    const float v[4] = {even, odd, even, odd};
    return vld1q_f32(v);
}

void okp__k_pregain_neon(const float *restrict up, const float *restrict mid, const float *restrict down,
                         float *restrict out, size_t n, int first_is_g, int row_colour, const okp__pregain *pg)
{
    const int cx = row_colour;
    const int cy = cx == OKP__CFA_R ? OKP__CFA_B : OKP__CFA_R;
    const int x_is_red = cx == OKP__CFA_R;
    const int G = OKP__CFA_G, R = OKP__CFA_R, B = OKP__CFA_B;
#define PICK(gv, xv) (first_is_g ? alt((gv), (xv)) : alt((xv), (gv)))
    const uint32_t gm[4] = {first_is_g ? ~0u : 0u, first_is_g ? 0u : ~0u, first_is_g ? ~0u : 0u, first_is_g ? 0u : ~0u};
    const uint32x4_t green = vld1q_u32(gm);
    const float32x4_t wb_s = PICK(pg->wb[G], pg->wb[cx]), knee_s = PICK(pg->knee[G], pg->knee[cx]);
    const float32x4_t inv_s = PICK(pg->knee_inv[G], pg->knee_inv[cx]);
    const float32x4_t wb_a = PICK(pg->wb[R], pg->wb[G]), knee_a = PICK(pg->knee[R], pg->knee[G]);
    const float32x4_t inv_a = PICK(pg->knee_inv[R], pg->knee_inv[G]);
    const float32x4_t wb_b = PICK(pg->wb[B], pg->wb[cy]), knee_b = PICK(pg->knee[B], pg->knee[cy]);
    const float32x4_t inv_b = PICK(pg->knee_inv[B], pg->knee_inv[cy]);
#undef PICK
    const float32x4_t half = vdupq_n_f32(0.5f), quarter = vdupq_n_f32(0.25f);
    const float32x4_t white_out = vdupq_n_f32(pg->white_out);

    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t l = vld1q_f32(mid + i);
        const float32x4_t v = vmulq_f32(l, wb_s);
        const uint32x4_t below = vcleq_f32(l, knee_s);
        if (okp__n_all(below)) {
            vst1q_f32(out + i, v);
            continue;
        }
        const float32x4_t hsum = vaddq_f32(vld1q_f32(mid + i - 1), vld1q_f32(mid + i + 1));
        const float32x4_t vsum = vaddq_f32(vld1q_f32(up + i), vld1q_f32(down + i));
        const float32x4_t lx = vmulq_f32(half, hsum), ly = vmulq_f32(half, vsum);
        const float32x4_t corners = vaddq_f32(vaddq_f32(vld1q_f32(up + i - 1), vld1q_f32(up + i + 1)),
                                              vaddq_f32(vld1q_f32(down + i - 1), vld1q_f32(down + i + 1)));
        const float32x4_t edges = vmulq_f32(quarter, vaddq_f32(hsum, vsum));
        const float32x4_t corner = vmulq_f32(quarter, corners);
        const float32x4_t la = okp__n_blend(green, x_is_red ? lx : ly, edges);
        const float32x4_t lb = okp__n_blend(green, x_is_red ? ly : lx, corner);

        const float32x4_t a = smooth(l, knee_s, inv_s);
        const float32x4_t aa = smooth(la, knee_a, inv_a);
        const float32x4_t ab = smooth(lb, knee_b, inv_b);
        const float32x4_t ma = vmulq_f32(la, wb_a), mb = vmulq_f32(lb, wb_b);
        const float32x4_t mean = vmulq_f32(half, vaddq_f32(ma, mb));
        const float32x4_t fa = mix(mean, ma, ab), fb = mix(mean, mb, aa);
        float32x4_t e = okp__n_gt_sel(mean, fa);
        e = okp__n_gt_sel(e, fb);
        e = mix(e, white_out, vmulq_f32(aa, ab));
        float32x4_t o = mix(v, okp__n_gt_sel(v, e), a);
        o = okp__n_lt_sel(o, white_out);
        vst1q_f32(out + i, okp__n_blend(below, v, o));
    }
    if (i < n) okp__k_pregain(up + i, mid + i, down + i, out + i, n - i, first_is_g ^ (int)(i & 1u), row_colour, pg);
}
