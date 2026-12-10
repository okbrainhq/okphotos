/*
 * rcd.c - stage 4 at full resolution: a ratio-corrected, directional demosaic of the RCD class
 * (wave 5; PLAN 7.3 "a better demosaic (RCD class)"). Scalar reference kernels; the AVX2 and
 * NEON versions (rcd_avx2.c, rcd_neon.c, both from rcd_vec.h) are bit-identical to them.
 *
 * PROVENANCE. Written from the published description of "Ratio Corrected Demosaicing" by
 * Luis Sanz Rodriguez (2017; the method notes of its v2.x releases and the descriptions of it
 * in the RawTherapee and darktable manuals): directional discrimination from the energy of a
 * high-pass filter of the mosaic, green from the two cardinal estimates with a ratio
 * correction against a low-pass filter, then red and blue by colour differences along the
 * diagonals (at the opposite chroma sites) and the cardinals (at green sites). No source code
 * of another implementation was copied or translated; the code below, its arrangement into
 * row kernels, its exactness properties and its handling of values outside 0..1 are this
 * project's own. Where it differs from the published method is listed under DIFFERENCES.
 *
 * THE METHOD, per photosite, on the white-balanced CFA `c` of stage 3 (N, S, W, E and NW, NE,
 * SW, SE name the neighbours; "+k" k sites further in that direction)
 *
 *   1  high-pass energies (okp__k_rcd_hpf), for the four directions d = V, H, P (the NW-SE
 *      diagonal) and Q (NE-SW), with c[k] the site k steps along d:
 *        hpf_d = ((c[-3] - c[-1] - c[+1] + c[+3]) - 3 (c[-2] + c[+2]) + 6 c[0]) ^ 2
 *      In a mosaic the sites at odd steps hold another colour than those at even steps, so
 *      this is the energy of the colour-difference signal's variation along d.
 *   2  direction maps (okp__k_rcd_dir): with stat_d = max(EPS^2, the sum of hpf_d at the site
 *      and its two neighbours along d)
 *        VH = stat_V / (stat_V + stat_H)      0: detail runs along columns (interpolate
 *        PQ = stat_P / (stat_P + stat_Q)         vertically), 1: along rows; same for P, Q
 *   3  low-pass (okp__k_rcd_lpf): lpf = c/4 + (N + S + W + E)/8 + (NW + NE + SW + SE)/16
 *   4  green at a red or blue site (okp__k_rcd_green):
 *        grad_N = EPS + |N - S| + |c - N+1| + |N - N+2| + |N+1 - N+3|        (same for S, W, E)
 *        est_N  = N + N (lpf - lpf_N+1) / (EPS + |lpf| + |lpf_N+1|)          the ratio correction:
 *                 the green neighbour scaled by how the low-pass changes towards the site
 *        V      = est_N + (est_S - est_N) grad_N / (grad_N + grad_S)         the estimate on the
 *        H      = est_W + (est_E - est_W) grad_W / (grad_W + grad_E)         flatter side wins
 *        vh     = whichever of VH at the site and the mean VH of its four diagonal
 *                 neighbours is further from 1/2 (the more decided one)
 *        green  = V + (H - V) vh
 *   5  the opposite colour at a red or blue site (okp__k_rcd_cross), from its four diagonal
 *      neighbours x and the green plane g of step 4:
 *        grad_NW = EPS + |x_NW - x_SE| + |x_NW - x_NW+2| + |g - g_NW+1|      (same for SE, NE, SW)
 *        est_NW  = x_NW + (g - g_NW)                                         colour difference
 *        P = est_NW + (est_SE - est_NW) grad_NW / (grad_NW + grad_SE), Q likewise for NE, SW
 *        value   = P + (Q - P) pq          pq chosen from PQ like vh from VH
 *   6  red and blue at a green site (okp__k_rcd_rgb), each from its four cardinal neighbours
 *      x (two of them measured, two from step 5):
 *        grad_N = EPS + |g - g_N+1| + |x_N - x_S| + |x_N - x_N+2|            (same for S, W, E)
 *        est_N  = x_N + (g - g_N)
 *        V, H and value = V + (H - V) vh as in step 4
 *
 * DIFFERENCES FROM THE PUBLISHED METHOD
 *   - No clamp to 0..1 on the way in or out: stage 3 keeps values below black negative and
 *     highlight headroom above 1.0 (docs/PIPELINE.md 3, 4), and so does this. The ratio
 *     correction divides by EPS + |lpf| + |lpf'| (the published form has no absolute values),
 *     so the factor it applies to a green neighbour is always within 0..2, also where noise
 *     takes the low-pass through zero.
 *   - Every blend is written "one estimate plus a weight times the difference to the other"
 *     and every colour difference "neighbour plus (g - g at the neighbour)", never as a
 *     weighted sum to be divided. On a field that is constant per colour all those differences
 *     are exactly zero, so such a field comes out exactly constant, bit for bit, whatever the
 *     direction maps say: a blown area stays exactly white (the highlight rule of stage 3
 *     relies on it) and no rounding noise is added to smooth areas. okp__k_mhc promised the
 *     same.
 *
 * NEIGHBOURHOOD. An output pixel depends on the CFA up to 10 photosites away in each direction
 * (OKP__RCD_MARGIN): step 6 reads step 5 three sites away, step 5 reads green two sites away
 * diagonally, green reads VH one site away diagonally, VH reads the CFA four sites away. The
 * driver (develop.c, okp__rcd_rows) computes each plane on exactly the margin the next one reads,
 * from a CFA mirrored at the edge of the sensor's valid area, so a pixel's value never depends
 * on the rectangle it was computed in: tiles equal the whole image bit for bit.
 */
