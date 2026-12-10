/*
 * tone_local.c - stage 9, the locally adaptive part: highlights and shadows on a base/detail
 * split of log luminance (pipeline/stages.h has the operator and the scale rule;
 * docs/PIPELINE.md 16.3 the reasons).
 *
 * What is here:
 *   - the luminance grid of a base: the exact area mean of linear RGB over at most
 *     OKP__TONE_GRID cells along the long edge, built once per base on the context's pool and
 *     kept in okp_base.tone_grid (a tile-based base keeps it on its scale-8 overview);
 *   - the guided filter on that grid (He, Sun and Tang 2010, self-guided; the box means are
 *     running sums, O(cells) whatever the radius): the coefficients (a, b), recomputed only
 *     when the luminance weights of stages 7 + 8 change;
 *   - the gain table over the base luminance and the scalar kernel.
 *
 * Why a guided filter on a grid and not a bilateral grid or a pyramid: its output is LINEAR in
 * the guide inside a window (base = a L + b), so the coefficients can be computed at any small
 * resolution and applied to the full-resolution pixel's own L ("fast guided filter"). The
 * base then has the pixel's own edges at every zoom, and what a render needs from the rest of
 * the image is two smooth numbers per pixel: a viewport, a tile and an export strip all read
 * them from the same 256-cell grid, with no overlap and no dependence on the output size. A
 * bilateral grid needs a third (range) dimension to do the same; a pyramid ties the result to
 * the pixel grid of each render.
 *
 * Cost: the grid reads the base once (about a millisecond for a 2092 x 1396 base on the pool);
 * the filter runs on 256 x 171 cells; a pixel costs one table lookup for log2, eight grid
 * reads and one table lookup for the gain.
 */
#include "pipeline/stages.h"

#include "base/base.h"
#include "util/pool.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct okp__tone_grid {
    uint32_t gw, gh, radius;
    float   *rgb;      /* gw * gh * 3: cell means, linear working space      */
    float   *ab;       /* (gh + 1) * 2 * (gw + 1): the coefficients          */
    float    wkey[3];  /* the luminance weights `ab` was computed for        */
    int      have_ab;
};

void okp__tone_grid_free(struct okp__tone_grid *g)
{
    if (!g) return;
    free(g->rgb);
    okp__aligned_free(g->ab);
    free(g);
}

/* ---- the log2 table ---- */

static float g_log2y[OKP__TONE_LUT_N + 2];
static pthread_once_t g_log2y_once = PTHREAD_ONCE_INIT;

static void log2y_init(void)
{
    for (int i = 0; i <= OKP__TONE_LUT_N + 1; i++) {
        const double u = (double)(i > OKP__TONE_LUT_N ? OKP__TONE_LUT_N : i) / OKP__TONE_LUT_N;
        const double y = (double)OKP__TONE_Y_MAX * u * u * u * u;
        g_log2y[i] = (float)log2(y > OKP__TONE_Y_LO ? y : OKP__TONE_Y_LO);
    }
}

const float *okp__tone_log2_table(void)
{
    pthread_once(&g_log2y_once, log2y_init);
    return g_log2y;
}

/* The table lookup of okp__tone_local_gain for one luminance. */
static float log2y_of(const float *tab, float lum)
{
    lum = lum > 0.0f ? (lum < OKP__TONE_Y_MAX ? lum : OKP__TONE_Y_MAX) : 0.0f;
    const float u = sqrtf(sqrtf(lum * (1.0f / OKP__TONE_Y_MAX))) * (float)OKP__TONE_LUT_N;
    const int k = (int)u;
    return tab[k] + (u - (float)k) * (tab[k + 1] - tab[k]);
}

/* ---- the grid ---- */

void okp__tone_grid_size(uint32_t w, uint32_t h, uint32_t *gw, uint32_t *gh, uint32_t *radius)
{
    const uint32_t longest = w > h ? w : h;
    const uint32_t gl = longest < OKP__TONE_GRID ? (longest ? longest : 1) : OKP__TONE_GRID;
    uint32_t a = (uint32_t)(((uint64_t)w * gl + longest / 2) / (longest ? longest : 1));
    uint32_t b = (uint32_t)(((uint64_t)h * gl + longest / 2) / (longest ? longest : 1));
    *gw = a ? a : 1;
    *gh = b ? b : 1;
    const uint32_t r = (gl * OKP__TONE_RADIUS + OKP__TONE_GRID / 2) / OKP__TONE_GRID;
    *radius = r ? r : 1;
}

typedef struct span {
    uint32_t first, last; /* base positions first..last inclusive       */
    float    wf, wl;      /* weights of the first and the last position */
} span;

/* Cell i of n over `size` base pixels covers [i size / n, (i + 1) size / n). */
static void cell_span(uint32_t i, uint32_t n, uint32_t size, span *sp)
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

typedef struct grid_job {
    const okp_base *src;
    struct okp__tone_grid *g;
    const span *cols;
} grid_job;

