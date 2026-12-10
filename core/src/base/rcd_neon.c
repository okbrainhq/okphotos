/*
 * rcd_neon.c - the RCD kernels of rcd.c with NEON, four sites at a time (wave 5). The bodies
 * are in rcd_vec.h; the same operations in the same order as the scalar kernels
 * (base/base_simd.h, simd/okp_neon.h).
 */
#include "base/base_simd.h"
#include "simd/okp_neon.h"

#define RCD_VL OKP__V4
typedef float32x4_t rcd_v;
typedef uint32x4_t  rcd_m;

static inline float32x4_t rcd_n_abs(float32x4_t a)
{
    return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(a), vdupq_n_u32(0x7fffffffu)));
}

static inline uint32x4_t rcd_n_green(int first_is_g)
{
    static const uint32_t even[4] = {0xffffffffu, 0u, 0xffffffffu, 0u}, odd[4] = {0u, 0xffffffffu, 0u, 0xffffffffu};
    return vld1q_u32(first_is_g ? even : odd);
}

static inline void rcd_n_store_rgb(float *p, float32x4_t r, float32x4_t g, float32x4_t b)
{
    float32x4x3_t px;
    px.val[0] = r;
    px.val[1] = g;
    px.val[2] = b;
    vst3q_f32(p, px);
}

#define RCD_LOAD(p)        vld1q_f32(p)
#define RCD_STORE(p, v)    vst1q_f32((p), (v))
#define RCD_SET1(x)        vdupq_n_f32(x)
#define RCD_ADD(a, b)      vaddq_f32((a), (b))
#define RCD_SUB(a, b)      vsubq_f32((a), (b))
#define RCD_MUL(a, b)      vmulq_f32((a), (b))
#define RCD_DIV(a, b)      vdivq_f32((a), (b))
#define RCD_ABS(a)         rcd_n_abs(a)
#define RCD_GT_SEL(a, b)   okp__n_gt_sel((a), (b))
#define RCD_LT(a, b)       vcltq_f32((a), (b))
#define RCD_BLEND(m, a, b) okp__n_blend((m), (a), (b))
#define RCD_GREEN(first_is_g)     rcd_n_green(first_is_g)
#define RCD_STORE_RGB(p, r, g, b) rcd_n_store_rgb((p), (r), (g), (b))
#define RCD_NAME(kernel)          okp__k_rcd_##kernel##_neon

#include "base/rcd_vec.h"
