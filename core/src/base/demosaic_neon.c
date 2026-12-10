/*
 * demosaic_neon.c - stage 4 with NEON (WP-A6): Malvar-He-Cutler, 2 x 2 binning and the 2 x 2
 * box reduction. Same operations as okp__k_mhc, okp__k_bin2 and okp__k_box2 in demosaic.c;
 * the MHC layout is that of demosaic_avx2.c with four lanes (base/base_simd.h).
 */
#include "base/base_simd.h"
#include "simd/okp_neon.h"

void okp__k_mhc_neon(const float *restrict m2, const float *restrict m1, const float *restrict c0,
                     const float *restrict p1, const float *restrict p2, float *restrict rgb, size_t n, int first_is_g,
                     int row_colour)
{
    const int x_is_red = row_colour == OKP__CFA_R;
    const uint32_t gm[4] = {first_is_g ? ~0u : 0u, first_is_g ? 0u : ~0u, first_is_g ? ~0u : 0u, first_is_g ? 0u : ~0u};
    const uint32x4_t green = vld1q_u32(gm);
    const float32x4_t half = vdupq_n_f32(0.5f), eighth = vdupq_n_f32(0.125f), quarter = vdupq_n_f32(0.25f);
    const float32x4_t k3_16 = vdupq_n_f32(0.1875f);
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4_t c = vld1q_f32(c0 + i);
        const float32x4_t cl = vld1q_f32(c0 + i - 1), cr = vld1q_f32(c0 + i + 1);
        const float32x4_t cll = vld1q_f32(c0 + i - 2), crr = vld1q_f32(c0 + i + 2);
        const float32x4_t uc = vld1q_f32(m1 + i), ul = vld1q_f32(m1 + i - 1), ur = vld1q_f32(m1 + i + 1);
        const float32x4_t dc = vld1q_f32(p1 + i), dl = vld1q_f32(p1 + i - 1), dr = vld1q_f32(p1 + i + 1);
        const float32x4_t uu = vld1q_f32(m2 + i), dd = vld1q_f32(p2 + i);

        const float32x4_t along = vaddq_f32(vsubq_f32(c, cll), vsubq_f32(c, crr));
        const float32x4_t across = vaddq_f32(vsubq_f32(c, uu), vsubq_f32(c, dd));
        const float32x4_t diag = vaddq_f32(vaddq_f32(vsubq_f32(c, ul), vsubq_f32(c, ur)),
                                           vaddq_f32(vsubq_f32(c, dl), vsubq_f32(c, dr)));
        const float32x4_t hsum = vaddq_f32(cl, cr), vsum = vaddq_f32(uc, dc);
        const float32x4_t h = vaddq_f32(vmulq_f32(half, hsum),
                                        vmulq_f32(eighth, vsubq_f32(vaddq_f32(diag, along), vmulq_f32(half, across))));
        const float32x4_t v = vaddq_f32(vmulq_f32(half, vsum),
                                        vmulq_f32(eighth, vsubq_f32(vaddq_f32(diag, across), vmulq_f32(half, along))));
        const float32x4_t lap = vaddq_f32(along, across);
        const float32x4_t gest = vaddq_f32(vmulq_f32(quarter, vaddq_f32(hsum, vsum)), vmulq_f32(eighth, lap));
        const float32x4_t dsum = vaddq_f32(vaddq_f32(ul, ur), vaddq_f32(dl, dr));
        const float32x4_t dest = vaddq_f32(vmulq_f32(quarter, dsum), vmulq_f32(k3_16, lap));

        const float32x4_t own = okp__n_blend(green, h, c);
        const float32x4_t other = okp__n_blend(green, v, dest);
        float32x4x3_t px;
        px.val[0] = x_is_red ? own : other;
        px.val[1] = okp__n_blend(green, c, gest);
        px.val[2] = x_is_red ? other : own;
        vst3q_f32(rgb + 3 * i, px);
    }
    if (i < n)
        okp__k_mhc(m2 + i, m1 + i, c0 + i, p1 + i, p2 + i, rgb + 3 * i, n - i, first_is_g ^ (int)(i & 1u), row_colour);
}

void okp__k_bin2_neon(const float *restrict r0, const float *restrict r1, float *restrict rgb, size_t n, int first_is_g,
                      int row_colour)
{
    const int x_is_red = row_colour == OKP__CFA_R;
    const float32x4_t half = vdupq_n_f32(0.5f);
    size_t j = 0;
    for (; j + OKP__V4 <= n; j += OKP__V4) {
        const float32x4x2_t a = vld2q_f32(r0 + 2 * j), b = vld2q_f32(r1 + 2 * j); /* even, odd sites */
        const float32x4_t ag = first_is_g ? a.val[0] : a.val[1], ax = first_is_g ? a.val[1] : a.val[0];
        const float32x4_t bg = first_is_g ? b.val[1] : b.val[0], by = first_is_g ? b.val[0] : b.val[1];
        float32x4x3_t px;
        px.val[0] = x_is_red ? ax : by;
        px.val[1] = vmulq_f32(half, vaddq_f32(ag, bg));
        px.val[2] = x_is_red ? by : ax;
        vst3q_f32(rgb + 3 * j, px);
    }
    if (j < n) okp__k_bin2(r0 + 2 * j, r1 + 2 * j, rgb + 3 * j, n - j, first_is_g, row_colour);
}

void okp__k_box2_neon(const float *restrict a, const float *restrict b, float *restrict out, size_t n)
{
    const float32x4_t quarter = vdupq_n_f32(0.25f);
    size_t j = 0;
    for (; j + OKP__V4 <= n; j += OKP__V4) {
        const float32x4x3_t a0 = vld3q_f32(a + 6 * j), a1 = vld3q_f32(a + 6 * j + 12);
        const float32x4x3_t b0 = vld3q_f32(b + 6 * j), b1 = vld3q_f32(b + 6 * j + 12);
        float32x4x3_t px;
        for (int c = 0; c < 3; c++) {
            /* vpaddq: (p[2k] + p[2k + 1]) for the four output pixels. */
            const float32x4_t sa = vpaddq_f32(a0.val[c], a1.val[c]), sb = vpaddq_f32(b0.val[c], b1.val[c]);
            px.val[c] = vmulq_f32(quarter, vaddq_f32(sa, sb));
        }
        vst3q_f32(out + 3 * j, px);
    }
    if (j < n) okp__k_box2(a + 6 * j, b + 6 * j, out + 3 * j, n - j);
}
