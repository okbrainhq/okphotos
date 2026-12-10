/*
 * rcd_vec.h - the bodies of the vector versions of the RCD kernels of rcd.c, written once
 * against a dozen macros that rcd_avx2.c (8 lanes) and rcd_neon.c (4 lanes) define before
 * including this file. Not a header in the usual sense: it defines functions.
 *
 * EXACTNESS (base/base_simd.h): every lane performs the IEEE single-precision operations of
 * the scalar kernel in the scalar kernel's order (no fused multiply-add: these files are
 * compiled with -ffp-contract=off; division is correctly rounded in both instruction sets;
 * |x| clears the sign bit like fabsf; the two selections are the scalar comparisons). A row's
 * tail is done by the scalar kernel. So the vector kernels return the scalar kernels' bits
 * (core/tests/test_simd.c), which is what lets a pixel be computed in a vector lane in one
 * tile and by a scalar tail in another (tile == whole image, core/tests/test_base.c).
 *
 * The scalar kernels compute the interpolated values only at the sites that need them; here
 * both kinds of site are computed in every lane and the lane's kind picks one. A lane of the
 * "wrong" kind reads the same in-range neighbours and its result is discarded.
 *
 * The including file defines:
 *   RCD_VL                 lanes per vector
 *   rcd_v, rcd_m           the vector and the lane-mask types
 *   RCD_LOAD(p) RCD_STORE(p, v) RCD_SET1(x)
 *   RCD_ADD RCD_SUB RCD_MUL RCD_DIV (a, b), RCD_ABS(a)
 *   RCD_GT_SEL(a, b)       a > b ? a : b
 *   RCD_LT(a, b)           the mask of a < b
 *   RCD_BLEND(m, a, b)     m ? a : b
 *   RCD_GREEN(first_is_g)  the mask of the green lanes of a row
 *   RCD_STORE_RGB(p, r, g, b)   RCD_VL interleaved pixels
 *   RCD_NAME(kernel)       the name of the function
 */

void RCD_NAME(hpf)(const float *restrict c0, ptrdiff_t s, float *restrict v, float *restrict h, float *restrict p,
                   float *restrict q, size_t n)
{
    const float *restrict m3 = c0 - 3 * s, *restrict m2 = c0 - 2 * s, *restrict m1 = c0 - s;
    const float *restrict p1 = c0 + s, *restrict p2 = c0 + 2 * s, *restrict p3 = c0 + 3 * s;
    const rcd_v k3 = RCD_SET1(3.0f), k6 = RCD_SET1(6.0f);
    size_t i = 0;
#define RCD_HPF(a, b, c, d, e, f) \
    RCD_ADD(RCD_SUB(RCD_ADD(RCD_SUB(RCD_SUB(RCD_LOAD(a), RCD_LOAD(b)), RCD_LOAD(c)), RCD_LOAD(d)), \
                    RCD_MUL(k3, RCD_ADD(RCD_LOAD(e), RCD_LOAD(f)))), six)
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const rcd_v six = RCD_MUL(k6, RCD_LOAD(c0 + i));
        const rcd_v fv = RCD_HPF(m3 + i, m1 + i, p1 + i, p3 + i, m2 + i, p2 + i);
        const rcd_v fh = RCD_HPF(c0 + i - 3, c0 + i - 1, c0 + i + 1, c0 + i + 3, c0 + i - 2, c0 + i + 2);
        const rcd_v fp = RCD_HPF(m3 + i - 3, m1 + i - 1, p1 + i + 1, p3 + i + 3, m2 + i - 2, p2 + i + 2);
        const rcd_v fq = RCD_HPF(m3 + i + 3, m1 + i + 1, p1 + i - 1, p3 + i - 3, m2 + i + 2, p2 + i - 2);
        RCD_STORE(v + i, RCD_MUL(fv, fv));
        RCD_STORE(h + i, RCD_MUL(fh, fh));
        RCD_STORE(p + i, RCD_MUL(fp, fp));
        RCD_STORE(q + i, RCD_MUL(fq, fq));
    }
#undef RCD_HPF
    if (i < n) okp__k_rcd_hpf(c0 + i, s, v + i, h + i, p + i, q + i, n - i);
}

