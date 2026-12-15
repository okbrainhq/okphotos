/*
 * presence.c - Texture, Clarity and Dehaze: three distinct, edge-aware spatial signed controls
 * (-100..100, 0 bit-exact no-op), anchored to the uncropped base image through a shared bounded
 * cache on okp_base (okp_base.presence_cache).
 *
 * Research basis (original implementation from first principles; no proprietary algorithms):
 *  - Atmospheric scattering & dark channel prior: K. He, J. Sun, X. Tang, "Single Image Haze
 *    Removal Using Dark Channel Prior", IEEE TPAMI 33(12), 2011.
 *  - Edge-preserving guided filtering & fast guided filter: K. He, J. Sun, X. Tang, "Guided
 *    Image Filtering", IEEE TPAMI 35(6), 2013; K. He, J. Sun, "Fast Guided Filter", 2015.
 *  - Frequency-selective Texture vs broader midtone Clarity design goals: Adobe ACR Texture
 *    discussion (Max Wendt, 2019) and Lightroom Presence documentation.
 *
 * Shared uncropped grids (scale-consistency rule, matching tone_local.c):
 *  - Coarse grid (<= OKP__PRESENCE_COARSE = 256 cells along long edge): serves Dehaze dark
 *    channel + guided transmission refinement and Clarity wide self-guided local contrast.
 *  - Fine grid (<= OKP__PRESENCE_FINE = 1024 cells along long edge): serves Texture's
 *    noise prefilter and edge-aware band-pass. For bases/overviews whose long
 *    edge is already <= 1024 (including scale-8 overviews of <= 50 MP RAW files), the fine
 *    grid reads src->px directly with zero extra RGB storage.
 *  - All radii are fractions of the uncropped grid long edge, never output pixels. Sampling uses
 *    the render sampler's affine base map, so previews, zoomed viewports, scale-1 tiles,
 *    crops, rotations, flips, straighten angles, export strips and brush layers all agree
 *    seamlessly without per-layer grid copies or full-resolution pyramids.
 */
#include "pipeline/stages.h"

#include "base/base.h"
#include "util/pool.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ---- tunable signal constants ---- */

/* Dehaze: patch min radius (~1.2% of long edge), guided refinement radius (~3.9%), eps in
 * perceptual [0, 1] space, max haze weight omega, bounded inverse transmission floor, and
 * negative forward-scattering optical depth scale. */
#define DEHAZE_PATCH_REF   3u
#define DEHAZE_GUIDE_REF   10u
#define DEHAZE_GUIDE_EPS   0.002
#define DEHAZE_OMEGA       0.94f
#define DEHAZE_T_MIN       0.22f
#define DEHAZE_SHADOW_FLR  0.10f
#define DEHAZE_NEG_BETA    0.56
#define DEHAZE_NEG_LUT_N   1024

/* Clarity: broad self-guided radius (~4.7% of long edge), perceptual edge eps. */
#define CLARITY_RADIUS_REF 12u
#define CLARITY_EPS        0.032

/* Texture: one-cell binomial prefilter, medium guided surround, and perceptual coring. */
#define TEX_RADIUS_REF     8u
#define TEX_EPS            0.028
#define TEX_CORE_THR       0.0045f
#define TEX_SOFT_LIMIT     0.13f

/* Minimum cell count to dispatch grid filtering across worker pool threads. */
#define GRID_MT_MIN_CELLS  32768u

/* ---- static read-only LUTs (built once via pthread_once) ---- */

static float g_eotf[OKP__OETF_LUT_N + 2];
static float g_neg_trans[DEHAZE_NEG_LUT_N + 2];
static pthread_once_t g_presence_once = PTHREAD_ONCE_INIT;

static void presence_luts_init(void)
{
    for (int i = 0; i <= OKP__OETF_LUT_N + 1; i++) {
        const double p = (double)(i > OKP__OETF_LUT_N ? OKP__OETF_LUT_N : i) / (double)OKP__OETF_LUT_N;
        g_eotf[i] = (float)okp__srgb_eotf(p);
    }
    for (int i = 0; i <= DEHAZE_NEG_LUT_N + 1; i++) {
        const double x = (double)(i > DEHAZE_NEG_LUT_N ? DEHAZE_NEG_LUT_N : i) / (double)DEHAZE_NEG_LUT_N;
        g_neg_trans[i] = (float)exp(-DEHAZE_NEG_BETA * x);
    }
}

static inline void ensure_luts(void)
{
    pthread_once(&g_presence_once, presence_luts_init);
}

/* ---- small NaN-safe math helpers ---- */

