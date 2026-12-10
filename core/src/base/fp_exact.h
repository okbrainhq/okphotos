/*
 * fp_exact.h - include at the top of a kernel file whose results must not depend on where a
 * pixel sits in a loop (WP-A4).
 *
 * The base image promises that a tile is bit-identical to the same pixels of a whole-image
 * build. Each pixel is computed by the same expressions either way, but a compiler that fuses
 * a multiply and an add into one FMA (allowed by default on targets that have it, such as
 * arm64) may do so in the vectorised body of a loop and not in its scalar tail, or the other
 * way round, and then the same pixel rounds differently depending on its column. Turning
 * contraction off for these files makes every operation a plain IEEE one. WP-A6's SIMD kernels
 * must keep the scalar operation order for the same reason (or prove bit equality in tests).
 */
#ifndef OKP_FP_EXACT_H
#define OKP_FP_EXACT_H

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#endif /* OKP_FP_EXACT_H */