void RCD_NAME(dir)(const float *restrict a0, const float *restrict a1, const float *restrict a2,
                   const float *restrict b0, const float *restrict b1, const float *restrict b2, float *restrict out,
                   size_t n)
{
    const rcd_v epssq = RCD_SET1(OKP__RCD_EPSSQ);
    size_t i = 0;
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const rcd_v sa = RCD_ADD(RCD_ADD(RCD_LOAD(a0 + i), RCD_LOAD(a1 + i)), RCD_LOAD(a2 + i));
        const rcd_v sb = RCD_ADD(RCD_ADD(RCD_LOAD(b0 + i), RCD_LOAD(b1 + i)), RCD_LOAD(b2 + i));
        const rcd_v a = RCD_GT_SEL(sa, epssq), b = RCD_GT_SEL(sb, epssq);
        RCD_STORE(out + i, RCD_DIV(a, RCD_ADD(a, b)));
    }
    if (i < n) okp__k_rcd_dir(a0 + i, a1 + i, a2 + i, b0 + i, b1 + i, b2 + i, out + i, n - i);
}

void RCD_NAME(lpf)(const float *restrict c0, ptrdiff_t s, float *restrict out, size_t n)
{
    const float *restrict m1 = c0 - s, *restrict p1 = c0 + s;
    const rcd_v k4 = RCD_SET1(0.25f), k8 = RCD_SET1(0.125f), k16 = RCD_SET1(0.0625f);
    size_t i = 0;
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const rcd_v edge = RCD_ADD(RCD_ADD(RCD_LOAD(m1 + i), RCD_LOAD(p1 + i)), RCD_ADD(RCD_LOAD(c0 + i - 1), RCD_LOAD(c0 + i + 1)));
        const rcd_v diag = RCD_ADD(RCD_ADD(RCD_LOAD(m1 + i - 1), RCD_LOAD(m1 + i + 1)), RCD_ADD(RCD_LOAD(p1 + i - 1), RCD_LOAD(p1 + i + 1)));
        RCD_STORE(out + i, RCD_ADD(RCD_ADD(RCD_MUL(k4, RCD_LOAD(c0 + i)), RCD_MUL(k8, edge)), RCD_MUL(k16, diag)));
    }
    if (i < n) okp__k_rcd_lpf(c0 + i, s, out + i, n - i);
}

/* rcd_disc of rcd.c at the lanes starting at d. */
static inline rcd_v rcd_v_disc(const float *restrict d, ptrdiff_t s)
{
    const rcd_v half = RCD_SET1(0.5f);
    const rcd_v c = RCD_LOAD(d);
    const rcd_v nb = RCD_MUL(RCD_SET1(0.25f), RCD_ADD(RCD_ADD(RCD_LOAD(d - s - 1), RCD_LOAD(d - s + 1)),
                                                      RCD_ADD(RCD_LOAD(d + s - 1), RCD_LOAD(d + s + 1))));
    return RCD_BLEND(RCD_LT(RCD_ABS(RCD_SUB(half, c)), RCD_ABS(RCD_SUB(half, nb))), nb, c);
}

/* rcd_mix of rcd.c. */
static inline rcd_v rcd_v_mix(rcd_v a, rcd_v b, rcd_v ga, rcd_v gb)
{
    return RCD_ADD(a, RCD_MUL(RCD_SUB(b, a), RCD_DIV(ga, RCD_ADD(ga, gb))));
}

/* rcd_ratio of rcd.c. */
static inline rcd_v rcd_v_ratio(rcd_v g, rcd_v l0, rcd_v l1)
{
    const rcd_v den = RCD_ADD(RCD_SET1(OKP__RCD_EPS), RCD_ADD(RCD_ABS(l0), RCD_ABS(l1)));
    return RCD_ADD(g, RCD_MUL(g, RCD_DIV(RCD_SUB(l0, l1), den)));
}

/* ((EPS + |a - b|) + |c - d|) + |a - e| ... : the gradient sums keep the scalar order. */
static inline rcd_v rcd_v_absdiff(rcd_v a, rcd_v b)
{
    return RCD_ABS(RCD_SUB(a, b));
}