#include "base/fp_exact.h"

#include "base/base.h"

#include <math.h>

#define RCD_EPS   OKP__RCD_EPS
#define RCD_EPSSQ OKP__RCD_EPSSQ

void okp__k_rcd_hpf(const float *restrict c0, ptrdiff_t s, float *restrict v, float *restrict h, float *restrict p,
                    float *restrict q, size_t n)
{
    const float *restrict m3 = c0 - 3 * s, *restrict m2 = c0 - 2 * s, *restrict m1 = c0 - s;
    const float *restrict p1 = c0 + s, *restrict p2 = c0 + 2 * s, *restrict p3 = c0 + 3 * s;
    for (ptrdiff_t i = 0; i < (ptrdiff_t)n; i++) {
        const float six = 6.0f * c0[i];
        const float fv = ((((m3[i] - m1[i]) - p1[i]) + p3[i]) - 3.0f * (m2[i] + p2[i])) + six;
        const float fh = ((((c0[i - 3] - c0[i - 1]) - c0[i + 1]) + c0[i + 3]) - 3.0f * (c0[i - 2] + c0[i + 2])) + six;
        const float fp = ((((m3[i - 3] - m1[i - 1]) - p1[i + 1]) + p3[i + 3]) - 3.0f * (m2[i - 2] + p2[i + 2])) + six;
        const float fq = ((((m3[i + 3] - m1[i + 1]) - p1[i - 1]) + p3[i - 3]) - 3.0f * (m2[i + 2] + p2[i - 2])) + six;
        v[i] = fv * fv;
        h[i] = fh * fh;
        p[i] = fp * fp;
        q[i] = fq * fq;
    }
}

void okp__k_rcd_dir(const float *restrict a0, const float *restrict a1, const float *restrict a2,
                    const float *restrict b0, const float *restrict b1, const float *restrict b2, float *restrict out,
                    size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const float sa = (a0[i] + a1[i]) + a2[i], sb = (b0[i] + b1[i]) + b2[i];
        const float a = sa > RCD_EPSSQ ? sa : RCD_EPSSQ, b = sb > RCD_EPSSQ ? sb : RCD_EPSSQ;
        out[i] = a / (a + b);
    }
}

void okp__k_rcd_lpf(const float *restrict c0, ptrdiff_t s, float *restrict out, size_t n)
{
    const float *restrict m1 = c0 - s, *restrict p1 = c0 + s;
    for (ptrdiff_t i = 0; i < (ptrdiff_t)n; i++)
        out[i] = (0.25f * c0[i] + 0.125f * ((m1[i] + p1[i]) + (c0[i - 1] + c0[i + 1]))) +
                 0.0625f * ((m1[i - 1] + m1[i + 1]) + (p1[i - 1] + p1[i + 1]));
}

