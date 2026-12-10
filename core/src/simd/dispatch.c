/*
 * dispatch.c - runtime kernel dispatch.
 *
 * WP-00 stub, extended by WP-A8a with CPU detection and the forward DCT kernel (okp_simd.h).
 * WP-A6 added the render and base kernels (pipeline/ *_avx2.c, *_neon.c, base/ *_avx2.c,
 * *_neon.c), the worker pool (util/pool.c) and the process-wide switch to the scalar
 * reference, and sets okp__cap_simd.
 *
 * Build rules in core/core.mk:
 *   *_avx2.c  in any directory, compiled only on x86-64, with -mavx2 -mfma -ffp-contract=off
 *   *_neon.c  in any directory, compiled only on arm64, with -ffp-contract=off
 * Every kernel keeps a scalar reference in a file without a suffix.
 */
#include "okp_internal.h"
#include "simd/okp_simd.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int okp__cap_simd(void)
{
    return 1; /* WP-A6: thread pool, render and base kernels */
}

static pthread_once_t isa_once = PTHREAD_ONCE_INIT;
static okp__isa isa_hw = OKP__ISA_SCALAR;   /* what this build and CPU can run */
static okp__isa isa_best = OKP__ISA_SCALAR; /* what the library uses: isa_hw unless forced */

static void isa_detect(void)
{
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    /* __builtin_cpu_supports checks CPUID and, for AVX, that the OS enables the YMM state
     * (XGETBV), in both libgcc and compiler-rt. */
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) isa_hw = OKP__ISA_AVX2;
#elif defined(__aarch64__) || defined(_M_ARM64)
    isa_hw = OKP__ISA_NEON; /* Advanced SIMD is part of the base arm64 architecture */
#endif
    isa_best = isa_hw;
    /* OKPHOTOS_SIMD=scalar (or off, or 0): the scalar reference kernels everywhere in this
     * process, read once. For tests and for comparing renders (okphotoctl, the Go tests);
     * OKP_CTX_NO_SIMD does the same for one context. */
    const char *e = getenv("OKPHOTOS_SIMD");
    if (e && (strcmp(e, "scalar") == 0 || strcmp(e, "off") == 0 || strcmp(e, "0") == 0)) isa_best = OKP__ISA_SCALAR;
}

okp__isa okp__simd_isa(void)
{
    pthread_once(&isa_once, isa_detect);
    return isa_best;
}

int okp__simd_isa_available(okp__isa isa)
{
    if (isa == OKP__ISA_SCALAR) return 1;
    pthread_once(&isa_once, isa_detect);
    return isa_hw == isa;
}

const char *okp__simd_isa_name(okp__isa isa)
{
    switch (isa) {
    case OKP__ISA_SCALAR: return "scalar";
    case OKP__ISA_AVX2:   return "avx2";
    case OKP__ISA_NEON:   return "neon";
    }
    return "unknown";
}

okp__fdct_quant_fn okp__fdct_quant_get(okp__isa isa)
{
    if (!okp__simd_isa_available(isa)) return okp__fdct_quant_scalar;
    switch (isa) {
#if defined(__x86_64__) || defined(_M_X64)
    case OKP__ISA_AVX2: return okp__fdct_quant_avx2;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    case OKP__ISA_NEON: return okp__fdct_quant_neon;
#endif
    default: return okp__fdct_quant_scalar;
    }
}

okp__idct_fn okp__idct_get(okp__isa isa)
{
    if (!okp__simd_isa_available(isa)) return okp__idct_scalar;
    switch (isa) {
#if defined(__x86_64__) || defined(_M_X64)
    case OKP__ISA_AVX2: return okp__idct_avx2;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    case OKP__ISA_NEON: return okp__idct_neon;
#endif
    default: return okp__idct_scalar;
    }
}

okp__ycc_rgb_fn okp__ycc_rgb_get(okp__isa isa)
{
    if (!okp__simd_isa_available(isa)) return okp__ycc_rgb_scalar;
    switch (isa) {
#if defined(__x86_64__) || defined(_M_X64)
    case OKP__ISA_AVX2: return okp__ycc_rgb_avx2;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    case OKP__ISA_NEON: return okp__ycc_rgb_neon;
#endif
    default: return okp__ycc_rgb_scalar;
    }
}