static inline float clamp01f(float v)
{
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

static inline float clampf(float v, float lo, float hi)
{
    return v > lo ? (v < hi ? v : hi) : lo;
}

static inline float sanitize_rgb(float v)
{
    return v > -1e4f ? (v < 1e4f ? v : 1e4f) : (v <= -1e4f ? -1e4f : 0.0f);
}

static inline float smoothstepf(float e0, float e1, float x)
{
    float t = (x - e0) / (e1 - e0);
    t = clamp01f(t);
    return t * t * (3.0f - 2.0f * t);
}

static inline float oetf_at(const float *lut, float y)
{
    const float u = sqrtf(clamp01f(y)) * (float)OKP__OETF_LUT_N;
    const int k = (int)u;
    const float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

static inline float eotf_at(const float *lut, float p)
{
    const float u = clamp01f(p) * (float)OKP__OETF_LUT_N;
    const int k = (int)u;
    const float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

static inline float neg_trans_at(const float *lut, float x)
{
    const float u = clamp01f(x) * (float)DEHAZE_NEG_LUT_N;
    const int k = (int)u;
    const float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

static inline float canon_f(float v)
{
    return v == 0.0f ? 0.0f : v;
}

/* ---- row bounds clipping (respect black outside straightened image) ---- */

int okp__row_in_base(const okp__sampler *s, uint32_t oy, uint32_t *lo, uint32_t *hi)
{
    if (s->out_w == 0) {
        *lo = *hi = 0;
        return 0;
    }
    if (s->mode != OKP__SAMPLE_AFFINE) {
        *lo = 0;
        *hi = s->out_w;
        return 1;
    }
    const double bx0 = s->ox0 + (double)oy * s->dyx;
    const double by0 = s->oy0 + (double)oy * s->dyy;
    const double dxx = s->dxx, dxy = s->dxy;
    const double x_min = -1e-6, x_max = (double)s->base->width + 1e-6;
    const double y_min = -1e-6, y_max = (double)s->base->height + 1e-6;

    double t0 = 0.0, t1 = (double)(s->out_w - 1u);
    if (fabs(dxx) < 1e-15) {
        if (!(bx0 >= x_min && bx0 <= x_max)) {
            *lo = *hi = 0;
            return 0;
        }
    } else {
        double a = (x_min - bx0) / dxx, b = (x_max - bx0) / dxx;
        if (a > b) {
            double sw = a;
            a = b;
            b = sw;
        }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
        if (t0 > t1) {
            *lo = *hi = 0;
            return 0;
        }
    }
    if (fabs(dxy) < 1e-15) {
        if (!(by0 >= y_min && by0 <= y_max)) {
            *lo = *hi = 0;
            return 0;
        }
    } else {
        double a = (y_min - by0) / dxy, b = (y_max - by0) / dxy;
        if (a > b) {
            double sw = a;
            a = b;
            b = sw;
        }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
        if (t0 > t1) {
            *lo = *hi = 0;
            return 0;
        }
    }
    double c0 = ceil(t0 - 1e-9);
    double c1 = floor(t1 + 1e-9) + 1.0;
    if (c0 < 0.0) c0 = 0.0;
    if (c1 > (double)s->out_w) c1 = (double)s->out_w;
    if (!(c0 < c1)) {
        *lo = *hi = 0;
        return 0;
    }
    *lo = (uint32_t)c0;
    *hi = (uint32_t)c1;
    return 1;
}

/* ---- shared presence cache owned by okp_base ---- */

typedef struct upstream_key {
    float    matrix[3][3];
    float    dehaze;
    float    highlights, shadows, whites, blacks;
    uint32_t look;
    float    contrast;
    uint32_t curve_n;
    float    curve_pt[OKP_CURVE_MAX_POINTS][2];
} upstream_key;

struct okp__presence_cache {
    /* Coarse grid (<= 256 long edge). */
    uint32_t cw, ch;
    float   *coarse_rgb; /* cw * ch * 3, interleaved Rec.2020 */

    /* Fine grid (<= 1024 long edge). fine_rgb is NULL when reading src->px directly. */
    uint32_t fw, fh;
    float   *fine_rgb;
    int      have_fine_grid;

    /* Global scene-linear Dehaze (after matrix): depends only on matrix[3][3]. */
    float *dehaze_ab; /* (ch + 1) * 2 * (cw + 1) */
    float  dehaze_airlight;
    float  dehaze_airlight_veil;
    float  dehaze_mkey[3][3];
    int    have_dehaze;

    /* Post-global display-linear Clarity (coarse grid). */
    float       *clar_ab; /* (ch + 1) * 2 * (cw + 1) */
    upstream_key clar_key;
    int          have_clar;

    /* Post-global display-linear Dehaze for brush layers (coarse grid). */
    float       *layer_dehaze_ab; /* (ch + 1) * 2 * (cw + 1) */
    float        layer_dehaze_airlight;
    float        layer_dehaze_airlight_veil;
    upstream_key layer_dehaze_key;
    int          have_layer_dehaze;

    /* Post-global display-linear Texture band-pass (fine grid, 1 float per cell). */
    float       *tex_band; /* (fh + 1) * (fw + 1) */
    upstream_key tex_key;
    int          have_tex;
};

void okp__presence_cache_free(struct okp__presence_cache *c)
{
    if (!c) return;
    free(c->coarse_rgb);
    free(c->fine_rgb);
    okp__aligned_free(c->dehaze_ab);
    okp__aligned_free(c->clar_ab);
    okp__aligned_free(c->layer_dehaze_ab);
    okp__aligned_free(c->tex_band);
    free(c);
}

static void make_upstream_key(upstream_key *k, const float matrix[3][3], const okp_params *p)
{
    memset(k, 0, sizeof *k);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) k->matrix[i][j] = canon_f(matrix[i][j]);
    k->dehaze = canon_f(p->dehaze);
    k->highlights = canon_f(p->highlights);
    k->shadows = canon_f(p->shadows);
    k->whites = canon_f(p->whites);
    k->blacks = canon_f(p->blacks);
    k->look = p->look;
    k->contrast = canon_f(p->contrast);
    k->curve_n = p->curve_rgb.n;
    if (k->curve_n >= 2 && k->curve_n <= OKP_CURVE_MAX_POINTS) {
        for (uint32_t i = 0; i < k->curve_n; i++) {
            k->curve_pt[i][0] = canon_f(p->curve_rgb.pt[i][0]);
            k->curve_pt[i][1] = canon_f(p->curve_rgb.pt[i][1]);
        }
    } else {
        k->curve_n = 0;
    }
}

static void grid_dims(uint32_t w, uint32_t h, uint32_t max_long, uint32_t *gw, uint32_t *gh)
{
    const uint32_t longest = w > h ? w : h;
    const uint32_t gl = longest < max_long ? (longest ? longest : 1u) : max_long;
    const uint32_t a = (uint32_t)(((uint64_t)w * gl + longest / 2) / (longest ? longest : 1u));
    const uint32_t b = (uint32_t)(((uint64_t)h * gl + longest / 2) / (longest ? longest : 1u));
    *gw = a ? a : 1u;
    *gh = b ? b : 1u;
}

static uint32_t scaled_radius(uint32_t gl, uint32_t ref_r, uint32_t ref_long, uint32_t min_r)
{
    uint32_t r = (uint32_t)(((uint64_t)gl * ref_r + ref_long / 2) / ref_long);
    return r < min_r ? min_r : r;
}

/* ---- area-average downsampling onto a grid (matches tone_local.c) ---- */

typedef struct cell_span_t {
    uint32_t first, last;
    float    wf, wl;
} cell_span_t;

static void make_span(uint32_t i, uint32_t n, uint32_t size, cell_span_t *sp)
{
    const double lo = (double)i * size / n, hi = (double)(i + 1) * size / n;
    uint32_t first = (uint32_t)lo, last = (uint32_t)ceil(hi);
    last = last > first ? last - 1 : first;
    if (last >= size) last = size - 1;
    sp->first = first;
    sp->last = last;
    if (first == last) {
        sp->wf = sp->wl = (float)(hi - lo);
    } else {
        sp->wf = (float)((double)(first + 1) - lo);
        sp->wl = (float)(hi - (double)last);
    }
}

typedef struct downsample_job {
    const float       *src_px;
    uint32_t           src_w, src_h;
    size_t             src_stride;
    float             *dst_rgb;
    uint32_t           gw, gh;
    const cell_span_t *cols;
    const okp_cancel  *cancel;
} downsample_job;

static int downsample_rows(void *arg, uint32_t j0, uint32_t j1)
{
    const downsample_job *job = arg;
    const uint32_t gw = job->gw, gh = job->gh;
    const double norm = ((double)gw / job->src_w) * ((double)gh / job->src_h);
    double *acc = malloc((size_t)gw * 3 * sizeof *acc);
    if (!acc) return OKP_E_NOMEM;
    for (uint32_t j = j0; j < j1; j++) {
        if (okp__cancelled(job->cancel)) {
            free(acc);
            return OKP_E_CANCELLED;
        }
        cell_span_t rs;
        make_span(j, gh, job->src_h, &rs);
        memset(acc, 0, (size_t)gw * 3 * sizeof *acc);
        for (uint32_t y = rs.first; y <= rs.last; y++) {
            const double wy = y == rs.first ? rs.wf : (y == rs.last ? rs.wl : 1.0);
            const float *row = job->src_px + (size_t)y * job->src_stride;
            for (uint32_t i = 0; i < gw; i++) {
                const cell_span_t *c = &job->cols[i];
                const float *p = row + (size_t)c->first * 3;
                double r = (double)sanitize_rgb(p[0]) * c->wf;
                double g = (double)sanitize_rgb(p[1]) * c->wf;
                double b = (double)sanitize_rgb(p[2]) * c->wf;
                if (c->last > c->first) {
                    float fr = 0.0f, fg = 0.0f, fb = 0.0f;
                    for (uint32_t x = c->first + 1; x < c->last; x++) {
                        const float *q = row + (size_t)x * 3;
                        fr += sanitize_rgb(q[0]);
                        fg += sanitize_rgb(q[1]);
                        fb += sanitize_rgb(q[2]);
                    }
                    const float *q = row + (size_t)c->last * 3;
                    r += (double)fr + (double)sanitize_rgb(q[0]) * c->wl;
                    g += (double)fg + (double)sanitize_rgb(q[1]) * c->wl;
                    b += (double)fb + (double)sanitize_rgb(q[2]) * c->wl;
                }
                acc[i * 3] += r * wy;
                acc[i * 3 + 1] += g * wy;
                acc[i * 3 + 2] += b * wy;
            }
        }
        float *out = job->dst_rgb + (size_t)j * gw * 3;
        for (uint32_t i = 0; i < gw * 3; i++) out[i] = (float)(acc[i] * norm);
    }
    free(acc);
    return OKP_OK;
}

static int build_area_grid(const float *src_px, uint32_t src_w, uint32_t src_h, size_t src_stride,
                           uint32_t gw, uint32_t gh, const okp_ctx *ctx, const okp_cancel *cancel,
                           float **out_rgb)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    float *rgb = malloc((size_t)gw * gh * 3 * sizeof(float));
    cell_span_t *cols = malloc((size_t)gw * sizeof *cols);
    if (!rgb || !cols) {
        free(rgb);
        free(cols);
        return OKP_E_NOMEM;
    }
    for (uint32_t i = 0; i < gw; i++) make_span(i, gw, src_w, &cols[i]);
    downsample_job job = {src_px, src_w, src_h, src_stride, rgb, gw, gh, cols, cancel};
    const uint32_t threads = (uint64_t)src_w * src_h >= GRID_MT_MIN_CELLS ? okp__ctx_threads(ctx) : 1u;
    const uint32_t grain = gh >= 64 ? 8u : 4u;
    int rc = okp__pool_ranges(okp__ctx_pool(ctx), gh, grain, threads, downsample_rows, &job, cancel);
    free(cols);
    if (rc != OKP_OK) {
        free(rgb);
        return rc;
    }
    *out_rgb = rgb;
    return OKP_OK;
}

static struct okp__presence_cache *ensure_cache(okp_base *src)
{
    if (!src->presence_cache) src->presence_cache = calloc(1, sizeof *src->presence_cache);
    return src->presence_cache;
}

static int ensure_coarse_grid(okp_base *src, struct okp__presence_cache *c, const okp_cancel *cancel)
{
    if (c->coarse_rgb) return OKP_OK;
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    uint32_t cw = 0, ch = 0;
    grid_dims(src->width, src->height, OKP__PRESENCE_COARSE, &cw, &ch);
    const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
    float *rgb = NULL;
    /* Always downsample canonically from src->px so coarse-grid results never depend on whether
     * fine_rgb was already materialized by an earlier Texture render. */
    int rc = build_area_grid(src->px, src->width, src->height, src->stride, cw, ch, ctx, cancel, &rgb);
    if (rc != OKP_OK) return rc;
    c->cw = cw;
    c->ch = ch;
    c->coarse_rgb = rgb;
    return OKP_OK;
}

static int ensure_fine_grid(okp_base *src, struct okp__presence_cache *c, const okp_cancel *cancel)
{
    if (c->have_fine_grid) return OKP_OK;
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    uint32_t fw = 0, fh = 0;
    grid_dims(src->width, src->height, OKP__PRESENCE_FINE, &fw, &fh);
    if (fw == src->width && fh == src->height) {
        /* Read src->px directly: zero extra RGB memory for bases/overviews <= 1024 long edge. */
        c->fw = fw;
        c->fh = fh;
        c->fine_rgb = NULL;
        c->have_fine_grid = 1;
        return OKP_OK;
    }
    const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
    float *rgb = NULL;
    int rc = build_area_grid(src->px, src->width, src->height, src->stride, fw, fh, ctx, cancel, &rgb);
    if (rc != OKP_OK) return rc;
    c->fw = fw;
    c->fh = fh;
    c->fine_rgb = rgb;
    c->have_fine_grid = 1;
    return OKP_OK;
}

/* ---- fast O(N) box mean (parallelized, double running sum on float buffers) ---- */

typedef struct box2_job {
    const float      *s0, *s1; /* s1 may be NULL (single-channel mode) */
    float            *t0, *t1;
    float            *d0, *d1;
    uint32_t          w, h, r;
    const okp_cancel *cancel;
} box2_job;

static int box2_horiz(void *arg, uint32_t y0, uint32_t y1)
{
    const box2_job *j = arg;
    const uint32_t w = j->w, r = j->r;
    const int pair = j->s1 != NULL;
    for (uint32_t y = y0; y < y1; y++) {
        if (((y - y0) & 31u) == 0 && okp__cancelled(j->cancel)) return OKP_E_CANCELLED;
        const float *a = j->s0 + (size_t)y * w;
        float *oa = j->t0 + (size_t)y * w;
        if (!pair) {
            if (r == 1 && w >= 3) {
                oa[0] = (float)((double)a[0] + (double)a[1]);
                for (uint32_t x = 1; x + 1 < w; x++) oa[x] = (float)((double)a[x - 1] + (double)a[x] + (double)a[x + 1]);
                oa[w - 1] = (float)((double)a[w - 2] + (double)a[w - 1]);
            } else {
                double sum = 0.0;
                for (uint32_t x = 0; x <= r && x < w; x++) sum += (double)a[x];
                for (uint32_t x = 0; x < w; x++) {
                    oa[x] = (float)sum;
                    if (x + r + 1 < w) sum += (double)a[x + r + 1];
                    if (x >= r) sum -= (double)a[x - r];
                }
            }
        } else {
            const float *b = j->s1 + (size_t)y * w;
            float *ob = j->t1 + (size_t)y * w;
            if (r == 1 && w >= 3) {
                oa[0] = (float)((double)a[0] + (double)a[1]);
                ob[0] = (float)((double)b[0] + (double)b[1]);
                for (uint32_t x = 1; x + 1 < w; x++) {
                    oa[x] = (float)((double)a[x - 1] + (double)a[x] + (double)a[x + 1]);
                    ob[x] = (float)((double)b[x - 1] + (double)b[x] + (double)b[x + 1]);
                }
                oa[w - 1] = (float)((double)a[w - 2] + (double)a[w - 1]);
                ob[w - 1] = (float)((double)b[w - 2] + (double)b[w - 1]);
            } else {
                double sa = 0.0, sb = 0.0;
                for (uint32_t x = 0; x <= r && x < w; x++) {
                    sa += (double)a[x];
                    sb += (double)b[x];
                }
                for (uint32_t x = 0; x < w; x++) {
                    oa[x] = (float)sa;
                    ob[x] = (float)sb;
                    if (x + r + 1 < w) {
                        sa += (double)a[x + r + 1];
                        sb += (double)b[x + r + 1];
                    }
                    if (x >= r) {
                        sa -= (double)a[x - r];
                        sb -= (double)b[x - r];
                    }
                }
            }
        }
    }
    return OKP_OK;
}

/* Cache-tiled vertical pass: sweeps 32 adjacent columns per row so every read/write is
 * contiguous in L1 cache instead of striding across rows. */
#define BOX_VTILE 32u

static int box2_vert(void *arg, uint32_t x0, uint32_t x1)
{
    const box2_job *j = arg;
    const uint32_t w = j->w, h = j->h, r = j->r;
    const int pair = j->t1 != NULL;
    double sa[BOX_VTILE], sb[BOX_VTILE], inv_wx[BOX_VTILE];

    for (uint32_t xb = x0; xb < x1; xb += BOX_VTILE) {
        if (okp__cancelled(j->cancel)) return OKP_E_CANCELLED;
        const uint32_t cnt = x1 - xb < BOX_VTILE ? x1 - xb : BOX_VTILE;
        for (uint32_t k = 0; k < cnt; k++) {
            const uint32_t x = xb + k;
            const uint32_t lo = x > r ? x - r : 0u;
            const uint32_t hi = x + r < w ? x + r : w - 1u;
            inv_wx[k] = 1.0 / (double)(hi - lo + 1u);
            sa[k] = 0.0;
            sb[k] = 0.0;
        }
        const uint32_t init_y = r < h ? r + 1u : h;
        if (!pair) {
            for (uint32_t y = 0; y < init_y; y++) {
                const float *row = j->t0 + (size_t)y * w + xb;
                for (uint32_t k = 0; k < cnt; k++) sa[k] += (double)row[k];
            }
            for (uint32_t y = 0; y < h; y++) {
                const uint32_t ylo = y > r ? y - r : 0u;
                const uint32_t yhi = y + r < h ? y + r : h - 1u;
                const double inv_wy = 1.0 / (double)(yhi - ylo + 1u);
                float *dst = j->d0 + (size_t)y * w + xb;
                for (uint32_t k = 0; k < cnt; k++) dst[k] = (float)(sa[k] * inv_wx[k] * inv_wy);
                if (y + r + 1u < h) {
                    const float *add = j->t0 + (size_t)(y + r + 1u) * w + xb;
                    for (uint32_t k = 0; k < cnt; k++) sa[k] += (double)add[k];
                }
                if (y >= r) {
                    const float *sub = j->t0 + (size_t)(y - r) * w + xb;
                    for (uint32_t k = 0; k < cnt; k++) sa[k] -= (double)sub[k];
                }
            }
        } else {
            for (uint32_t y = 0; y < init_y; y++) {
                const float *ra = j->t0 + (size_t)y * w + xb;
                const float *rb = j->t1 + (size_t)y * w + xb;
                for (uint32_t k = 0; k < cnt; k++) {
                    sa[k] += (double)ra[k];
                    sb[k] += (double)rb[k];
                }
            }
            for (uint32_t y = 0; y < h; y++) {
                const uint32_t ylo = y > r ? y - r : 0u;
                const uint32_t yhi = y + r < h ? y + r : h - 1u;
                const double inv_wy = 1.0 / (double)(yhi - ylo + 1u);
                float *da = j->d0 + (size_t)y * w + xb;
                float *db = j->d1 + (size_t)y * w + xb;
                for (uint32_t k = 0; k < cnt; k++) {
                    const double inv = inv_wx[k] * inv_wy;
                    da[k] = (float)(sa[k] * inv);
                    db[k] = (float)(sb[k] * inv);
                }
                if (y + r + 1u < h) {
                    const float *aa = j->t0 + (size_t)(y + r + 1u) * w + xb;
                    const float *ab = j->t1 + (size_t)(y + r + 1u) * w + xb;
                    for (uint32_t k = 0; k < cnt; k++) {
                        sa[k] += (double)aa[k];
                        sb[k] += (double)ab[k];
                    }
                }
                if (y >= r) {
                    const float *xa = j->t0 + (size_t)(y - r) * w + xb;
                    const float *xb_ = j->t1 + (size_t)(y - r) * w + xb;
                    for (uint32_t k = 0; k < cnt; k++) {
                        sa[k] -= (double)xa[k];
                        sb[k] -= (double)xb_[k];
                    }
                }
            }
        }
    }
    return OKP_OK;
}

static int box_mean_pair(const float *s0, const float *s1, float *d0, float *d1, float *t0, float *t1,
                         uint32_t w, uint32_t h, uint32_t r, const okp_ctx *ctx, const okp_cancel *cancel)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    box2_job job = {s0, s1, t0, t1, d0, d1, w, h, r, cancel};
    const uint32_t threads = (uint64_t)w * h >= GRID_MT_MIN_CELLS ? okp__ctx_threads(ctx) : 1u;
    if (threads <= 1u) {
        int rc = box2_horiz(&job, 0, h);
        if (rc == OKP_OK) rc = box2_vert(&job, 0, w);
        return rc;
    }
    okp__pool *pool = okp__ctx_pool(ctx);
    const uint32_t gh = h >= 64 ? 16u : 4u;
    const uint32_t gw = w >= 64 ? BOX_VTILE : 16u;
    int rc = okp__pool_ranges(pool, h, gh, threads, box2_horiz, &job, cancel);
    if (rc == OKP_OK) rc = okp__pool_ranges(pool, w, gw, threads, box2_vert, &job, cancel);
    return rc;
}

/* ---- guided filters (He, Sun & Tang TPAMI 2013) ---- */

/* General guided filter of `src` guided by `guide` (src == guide is self-guided).
 * Caller supplies six scratch planes for self guidance or eight for cross guidance.
 * Writes (h + 1) rows of 2 * (w + 1) interleaved (A, B) floats into `ab`. Returns OKP_OK on success. */
static int guided_filter_ab(const float *guide, const float *src, uint32_t w, uint32_t h, uint32_t radius,
                            double eps, float grid_weight, float *ab, float *buf, const okp_ctx *ctx,
                            const okp_cancel *cancel)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    const size_t n = (size_t)w * h;
    const int self = src == guide;
    float *ii = buf;
    float *mi = buf + n;
    float *mii = buf + 2 * n;
    float *t0 = buf + 3 * n;
    float *t1 = buf + 4 * n;
    float *b_arr = buf + 5 * n;

    for (size_t i = 0; i < n; i++) ii[i] = guide[i] * guide[i];
    int rc = box_mean_pair(guide, ii, mi, mii, t0, t1, w, h, radius, ctx, cancel);
    if (rc != OKP_OK) return rc;

    if (self) {
        /* Compare net directional change across each window to its contrast. Signed
         * gradients cancel on repeating detail, not across a single step (span^2 >=
         * 4*variance). Protect the step here, not by attenuating every residual again.
         * Reuse dead planes: box_mean_pair finishes both horizontal reads into t0/t1
         * before the vertical pass writes the results back. */
        const float span = (float)radius + 0.5f;
        for (uint32_t y = 0; y < h; y++) {
            if ((y & 31u) == 0 && okp__cancelled(cancel)) return OKP_E_CANCELLED;
            for (uint32_t x = 0; x < w; x++) {
                const size_t i = (size_t)y * w + x;
                ii[i] = span * (guide[i + (x + 1 < w)] - guide[i - (x > 0)]);
                b_arr[i] = span * (guide[i + (y + 1 < h ? w : 0)] - guide[i - (y ? w : 0)]);
            }
        }
        rc = box_mean_pair(ii, b_arr, ii, b_arr, t0, t1, w, h, radius, ctx, cancel);
        if (rc != OKP_OK) return rc;
        for (size_t i = 0; i < n; i++) {
            double var = (double)mii[i] - (double)mi[i] * (double)mi[i];
            if (!(var > 0.0)) var = 0.0;
            const float change2 = ii[i] * ii[i] + b_arr[i] * b_arr[i];
            const float edge = smoothstepf(2.1f, 3.7f, change2 / ((float)var + 0.0001f));
            /* Do not amplify grain on flat patches. The Texture guide has
             * already passed a binomial low-pass, so its noise floor is lower. */
            const float threshold = grid_weight > 0.0f ? 0.00015f : 0.000045f;
            const float detail = smoothstepf(0.000005f, threshold, (float)var);
            const double blend = detail * (1.0 - edge) * eps / (var + eps);
            ii[i] = (float)(1.0 - blend);
            b_arr[i] = (float)(mi[i] * blend);
        }
    } else {
        float *ip = buf + 6 * n;
        float *mp = buf + 7 * n;
        for (size_t i = 0; i < n; i++) ip[i] = guide[i] * src[i];
        /* Re-use t0/t1 as scratch; output mean_p -> mp, mean_ip -> b_arr. */
        rc = box_mean_pair(src, ip, mp, b_arr, t0, t1, w, h, radius, ctx, cancel);
        if (rc != OKP_OK) return rc;
        for (size_t i = 0; i < n; i++) {
            double var = (double)mii[i] - (double)mi[i] * (double)mi[i];
            if (!(var > 0.0)) var = 0.0;
            const double cov = (double)b_arr[i] - (double)mi[i] * (double)mp[i];
            const double a = cov / (var + eps);
            ii[i] = (float)a;
            b_arr[i] = (float)((double)mp[i] - a * (double)mi[i]);
        }
    }

    /* Second pass: average a and b -> mi, mii. */
    rc = box_mean_pair(ii, b_arr, mi, mii, t0, t1, w, h, radius, ctx, cancel);
    if (rc != OKP_OK) return rc;
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;

    /* Interleave with 1-cell border replication for branch-free bilinear sampling. */
    const size_t row = 2u * ((size_t)w + 1u);
    for (uint32_t y = 0; y <= h; y++) {
        const uint32_t sy = y < h ? y : h - 1u;
        float *o = ab + (size_t)y * row;
        const float *pa = mi + (size_t)sy * w;
        const float *pb = mii + (size_t)sy * w;
        for (uint32_t x = 0; x <= w; x++) {
            const uint32_t sx = x < w ? x : w - 1u;
            /* For Clarity, evaluate most of the residual on the coarse grid:
             * retain only a little full-res guidance, not sensor-frequency gain. */
            const float coarse = grid_weight * (1.0f - pa[sx]);
            o[2 * x] = pa[sx] + coarse;
            o[2 * x + 1] = pb[sx] - coarse * guide[(size_t)sy * w + sx];
        }
    }
    return OKP_OK;
}