void RCD_NAME(green)(const float *restrict c0, const float *restrict lpf, const float *restrict dir, ptrdiff_t s,
                     float *restrict out, size_t n, int first_is_g)
{
    const rcd_m green = RCD_GREEN(first_is_g);
    const rcd_v eps = RCD_SET1(OKP__RCD_EPS);
    size_t i = 0;
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const float *restrict cc = c0 + i, *restrict ll = lpf + i;
        const rcd_v c = RCD_LOAD(cc);
        const rcd_v gn = RCD_LOAD(cc - s), gs = RCD_LOAD(cc + s), gw = RCD_LOAD(cc - 1), ge = RCD_LOAD(cc + 1);
        const rcd_v cn = RCD_LOAD(cc - 2 * s), cs = RCD_LOAD(cc + 2 * s), cw = RCD_LOAD(cc - 2), ce = RCD_LOAD(cc + 2);
        const rcd_v grad_n = RCD_ADD(RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(gn, gs)), rcd_v_absdiff(c, cn)),
                                             rcd_v_absdiff(gn, RCD_LOAD(cc - 3 * s))), rcd_v_absdiff(cn, RCD_LOAD(cc - 4 * s)));
        const rcd_v grad_s = RCD_ADD(RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(gs, gn)), rcd_v_absdiff(c, cs)),
                                             rcd_v_absdiff(gs, RCD_LOAD(cc + 3 * s))), rcd_v_absdiff(cs, RCD_LOAD(cc + 4 * s)));
        const rcd_v grad_w = RCD_ADD(RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(gw, ge)), rcd_v_absdiff(c, cw)),
                                             rcd_v_absdiff(gw, RCD_LOAD(cc - 3))), rcd_v_absdiff(cw, RCD_LOAD(cc - 4)));
        const rcd_v grad_e = RCD_ADD(RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(ge, gw)), rcd_v_absdiff(c, ce)),
                                             rcd_v_absdiff(ge, RCD_LOAD(cc + 3))), rcd_v_absdiff(ce, RCD_LOAD(cc + 4)));
        const rcd_v l0 = RCD_LOAD(ll);
        const rcd_v est_n = rcd_v_ratio(gn, l0, RCD_LOAD(ll - 2 * s)), est_s = rcd_v_ratio(gs, l0, RCD_LOAD(ll + 2 * s));
        const rcd_v est_w = rcd_v_ratio(gw, l0, RCD_LOAD(ll - 2)), est_e = rcd_v_ratio(ge, l0, RCD_LOAD(ll + 2));
        const rcd_v v = rcd_v_mix(est_n, est_s, grad_n, grad_s), h = rcd_v_mix(est_w, est_e, grad_w, grad_e);
        const rcd_v est = RCD_ADD(v, RCD_MUL(RCD_SUB(h, v), rcd_v_disc(dir + i, s)));
        RCD_STORE(out + i, RCD_BLEND(green, c, est));
    }
    if (i < n) okp__k_rcd_green(c0 + i, lpf + i, dir + i, s, out + i, n - i, first_is_g ^ (int)(i & 1u));
}

void RCD_NAME(cross)(const float *restrict c0, const float *restrict g, const float *restrict dir, ptrdiff_t s,
                     float *restrict out, size_t n, int first_is_g)
{
    const rcd_m green = RCD_GREEN(first_is_g);
    const rcd_v eps = RCD_SET1(OKP__RCD_EPS), zero = RCD_SET1(0.0f);
    size_t i = 0;
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const float *restrict cc = c0 + i, *restrict gg = g + i;
        const rcd_v g0 = RCD_LOAD(gg);
        const rcd_v nw = RCD_LOAD(cc - s - 1), se = RCD_LOAD(cc + s + 1), ne = RCD_LOAD(cc - s + 1), sw = RCD_LOAD(cc + s - 1);
        const rcd_v grad_nw = RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(nw, se)), rcd_v_absdiff(nw, RCD_LOAD(cc - 3 * s - 3))),
                                      rcd_v_absdiff(g0, RCD_LOAD(gg - 2 * s - 2)));
        const rcd_v grad_se = RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(se, nw)), rcd_v_absdiff(se, RCD_LOAD(cc + 3 * s + 3))),
                                      rcd_v_absdiff(g0, RCD_LOAD(gg + 2 * s + 2)));
        const rcd_v grad_ne = RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(ne, sw)), rcd_v_absdiff(ne, RCD_LOAD(cc - 3 * s + 3))),
                                      rcd_v_absdiff(g0, RCD_LOAD(gg - 2 * s + 2)));
        const rcd_v grad_sw = RCD_ADD(RCD_ADD(RCD_ADD(eps, rcd_v_absdiff(sw, ne)), rcd_v_absdiff(sw, RCD_LOAD(cc + 3 * s - 3))),
                                      rcd_v_absdiff(g0, RCD_LOAD(gg + 2 * s - 2)));
        const rcd_v est_nw = RCD_ADD(nw, RCD_SUB(g0, RCD_LOAD(gg - s - 1))), est_se = RCD_ADD(se, RCD_SUB(g0, RCD_LOAD(gg + s + 1)));
        const rcd_v est_ne = RCD_ADD(ne, RCD_SUB(g0, RCD_LOAD(gg - s + 1))), est_sw = RCD_ADD(sw, RCD_SUB(g0, RCD_LOAD(gg + s - 1)));
        const rcd_v p = rcd_v_mix(est_nw, est_se, grad_nw, grad_se), q = rcd_v_mix(est_ne, est_sw, grad_ne, grad_sw);
        const rcd_v est = RCD_ADD(p, RCD_MUL(RCD_SUB(q, p), rcd_v_disc(dir + i, s)));
        RCD_STORE(out + i, RCD_BLEND(green, zero, est));
    }
    if (i < n) okp__k_rcd_cross(c0 + i, g + i, dir + i, s, out + i, n - i, first_is_g ^ (int)(i & 1u));
}

