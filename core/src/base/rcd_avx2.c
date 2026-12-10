/*
 * rcd_avx2.c - the RCD kernels of rcd.c with AVX2, eight sites at a time (wave 5). The bodies
 * are in rcd_vec.h; bit-identical to the scalar kernels (base/base_simd.h, simd/okp_avx2.h).
 */
#include "base/base_simd.h"
#include "simd/okp_avx2.h"

#define RCD_VL OKP__V8
typedef __m256 rcd_v;
typedef __m256 rcd_m;
#define RCD_LOAD(p)        _mm256_loadu_ps(p)
#define RCD_STORE(p, v)    _mm256_storeu_ps((p), (v))
#define RCD_SET1(x)        _mm256_set1_ps(x)
#define RCD_ADD(a, b)      _mm256_add_ps((a), (b))
#define RCD_SUB(a, b)      _mm256_sub_ps((a), (b))
#define RCD_MUL(a, b)      _mm256_mul_ps((a), (b))
#define RCD_DIV(a, b)      _mm256_div_ps((a), (b))
#define RCD_ABS(a)         _mm256_andnot_ps(_mm256_set1_ps(-0.0f), (a))
#define RCD_GT_SEL(a, b)   okp__v_gt_sel((a), (b))
#define RCD_LT(a, b)       _mm256_cmp_ps((a), (b), _CMP_LT_OQ)
#define RCD_BLEND(m, a, b) okp__v_blend((m), (a), (b))
#define RCD_GREEN(first_is_g)                                                              \
    _mm256_castsi256_ps((first_is_g) ? _mm256_setr_epi32(-1, 0, -1, 0, -1, 0, -1, 0) \
                                     : _mm256_setr_epi32(0, -1, 0, -1, 0, -1, 0, -1))
#define RCD_STORE_RGB(p, r, g, b) okp__v_store_rgb8((p), (r), (g), (b))
#define RCD_NAME(kernel)          okp__k_rcd_##kernel##_avx2

#include "base/rcd_vec.h"
