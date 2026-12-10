/*
 * okp_simd.h - runtime kernel dispatch and the kernels that have SIMD versions.
 *
 * Kernel files follow docs/PIPELINE.md section 11: <name>.c is the scalar reference (always
 * built), <name>_avx2.c is compiled only on x86-64 with -mavx2 -mfma, <name>_neon.c only on arm64.
 * A kernel's SIMD version is called only after okp__simd_isa() has confirmed the CPU (and OS)
 * support it, and its output must equal the scalar reference: every kernel here is bit-exact
 * (integer arithmetic only), tested by core/tests/test_jpeg.c.
 *
 * WP-A8a added the dispatch and the forward DCT kernel; WP-A6 adds the render kernels and the
 * thread pool beside them.
 */
#ifndef OKP_SIMD_H
#define OKP_SIMD_H

#include <stddef.h>
#include <stdint.h>

typedef enum okp__isa {
    OKP__ISA_SCALAR = 0,
    OKP__ISA_AVX2   = 1, /* x86-64 with AVX2 + FMA, and an OS that saves the YMM state */
    OKP__ISA_NEON   = 2  /* arm64 (Advanced SIMD is mandatory there)                  */
} okp__isa;

/* The instruction set the library uses: the best one this build and CPU support, detected
 * once (thread-safe), or OKP__ISA_SCALAR when the environment variable OKPHOTOS_SIMD is
 * "scalar", "off" or "0" when it is first asked (WP-A6: a process-wide switch to the scalar
 * reference for tests and comparisons; OKP_CTX_NO_SIMD is the per-context one). */
okp__isa    okp__simd_isa(void);
/* 1 when `isa` was compiled into this build and the CPU supports it, whatever OKPHOTOS_SIMD
 * says (tests compare every available set with the scalar one). Scalar is always 1. */
int         okp__simd_isa_available(okp__isa isa);
/* "scalar", "avx2", "neon". */
const char *okp__simd_isa_name(okp__isa isa);

/* ---- forward DCT + quantisation (simd/fdct.c, fdct_avx2.c, fdct_neon.c) ----
 *
 * The 8x8 forward DCT of ITU-T T.81 section A.3.3,
 *     F(u,v) = 1/4 C(u) C(v) sum_x sum_y f(x,y) cos((2x+1)u pi/16) cos((2y+1)v pi/16),
 * computed as two passes of an integer matrix product with the orthonormal basis scaled by 2^14
 * (OKP__FDCT_BASIS). Only exact integer operations are used, so every implementation gives the
 * same bits whatever its evaluation order:
 *
 *   pass 1 (rows):    R[y][u] = (sum_x f[y][x] * B[u][x] + 2^8)  >> 9    (int16: 2^5 F_1D)
 *   pass 2 (columns): G[v][u] = (sum_y B[v][y] * R[y][u] + 2^15) >> 16   (8 F(u,v), rounded)
 *   quantise (T.81 A.3.4, round half away from zero):
 *                     Sq[v][u] = sign(G) * (((|G| + 4 Q) * mul) >> shift)
 *
 * where (mul, shift) is an exact reciprocal of 8 Q for every |G| + 4 Q < 2^15 (see
 * okp__qtab_init). `>>` on a negative int is an arithmetic shift on every supported compiler
 * (checked at compile time in fdct.c). Input: level-shifted samples (-128..127), row-major with
 * `stride` int16 between rows. Output: 64 quantised coefficients in natural (row-major) order.
 */
typedef struct okp__qtab {
    uint16_t q[64];     /* quantiser, natural order, 1..255                  */
    int32_t  bias[64];  /* 4 * q                                             */
    uint32_t mul[64];   /* ceil(2^shift / (8 q))                             */
    uint32_t shift[64]; /* 15 + ceil(log2(8 q))                              */
} okp__qtab;

extern const int16_t okp__fdct_basis[8][8]; /* round(2^14 a(u) cos((2x+1) u pi / 16)) */

/* Fills the reciprocals of a table whose q[] is set. */
void okp__qtab_init(okp__qtab *t);

typedef void (*okp__fdct_quant_fn)(const int16_t *in, size_t stride, const okp__qtab *q,
                                   int16_t out[64]);

void okp__fdct_quant_scalar(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64]);
#if defined(__x86_64__) || defined(_M_X64)
void okp__fdct_quant_avx2(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64]);
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
void okp__fdct_quant_neon(const int16_t *in, size_t stride, const okp__qtab *q, int16_t out[64]);
#endif

/* The kernel for `isa`, or the scalar reference when `isa` is not available here. */
okp__fdct_quant_fn okp__fdct_quant_get(okp__isa isa);

/* ---- scaled inverse DCT of the JPEG decoder (simd/idct.c, idct_avx2.c, idct_neon.c) ----
 *
 * The picture of one 8x8 block of dequantised coefficients (natural order, row v * 8 + u) at
 * nh x nv samples, nh and nv each 1, 2, 4 or 8: the N-point inverse DCT of the first N
 * coefficients along each axis, scaled so that the mean is kept (N = 8 is the inverse of
 * T.81 A.3.3; N = 1 is the block mean). Only the coefficients with u < nh and v < nv are
 * read. With M = okp__idct_basis[log2 N] (the N-point basis scaled by 2^14):
 *
 *   pass 1: T[v][x] = sat16((sum_u C[v][u] * Mh[u][x] + 2^10) >> 11)        (8 * 1-D inverse)
 *   pass 2: out[y][x] = clamp8(((sum_v T[v][x] * Mv[v][y] + 2^16) >> 17) + 128)
 *
 * Exact integer sums and saturating narrowing: every implementation gives the same bytes
 * (core/tests/test_simd.c, test_jpegdec.c). The SIMD versions take nh, nv of 4 or 8 and pass
 * the smaller sizes to the scalar code. `out` rows are `stride` bytes apart; exactly nh bytes
 * of nv rows are written.
 */
extern const int16_t okp__idct_basis[4][8][8];

typedef void (*okp__idct_fn)(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv);

void okp__idct_scalar(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv);
#if defined(__x86_64__) || defined(_M_X64)
void okp__idct_avx2(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv);
#endif
#if defined(__aarch64__) || defined(_M_ARM64) || defined(OKP_TEST_NEON_EMUL)
void okp__idct_neon(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv);
#endif
/* The sample every output of a block with only a DC coefficient has (any nh, nv). */
uint8_t okp__idct_dc(int16_t dc);
okp__idct_fn okp__idct_get(okp__isa isa);

/* ---- Y'CbCr to R'G'B' rows of the JPEG decoder (simd/idct.c, idct_avx2.c, idct_neon.c) ----
 * n pixels of full-range JFIF Y'CbCr to RGB8 (bpp 3) or RGBA8 (bpp 4, alpha 255), in 16-bit
 * fixed point, bit-identical in every implementation. */
typedef void (*okp__ycc_rgb_fn)(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n,
                                int bpp);
void okp__ycc_rgb_scalar(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp);
#if defined(__x86_64__) || defined(_M_X64)
void okp__ycc_rgb_avx2(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp);
#endif
#if defined(__aarch64__) || defined(_M_ARM64) || defined(OKP_TEST_NEON_EMUL)
void okp__ycc_rgb_neon(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *dst, size_t n, int bpp);
#endif
okp__ycc_rgb_fn okp__ycc_rgb_get(okp__isa isa);

#endif /* OKP_SIMD_H */
