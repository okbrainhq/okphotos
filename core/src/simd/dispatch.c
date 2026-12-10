/*
 * dispatch.c - runtime kernel dispatch.
 *
 * WP-00 stub, extended by WP-A8a with CPU detection and the forward DCT kernel (okp_simd.h).
 * WP-A6 adds the thread pool and the render kernels, and flips okp__cap_simd.
 *
 * Build rules already in core/core.mk for this directory:
 *   *_avx2.c  compiled only on x86-64, with -mavx2 -mfma
 *   *_neon.c  compiled only on arm64
 * Every kernel keeps a scalar reference in a file without a suffix.
 */
#include "okp_internal.h"
#include "simd/okp_simd.h"

#include <pthread.h>

int okp__cap_simd(void)
{
    return 0; /* WP-A6 returns 1 (render kernels and thread pool) */
}

static pthread_once_t isa_once = PTHREAD_ONCE_INIT;
static okp__isa isa_best = OKP__ISA_SCALAR;

static void isa_detect(void)
{
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    /* __builtin_cpu_supports checks CPUID and, for AVX, that the OS enables the YMM state
     * (XGETBV), in both libgcc and compiler-rt. */
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) isa_best = OKP__ISA_AVX2;
#elif defined(__aarch64__) || defined(_M_ARM64)
    isa_best = OKP__ISA_NEON; /* Advanced SIMD is part of the base arm64 architecture */
#endif
}

okp__isa okp__simd_isa(void)
{
    pthread_once(&isa_once, isa_detect);
    return isa_best;
}

int okp__simd_isa_available(okp__isa isa)
{
    if (isa == OKP__ISA_SCALAR) return 1;
    return okp__simd_isa() == isa;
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