/* [1 2 1]/4 in each direction nulls Nyquist before detail extraction, without
 * losing most of a 6-10 cell texture as two stacked box filters would. */
static void texture_prefilter(float *p, float *tmp, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            tmp[i] = 0.25f * (p[i - (x > 0)] + 2.0f * p[i] + p[i + (x + 1 < w)]);
        }
    }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            p[i] = 0.25f * (tmp[i - (y ? w : 0)] + 2.0f * tmp[i] + tmp[i + (y + 1 < h ? w : 0)]);
        }
    }
}

/* ---- O(N) separable 2D sliding-window minimum for the dark channel ---- */

static void min_1d_deque(const float *src, ptrdiff_t sstep, float *dst, ptrdiff_t dstep,
                         uint32_t n, uint32_t r, uint32_t *dq)
{
    uint32_t head = 0, tail = 0;
    const uint32_t init_end = r < n ? r + 1u : n;
    for (uint32_t i = 0; i < init_end; i++) {
        const float v = src[(ptrdiff_t)i * sstep];
        while (tail > head && src[(ptrdiff_t)dq[tail - 1u] * sstep] >= v) tail--;
        dq[tail++] = i;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (i > r && dq[head] < i - r) head++;
        dst[(ptrdiff_t)i * dstep] = src[(ptrdiff_t)dq[head] * sstep];
        const uint32_t add = i + r + 1u;
        if (add < n) {
            const float v = src[(ptrdiff_t)add * sstep];
            while (tail > head && src[(ptrdiff_t)dq[tail - 1u] * sstep] >= v) tail--;
            dq[tail++] = add;
        }
    }
}

