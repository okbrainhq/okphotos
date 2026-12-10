/*
 * linearize_neon.c - stage 2 with NEON (WP-A6). Same operations as okp__k_linearize
 * (base/base_simd.h); rows with a LinearizationTable or per-column black deltas are the scalar
 * function's.
 */
#include "base/base_simd.h"
#include "simd/okp_neon.h"

void okp__k_linearize_neon(const uint16_t *restrict raw, float *restrict out, size_t n, const okp__lin_row *row)
{
    if (row->table || row->delta_h) {
        okp__k_linearize(raw, out, n, row);
        return;
    }
    const uint32_t p0 = row->x0 & 1u;
    const float b0 = row->black[p0] + row->delta_v, b1 = row->black[p0 ^ 1u] + row->delta_v;
    const float s0 = row->scale[p0], s1 = row->scale[p0 ^ 1u];
    const float bk[4] = {b0, b1, b0, b1}, sc[4] = {s0, s1, s0, s1};
    const float32x4_t black = vld1q_f32(bk), scale = vld1q_f32(sc);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const uint16x8_t codes = vld1q_u16(raw + i);
        const float32x4_t lo = vcvtq_f32_u32(vmovl_u16(vget_low_u16(codes)));
        const float32x4_t hi = vcvtq_f32_u32(vmovl_u16(vget_high_u16(codes)));
        vst1q_f32(out + i, vmulq_f32(vsubq_f32(lo, black), scale));
        vst1q_f32(out + i + 4, vmulq_f32(vsubq_f32(hi, black), scale));
    }
    if (i < n) {
        okp__lin_row tail = *row;
        tail.x0 = row->x0 + (uint32_t)i;
        okp__k_linearize(raw + i, out + i, n - i, &tail);
    }
}
