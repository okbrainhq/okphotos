/*
 * resample.c - stage 12: crop, rotate, flip and resample, as one sampling step.
 *
 * The geometry of docs/PIPELINE.md section 6 (okp__geom_dev_to_base) is an affine map as long as
 * lens corrections live in the base, which they do. okp__sampler_init therefore evaluates it at
 * three points and stores the map from output pixels to base coordinates as an origin and two
 * step vectors; the row kernel never calls the geometry code again.
 *
 * Filter. Let f be the number of base pixels one output pixel covers along an output axis.
 *   f <= 1 (enlarging, or 1:1): one bilinear tap.
 *   f > 1  (reducing): n = ceil(f) bilinear taps per axis, spaced evenly across (f - 1) base
 *          pixels around the pixel centre, averaged. For whole-number reductions of an aligned
 *          view the taps sit exactly on base pixel centres, so this is the exact box (area)
 *          average; in between it is a tent convolved with a comb, which stays within a few
 *          percent of the box filter's response and, unlike switching filters, is continuous in f
 *          (at f = 1 the taps coincide and it is plain bilinear interpolation).
 * n is capped at OKP__MAX_TAPS per axis; a caller that reduces by more than that should pick a
 * smaller base scale (docs/PIPELINE.md section 7 makes that the caller's job anyway).
 * Averaging happens in scene-linear light, before any tone curve, which is the physically
 * correct place for it.
 *
 * Two kernels, the same filter:
 *   axis-aligned (no crop angle; any rotation, flip and EXIF orientation). A sum of bilinear taps
 *     on an axis-aligned grid is separable, so the taps along each axis are folded into a few
 *     weights over consecutive base pixels: per output column once per render, per output row on
 *     the fly. A row is then (1) a weighted sum of a few base lines into scratch and (2) a short
 *     weighted sum per output pixel. Coordinates are clamped to the image; nothing is ever
 *     outside it.
 *   affine (crop angle != 0, and reductions beyond the tap limit): base coordinates per pixel
 *     and tap; a tap outside the image is black (docs/PIPELINE.md section 6), which also
 *     anti-aliases the slanted image edge.
 *
 * WP-A7 owns the high-quality resampler that replaces this file's filter; the sampler struct and
 * the kernel signature are the interface it keeps.
 */
#include "pipeline/stages.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SPAN (OKP__MAX_TAPS + 1u)

/* One bilinear tap along one axis: the two pixel indices and the weight of the second. `c` is a
 * continuous coordinate; it is clamped to the pixel centres at the edges. A weight that differs
 * from 0 or 1 by rounding only is snapped, so that views aligned with the pixel grid read each
 * pixel exactly. */
static inline void tap(double c, uint32_t size, uint32_t *i0, uint32_t *i1, float *w)
{
    double f = c - 0.5, last = (double)(size - 1);
    if (!(f > 0.0)) f = 0.0;
    if (f > last) f = last;
    uint32_t i = (uint32_t)f;
    double frac = f - (double)i;
    if (frac < 1e-5) frac = 0.0;
    if (frac > 1.0 - 1e-5 && i + 1 < size) {
        frac = 0.0;
        i++;
    }
    *i0 = i;
    *i1 = i + 1 < size ? i + 1 : i;
    *w = (float)frac;
}

static inline double sub_offset(uint32_t k, uint32_t n, double spacing)
{
    return ((double)k - 0.5 * (double)(n - 1)) * spacing;
}

/* Taps for a footprint of f base pixels. Returns 0 when f is beyond the tap limit. */
static int taps_for(double f, uint32_t *n, double *spacing)
{
    *n = 1;
    *spacing = 0.0;
    if (f > 1.0 + 1e-6) {
        double want = ceil(f - 1e-6);
        *n = want > (double)OKP__MAX_TAPS ? OKP__MAX_TAPS : (uint32_t)want;
        *spacing = (1.0 - 1.0 / f) / (double)(*n - 1);
        return want <= (double)OKP__MAX_TAPS;
    }
    return 1;
}

/*
 * Folds the n taps of one output position into weights over consecutive base indices.
 * `centre` is the output coordinate (ox or oy), origin and step map it to the base axis.
 * Writes the first index and up to MAX_SPAN weights; returns how many are in use.
 */