static int min_filter_2d(const float *src, float *dst, uint32_t w, uint32_t h, uint32_t r,
                         const okp_cancel *cancel)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    const size_t n = (size_t)w * h;
    const uint32_t maxd = w > h ? w : h;
    float *tmp = malloc(n * sizeof(float));
    uint32_t *dq = malloc((size_t)maxd * sizeof *dq);
    if (!tmp || !dq) {
        free(tmp);
        free(dq);
        return OKP_E_NOMEM;
    }
    int rc = OKP_OK;
    for (uint32_t y = 0; y < h; y++) {
        if ((y & 31u) == 0 && okp__cancelled(cancel)) {
            rc = OKP_E_CANCELLED;
            break;
        }
        min_1d_deque(src + (size_t)y * w, 1, tmp + (size_t)y * w, 1, w, r, dq);
    }
    if (rc == OKP_OK) {
        for (uint32_t x = 0; x < w; x++) {
            if ((x & 31u) == 0 && okp__cancelled(cancel)) {
                rc = OKP_E_CANCELLED;
                break;
            }
            min_1d_deque(tmp + x, (ptrdiff_t)w, dst + x, (ptrdiff_t)w, h, r, dq);
        }
    }
    free(tmp);
    free(dq);
    return rc;
}

/* ---- Dehaze grid builder (scene-linear for global, display-linear for brush layers) ---- */

/* Computes neutral airlight A, A_veil and guided transmission coefficients `ab` from a coarse
 * linear RGB buffer `rgb` (cw * ch * 3, already transformed to the working light of the stage). */