static int grid_rows(void *arg, uint32_t j0, uint32_t j1)
{
    const grid_job *job = arg;
    const okp_base *src = job->src;
    const uint32_t gw = job->g->gw, gh = job->g->gh;
    const double norm = ((double)gw / src->width) * ((double)gh / src->height);
    double *acc = malloc((size_t)gw * 3 * sizeof *acc);
    if (!acc) return OKP_E_NOMEM;
    for (uint32_t j = j0; j < j1; j++) {
        span rs;
        cell_span(j, gh, src->height, &rs);
        memset(acc, 0, (size_t)gw * 3 * sizeof *acc);
        for (uint32_t y = rs.first; y <= rs.last; y++) {
            const double wy = y == rs.first ? rs.wf : (y == rs.last ? rs.wl : 1.0);
            const float *row = src->px + (size_t)y * src->stride;
            for (uint32_t i = 0; i < gw; i++) {
                const span *c = &job->cols[i];
                const float *p = row + (size_t)c->first * 3;
                double r = (double)p[0] * c->wf, g = (double)p[1] * c->wf, b = (double)p[2] * c->wf;
                if (c->last > c->first) {
                    float fr = 0.0f, fg = 0.0f, fb = 0.0f; /* a cell's row is a few dozen pixels */
                    for (uint32_t x = c->first + 1; x < c->last; x++) {
                        const float *q = row + (size_t)x * 3;
                        fr += q[0], fg += q[1], fb += q[2];
                    }
                    const float *q = row + (size_t)c->last * 3;
                    r += (double)fr + (double)q[0] * c->wl;
                    g += (double)fg + (double)q[1] * c->wl;
                    b += (double)fb + (double)q[2] * c->wl;
                }
                acc[i * 3] += r * wy, acc[i * 3 + 1] += g * wy, acc[i * 3 + 2] += b * wy;
            }
        }
        float *out = job->g->rgb + (size_t)j * gw * 3;
        for (uint32_t i = 0; i < gw * 3; i++) out[i] = (float)(acc[i] * norm);
    }
    free(acc);
    return OKP_OK;
}

/* The grid of a base held whole. NULL when out of memory. */
static struct okp__tone_grid *grid_build(const okp_base *src)
{
    struct okp__tone_grid *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    okp__tone_grid_size(src->width, src->height, &g->gw, &g->gh, &g->radius);
    g->rgb = malloc((size_t)g->gw * g->gh * 3 * sizeof(float));
    g->ab = okp__aligned_alloc((size_t)(g->gh + 1) * 2 * (g->gw + 1) * sizeof(float));
    span *cols = malloc((size_t)g->gw * sizeof *cols);
    int ok = g->rgb && g->ab && cols;
    if (ok) {
        for (uint32_t i = 0; i < g->gw; i++) cell_span(i, g->gw, src->width, &cols[i]);
        grid_job job = {src, g, cols};
        const okp_ctx *ctx = src->img ? src->img->ctx : NULL;
        ok = okp__pool_ranges(okp__ctx_pool(ctx), g->gh, 4, okp__ctx_threads(ctx), grid_rows, &job, NULL) == OKP_OK;
    }
    free(cols);
    if (!ok) {
        okp__tone_grid_free(g);
        return NULL;
    }
    return g;
}

/* ---- the guided filter ---- */

/* Mean over the (2r + 1)^2 window clipped to the grid, by running sums. tmp: w * h doubles. */
static void box_mean(const double *src, double *dst, double *tmp, uint32_t w, uint32_t h, uint32_t r)
{
    for (uint32_t y = 0; y < h; y++) {
        const double *s = src + (size_t)y * w;
        double *t = tmp + (size_t)y * w;
        double sum = 0.0;
        for (uint32_t x = 0; x <= r && x < w; x++) sum += s[x];
        for (uint32_t x = 0; x < w; x++) {
            t[x] = sum;
            if (x + r + 1 < w) sum += s[x + r + 1];
            if (x >= r) sum -= s[x - r];
        }
    }
    for (uint32_t x = 0; x < w; x++) {
        const uint32_t x0 = x > r ? x - r : 0, x1 = x + r < w ? x + r : w - 1;
        double sum = 0.0;
        for (uint32_t y = 0; y <= r && y < h; y++) sum += tmp[(size_t)y * w + x];
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t y0 = y > r ? y - r : 0, y1 = y + r < h ? y + r : h - 1;
            dst[(size_t)y * w + x] = sum / ((double)(x1 - x0 + 1) * (double)(y1 - y0 + 1));
            if (y + r + 1 < h) sum += tmp[(size_t)(y + r + 1) * w + x];
            if (y >= r) sum -= tmp[(size_t)(y - r) * w + x];
        }
    }
}