static uint32_t fold_taps(double centre, double origin, double step, uint32_t n, double spacing, uint32_t size,
                          uint32_t *first, float w[MAX_SPAN + 1])
{
    uint32_t i0[OKP__MAX_TAPS], i1[OKP__MAX_TAPS], lo = 0xffffffffu, hi = 0;
    float f[OKP__MAX_TAPS];
    for (uint32_t k = 0; k < n; k++) {
        tap(origin + (centre + sub_offset(k, n, spacing)) * step, size, &i0[k], &i1[k], &f[k]);
        uint32_t top = f[k] > 0.0f ? i1[k] : i0[k];
        if (i0[k] < lo) lo = i0[k];
        if (top > hi) hi = top;
    }
    /* Taps are at most one base pixel apart (the caller guarantees f <= OKP__MAX_TAPS), so they
     * touch at most n + 1 consecutive pixels. The clamp is a guard only. */
    uint32_t span = hi - lo + 1;
    if (span > MAX_SPAN) span = MAX_SPAN;
    for (uint32_t i = 0; i <= MAX_SPAN; i++) w[i] = 0.0f;
    const float share = 1.0f / (float)n;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t a = i0[k] - lo, b = i1[k] - lo;
        if (a >= span) a = span - 1;
        if (b >= span) b = span - 1;
        w[a] += (1.0f - f[k]) * share;
        w[b] += f[k] * share;
    }
    *first = lo;
    return span;
}