static int dehaze_from_coarse_rgb(const float *rgb, uint32_t cw, uint32_t ch, const okp_ctx *ctx,
                                  const okp_cancel *cancel, float *ab, float *out_A, float *out_A_veil)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    ensure_luts();
    const float *oetf = okp__cs()->oetf;
    const size_t n = (size_t)cw * ch;
    float *buf = malloc(n * 12 * sizeof(float));
    if (!buf) return OKP_E_NOMEM;
    float *d0 = buf;
    float *dark = buf + n;
    float *lum = buf + 2 * n;
    float *guide = buf + 3 * n;

    for (size_t i = 0; i < n; i++) {
        const float *p = rgb + i * 3;
        const float r = clampf(p[0], 0.0f, 4.0f);
        const float g = clampf(p[1], 0.0f, 4.0f);
        const float b = clampf(p[2], 0.0f, 4.0f);
        float m = r < g ? r : g;
        if (b < m) m = b;
        d0[i] = m;
        const float y = OKP__LUMA_R * r + OKP__LUMA_G * g + OKP__LUMA_B * b;
        lum[i] = y;
        guide[i] = oetf_at(oetf, y);
    }

    const uint32_t cl = cw > ch ? cw : ch;
    const uint32_t r_patch = scaled_radius(cl, DEHAZE_PATCH_REF, OKP__PRESENCE_COARSE, 1u);
    const uint32_t r_guide = scaled_radius(cl, DEHAZE_GUIDE_REF, OKP__PRESENCE_COARSE, 2u);

    int rc = min_filter_2d(d0, dark, cw, ch, r_patch, cancel);
    if (rc != OKP_OK) {
        free(buf);
        return rc;
    }

    /* Robust neutral airlight A: mean capped luminance over the top 1% brightest dark-channel
     * cells (falls back to 98th-percentile luminance when dark channel is everywhere ~0). */
    float d_max = 0.0f;
    for (size_t i = 0; i < n; i++)
        if (dark[i] > d_max) d_max = dark[i];

    double a_raw = 0.75;
    if (d_max > 1e-4f) {
        uint32_t hist[256] = {0};
        const float inv = 255.0f / d_max;
        for (size_t i = 0; i < n; i++) {
            int bin = (int)(dark[i] * inv);
            if (bin < 0) bin = 0;
            if (bin > 255) bin = 255;
            hist[bin]++;
        }
        const size_t want = n / 100u > 1u ? n / 100u : 1u;
        size_t acc = 0;
        int thr_bin = 255;
        for (int b = 255; b >= 0; b--) {
            acc += hist[b];
            thr_bin = b;
            if (acc >= want) break;
        }
        const float thr = ((float)thr_bin / 255.0f) * d_max * 0.999999f;
        /* Among the haziest top-1% dark-channel cells, average the brightest quarter of capped
         * luminance (follows He et al.'s brightest-in-top-dark-channel airlight selection while
         * staying robust against single-pixel outliers and preserving neutral scalar A). */
        uint32_t lhist[256] = {0};
        size_t cnt = 0;
        for (size_t i = 0; i < n; i++) {
            if (dark[i] >= thr) {
                const float y = clamp01f(lum[i]);
                int lb = (int)(y * 255.0f);
                if (lb > 255) lb = 255;
                lhist[lb]++;
                cnt++;
            }
        }
        if (cnt > 0) {
            const size_t top_q = cnt / 4u > 1u ? cnt / 4u : 1u;
            size_t lacc = 0;
            int lthr_bin = 255;
            for (int b = 255; b >= 0; b--) {
                lacc += lhist[b];
                lthr_bin = b;
                if (lacc >= top_q) break;
            }
            const float lthr = ((float)lthr_bin / 255.0f) * 0.999999f;
            double sum = 0.0;
            size_t lcnt = 0;
            for (size_t i = 0; i < n; i++) {
                if (dark[i] >= thr) {
                    const float y = clamp01f(lum[i]);
                    if (y >= lthr) {
                        sum += (double)y;
                        lcnt++;
                    }
                }
            }
            if (lcnt > 0) a_raw = sum / (double)lcnt;
        }
    } else {
        uint32_t hist[256] = {0};
        for (size_t i = 0; i < n; i++) {
            int bin = (int)(clamp01f(lum[i]) * 255.0f);
            hist[bin]++;
        }
        const size_t want = n / 50u > 1u ? n / 50u : 1u;
        size_t acc = 0;
        int thr_bin = 255;
        for (int b = 255; b >= 0; b--) {
            acc += hist[b];
            thr_bin = b;
            if (acc >= want) break;
        }
        a_raw = (double)thr_bin / 255.0;
    }

    const float A = clampf((float)a_raw, 0.15f, 1.0f);
    const float A_veil = clampf((float)a_raw, 0.78f, 0.92f);

    /* Keep the wide minimum for airlight. Blend a 3x3 minimum into depth so
     * a dark branch does not clear its entire neighbourhood. Reuse the spent
     * luminance plane; the small stencil needs no second deque allocation. */
    const float inv_A = 1.0f / A;
    for (uint32_t y = 0; y < ch; y++) {
        for (uint32_t x = 0; x < cw; x++) {
            const size_t i = (size_t)y * cw + x;
            float near = d0[i];
            for (uint32_t j = y ? y - 1 : 0; j <= y + 1 && j < ch; j++) {
                const float *line = d0 + (size_t)j * cw;
                for (uint32_t k = x ? x - 1 : 0; k <= x + 1 && k < cw; k++)
                    if (line[k] < near) near = line[k];
            }
            const float nd = clamp01f((0.35f * dark[i] + 0.65f * near) * inv_A);
            const float knee = 0.15f - 0.135f * smoothstepf(0.12f, 0.32f, nd);
            /* A small share of the cell-to-patch difference restores depth
             * where even the small minimum is nearly black. */
            const float spread = 0.26f * (d0[i] - near) + 0.32f * (near - dark[i]);
            const float mixed = spread * inv_A * (1.0f - smoothstepf(0.01f, 0.07f, nd));
            lum[i] = 1.0f - DEHAZE_OMEGA * clamp01f(nd * nd / (nd + knee) + mixed);
        }
    }

    rc = guided_filter_ab(guide, lum, cw, ch, r_guide, DEHAZE_GUIDE_EPS, 0.0f, ab, buf + 4 * n, ctx, cancel);
    free(buf);
    if (rc != OKP_OK) return rc;
    *out_A = A;
    *out_A_veil = A_veil;
    return OKP_OK;
}

static int fail_presence(okp_err *err, int rc, const char *nomem_msg)
{
    if (rc == OKP_E_CANCELLED) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
    return okp__fail(err, rc, "%s", nomem_msg);
}

static const float g_dehaze_fallback[8] = {0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f};
static const float g_tex_fallback[4] = {0.0f, 0.0f, 0.0f, 0.0f};
static const float g_clar_fallback[8] = {1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f};

static void dehaze_fallback(okp__dehaze *d, float strength)
{
    /* 1x1 identity transmission (a = 0, b = 1 -> t_est = 1, h = 0). */
    d->ab = g_dehaze_fallback;
    d->row = 4;
    d->gx_max = d->gy_max = 0.0f;
    d->kx = d->ky = 0.0;
    d->strength = strength;
    d->airlight = 0.75f;
    d->airlight_veil = 0.75f;
}

int okp__dehaze_build(okp__dehaze *d, const okp_base *base, const float matrix[3][3], float dehaze,
                      const okp_cancel *cancel, okp_err *err)
{
    ensure_luts();
    const float strength = dehaze / 100.0f;
    okp_base *src = (okp_base *)(uintptr_t)okp__base_overview(base);
    if (!src || !src->px || !src->width || !src->height || !base->width || !base->height) {
        dehaze_fallback(d, strength);
        return OKP_OK;
    }
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
    struct okp__presence_cache *c = ensure_cache(src);
    if (!c) return okp__fail(err, OKP_E_NOMEM, "out of memory for the dehaze grid");
    int rc = ensure_coarse_grid(src, c, cancel);
    if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the dehaze grid");

    float mkey[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) mkey[i][j] = canon_f(matrix[i][j]);

    if (!c->have_dehaze || memcmp(c->dehaze_mkey, mkey, sizeof mkey) != 0) {
        c->have_dehaze = 0;
        if (!c->dehaze_ab) {
            c->dehaze_ab = okp__aligned_alloc((size_t)(c->ch + 1u) * 2u * (c->cw + 1u) * sizeof(float));
            if (!c->dehaze_ab) return okp__fail(err, OKP_E_NOMEM, "out of memory for the dehaze grid");
        }
        const size_t n = (size_t)c->cw * c->ch;
        float *tr = malloc(n * 3 * sizeof(float));
        if (!tr) return okp__fail(err, OKP_E_NOMEM, "out of memory for the dehaze grid");
        for (size_t i = 0; i < n; i++) {
            const float *p = c->coarse_rgb + i * 3;
            const float x = p[0], y = p[1], z = p[2];
            tr[i * 3] = matrix[0][0] * x + matrix[0][1] * y + matrix[0][2] * z;
            tr[i * 3 + 1] = matrix[1][0] * x + matrix[1][1] * y + matrix[1][2] * z;
            tr[i * 3 + 2] = matrix[2][0] * x + matrix[2][1] * y + matrix[2][2] * z;
        }
        const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
        float airlight = 0.0f, airlight_veil = 0.0f;
        rc = dehaze_from_coarse_rgb(tr, c->cw, c->ch, ctx, cancel, c->dehaze_ab, &airlight, &airlight_veil);
        free(tr);
        if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the dehaze grid");
        c->dehaze_airlight = airlight;
        c->dehaze_airlight_veil = airlight_veil;
        memcpy(c->dehaze_mkey, mkey, sizeof mkey);
        c->have_dehaze = 1;
    }

    d->ab = c->dehaze_ab;
    d->row = 2u * ((size_t)c->cw + 1u);
    d->gx_max = (float)(c->cw - 1u);
    d->gy_max = (float)(c->ch - 1u);
    d->kx = (double)c->cw / (double)base->width;
    d->ky = (double)c->ch / (double)base->height;
    d->strength = strength;
    d->airlight = c->dehaze_airlight;
    d->airlight_veil = c->dehaze_airlight_veil;
    return OKP_OK;
}

/* ---- upstream transform of a grid to display-linear RGB / perceptual lightness ---- */

