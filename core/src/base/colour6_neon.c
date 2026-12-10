/*
 * colour6_neon.c - stage 6 with NEON (WP-A6). Same operations as okp__k_cam_to_work in
 * colour6.c (base/base_simd.h).
 */
#include "base/base_simd.h"
#include "simd/okp_neon.h"

void okp__k_cam_to_work_neon(float *restrict rgb, size_t n, const float m[3][2])
{
    const float32x4_t m00 = vdupq_n_f32(m[0][0]), m01 = vdupq_n_f32(m[0][1]);
    const float32x4_t m10 = vdupq_n_f32(m[1][0]), m11 = vdupq_n_f32(m[1][1]);
    const float32x4_t m20 = vdupq_n_f32(m[2][0]), m21 = vdupq_n_f32(m[2][1]);
    size_t i = 0;
    for (; i + OKP__V4 <= n; i += OKP__V4) {
        const float32x4x3_t in = vld3q_f32(rgb + 3 * i);
        const float32x4_t g = in.val[1];
        const float32x4_t dr = vsubq_f32(in.val[0], g), db = vsubq_f32(in.val[2], g);
        float32x4x3_t px;
        px.val[0] = vaddq_f32(g, vaddq_f32(vmulq_f32(m00, dr), vmulq_f32(m01, db)));
        px.val[1] = vaddq_f32(g, vaddq_f32(vmulq_f32(m10, dr), vmulq_f32(m11, db)));
        px.val[2] = vaddq_f32(g, vaddq_f32(vmulq_f32(m20, dr), vmulq_f32(m21, db)));
        vst3q_f32(rgb + 3 * i, px);
    }
    if (i < n) okp__k_cam_to_work(rgb + 3 * i, n - i, m);
}