int okp__sampler_init(okp__sampler *s, const okp_base *base, const okp__geom *g, const okp_view *view,
                      okp_err *err)
{
    memset(s, 0, sizeof *s);
    if (!base->px && !base->tiles) return okp__fail(err, OKP_E_INVALID, "the base has no pixels");
    s->base = base;
    s->px = base->px; /* NULL for a tile-based base: okp__render_tiled supplies windows */
    s->px_stride = base->stride;
    s->out_w = view->out_w;
    s->out_h = view->out_h;

    /* The view rectangle, with the documented 1e-6 tolerance clamped away. */
    double vx = view->x, vy = view->y, vw = view->w, vh = view->h;
    if (vx < 0.0) vx = 0.0;
    if (vy < 0.0) vy = 0.0;
    if (vx + vw > 1.0) vw = 1.0 - vx;
    if (vy + vh > 1.0) vh = 1.0 - vy;

    /* Output pixel (ox, oy) shows the developed point
     * (vx + (ox + 0.5) / out_w * vw, vy + (oy + 0.5) / out_h * vh). The steps are measured over
     * the whole view, not over one pixel, so they carry no cancellation error. */
    const double W = (double)s->out_w, H = (double)s->out_h;
    const double u0 = vx + 0.5 / W * vw, v0 = vy + 0.5 / H * vh;
    double ax, ay, bx, by, cx, cy;
    okp__geom_dev_to_base(g, u0, v0, &ax, &ay);
    okp__geom_dev_to_base(g, u0 + vw, v0, &bx, &by);
    okp__geom_dev_to_base(g, u0, v0 + vh, &cx, &cy);
    s->ox0 = ax;
    s->oy0 = ay;
    s->dxx = (bx - ax) / W;
    s->dxy = (by - ay) / W;
    s->dyx = (cx - ax) / H;
    s->dyy = (cy - ay) / H;

    int within = taps_for(hypot(s->dxx, s->dxy), &s->nx, &s->sx);
    within &= taps_for(hypot(s->dyx, s->dyy), &s->ny, &s->sy);

    const double eps = 1e-9;
    s->mode = OKP__SAMPLE_AFFINE;
    if (within && fabs(s->dxy) < eps && fabs(s->dyx) < eps) {
        s->mode = OKP__SAMPLE_AXIS;
        s->dxy = s->dyx = 0.0;
    } else if (within && fabs(s->dxx) < eps && fabs(s->dyy) < eps) {
        s->mode = OKP__SAMPLE_AXIS_T;
        s->dxx = s->dyy = 0.0;
    }
    if (s->mode == OKP__SAMPLE_AFFINE) return OKP_OK;

    /* Column weights: the taps along the output x axis, folded. */
    const int transposed = s->mode == OKP__SAMPLE_AXIS_T;
    const double origin = transposed ? s->oy0 : s->ox0, step = transposed ? s->dxy : s->dxx;
    const uint32_t size = transposed ? base->height : base->width;
    uint32_t span = 1, lo = 0xffffffffu, hi = 0;
    for (uint32_t ox = 0; ox < s->out_w; ox++) {
        uint32_t first;
        float w[MAX_SPAN + 1];
        uint32_t n = fold_taps((double)ox, origin, step, s->nx, s->sx, size, &first, w);
        if (n > span) span = n;
        if (first < lo) lo = first;
        if (first + n - 1 > hi) hi = first + n - 1;
    }
    s->col_span = span;
    s->col_first = lo;
    s->col_count = hi - lo + 1;
    s->col_start = malloc((size_t)s->out_w * sizeof *s->col_start);
    s->col_w = malloc((size_t)s->out_w * span * sizeof *s->col_w);
    if (!s->col_start || !s->col_w) {
        okp__sampler_free(s);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    s->col_exact = span == 1;
    for (uint32_t ox = 0; ox < s->out_w; ox++) {
        uint32_t first;
        float w[MAX_SPAN + 1];
        fold_taps((double)ox, origin, step, s->nx, s->sx, size, &first, w);
        /* Keep every column's window inside [col_first, col_first + col_count). */
        uint32_t start = first - lo;
        uint32_t shift = 0;
        if (start + span > s->col_count) shift = start + span - s->col_count;
        s->col_start[ox] = start - shift;
        float *dst = s->col_w + (size_t)ox * span;
        for (uint32_t i = 0; i < span; i++) dst[i] = i >= shift ? w[i - shift] : 0.0f;
    }
    s->tmp_floats = (size_t)s->col_count * 3 + OKP__ROW_PAD;
    return OKP_OK;
}

void okp__sampler_free(okp__sampler *s)
{
    if (!s) return;
    free(s->col_start);
    free(s->col_w);
    s->col_start = NULL;
    s->col_w = NULL;
}

static void resample_axis(const okp__sampler *s, uint32_t oy, float *restrict r, float *restrict g,
                          float *restrict b, float *restrict tmp)
{
    const okp_base *base = s->base;
    const uint32_t w = s->out_w, span = s->col_span, count = s->col_count;
    const int transposed = s->mode == OKP__SAMPLE_AXIS_T;
    const size_t stride = s->px_stride;
    /* The pixel source and the base pixel at its origin (the base itself, or a window). */
    const float *const px = s->px;
    const uint32_t wx = s->win_x, wy = s->win_y;

    /* Row weights: the taps along the output y axis, folded. */
    uint32_t row_first;
    float rw[MAX_SPAN + 1];
    const uint32_t rows = fold_taps((double)oy, transposed ? s->ox0 : s->oy0, transposed ? s->dyx : s->dyy, s->ny, s->sy,
                                    transposed ? base->width : base->height, &row_first, rw);

    /* Step 1: `line` holds, for every base position a column may read, the weighted sum across
     * the row axis: count interleaved RGB pixels. */
    const float *line;
    if (!transposed) {
        const float *src = px + (size_t)(row_first - wy) * stride + (size_t)(s->col_first - wx) * 3;
        if (rows == 1) {
            line = src; /* one base line with weight 1: read it in place */
        } else {
            const size_t n = (size_t)count * 3;
            for (uint32_t j = 0; j < rows; j++) {
                const float *restrict in = src + (size_t)j * stride;
                const float wj = rw[j];
                if (j == 0) {
                    for (size_t i = 0; i < n; i++) tmp[i] = wj * in[i];
                } else {
                    for (size_t i = 0; i < n; i++) tmp[i] += wj * in[i];
                }
            }
            line = tmp;
        }
    } else {
        /* Output x runs down the base: position c is base row col_first + c, and the row axis
         * is base x. */
        const float *src = px + (size_t)(s->col_first - wy) * stride + (size_t)(row_first - wx) * 3;
        for (uint32_t c = 0; c < count; c++) {
            const float *in = src + (size_t)c * stride;
            float v0 = rw[0] * in[0], v1 = rw[0] * in[1], v2 = rw[0] * in[2];
            for (uint32_t j = 1; j < rows; j++) {
                v0 += rw[j] * in[j * 3];
                v1 += rw[j] * in[j * 3 + 1];
                v2 += rw[j] * in[j * 3 + 2];
            }
            tmp[(size_t)c * 3] = v0;
            tmp[(size_t)c * 3 + 1] = v1;
            tmp[(size_t)c * 3 + 2] = v2;
        }
        line = tmp;
    }

    /* Step 2: each output pixel is a weighted sum of `span` consecutive positions of the line. */
    const uint32_t *start = s->col_start;
    if (span == 1) {
        for (uint32_t x = 0; x < w; x++) {
            const float *p = line + (size_t)start[x] * 3;
            r[x] = p[0];
            g[x] = p[1];
            b[x] = p[2];
        }
    } else if (span == 2) {
        const float *cw = s->col_w;
        for (uint32_t x = 0; x < w; x++) {
            const float *p = line + (size_t)start[x] * 3;
            const float w0 = cw[2 * x], w1 = cw[2 * x + 1];
            r[x] = w0 * p[0] + w1 * p[3];
            g[x] = w0 * p[1] + w1 * p[4];
            b[x] = w0 * p[2] + w1 * p[5];
        }
    } else if (span == 3) {
        const float *cw = s->col_w;
        for (uint32_t x = 0; x < w; x++) {
            const float *p = line + (size_t)start[x] * 3;
            const float w0 = cw[3 * x], w1 = cw[3 * x + 1], w2 = cw[3 * x + 2];
            r[x] = w0 * p[0] + w1 * p[3] + w2 * p[6];
            g[x] = w0 * p[1] + w1 * p[4] + w2 * p[7];
            b[x] = w0 * p[2] + w1 * p[5] + w2 * p[8];
        }
    } else {
        for (uint32_t x = 0; x < w; x++) {
            const float *p = line + (size_t)start[x] * 3;
            const float *cw = s->col_w + (size_t)x * span;
            float v0 = 0.0f, v1 = 0.0f, v2 = 0.0f;
            for (uint32_t i = 0; i < span; i++) {
                v0 += cw[i] * p[i * 3];
                v1 += cw[i] * p[i * 3 + 1];
                v2 += cw[i] * p[i * 3 + 2];
            }
            r[x] = v0;
            g[x] = v1;
            b[x] = v2;
        }
    }
}

static void resample_affine(const okp__sampler *s, uint32_t oy, float *restrict r, float *restrict g,
                            float *restrict b)
{
    const okp_base *base = s->base;
    const float *px = s->px;
    const size_t stride = s->px_stride;
    const uint32_t w = s->out_w, bw = base->width, bh = base->height;
    const uint32_t win_x = s->win_x, win_y = s->win_y, xb = s->x_begin;
    /* A hair of tolerance, so that a tap that sits on the image edge up to rounding counts as
     * inside. */
    const double lo = -1e-6, hi_x = (double)bw + 1e-6, hi_y = (double)bh + 1e-6;
    const double max_x = (double)(bw - 1), max_y = (double)(bh - 1);

    memset(r, 0, (size_t)w * sizeof *r);
    memset(g, 0, (size_t)w * sizeof *g);
    memset(b, 0, (size_t)w * sizeof *b);
    for (uint32_t ky = 0; ky < s->ny; ky++) {
        const double fy = (double)oy + sub_offset(ky, s->ny, s->sy);
        for (uint32_t kx = 0; kx < s->nx; kx++) {
            const double fx = sub_offset(kx, s->nx, s->sx);
            const double x0 = s->ox0 + fx * s->dxx + fy * s->dyx;
            const double y0 = s->oy0 + fx * s->dxy + fy * s->dyy;
            for (uint32_t x = 0; x < w; x++) {
                double bx = x0 + (double)(x + xb) * s->dxx, by = y0 + (double)(x + xb) * s->dxy;
                if (!(bx >= lo && by >= lo && bx <= hi_x && by <= hi_y)) continue; /* black; also NaN */
                double sx = bx - 0.5, sy = by - 0.5;
                if (sx < 0.0) sx = 0.0;
                if (sy < 0.0) sy = 0.0;
                if (sx > max_x) sx = max_x;
                if (sy > max_y) sy = max_y;
                uint32_t ix = (uint32_t)sx, iy = (uint32_t)sy;
                uint32_t ix1 = ix + 1 < bw ? ix + 1 : ix, iy1 = iy + 1 < bh ? iy + 1 : iy;
                float wx = (float)(sx - (double)ix), wy = (float)(sy - (double)iy);
                const float *row0 = px + (size_t)(iy - win_y) * stride, *row1 = px + (size_t)(iy1 - win_y) * stride;
                const float *a = row0 + (size_t)(ix - win_x) * 3, *c = row0 + (size_t)(ix1 - win_x) * 3;
                const float *d = row1 + (size_t)(ix - win_x) * 3, *e = row1 + (size_t)(ix1 - win_x) * 3;
                float t0 = a[0] + wx * (c[0] - a[0]), t1 = a[1] + wx * (c[1] - a[1]), t2 = a[2] + wx * (c[2] - a[2]);
                float u0 = d[0] + wx * (e[0] - d[0]), u1 = d[1] + wx * (e[1] - d[1]), u2 = d[2] + wx * (e[2] - d[2]);
                r[x] += t0 + wy * (u0 - t0);
                g[x] += t1 + wy * (u1 - t1);
                b[x] += t2 + wy * (u2 - t2);
            }
        }
    }
    if (s->nx * s->ny > 1) {
        const float k = 1.0f / (float)(s->nx * s->ny);
        for (uint32_t x = 0; x < w; x++) {
            r[x] *= k;
            g[x] *= k;
            b[x] *= k;
        }
    }
}

/*
 * What the two kernels above read (WP-A4, for bases that exist as windows of tiles only). It
 * is computed with the kernels' own tap arithmetic, so it is exact for the axis-aligned modes;
 * for the affine mode it is the bounding box of the tap positions with one pixel to spare.
 */
void okp__sampler_footprint(const okp__sampler *s, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                            uint32_t rect[4])
{
    const okp_base *base = s->base;
    rect[0] = rect[1] = rect[2] = rect[3] = 0;
    if (y1 <= y0) return;
    if (s->mode != OKP__SAMPLE_AFFINE) {
        /* The rows of the strip, folded as resample_axis folds them: the mapping is monotone in
         * oy, so the first and the last row bound the rest. */
        const int transposed = s->mode == OKP__SAMPLE_AXIS_T;
        uint32_t lo = 0xffffffffu, hi = 0;
        for (int k = 0; k < 2; k++) {
            uint32_t first;
            float rw[MAX_SPAN + 1];
            const uint32_t rows = fold_taps((double)(k ? y1 - 1 : y0), transposed ? s->ox0 : s->oy0,
                                            transposed ? s->dyx : s->dyy, s->ny, s->sy,
                                            transposed ? base->width : base->height, &first, rw);
            if (first < lo) lo = first;
            if (first + rows - 1 > hi) hi = first + rows - 1;
        }
        rect[transposed ? 0 : 1] = lo;
        rect[transposed ? 2 : 3] = hi - lo + 1;
        rect[transposed ? 1 : 0] = s->col_first;
        rect[transposed ? 3 : 2] = s->col_count;
        return;
    }
    if (x1 <= x0) return;
    /* Affine: the tap positions are linear in (output x, output y, tap offsets), so their
     * extremes are at the corners of that box. */
    double min_x = 1e300, max_x = -1e300, min_y = 1e300, max_y = -1e300;
    for (int c = 0; c < 16; c++) {
        const double ox = (double)(c & 1 ? x1 - 1 : x0) + sub_offset(c & 2 ? s->nx - 1 : 0, s->nx, s->sx);
        const double oy = (double)(c & 4 ? y1 - 1 : y0) + sub_offset(c & 8 ? s->ny - 1 : 0, s->ny, s->sy);
        const double bx = s->ox0 + ox * s->dxx + oy * s->dyx, by = s->oy0 + ox * s->dxy + oy * s->dyy;
        if (bx < min_x) min_x = bx;
        if (bx > max_x) max_x = bx;
        if (by < min_y) min_y = by;
        if (by > max_y) max_y = by;
    }
    /* A tap at b reads pixels floor(b - 0.5) and the next one; one more on each side covers
     * rounding. Clip to the image: taps outside it read nothing. */
    const double bw = (double)base->width, bh = (double)base->height;
    double fx0 = floor(min_x - 0.5) - 1.0, fx1 = floor(max_x - 0.5) + 3.0;
    double fy0 = floor(min_y - 0.5) - 1.0, fy1 = floor(max_y - 0.5) + 3.0;
    if (!(fx0 > 0.0)) fx0 = 0.0;
    if (!(fy0 > 0.0)) fy0 = 0.0;
    if (!(fx1 < bw)) fx1 = bw;
    if (!(fy1 < bh)) fy1 = bh;
    if (!(fx1 > fx0) || !(fy1 > fy0)) return;
    rect[0] = (uint32_t)fx0;
    rect[1] = (uint32_t)fy0;
    rect[2] = (uint32_t)(fx1 - fx0);
    rect[3] = (uint32_t)(fy1 - fy0);
}

void okp__k_resample(const okp__sampler *s, uint32_t oy, float *r, float *g, float *b, float *tmp)
{
    if (s->mode == OKP__SAMPLE_AFFINE) resample_affine(s, oy, r, g, b);
    else resample_axis(s, oy, r, g, b, tmp);
}