typedef struct grid_xform_job {
    const float      *src_rgb;
    size_t            src_stride; /* floats per row of src_rgb */
    uint32_t          gw, gh;
    const okp__plan  *plan;
    const float      *oetf;
    float            *out_p;   /* optional: gw * gh perceptual lightness P */
    float            *out_rgb; /* optional: gw * gh * 3 display-linear RGB */
    const okp_cancel *cancel;
} grid_xform_job;

static int grid_xform_rows(void *arg, uint32_t j0, uint32_t j1)
{
    const grid_xform_job *job = arg;
    const uint32_t gw = job->gw, gh = job->gh;
    const okp__plan *plan = job->plan;
    const size_t len = ((size_t)gw + OKP__ROW_PAD + 15u) & ~(size_t)15u;
    float *scratch = okp__aligned_alloc(3u * len * sizeof(float));
    if (!scratch) return OKP_E_NOMEM;
    float *r = scratch, *g = scratch + len, *b = scratch + 2u * len;

    /* Cell centre i of gw maps to fractional coordinate (i + 0.5) / gw of the base.
     * In a target grid of tw x th cells, that is (i + 0.5) * tw / gw - 0.5. */
    const double d_kx = (plan->stages & OKP__ST_DEHAZE) ? ((double)(plan->dehaze.gx_max + 1.0f) / (double)gw) : 0.0;
    const double d_ky = (plan->stages & OKP__ST_DEHAZE) ? ((double)(plan->dehaze.gy_max + 1.0f) / (double)gh) : 0.0;
    const double t_kx = (plan->stages & OKP__ST_TONE_LOCAL) ? ((double)(plan->tone_local.gx_max + 1.0f) / (double)gw) : 0.0;
    const double t_ky = (plan->stages & OKP__ST_TONE_LOCAL) ? ((double)(plan->tone_local.gy_max + 1.0f) / (double)gh) : 0.0;

    for (uint32_t j = j0; j < j1; j++) {
        if (((j - j0) & 7u) == 0 && okp__cancelled(job->cancel)) {
            okp__aligned_free(scratch);
            return OKP_E_CANCELLED;
        }
        const float *src = job->src_rgb + (size_t)j * job->src_stride;
        for (uint32_t i = 0; i < gw; i++) {
            r[i] = sanitize_rgb(src[3 * i]);
            g[i] = sanitize_rgb(src[3 * i + 1]);
            b[i] = sanitize_rgb(src[3 * i + 2]);
        }
        if (plan->stages & OKP__ST_MATRIX) okp__k_matrix(plan->matrix, r, g, b, gw);
        if (plan->stages & OKP__ST_DEHAZE) {
            float pos[4] = {(float)(0.5 * d_kx - 0.5), (float)d_kx, (float)(((double)j + 0.5) * d_ky - 0.5), 0.0f};
            okp__k_dehaze(&plan->dehaze, pos, NULL, r, g, b, gw);
        }
        if (plan->stages & OKP__ST_TONE_LOCAL) {
            float pos[4] = {(float)(0.5 * t_kx - 0.5), (float)t_kx, (float)(((double)j + 0.5) * t_ky - 0.5), 0.0f};
            okp__k_tone_local(&plan->tone_local, pos, r, g, b, gw);
        }
        if (plan->stages & OKP__ST_TONE) okp__k_tone(&plan->tone, r, g, b, gw);
        if (plan->stages & OKP__ST_CURVE) okp__k_curve(&plan->curve, r, g, b, gw);
        else okp__k_clamp01(r, g, b, gw);

        if (job->out_p) {
            float *op = job->out_p + (size_t)j * gw;
            for (uint32_t i = 0; i < gw; i++) {
                const float lum = OKP__LUMA_R * r[i] + OKP__LUMA_G * g[i] + OKP__LUMA_B * b[i];
                op[i] = oetf_at(job->oetf, lum);
            }
        }
        if (job->out_rgb) {
            float *or_ = job->out_rgb + (size_t)j * gw * 3u;
            for (uint32_t i = 0; i < gw; i++) {
                or_[3 * i] = r[i];
                or_[3 * i + 1] = g[i];
                or_[3 * i + 2] = b[i];
            }
        }
    }
    okp__aligned_free(scratch);
    return OKP_OK;
}

static int transform_grid(const float *src_rgb, size_t src_stride, uint32_t gw, uint32_t gh,
                          const okp__plan *plan, const okp_ctx *ctx, const okp_cancel *cancel,
                          float *out_p, float *out_rgb)
{
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    grid_xform_job job = {src_rgb, src_stride, gw, gh, plan, okp__cs()->oetf, out_p, out_rgb, cancel};
    const uint32_t threads = (uint64_t)gw * gh >= GRID_MT_MIN_CELLS ? okp__ctx_threads(ctx) : 1u;
    const uint32_t grain = gh >= 64 ? 16u : 4u;
    return okp__pool_ranges(okp__ctx_pool(ctx), gh, grain, threads, grid_xform_rows, &job, cancel);
}

/* ---- Texture & Clarity plan builder ---- */

static void presence_fallback(okp__presence *pr, uint32_t flags, float texture, float clarity)
{
    pr->flags = flags;
    pr->texture = texture;
    pr->clarity = clarity;
    pr->tex_band = g_tex_fallback;
    pr->tex_row = 2;
    pr->tx_max = pr->ty_max = 0.0f;
    pr->tkx = pr->tky = 0.0;
    pr->clar_ab = g_clar_fallback;
    pr->clar_row = 4;
    pr->cx_max = pr->cy_max = 0.0f;
    pr->ckx = pr->cky = 0.0;
}

static int build_clarity_cache(okp_base *src, struct okp__presence_cache *c, const okp__plan *plan,
                               const upstream_key *key, const okp_cancel *cancel)
{
    int rc = ensure_coarse_grid(src, c, cancel);
    if (rc != OKP_OK) return rc;
    if (c->have_clar && memcmp(&c->clar_key, key, sizeof *key) == 0) return OKP_OK;
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    c->have_clar = 0;
    if (!c->clar_ab) {
        c->clar_ab = okp__aligned_alloc((size_t)(c->ch + 1u) * 2u * (c->cw + 1u) * sizeof(float));
        if (!c->clar_ab) return OKP_E_NOMEM;
    }
    const size_t n = (size_t)c->cw * c->ch;
    float *p = malloc(7 * n * sizeof(float));
    if (!p) return OKP_E_NOMEM;
    const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
    rc = transform_grid(c->coarse_rgb, (size_t)c->cw * 3u, c->cw, c->ch, plan, ctx, cancel, p, NULL);
    if (rc == OKP_OK) {
        const uint32_t cl = c->cw > c->ch ? c->cw : c->ch;
        const uint32_t r_clar = scaled_radius(cl, CLARITY_RADIUS_REF, OKP__PRESENCE_COARSE, 2u);
        rc = guided_filter_ab(p, p, c->cw, c->ch, r_clar, CLARITY_EPS, 0.78f, c->clar_ab, p + n, ctx, cancel);
    }
    free(p);
    if (rc != OKP_OK) return rc;
    c->clar_key = *key;
    c->have_clar = 1;
    return OKP_OK;
}

static int build_texture_cache(okp_base *src, struct okp__presence_cache *c, const okp__plan *plan,
                               const upstream_key *key, const okp_cancel *cancel)
{
    int rc = ensure_fine_grid(src, c, cancel);
    if (rc != OKP_OK) return rc;
    if (c->have_tex && memcmp(&c->tex_key, key, sizeof *key) == 0) return OKP_OK;
    if (okp__cancelled(cancel)) return OKP_E_CANCELLED;
    c->have_tex = 0;
    if (!c->tex_band) {
        c->tex_band = okp__aligned_alloc((size_t)(c->fh + 1u) * (size_t)(c->fw + 1u) * sizeof(float));
        if (!c->tex_band) return OKP_E_NOMEM;
    }
    const size_t n = (size_t)c->fw * c->fh;
    const size_t row = (size_t)c->fw + 1u;
    float *buf = malloc((7u * n + 2u * row * (c->fh + 1u)) * sizeof(float));
    if (!buf) return OKP_E_NOMEM;
    float *p = buf;
    float *ab = buf + 7u * n;

    const float *src_rgb = c->fine_rgb ? c->fine_rgb : src->px;
    const size_t src_stride = c->fine_rgb ? (size_t)c->fw * 3u : src->stride;
    const okp_ctx *ctx = src->img ? src->img->ctx : NULL;

    rc = transform_grid(src_rgb, src_stride, c->fw, c->fh, plan, ctx, cancel, p, NULL);
    if (rc == OKP_OK) {
        const uint32_t fl = c->fw > c->fh ? c->fw : c->fh;
        const uint32_t radius = scaled_radius(fl, TEX_RADIUS_REF, OKP__PRESENCE_FINE, 3u);
        texture_prefilter(p, ab, c->fw, c->fh);
        rc = guided_filter_ab(p, p, c->fw, c->fh, radius, TEX_EPS, 0.0f, ab, p + n, ctx, cancel);
        if (rc == OKP_OK) {
            const float thr2 = TEX_CORE_THR * TEX_CORE_THR;
            const float inv_lim = 1.0f / TEX_SOFT_LIMIT;
            for (uint32_t y = 0; y <= c->fh; y++) {
                if ((y & 31u) == 0 && okp__cancelled(cancel)) {
                    rc = OKP_E_CANCELLED;
                    break;
                }
                const uint32_t sy = y < c->fh ? y : c->fh - 1u;
                float *o = c->tex_band + (size_t)y * row;
                const float *src_row = p + (size_t)sy * c->fw;
                const float *coeff = ab + 2u * y * row;
                for (uint32_t x = 0; x <= c->fw; x++) {
                    const uint32_t sx = x < c->fw ? x : c->fw - 1u;
                    const float d = (1.0f - coeff[2 * x]) * src_row[sx] - coeff[2 * x + 1];
                    const float d2 = d * d;
                    const float cored = d * (d2 / (d2 + thr2));
                    const float ad = cored < 0.0f ? -cored : cored;
                    o[x] = cored / sqrtf(1.0f + (ad * inv_lim) * (ad * inv_lim));
                }
            }
        }
    }
    free(buf);
    if (rc != OKP_OK) return rc;
    c->tex_key = *key;
    c->have_tex = 1;
    return OKP_OK;
}

