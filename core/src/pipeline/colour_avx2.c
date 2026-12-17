/*
 * colour_avx2.c - stage 11 (HSL bands, vibrance, saturation in Oklab) with AVX2 (WP-A6).
 * Bit-identical to okp__k_colour in colour.c (simd/okp_avx2.h): the same difference forms
 * (so neutrals stay exactly neutral), the same table lookups for the cube roots and the hue,
 * the same operation order. The tail of a row is the scalar function itself.
 */
#include "pipeline/stages.h"
#include "simd/okp_avx2.h"

/* t0 + t1 * d1 + t2 * d2, left to right. */
static inline __m256 dot_diff(__m256 t0, __m256 t1, __m256 d1, __m256 t2, __m256 d2)
{
    return _mm256_add_ps(_mm256_add_ps(t0, _mm256_mul_ps(t1, d1)), _mm256_mul_ps(t2, d2));
}

/* `v < 0 ? -v : v` */
static inline __m256 abs_sel(__m256 v)
{
    const __m256 neg = _mm256_xor_ps(v, _mm256_set1_ps(-0.0f));
    return okp__v_blend(_mm256_cmp_ps(v, _mm256_setzero_ps(), _CMP_LT_OQ), neg, v);
}

/* okp__hue_index (stages.h) on eight lanes. */
static inline __m256 hue_index(__m256 a, __m256 b)
{
    const __m256 d = _mm256_add_ps(abs_sel(a), abs_sel(b));
    const __m256 ok = _mm256_cmp_ps(d, _mm256_set1_ps(1e-20f), _CMP_GT_OQ);
    const __m256 q = _mm256_div_ps(a, d);
    const __m256 up = _mm256_cmp_ps(b, _mm256_setzero_ps(), _CMP_GE_OQ);
    const __m256 p = okp__v_blend(up, _mm256_sub_ps(_mm256_set1_ps(1.0f), q), _mm256_add_ps(_mm256_set1_ps(3.0f), q));
    return _mm256_and_ps(ok, _mm256_mul_ps(p, _mm256_set1_ps((float)(OKP__HUE_LUT_N / 4))));
}