/* The more decided of a direction map's value at the site and the mean of its four diagonal
 * neighbours. */
static inline float rcd_disc(const float *restrict d, ptrdiff_t s, ptrdiff_t i)
{
    const float c = d[i];
    const float nb = 0.25f * ((d[i - s - 1] + d[i - s + 1]) + (d[i + s - 1] + d[i + s + 1]));
    return fabsf(0.5f - c) < fabsf(0.5f - nb) ? nb : c;
}

/* a + (b - a) * ga / (ga + gb): between two estimates, towards the one with the smaller
 * gradient. Exactly `a` when a == b. */
static inline float rcd_mix(float a, float b, float ga, float gb)
{
    return a + (b - a) * (ga / (ga + gb));
}

/* The ratio-corrected green estimate from the neighbour `g` whose low-pass partner is l1. */
static inline float rcd_ratio(float g, float l0, float l1)
{
    return g + g * ((l0 - l1) / (RCD_EPS + (fabsf(l0) + fabsf(l1))));
}

void okp__k_rcd_green(const float *restrict c0, const float *restrict lpf, const float *restrict dir, ptrdiff_t s,
                      float *restrict out, size_t n, int first_is_g)
{
    const ptrdiff_t count = (ptrdiff_t)n;
    for (ptrdiff_t i = first_is_g ? 0 : 1; i < count; i += 2) out[i] = c0[i];
    for (ptrdiff_t i = first_is_g ? 1 : 0; i < count; i += 2) {
        const float c = c0[i];
        const float gn = c0[i - s], gs = c0[i + s], gw = c0[i - 1], ge = c0[i + 1];
        const float cn = c0[i - 2 * s], cs = c0[i + 2 * s], cw = c0[i - 2], ce = c0[i + 2];
        const float grad_n = (((RCD_EPS + fabsf(gn - gs)) + fabsf(c - cn)) + fabsf(gn - c0[i - 3 * s])) + fabsf(cn - c0[i - 4 * s]);
        const float grad_s = (((RCD_EPS + fabsf(gs - gn)) + fabsf(c - cs)) + fabsf(gs - c0[i + 3 * s])) + fabsf(cs - c0[i + 4 * s]);
        const float grad_w = (((RCD_EPS + fabsf(gw - ge)) + fabsf(c - cw)) + fabsf(gw - c0[i - 3])) + fabsf(cw - c0[i - 4]);
        const float grad_e = (((RCD_EPS + fabsf(ge - gw)) + fabsf(c - ce)) + fabsf(ge - c0[i + 3])) + fabsf(ce - c0[i + 4]);
        const float l0 = lpf[i];
        const float est_n = rcd_ratio(gn, l0, lpf[i - 2 * s]), est_s = rcd_ratio(gs, l0, lpf[i + 2 * s]);
        const float est_w = rcd_ratio(gw, l0, lpf[i - 2]), est_e = rcd_ratio(ge, l0, lpf[i + 2]);
        const float v = rcd_mix(est_n, est_s, grad_n, grad_s), h = rcd_mix(est_w, est_e, grad_w, grad_e);
        out[i] = v + (h - v) * rcd_disc(dir, s, i);
    }
}