int okp__tone_guided(const float *lum, uint32_t gw, uint32_t gh, uint32_t radius, double eps, float *ab)
{
    const size_t n = (size_t)gw * gh;
    double *buf = calloc(n * 5, sizeof *buf);
    if (!buf) return 0;
    double *v = buf, *vv = buf + n, *mean = buf + 2 * n, *corr = buf + 3 * n, *tmp = buf + 4 * n;
    for (size_t i = 0; i < n; i++) {
        v[i] = (double)lum[i];
        vv[i] = v[i] * v[i];
    }
    box_mean(v, mean, tmp, gw, gh, radius);
    box_mean(vv, corr, tmp, gw, gh, radius);
    /* a = var / (var + eps), b = mean (1 - a): in place of v and vv. */
    for (size_t i = 0; i < n; i++) {
        double var = corr[i] - mean[i] * mean[i];
        if (!(var > 0.0)) var = 0.0;
        const double a = var / (var + eps);
        v[i] = a;
        vv[i] = mean[i] * (1.0 - a);
    }
    box_mean(v, mean, tmp, gw, gh, radius);
    box_mean(vv, corr, tmp, gw, gh, radius);
    /* Interleave, with the last column and row repeated so that a bilinear read never needs a
     * bounds check. */
    const size_t row = 2 * ((size_t)gw + 1);
    for (uint32_t y = 0; y <= gh; y++) {
        const uint32_t sy = y < gh ? y : gh - 1;
        float *o = ab + (size_t)y * row;
        for (uint32_t x = 0; x <= gw; x++) {
            const uint32_t sx = x < gw ? x : gw - 1;
            o[2 * x] = (float)mean[(size_t)sy * gw + sx];
            o[2 * x + 1] = (float)corr[(size_t)sy * gw + sx];
        }
    }
    free(buf);
    return 1;
}

static int grid_coefficients(struct okp__tone_grid *g, const float w[3], const float *log2y)
{
    const size_t n = (size_t)g->gw * g->gh;
    float *lum = malloc(n * sizeof *lum);
    if (!lum) return 0;
    for (size_t i = 0; i < n; i++) {
        const float *p = g->rgb + i * 3;
        lum[i] = log2y_of(log2y, w[0] * p[0] + w[1] * p[1] + w[2] * p[2]);
    }
    const int ok = okp__tone_guided(lum, g->gw, g->gh, g->radius, OKP__TONE_EPS, g->ab);
    free(lum);
    return ok;
}

/* ---- the plan's part ---- */

int okp__tone_local_build(okp__tone_local *t, const okp_base *base, const float matrix[3][3], double highlights,
                          double shadows, okp_err *err)
{
    t->log2y = okp__tone_log2_table();
    for (int i = 0; i <= OKP__TONE_LOCAL_LUT_N + 1; i++) {
        const int k = i > OKP__TONE_LOCAL_LUT_N ? OKP__TONE_LOCAL_LUT_N : i;
        const double b = OKP__TONE_B_LO + (OKP__TONE_B_HI - OKP__TONE_B_LO) * k / OKP__TONE_LOCAL_LUT_N;
        t->lut[i] = (float)okp__tone_eval(exp2(b), highlights, shadows, 0.0, 0.0, NULL);
    }
    /* The luminance of a pixel after stages 7 + 8, as weights on the base's RGB. */
    float w[3];
    for (int c = 0; c < 3; c++)
        w[c] = OKP__LUMA_R * matrix[0][c] + OKP__LUMA_G * matrix[1][c] + OKP__LUMA_B * matrix[2][c];

    /* The picture the grid is made from: the base itself, or the scale-8 overview of a
     * tile-based one. The cache lives on that base (one render per base at a time). */
    okp_base *src = (okp_base *)(uintptr_t)okp__base_overview(base);
    if (!src || !src->px || !src->width || !src->height) {
        /* Nothing to build a grid from: a = 1, b = 0 everywhere, the global curve. */
        static const float one[8] = {1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f};
        memcpy(t->fallback, one, sizeof one);
        t->ab = t->fallback;
        t->row = 4;
        t->gx_max = t->gy_max = 0.0f;
        t->kx = t->ky = 0.0;
        return OKP_OK;
    }
    struct okp__tone_grid *g = src->tone_grid;
    if (!g) {
        g = grid_build(src);
        if (!g) return okp__fail(err, OKP_E_NOMEM, "out of memory for the tone grid");
        src->tone_grid = g;
    }
    if (!g->have_ab || memcmp(g->wkey, w, sizeof w) != 0) {
        g->have_ab = 0;
        if (!grid_coefficients(g, w, t->log2y)) return okp__fail(err, OKP_E_NOMEM, "out of memory for the tone grid");
        memcpy(g->wkey, w, sizeof w);
        g->have_ab = 1;
    }
    t->ab = g->ab;
    t->row = 2 * ((size_t)g->gw + 1);
    t->gx_max = (float)(g->gw - 1);
    t->gy_max = (float)(g->gh - 1);
    t->kx = (double)g->gw / base->width;
    t->ky = (double)g->gh / base->height;
    return OKP_OK;
}

void okp__k_tone_local(const okp__tone_local *t, const float pos[4], float *restrict r, float *restrict g,
                       float *restrict b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const float lum = OKP__LUMA_R * r[i] + OKP__LUMA_G * g[i] + OKP__LUMA_B * b[i];
        const float gain = okp__tone_local_gain(t, lum, pos[0] + (float)i * pos[1], pos[2] + (float)i * pos[3]);
        r[i] *= gain;
        g[i] *= gain;
        b[i] *= gain;
    }
}
