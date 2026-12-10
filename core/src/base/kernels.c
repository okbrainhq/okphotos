/*
 * kernels.c - which stage 2, 3, 4 and 6 kernels a context uses (WP-A6, base/base_simd.h).
 */
#include "base/base_simd.h"
#include "simd/okp_simd.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The demosaic of scale 1 (base.h): -1 until first asked, then OKP__DEMOSAIC_*. */
static atomic_int demosaic_kind = -1;

int okp__demosaic_default(void)
{
    int k = atomic_load(&demosaic_kind);
    if (k < 0) {
        const char *e = getenv("OKPHOTOS_DEMOSAIC");
        int want = e && strcmp(e, "mhc") == 0 ? OKP__DEMOSAIC_MHC : OKP__DEMOSAIC_RCD;
        /* Two first callers read the same environment; a set_default in between wins. */
        if (atomic_compare_exchange_strong(&demosaic_kind, &k, want)) k = want;
    }
    return k;
}

void okp__demosaic_set_default(int kind)
{
    atomic_store(&demosaic_kind, kind == OKP__DEMOSAIC_MHC ? OKP__DEMOSAIC_MHC : OKP__DEMOSAIC_RCD);
}

const okp__base_kernels okp__base_kernels_scalar = {
    okp__k_linearize, okp__k_pregain, okp__k_mhc,       okp__k_bin2,      okp__k_box2,    okp__k_cam_to_work,
    okp__k_rcd_hpf,   okp__k_rcd_dir, okp__k_rcd_lpf,   okp__k_rcd_green, okp__k_rcd_cross, okp__k_rcd_rgb,
};

#if defined(__x86_64__) || defined(_M_X64)
static const okp__base_kernels kernels_avx2 = {
    okp__k_linearize_avx2, okp__k_pregain_avx2, okp__k_mhc_avx2,
    okp__k_bin2_avx2,      okp__k_box2_avx2,    okp__k_cam_to_work_avx2,
    okp__k_rcd_hpf_avx2,   okp__k_rcd_dir_avx2, okp__k_rcd_lpf_avx2,
    okp__k_rcd_green_avx2, okp__k_rcd_cross_avx2, okp__k_rcd_rgb_avx2,
};
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
static const okp__base_kernels kernels_neon = {
    okp__k_linearize_neon, okp__k_pregain_neon, okp__k_mhc_neon,
    okp__k_bin2_neon,      okp__k_box2_neon,    okp__k_cam_to_work_neon,
    okp__k_rcd_hpf_neon,   okp__k_rcd_dir_neon, okp__k_rcd_lpf_neon,
    okp__k_rcd_green_neon, okp__k_rcd_cross_neon, okp__k_rcd_rgb_neon,
};
#endif

const okp__base_kernels *okp__base_kernels_isa(int isa)
{
    if (isa == OKP__ISA_SCALAR) return &okp__base_kernels_scalar;
    if (!okp__simd_isa_available((okp__isa)isa)) return NULL;
#if defined(__x86_64__) || defined(_M_X64)
    if (isa == OKP__ISA_AVX2) return &kernels_avx2;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    if (isa == OKP__ISA_NEON) return &kernels_neon;
#endif
    return NULL;
}

const okp__base_kernels *okp__base_kernels_for(const okp_ctx *ctx)
{
    if (ctx && (ctx->opts.flags & OKP_CTX_NO_SIMD)) return &okp__base_kernels_scalar;
    const okp__base_kernels *k = okp__base_kernels_isa(okp__simd_isa());
    return k ? k : &okp__base_kernels_scalar;
}