int okp__presence_build(okp__presence *pr, const okp_base *base, const okp__plan *plan, const okp_params *params,
                        float texture, float clarity, const okp_cancel *cancel, okp_err *err)
{
    ensure_luts();
    uint32_t flags = 0;
    if (texture != 0.0f) flags |= OKP__PRESENCE_TEXTURE;
    if (clarity != 0.0f) flags |= OKP__PRESENCE_CLARITY;
    const float t_norm = texture / 100.0f;
    const float c_norm = clarity / 100.0f;
    presence_fallback(pr, flags, t_norm, c_norm);
    if (!flags) return OKP_OK;

    okp_base *src = (okp_base *)(uintptr_t)okp__base_overview(base);
    if (!src || !src->px || !src->width || !src->height || !base->width || !base->height) return OKP_OK;
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");

    struct okp__presence_cache *c = ensure_cache(src);
    if (!c) return okp__fail(err, OKP_E_NOMEM, "out of memory for the presence cache");

    upstream_key key;
    make_upstream_key(&key, plan->matrix, params);

    if (flags & OKP__PRESENCE_TEXTURE) {
        int rc = build_texture_cache(src, c, plan, &key, cancel);
        if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the texture grid");
        pr->tex_band = c->tex_band;
        pr->tex_row = (size_t)c->fw + 1u;
        pr->tx_max = (float)(c->fw - 1u);
        pr->ty_max = (float)(c->fh - 1u);
        pr->tkx = (double)c->fw / (double)base->width;
        pr->tky = (double)c->fh / (double)base->height;
    }
    if (flags & OKP__PRESENCE_CLARITY) {
        int rc = build_clarity_cache(src, c, plan, &key, cancel);
        if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the clarity grid");
        pr->clar_ab = c->clar_ab;
        pr->clar_row = 2u * ((size_t)c->cw + 1u);
        pr->cx_max = (float)(c->cw - 1u);
        pr->cy_max = (float)(c->ch - 1u);
        pr->ckx = (double)c->cw / (double)base->width;
        pr->cky = (double)c->ch / (double)base->height;
    }
    return OKP_OK;
}

int okp__dehaze_layer_build(okp__dehaze *d, const okp_base *base, const okp__plan *global_plan,
                            const okp_params *params, float dehaze, float layer_exp_gain,
                            const okp_cancel *cancel, okp_err *err)
{
    ensure_luts();
    const float strength = dehaze / 100.0f;
    okp_base *src = (okp_base *)(uintptr_t)okp__base_overview(base);
    if (!src || !src->px || !src->width || !src->height || !base->width || !base->height) {
        dehaze_fallback(d, strength);
        d->airlight *= layer_exp_gain;
        d->airlight_veil *= layer_exp_gain;
        return OKP_OK;
    }
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
    struct okp__presence_cache *c = ensure_cache(src);
    if (!c) return okp__fail(err, OKP_E_NOMEM, "out of memory for the layer dehaze grid");
    int rc = ensure_coarse_grid(src, c, cancel);
    if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the layer dehaze grid");

    upstream_key key;
    make_upstream_key(&key, global_plan->matrix, params);

    if (!c->have_layer_dehaze || memcmp(&c->layer_dehaze_key, &key, sizeof key) != 0) {
        c->have_layer_dehaze = 0;
        if (!c->layer_dehaze_ab) {
            c->layer_dehaze_ab = okp__aligned_alloc((size_t)(c->ch + 1u) * 2u * (c->cw + 1u) * sizeof(float));
            if (!c->layer_dehaze_ab) return okp__fail(err, OKP_E_NOMEM, "out of memory for the layer dehaze grid");
        }
        const size_t n = (size_t)c->cw * c->ch;
        float *disp_rgb = malloc(n * 3u * sizeof(float));
        if (!disp_rgb) return okp__fail(err, OKP_E_NOMEM, "out of memory for the layer dehaze grid");
        const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
        float airlight = 0.0f, airlight_veil = 0.0f;
        rc = transform_grid(c->coarse_rgb, (size_t)c->cw * 3u, c->cw, c->ch, global_plan, ctx, cancel, NULL, disp_rgb);
        if (rc == OKP_OK)
            rc = dehaze_from_coarse_rgb(disp_rgb, c->cw, c->ch, ctx, cancel, c->layer_dehaze_ab, &airlight,
                                        &airlight_veil);
        free(disp_rgb);
        if (rc != OKP_OK) return fail_presence(err, rc, "out of memory for the layer dehaze grid");
        c->layer_dehaze_airlight = airlight;
        c->layer_dehaze_airlight_veil = airlight_veil;
        c->layer_dehaze_key = key;
        c->have_layer_dehaze = 1;
    }

    d->ab = c->layer_dehaze_ab;
    d->row = 2u * ((size_t)c->cw + 1u);
    d->gx_max = (float)(c->cw - 1u);
    d->gy_max = (float)(c->ch - 1u);
    d->kx = (double)c->cw / (double)base->width;
    d->ky = (double)c->ch / (double)base->height;
    d->strength = strength;
    d->airlight = c->layer_dehaze_airlight * layer_exp_gain;
    d->airlight_veil = c->layer_dehaze_airlight_veil * layer_exp_gain;
    return OKP_OK;
}

/* ---- per-row kernels ---- */

static inline void sample_ab(const float *ab, size_t row, float gx_max, float gy_max,
                             float gx, float gy, float *out_a, float *out_b)
{
    gx = gx > 0.0f ? (gx < gx_max ? gx : gx_max) : 0.0f;
    gy = gy > 0.0f ? (gy < gy_max ? gy : gy_max) : 0.0f;
    const int ix = (int)gx, iy = (int)gy;
    const float fx = gx - (float)ix, fy = gy - (float)iy;
    const float *p = ab + (size_t)iy * row + (size_t)ix * 2u;
    const float *q = p + row;
    const float a0 = p[0] + fx * (p[2] - p[0]);
    const float b0 = p[1] + fx * (p[3] - p[1]);
    const float a1 = q[0] + fx * (q[2] - q[0]);
    const float b1 = q[1] + fx * (q[3] - q[1]);
    *out_a = a0 + fy * (a1 - a0);
    *out_b = b0 + fy * (b1 - b0);
}

static inline float sample_1(const float *grid, size_t row, float gx_max, float gy_max, float gx, float gy)
{
    gx = gx > 0.0f ? (gx < gx_max ? gx : gx_max) : 0.0f;
    gy = gy > 0.0f ? (gy < gy_max ? gy : gy_max) : 0.0f;
    const int ix = (int)gx, iy = (int)gy;
    const float fx = gx - (float)ix, fy = gy - (float)iy;
    const float *p = grid + (size_t)iy * row + (size_t)ix;
    const float *q = p + row;
    const float v0 = p[0] + fx * (p[1] - p[0]);
    const float v1 = q[0] + fx * (q[1] - q[0]);
    return v0 + fy * (v1 - v0);
}

/* Linear Rec.2020 -> sRGB extrema. Differences around green preserve exact
 * neutrals; a neutral veil subtracts equally in either set of primaries. */
static inline void display_bounds(float r, float g, float b, float *lo, float *hi)
{
    const float dr = r - g, db = b - g;
    const float (*m)[3] = okp__rec2020_to_srgb;
    const float sr = g + m[0][0] * dr + m[0][2] * db;
    const float sg = g + m[1][0] * dr + m[1][2] * db;
    const float sb = g + m[2][0] * dr + m[2][2] * db;
    *lo = fminf(sr, fminf(sg, sb));
    *hi = fmaxf(sr, fmaxf(sg, sb));
}

static inline float presence_amount(float s)
{
    return s * (1.0f + 0.9f * fabsf(s) * (1.0f - fabsf(s)));
}

