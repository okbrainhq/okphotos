/*
 * linearize_avx2.c - stage 2 with AVX2 (WP-A6). Bit-identical to okp__k_linearize
 * (base/base_simd.h): ((float)code - black) * scale per site, black and scale alternating
 * with the column parity. Rows with a LinearizationTable or per-column black deltas are the
 * scalar function's.
 */
#include "base/base_simd.h"
#include "simd/okp_avx2.h"

void okp__k_linearize_avx2(const uint16_t *restrict raw, float *restrict out, size_t n, const okp__lin_row *row)
{
    if (row->table || row->delta_h) {
        okp__k_linearize(raw, out, n, row);
        return;
    }
    const uint32_t p0 = row->x0 & 1u;
    const float b0 = row->black[p0] + row->delta_v, b1 = row->black[p0 ^ 1u] + row->delta_v;
    const float s0 = row->scale[p0], s1 = row->scale[p0 ^ 1u];
    /* Lane j holds column x0 + i + j; i is even, so lane parity is j's. */
    const __m256 black = _mm256_setr_ps(b0, b1, b0, b1, b0, b1, b0, b1);
    const __m256 scale = _mm256_setr_ps(s0, s1, s0, s1, s0, s1, s0, s1);
    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256i codes = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(const void *)(raw + i)));
        _mm256_storeu_ps(out + i, _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(codes), black), scale));
    }
    if (i < n) {
        okp__lin_row tail = *row;
        tail.x0 = row->x0 + (uint32_t)i;
        okp__k_linearize(raw + i, out + i, n - i, &tail);
    }
}