void okp__k_colour_avx2(const okp__colour *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *cb = okp__cs()->cbrt;
    const float (*tl)[3] = c->to_lms, (*fl)[3] = c->from_lms;
    const float (*ta)[3] = c->to_lab, (*fa)[3] = c->from_lab;
    const int q2_look = (c->flags & OKP__COLOUR_Q2_LOOK) != 0;
    const int hsl = (c->flags & OKP__COLOUR_HSL) != 0;
    const int chroma = (c->flags & (OKP__COLOUR_VIBRANCE | OKP__COLOUR_SATURATION)) != 0;
    const okp__q2_look_tables *q2 = q2_look ? okp__q2_look() : NULL;
    const float vc0f = OKP__VIBRANCE_C0 * OKP__VIBRANCE_C0, lc0f = OKP__HSL_L_C0 * OKP__HSL_L_C0;
    const float q2_c0f = OKP__Q2_LOOK_C0 * OKP__Q2_LOOK_C0, q2_lc0f = OKP__Q2_LOOK_LC0 * OKP__Q2_LOOK_LC0;
    const __m256 vib = _mm256_set1_ps(c->vibrance), sat = _mm256_set1_ps(c->saturation);
    const __m256 vc0 = _mm256_set1_ps(vc0f), lc0 = _mm256_set1_ps(lc0f), one = _mm256_set1_ps(1.0f);
    const __m256 q2_c0 = _mm256_set1_ps(q2_c0f), q2_lc0 = _mm256_set1_ps(q2_lc0f), two = _mm256_set1_ps(2.0f);
    const __m256 tl01 = _mm256_set1_ps(tl[0][1]), tl02 = _mm256_set1_ps(tl[0][2]);
    const __m256 tl11 = _mm256_set1_ps(tl[1][1]), tl12 = _mm256_set1_ps(tl[1][2]);
    const __m256 tl21 = _mm256_set1_ps(tl[2][1]), tl22 = _mm256_set1_ps(tl[2][2]);
    const __m256 ta01 = _mm256_set1_ps(ta[0][1]), ta02 = _mm256_set1_ps(ta[0][2]);
    const __m256 ta11 = _mm256_set1_ps(ta[1][1]), ta12 = _mm256_set1_ps(ta[1][2]);
    const __m256 ta21 = _mm256_set1_ps(ta[2][1]), ta22 = _mm256_set1_ps(ta[2][2]);
    const __m256 fa01 = _mm256_set1_ps(fa[0][1]), fa02 = _mm256_set1_ps(fa[0][2]);
    const __m256 fa11 = _mm256_set1_ps(fa[1][1]), fa12 = _mm256_set1_ps(fa[1][2]);
    const __m256 fa21 = _mm256_set1_ps(fa[2][1]), fa22 = _mm256_set1_ps(fa[2][2]);
    const __m256 fl01 = _mm256_set1_ps(fl[0][1]), fl02 = _mm256_set1_ps(fl[0][2]);
    const __m256 fl11 = _mm256_set1_ps(fl[1][1]), fl12 = _mm256_set1_ps(fl[1][2]);
    const __m256 fl21 = _mm256_set1_ps(fl[2][1]), fl22 = _mm256_set1_ps(fl[2][2]);
    const float *hue = &c->hue[0][0];
    const __m256i three = _mm256_set1_epi32(3);

    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 x = _mm256_loadu_ps(r + i), y = _mm256_loadu_ps(g + i), z = _mm256_loadu_ps(b + i);
        const __m256 dy = _mm256_sub_ps(y, x), dz = _mm256_sub_ps(z, x);
        __m256 l = dot_diff(x, tl01, dy, tl02, dz);
        __m256 m = dot_diff(x, tl11, dy, tl12, dz);
        __m256 s = dot_diff(x, tl21, dy, tl22, dz);
        l = okp__v_lut_sqrt(cb, l, (float)OKP__CBRT_LUT_N);
        m = okp__v_lut_sqrt(cb, m, (float)OKP__CBRT_LUT_N);
        s = okp__v_lut_sqrt(cb, s, (float)OKP__CBRT_LUT_N);
        __m256 dm = _mm256_sub_ps(m, l), ds = _mm256_sub_ps(s, l);
        __m256 L = dot_diff(l, ta01, dm, ta02, ds);
        __m256 A = _mm256_add_ps(_mm256_mul_ps(ta11, dm), _mm256_mul_ps(ta12, ds));
        __m256 B = _mm256_add_ps(_mm256_mul_ps(ta21, dm), _mm256_mul_ps(ta22, ds));

        if (q2_look) {
            const __m256 c2 = _mm256_add_ps(_mm256_mul_ps(A, A), _mm256_mul_ps(B, B));
            const __m256 u = hue_index(A, B);
            const __m256i k = _mm256_cvttps_epi32(u);
            const __m256 f = _mm256_sub_ps(u, _mm256_cvtepi32_ps(k));
            __m256 a0, a1;
            a0 = _mm256_i32gather_ps(q2->t_lo, k, 4), a1 = _mm256_i32gather_ps(q2->t_lo + 1, k, 4);
            const __m256 t_lo = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            a0 = _mm256_i32gather_ps(q2->t_hi, k, 4), a1 = _mm256_i32gather_ps(q2->t_hi + 1, k, 4);
            const __m256 t_hi = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            a0 = _mm256_i32gather_ps(q2->c_lo, k, 4), a1 = _mm256_i32gather_ps(q2->c_lo + 1, k, 4);
            const __m256 c_lo = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            a0 = _mm256_i32gather_ps(q2->c_hi, k, 4), a1 = _mm256_i32gather_ps(q2->c_hi + 1, k, 4);
            const __m256 c_hi = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            a0 = _mm256_i32gather_ps(q2->l_lo, k, 4), a1 = _mm256_i32gather_ps(q2->l_lo + 1, k, 4);
            const __m256 l_lo = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            a0 = _mm256_i32gather_ps(q2->l_hi, k, 4), a1 = _mm256_i32gather_ps(q2->l_hi + 1, k, 4);
            const __m256 l_hi = _mm256_add_ps(a0, _mm256_mul_ps(f, _mm256_sub_ps(a1, a0)));
            const __m256 wc = _mm256_div_ps(c2, _mm256_add_ps(c2, q2_c0));
            const __m256 wlc = _mm256_div_ps(c2, _mm256_add_ps(c2, q2_lc0));
            const __m256 tu = _mm256_add_ps(t_lo, _mm256_mul_ps(wc, t_hi));
            const __m256 tu2 = _mm256_mul_ps(tu, tu);
            const __m256 inv = _mm256_div_ps(one, _mm256_add_ps(one, tu2));
            const __m256 cs = _mm256_mul_ps(_mm256_sub_ps(one, tu2), inv);
            const __m256 sn = _mm256_mul_ps(_mm256_mul_ps(two, tu), inv);
            const __m256 sc = _mm256_add_ps(c_lo, _mm256_mul_ps(wc, c_hi));
            const __m256 na = _mm256_mul_ps(_mm256_sub_ps(_mm256_mul_ps(A, cs), _mm256_mul_ps(B, sn)), sc);
            B = _mm256_mul_ps(_mm256_add_ps(_mm256_mul_ps(A, sn), _mm256_mul_ps(B, cs)), sc);
            A = na;
            L = _mm256_mul_ps(L, _mm256_add_ps(_mm256_add_ps(one, _mm256_mul_ps(l_lo, wlc)), _mm256_mul_ps(l_hi, wc)));
        }
        if (hsl) {
            const __m256 c2 = _mm256_add_ps(_mm256_mul_ps(A, A), _mm256_mul_ps(B, B));
            const __m256 u = hue_index(A, B);
            const __m256i k = _mm256_cvttps_epi32(u);
            const __m256 f = _mm256_sub_ps(u, _mm256_cvtepi32_ps(k));
            const __m256i k3 = _mm256_mullo_epi32(k, three); /* c->hue[k] is hue[3 k] */
            const __m256 c0 = _mm256_i32gather_ps(hue, k3, 4), c1 = _mm256_i32gather_ps(hue + 3, k3, 4);
            const __m256 s0 = _mm256_i32gather_ps(hue + 1, k3, 4), s1 = _mm256_i32gather_ps(hue + 4, k3, 4);
            const __m256 q0 = _mm256_i32gather_ps(hue + 2, k3, 4), q1 = _mm256_i32gather_ps(hue + 5, k3, 4);
            const __m256 cs = _mm256_add_ps(c0, _mm256_mul_ps(f, _mm256_sub_ps(c1, c0)));
            const __m256 sn = _mm256_add_ps(s0, _mm256_mul_ps(f, _mm256_sub_ps(s1, s0)));
            const __m256 lc = _mm256_add_ps(q0, _mm256_mul_ps(f, _mm256_sub_ps(q1, q0)));
            const __m256 na = _mm256_sub_ps(_mm256_mul_ps(A, cs), _mm256_mul_ps(B, sn));
            B = _mm256_add_ps(_mm256_mul_ps(A, sn), _mm256_mul_ps(B, cs));
            A = na;
            L = _mm256_mul_ps(L, _mm256_add_ps(one, _mm256_mul_ps(lc, _mm256_div_ps(c2, _mm256_add_ps(c2, lc0)))));
        }
        if (chroma) {
            const __m256 c2 = _mm256_add_ps(_mm256_mul_ps(A, A), _mm256_mul_ps(B, B));
            const __m256 k = _mm256_mul_ps(sat, _mm256_add_ps(one, _mm256_mul_ps(vib, _mm256_div_ps(vc0, _mm256_add_ps(vc0, c2)))));
            A = _mm256_mul_ps(A, k);
            B = _mm256_mul_ps(B, k);
        }

        l = dot_diff(L, fa01, A, fa02, B);
        m = dot_diff(L, fa11, A, fa12, B);
        s = dot_diff(L, fa21, A, fa22, B);
        l = _mm256_mul_ps(_mm256_mul_ps(l, l), l);
        m = _mm256_mul_ps(_mm256_mul_ps(m, m), m);
        s = _mm256_mul_ps(_mm256_mul_ps(s, s), s);
        dm = _mm256_sub_ps(m, l);
        ds = _mm256_sub_ps(s, l);
        _mm256_storeu_ps(r + i, dot_diff(l, fl01, dm, fl02, ds));
        _mm256_storeu_ps(g + i, dot_diff(l, fl11, dm, fl12, ds));
        _mm256_storeu_ps(b + i, dot_diff(l, fl21, dm, fl22, ds));
    }
    if (i < n) okp__k_colour(c, r + i, g + i, b + i, n - i);
}