void okp__k_dehaze(const okp__dehaze *d, const float pos[4], const float *ref_luma,
                   float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    ensure_luts();
    const float *oetf = okp__cs()->oetf;
    const float *neg_lut = g_neg_trans;
    const float *ab = d->ab;
    const size_t row = d->row;
    const float gxm = d->gx_max, gym = d->gy_max;
    const float p0 = pos[0], p1 = pos[1], p2 = pos[2], p3 = pos[3];
    const float strength = d->strength;

    if (strength > 0.0f) {
        const float amount = presence_amount(strength);
        const float A = d->airlight;
        const float c_hl = 0.12f * A;
        for (size_t i = 0; i < n; i++) {
            const float cr = r[i], cg = g[i], cb = b[i];
            const float lum_g = ref_luma ? ref_luma[i] : (OKP__LUMA_R * cr + OKP__LUMA_G * cg + OKP__LUMA_B * cb);
            const float guide = oetf_at(oetf, lum_g);
            float a_t, b_t;
            sample_ab(ab, row, gxm, gym, p0 + (float)i * p1, p2 + (float)i * p3, &a_t, &b_t);
            const float t_est = clampf(a_t * guide + b_t, 0.10f, 1.0f);
            const float h = 1.0f - t_est;
            float t_eff = 1.0f - amount * h;
            if (t_eff < DEHAZE_T_MIN) t_eff = DEHAZE_T_MIN;

            /* Bound the boost above airlight by both its shoulder and display headroom. */
            float lo, hi;
            display_bounds(cr, cg, cb, &lo, &hi);
            if (hi > A && c_hl > 1e-12f) {
                const float inv_raw = 1.0f / t_eff;
                const float extra = (inv_raw - 1.0f) * (c_hl / (c_hl + (hi - A)));
                const float room = fmaxf(0.0f, 1.0f - hi);
                t_eff = 1.0f / (1.0f + extra * room / (room + extra * (hi - A) + 1e-6f));
            }

            /* Smooth p=8 minimum. Reserve a little more of the weakest display
             * channel near black, where quantisation alone can lose the colour. */
            const float veil = A * (1.0f - t_eff);
            if (!(lo > 0.0f) || !(veil > 1e-12f)) continue;
            const float shadow_floor = DEHAZE_SHADOW_FLR + 0.40f * (1.0f - smoothstepf(0.0f, 0.018f, lo));
            const float cap = lo * (1.0f - shadow_floor * t_eff);
            const float mn = veil < cap ? veil : cap;
            const float mx = veil > cap ? veil : cap;
            const float u = mn / mx;
            const float u2 = u * u;
            const float u4 = u2 * u2;
            const float u8 = u4 * u4;
            const float veil_eff = mn / sqrtf(sqrtf(sqrtf(1.0f + u8)));
            const float k_sh = veil_eff / veil;
            const float t_sh = 1.0f - k_sh * (1.0f - t_eff);
            const float inv_sh = 1.0f / t_sh;
            r[i] = (cr - veil_eff) * inv_sh;
            g[i] = (cg - veil_eff) * inv_sh;
            b[i] = (cb - veil_eff) * inv_sh;
        }
    } else if (strength < 0.0f) {
        const float s = -strength * (0.7f - 0.3f * strength);
        const float A_veil = d->airlight_veil;
        const float c_hl = 0.25f * A_veil;
        const float inv_hmax = 1.0f / DEHAZE_OMEGA;
        for (size_t i = 0; i < n; i++) {
            const float cr = r[i], cg = g[i], cb = b[i];
            const float lum_g = ref_luma ? ref_luma[i] : (OKP__LUMA_R * cr + OKP__LUMA_G * cg + OKP__LUMA_B * cb);
            const float guide = oetf_at(oetf, lum_g);
            float a_t, b_t;
            sample_ab(ab, row, gxm, gym, p0 + (float)i * p1, p2 + (float)i * p3, &a_t, &b_t);
            const float t_est = clampf(a_t * guide + b_t, 0.10f, 1.0f);
            const float h_norm = clamp01f((1.0f - t_est) * inv_hmax);
            /* Baseline depth + spatial haze/depth proxy: adds realistic atmospheric veil even
             * on clear scenes while deepening distant/bright areas more than foregrounds. */
            const float d_proxy = 0.20f + 0.80f * h_norm;
            float t_add = neg_trans_at(neg_lut, s * d_proxy);

            /* Highlight protection above A_veil: keeps bright speculars bright and monotonic. */
            float hi = cr > cg ? cr : cg;
            if (cb > hi) hi = cb;
            if (hi > A_veil && c_hl > 1e-12f) {
                const float w = c_hl / (c_hl + (hi - A_veil));
                t_add = 1.0f - w * (1.0f - t_add);
            }
            const float veil_add = A_veil * (1.0f - t_add);
            r[i] = cr * t_add + veil_add;
            g[i] = cg * t_add + veil_add;
            b[i] = cb * t_add + veil_add;
        }
    }
}

void okp__k_presence(const okp__presence *p, const float tex_pos[4], const float clar_pos[4],
                     const float *ref_luma, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    ensure_luts();
    const float *oetf = okp__cs()->oetf;
    const float *eotf = g_eotf;
    const int do_tex = (p->flags & OKP__PRESENCE_TEXTURE) != 0;
    const int do_clar = (p->flags & OKP__PRESENCE_CLARITY) != 0;
    if (!do_tex && !do_clar) return;

    const float *tex_band = p->tex_band;
    const size_t tex_row = p->tex_row;
    const float txm = p->tx_max, tym = p->ty_max;
    const float tp0 = tex_pos[0], tp1 = tex_pos[1], tp2 = tex_pos[2], tp3 = tex_pos[3];

    const float *clar_ab = p->clar_ab;
    const size_t clar_row = p->clar_row;
    const float cxm = p->cx_max, cym = p->cy_max;
    const float cp0 = clar_pos[0], cp1 = clar_pos[1], cp2 = clar_pos[2], cp3 = clar_pos[3];

    /* Lift the middle of the range without steepening the slope at zero.
     * Negative detail removal stays bounded by the original band. */
    const float c = p->clarity, t = p->texture;
    const float c_gain = (c >= 0.0f ? 1.95f : 0.86f) * presence_amount(c);
    const float t_gain_base = (t >= 0.0f ? 2.45f : 1.02f) * presence_amount(t);

    for (size_t i = 0; i < n; i++) {
        const float cr = r[i], cg = g[i], cb = b[i];
        const float lum = OKP__LUMA_R * cr + OKP__LUMA_G * cg + OKP__LUMA_B * cb;
        if (!(lum > 1e-6f)) continue;
        const float P = oetf_at(oetf, lum);
        float dP = 0.0f;
        float neg_clar_scale = 1.0f;

        if (do_clar) {
            const float P_ref = ref_luma ? oetf_at(oetf, ref_luma[i]) : P;
            float ac, bc;
            sample_ab(clar_ab, clar_row, cxm, cym, cp0 + (float)i * cp1, cp2 + (float)i * cp3, &ac, &bc);
            const float base_p = clamp01f(ac * P_ref + bc);
            float d_clar = P_ref - base_p;
            const float ad = d_clar < 0.0f ? -d_clar : d_clar;
            d_clar /= (1.0f + ad * 2.8f);
            const float w_mid = smoothstepf(0.035f, 0.29f, base_p) * (1.0f - smoothstepf(0.69f, 0.96f, base_p));
            const float eff_c = c_gain * w_mid;
            dP += eff_c * d_clar;
            if (eff_c < 0.0f) neg_clar_scale = 1.0f + eff_c;
        }

        if (do_tex) {
            const float d_tex = sample_1(tex_band, tex_row, txm, tym, tp0 + (float)i * tp1, tp2 + (float)i * tp3);
            const float w_tex = smoothstepf(0.02f, 0.12f, P) * (1.0f - smoothstepf(0.88f, 0.99f, P));
            const float t_gain = t_gain_base < 0.0f ? (t_gain_base * neg_clar_scale) : t_gain_base;
            dP += t_gain * w_tex * d_tex;
        }

        if (dP == 0.0f) continue;
        /* Reserve endpoint headroom even when both bands reinforce one another. */
        const float room = dP < 0 ? P : 1.0f - P;
        const float z = dP / (room + 1e-6f);
        const float P_out = clamp01f(P + dP / sqrtf(1.0f + z * z));
        const float Y_out = eotf_at(eotf, P_out);
        float gain = Y_out / lum;
        if (lum < 2e-4f) {
            const float f = lum * (1.0f / 2e-4f);
            gain = 1.0f + f * (gain - 1.0f);
        }
        gain = clampf(gain, 0.1f, 4.0f);

        /* Roll off toward the first display channel that would clip. */
        float lo, hi;
        display_bounds(cr, cg, cb, &lo, &hi);
        if (gain < 1.0f && lo > 0.0f && lo < 0.002f) {
            gain = 1.0f + (gain - 1.0f) * smoothstepf(0.0f, 0.002f, lo);
        } else if (gain > 1.0f) {
            const float headroom = fmaxf(0.0f, 1.0f - hi);
            const float z_hi = (gain - 1.0f) * hi / (headroom + 1e-6f);
            gain = 1.0f + (gain - 1.0f) / sqrtf(1.0f + z_hi * z_hi);
        }
        r[i] = cr * gain;
        g[i] = cg * gain;
        b[i] = cb * gain;
    }
}
