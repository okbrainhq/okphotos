/*
 * dispatch.c - runtime kernel dispatch. WP-00 stub; WP-A6 adds the thread pool and the kernels.
 *
 * Build rules already in core/core.mk for this directory:
 *   *_avx2.c  compiled only on x86-64, with -mavx2 -mfma
 *   *_neon.c  compiled only on arm64
 * Every kernel keeps a scalar reference in a file without a suffix.
 */
#include "okp_internal.h"

int okp__cap_simd(void)
{
    return 0; /* WP-A6 returns 1 */
}