/* rcd_at_green of rcd.c at the lanes starting at v, h, g. */
static inline rcd_v rcd_v_at_green(const float *restrict v, const float *restrict h, const float *restrict g, ptrdiff_t s,
                                   rcd_v g0, rcd_v dn, rcd_v ds, rcd_v dw, rcd_v de, rcd_v disc)
{
    const rcd_v eps = RCD_SET1(OKP__RCD_EPS);
    const rcd_v xn = RCD_LOAD(v - s), xs = RCD_LOAD(v + s), xw = RCD_LOAD(h - 1), xe = RCD_LOAD(h + 1);
    const rcd_v grad_n = RCD_ADD(RCD_ADD(RCD_ADD(eps, dn), rcd_v_absdiff(xn, xs)), rcd_v_absdiff(xn, RCD_LOAD(v - 3 * s)));
    const rcd_v grad_s = RCD_ADD(RCD_ADD(RCD_ADD(eps, ds), rcd_v_absdiff(xs, xn)), rcd_v_absdiff(xs, RCD_LOAD(v + 3 * s)));
    const rcd_v grad_w = RCD_ADD(RCD_ADD(RCD_ADD(eps, dw), rcd_v_absdiff(xw, xe)), rcd_v_absdiff(xw, RCD_LOAD(h - 3)));
    const rcd_v grad_e = RCD_ADD(RCD_ADD(RCD_ADD(eps, de), rcd_v_absdiff(xe, xw)), rcd_v_absdiff(xe, RCD_LOAD(h + 3)));
    const rcd_v est_n = RCD_ADD(xn, RCD_SUB(g0, RCD_LOAD(g - s))), est_s = RCD_ADD(xs, RCD_SUB(g0, RCD_LOAD(g + s)));
    const rcd_v est_w = RCD_ADD(xw, RCD_SUB(g0, RCD_LOAD(g - 1))), est_e = RCD_ADD(xe, RCD_SUB(g0, RCD_LOAD(g + 1)));
    const rcd_v ve = rcd_v_mix(est_n, est_s, grad_n, grad_s), he = rcd_v_mix(est_w, est_e, grad_w, grad_e);
    return RCD_ADD(ve, RCD_MUL(RCD_SUB(he, ve), disc));
}

void RCD_NAME(rgb)(const float *restrict c0, const float *restrict g, const float *restrict x,
                   const float *restrict dir, ptrdiff_t s, float *restrict rgb, size_t n, int first_is_g,
                   int row_colour)
{
    const int x_is_red = row_colour == OKP__CFA_R;
    const rcd_m green = RCD_GREEN(first_is_g);
    size_t i = 0;
    for (; i + RCD_VL <= n; i += RCD_VL) {
        const float *restrict cc = c0 + i, *restrict gg = g + i, *restrict xx = x + i;
        const rcd_v g0 = RCD_LOAD(gg);
        const rcd_v dn = rcd_v_absdiff(g0, RCD_LOAD(gg - 2 * s)), ds = rcd_v_absdiff(g0, RCD_LOAD(gg + 2 * s));
        const rcd_v dw = rcd_v_absdiff(g0, RCD_LOAD(gg - 2)), de = rcd_v_absdiff(g0, RCD_LOAD(gg + 2));
        const rcd_v disc = rcd_v_disc(dir + i, s);
        const rcd_v own_g = rcd_v_at_green(xx, cc, gg, s, g0, dn, ds, dw, de, disc);
        const rcd_v other_g = rcd_v_at_green(cc, xx, gg, s, g0, dn, ds, dw, de, disc);
        const rcd_v own = RCD_BLEND(green, own_g, RCD_LOAD(cc));
        const rcd_v other = RCD_BLEND(green, other_g, RCD_LOAD(xx));
        RCD_STORE_RGB(rgb + 3 * i, x_is_red ? own : other, g0, x_is_red ? other : own);
    }
    if (i < n) okp__k_rcd_rgb(c0 + i, g + i, x + i, dir + i, s, rgb + 3 * i, n - i, first_is_g ^ (int)(i & 1u), row_colour);
}