void okp__k_rcd_cross(const float *restrict c0, const float *restrict g, const float *restrict dir, ptrdiff_t s,
                      float *restrict out, size_t n, int first_is_g)
{
    const ptrdiff_t count = (ptrdiff_t)n;
    for (ptrdiff_t i = first_is_g ? 0 : 1; i < count; i += 2) out[i] = 0.0f;
    for (ptrdiff_t i = first_is_g ? 1 : 0; i < count; i += 2) {
        const float g0 = g[i];
        const float nw = c0[i - s - 1], se = c0[i + s + 1], ne = c0[i - s + 1], sw = c0[i + s - 1];
        const float grad_nw = ((RCD_EPS + fabsf(nw - se)) + fabsf(nw - c0[i - 3 * s - 3])) + fabsf(g0 - g[i - 2 * s - 2]);
        const float grad_se = ((RCD_EPS + fabsf(se - nw)) + fabsf(se - c0[i + 3 * s + 3])) + fabsf(g0 - g[i + 2 * s + 2]);
        const float grad_ne = ((RCD_EPS + fabsf(ne - sw)) + fabsf(ne - c0[i - 3 * s + 3])) + fabsf(g0 - g[i - 2 * s + 2]);
        const float grad_sw = ((RCD_EPS + fabsf(sw - ne)) + fabsf(sw - c0[i + 3 * s - 3])) + fabsf(g0 - g[i + 2 * s - 2]);
        const float est_nw = nw + (g0 - g[i - s - 1]), est_se = se + (g0 - g[i + s + 1]);
        const float est_ne = ne + (g0 - g[i - s + 1]), est_sw = sw + (g0 - g[i + s - 1]);
        const float p = rcd_mix(est_nw, est_se, grad_nw, grad_se), q = rcd_mix(est_ne, est_sw, grad_ne, grad_sw);
        out[i] = p + (q - p) * rcd_disc(dir, s, i);
    }
}

/* One colour at a green site: `v` holds it above and below (rows v - s, v + s, and three
 * rows away), `h` left and right. dn .. de are |g - g two sites away|. */
static inline float rcd_at_green(const float *restrict v, const float *restrict h, const float *restrict g, ptrdiff_t s,
                                 ptrdiff_t i, float dn, float ds, float dw, float de, float disc)
{
    const float g0 = g[i];
    const float xn = v[i - s], xs = v[i + s], xw = h[i - 1], xe = h[i + 1];
    const float grad_n = ((RCD_EPS + dn) + fabsf(xn - xs)) + fabsf(xn - v[i - 3 * s]);
    const float grad_s = ((RCD_EPS + ds) + fabsf(xs - xn)) + fabsf(xs - v[i + 3 * s]);
    const float grad_w = ((RCD_EPS + dw) + fabsf(xw - xe)) + fabsf(xw - h[i - 3]);
    const float grad_e = ((RCD_EPS + de) + fabsf(xe - xw)) + fabsf(xe - h[i + 3]);
    const float est_n = xn + (g0 - g[i - s]), est_s = xs + (g0 - g[i + s]);
    const float est_w = xw + (g0 - g[i - 1]), est_e = xe + (g0 - g[i + 1]);
    const float ve = rcd_mix(est_n, est_s, grad_n, grad_s), he = rcd_mix(est_w, est_e, grad_w, grad_e);
    return ve + (he - ve) * disc;
}

void okp__k_rcd_rgb(const float *restrict c0, const float *restrict g, const float *restrict x,
                    const float *restrict dir, ptrdiff_t s, float *restrict rgb, size_t n, int first_is_g,
                    int row_colour)
{
    const ptrdiff_t count = (ptrdiff_t)n;
    /* Where the row's own colour (left and right of a green site) and the other one go. */
    const int ix = row_colour == OKP__CFA_R ? 0 : 2, iy = 2 - ix;
    /* Green sites. The row's colour is measured left and right (c0) and comes from step 5 above
     * and below (x); the other colour the other way round. */
    for (ptrdiff_t i = first_is_g ? 0 : 1; i < count; i += 2) {
        const float g0 = g[i];
        const float dn = fabsf(g0 - g[i - 2 * s]), ds = fabsf(g0 - g[i + 2 * s]);
        const float dw = fabsf(g0 - g[i - 2]), de = fabsf(g0 - g[i + 2]);
        const float disc = rcd_disc(dir, s, i);
        float *restrict o = rgb + 3 * i;
        o[ix] = rcd_at_green(x, c0, g, s, i, dn, ds, dw, de, disc);
        o[1] = g0;
        o[iy] = rcd_at_green(c0, x, g, s, i, dn, ds, dw, de, disc);
    }
    /* Red and blue sites: all three are known. */
    for (ptrdiff_t i = first_is_g ? 1 : 0; i < count; i += 2) {
        float *restrict o = rgb + 3 * i;
        o[ix] = c0[i];
        o[1] = g[i];
        o[iy] = x[i];
    }
}
