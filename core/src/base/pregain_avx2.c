/*
 * pregain_avx2.c - stage 3 (white balance and the highlight rule) with AVX2 (WP-A6).
 * Bit-identical to okp__k_pregain in pregain.c (base/base_simd.h, simd/okp_avx2.h).
 *
 * Eight consecutive sites per step, green and non-green alternating. Each lane gets the
 * constants of its own kind of site (its colour's multiplier and knee, and the two colours
 * rebuild() is handed for it), so one branch-free expression serves both kinds; the lanes
 * keep exactly the scalar order of operations. A step whose sites are all at or below their
 * knee is the plain multiply, as in the scalar code.
 */
#include "base/base_simd.h"
#include "simd/okp_avx2.h"

/* smooth(x, lo, inv) of pregain.c: t = (x - lo) * inv; t = t < 0 ? 0 : (t > 1 ? 1 : t);
 * t * t * (3 - 2 t). */
static inline __m256 smooth(__m256 x, __m256 lo, __m256 inv)
{
    __m256 t = _mm256_mul_ps(_mm256_sub_ps(x, lo), inv);
    t = okp__v_gt_sel(_mm256_setzero_ps(), okp__v_lt_sel(_mm256_set1_ps(1.0f), t));
    return _mm256_mul_ps(_mm256_mul_ps(t, t), _mm256_sub_ps(_mm256_set1_ps(3.0f), _mm256_mul_ps(_mm256_set1_ps(2.0f), t)));
}

/* mix(x, y, t) = (1 - t) * x + t * y */
static inline __m256 mix(__m256 x, __m256 y, __m256 t)
{
    return _mm256_add_ps(_mm256_mul_ps(_mm256_sub_ps(_mm256_set1_ps(1.0f), t), x), _mm256_mul_ps(t, y));
}

/* Per-lane constants of one parity layout. */
typedef struct lanes {
    __m256 green;                  /* mask: the lane is a green site */
    __m256 wb_s, knee_s, inv_s;    /* the site's own colour          */
    __m256 wb_a, knee_a, inv_a;    /* colour `ca` handed to rebuild  */
    __m256 wb_b, knee_b, inv_b;    /* colour `cb`                    */
} lanes;

static __m256 alt(float even, float odd)
{
    return _mm256_setr_ps(even, odd, even, odd, even, odd, even, odd);
}

void okp__k_pregain_avx2(const float *restrict up, const float *restrict mid, const float *restrict down,
                         float *restrict out, size_t n, int first_is_g, int row_colour, const okp__pregain *pg)
{
    const int cx = row_colour;
    const int cy = cx == OKP__CFA_R ? OKP__CFA_B : OKP__CFA_R;
    const int x_is_red = cx == OKP__CFA_R;
    const int G = OKP__CFA_G, R = OKP__CFA_R, B = OKP__CFA_B;
    /* Even lanes are green when the first site is. Green lanes hand (R, B) to rebuild, the
     * others (G, cy); see okp__k_pregain. */
    lanes L;
#define PICK(gv, xv) (first_is_g ? alt((gv), (xv)) : alt((xv), (gv)))
    L.green = _mm256_castsi256_ps(first_is_g ? _mm256_setr_epi32(-1, 0, -1, 0, -1, 0, -1, 0)
                                             : _mm256_setr_epi32(0, -1, 0, -1, 0, -1, 0, -1));
    L.wb_s = PICK(pg->wb[G], pg->wb[cx]);
    L.knee_s = PICK(pg->knee[G], pg->knee[cx]);
    L.inv_s = PICK(pg->knee_inv[G], pg->knee_inv[cx]);
    L.wb_a = PICK(pg->wb[R], pg->wb[G]);
    L.knee_a = PICK(pg->knee[R], pg->knee[G]);
    L.inv_a = PICK(pg->knee_inv[R], pg->knee_inv[G]);
    L.wb_b = PICK(pg->wb[B], pg->wb[cy]);
    L.knee_b = PICK(pg->knee[B], pg->knee[cy]);
    L.inv_b = PICK(pg->knee_inv[B], pg->knee_inv[cy]);
#undef PICK
    const __m256 half = _mm256_set1_ps(0.5f), quarter = _mm256_set1_ps(0.25f);
    const __m256 white_out = _mm256_set1_ps(pg->white_out);

    size_t i = 0;
    for (; i + OKP__V8 <= n; i += OKP__V8) {
        const __m256 l = _mm256_loadu_ps(mid + i);
        const __m256 v = _mm256_mul_ps(l, L.wb_s);
        const __m256 below = _mm256_cmp_ps(l, L.knee_s, _CMP_LE_OQ); /* l <= knee (false for NaN) */
        if (_mm256_movemask_ps(below) == 0xff) {
            _mm256_storeu_ps(out + i, v);
            continue;
        }
        const __m256 ml = _mm256_loadu_ps(mid + i - 1), mr = _mm256_loadu_ps(mid + i + 1);
        const __m256 uc = _mm256_loadu_ps(up + i), dc = _mm256_loadu_ps(down + i);
        const __m256 hsum = _mm256_add_ps(ml, mr), vsum = _mm256_add_ps(uc, dc);
        /* Green sites: lx, ly. */
        const __m256 lx = _mm256_mul_ps(half, hsum), ly = _mm256_mul_ps(half, vsum);
        /* Red / blue sites: edges and corners. */
        const __m256 corners = _mm256_add_ps(_mm256_add_ps(_mm256_loadu_ps(up + i - 1), _mm256_loadu_ps(up + i + 1)),
                                             _mm256_add_ps(_mm256_loadu_ps(down + i - 1), _mm256_loadu_ps(down + i + 1)));
        const __m256 edges = _mm256_mul_ps(quarter, _mm256_add_ps(hsum, vsum));
        const __m256 corner = _mm256_mul_ps(quarter, corners);
        const __m256 la = okp__v_blend(L.green, x_is_red ? lx : ly, edges);
        const __m256 lb = okp__v_blend(L.green, x_is_red ? ly : lx, corner);

        /* rebuild(v, smooth(l, knee, inv), la, ca, lb, cb, pg) */
        const __m256 a = smooth(l, L.knee_s, L.inv_s);
        const __m256 aa = smooth(la, L.knee_a, L.inv_a);
        const __m256 ab = smooth(lb, L.knee_b, L.inv_b);
        const __m256 ma = _mm256_mul_ps(la, L.wb_a), mb = _mm256_mul_ps(lb, L.wb_b);
        const __m256 mean = _mm256_mul_ps(half, _mm256_add_ps(ma, mb));
        const __m256 fa = mix(mean, ma, ab), fb = mix(mean, mb, aa);
        __m256 e = okp__v_gt_sel(mean, fa);
        e = okp__v_gt_sel(e, fb);
        e = mix(e, white_out, _mm256_mul_ps(aa, ab));
        __m256 o = mix(v, okp__v_gt_sel(v, e), a);
        o = okp__v_lt_sel(o, white_out);
        _mm256_storeu_ps(out + i, okp__v_blend(below, v, o));
    }
    if (i < n) okp__k_pregain(up + i, mid + i, down + i, out + i, n - i, first_is_g ^ (int)(i & 1u), row_colour, pg);
}
