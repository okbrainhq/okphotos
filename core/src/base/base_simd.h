/*
 * base_simd.h - the stage 2, 3, 4 and 6 kernels of base/base.h with AVX2 and NEON, and the
 * per-context choice between them and the scalar reference (WP-A6).
 *
 * Every SIMD kernel here is BIT-IDENTICAL to its scalar reference in linearize.c, pregain.c,
 * demosaic.c, rcd.c and colour6.c: the same IEEE operations in the same order, no fused
 * multiply-add, the end of a row done by the scalar function. That is what keeps the promise
 * of docs/PIPELINE.md section 17.1, "tiles are bit-identical to a whole-image build", with a
 * pixel computed in a vector lane in one rectangle and by the scalar tail in another; and it
 * makes the base the same bits with and without SIMD (core/tests/test_simd.c compares every
 * kernel, core/tests/test_base.c and test_pool.c the builds).
 *
 * linearize: only the common case (no LinearizationTable, no per-column black deltas; every
 * v1 body) has a vector body; the others are the scalar function.
 */
#ifndef OKP_BASE_SIMD_H
#define OKP_BASE_SIMD_H

#include "base/base.h"

typedef struct okp__base_kernels {
    void (*linearize)(const uint16_t *raw, float *out, size_t n, const okp__lin_row *row);
    void (*pregain)(const float *up, const float *mid, const float *down, float *out, size_t n, int first_is_g,
                    int row_colour, const okp__pregain *pg);
    void (*mhc)(const float *m2, const float *m1, const float *c0, const float *p1, const float *p2, float *rgb,
                size_t n, int first_is_g, int row_colour);
    void (*bin2)(const float *r0, const float *r1, float *rgb, size_t n, int first_is_g, int row_colour);
    void (*box2)(const float *a, const float *b, float *out, size_t n);
    void (*cam_to_work)(float *rgb, size_t n, const float m[3][2]);
    /* Wave 5: the RCD demosaic of scale 1 (base.h, rcd.c). */
    void (*rcd_hpf)(const float *c0, ptrdiff_t s, float *v, float *h, float *p, float *q, size_t n);
    void (*rcd_dir)(const float *a0, const float *a1, const float *a2, const float *b0, const float *b1,
                    const float *b2, float *out, size_t n);
    void (*rcd_lpf)(const float *c0, ptrdiff_t s, float *out, size_t n);
    void (*rcd_green)(const float *c0, const float *lpf, const float *dir, ptrdiff_t s, float *out, size_t n,
                      int first_is_g);
    void (*rcd_cross)(const float *c0, const float *g, const float *dir, ptrdiff_t s, float *out, size_t n,
                      int first_is_g);
    void (*rcd_rgb)(const float *c0, const float *g, const float *x, const float *dir, ptrdiff_t s, float *rgb,
                    size_t n, int first_is_g, int row_colour);
} okp__base_kernels;

extern const okp__base_kernels okp__base_kernels_scalar;

#if defined(__x86_64__) || defined(_M_X64)
void okp__k_linearize_avx2(const uint16_t *raw, float *out, size_t n, const okp__lin_row *row);
void okp__k_pregain_avx2(const float *up, const float *mid, const float *down, float *out, size_t n, int first_is_g,
                         int row_colour, const okp__pregain *pg);
void okp__k_mhc_avx2(const float *m2, const float *m1, const float *c0, const float *p1, const float *p2, float *rgb,
                     size_t n, int first_is_g, int row_colour);
void okp__k_bin2_avx2(const float *r0, const float *r1, float *rgb, size_t n, int first_is_g, int row_colour);
void okp__k_box2_avx2(const float *a, const float *b, float *out, size_t n);
void okp__k_cam_to_work_avx2(float *rgb, size_t n, const float m[3][2]);
void okp__k_rcd_hpf_avx2(const float *c0, ptrdiff_t s, float *v, float *h, float *p, float *q, size_t n);
void okp__k_rcd_dir_avx2(const float *a0, const float *a1, const float *a2, const float *b0, const float *b1,
                         const float *b2, float *out, size_t n);
void okp__k_rcd_lpf_avx2(const float *c0, ptrdiff_t s, float *out, size_t n);
void okp__k_rcd_green_avx2(const float *c0, const float *lpf, const float *dir, ptrdiff_t s, float *out, size_t n,
                           int first_is_g);
void okp__k_rcd_cross_avx2(const float *c0, const float *g, const float *dir, ptrdiff_t s, float *out, size_t n,
                           int first_is_g);
void okp__k_rcd_rgb_avx2(const float *c0, const float *g, const float *x, const float *dir, ptrdiff_t s, float *rgb,
                         size_t n, int first_is_g, int row_colour);
#endif
/* OKP_TEST_NEON_EMUL: make core-neon-emul builds these on another machine (core/core.mk). */
#if defined(__aarch64__) || defined(_M_ARM64) || defined(OKP_TEST_NEON_EMUL)
void okp__k_linearize_neon(const uint16_t *raw, float *out, size_t n, const okp__lin_row *row);
void okp__k_pregain_neon(const float *up, const float *mid, const float *down, float *out, size_t n, int first_is_g,
                         int row_colour, const okp__pregain *pg);
void okp__k_mhc_neon(const float *m2, const float *m1, const float *c0, const float *p1, const float *p2, float *rgb,
                     size_t n, int first_is_g, int row_colour);
void okp__k_bin2_neon(const float *r0, const float *r1, float *rgb, size_t n, int first_is_g, int row_colour);
void okp__k_box2_neon(const float *a, const float *b, float *out, size_t n);
void okp__k_cam_to_work_neon(float *rgb, size_t n, const float m[3][2]);
void okp__k_rcd_hpf_neon(const float *c0, ptrdiff_t s, float *v, float *h, float *p, float *q, size_t n);
void okp__k_rcd_dir_neon(const float *a0, const float *a1, const float *a2, const float *b0, const float *b1,
                         const float *b2, float *out, size_t n);
void okp__k_rcd_lpf_neon(const float *c0, ptrdiff_t s, float *out, size_t n);
void okp__k_rcd_green_neon(const float *c0, const float *lpf, const float *dir, ptrdiff_t s, float *out, size_t n,
                           int first_is_g);
void okp__k_rcd_cross_neon(const float *c0, const float *g, const float *dir, ptrdiff_t s, float *out, size_t n,
                           int first_is_g);
void okp__k_rcd_rgb_neon(const float *c0, const float *g, const float *x, const float *dir, ptrdiff_t s, float *rgb,
                         size_t n, int first_is_g, int row_colour);
#endif

/* The set of an instruction set (okp__isa of simd/okp_simd.h): the scalar set for
 * OKP__ISA_SCALAR, NULL when this build or CPU lacks the ISA. */
const okp__base_kernels *okp__base_kernels_isa(int isa);
/* The set a context uses: the CPU's best unless OKP_CTX_NO_SIMD or OKPHOTOS_SIMD=scalar. */
const okp__base_kernels *okp__base_kernels_for(const okp_ctx *ctx);

#endif /* OKP_BASE_SIMD_H */
