/*
 * export.c - okp_export: full-resolution develop and encode, pipeline stages 1-14 (WP-A8b).
 * docs/PIPELINE.md section 19 is the contract; this comment is the map of the code.
 *
 *   source        rows of the developed image, W0 x H0, as float RGB (sRGB-encoded, or linear
 *                 sRGB when a resize follows):
 *                   RAW / synthetic  okp_render of the scale-1 base, strip by strip, as RGB16
 *                                    (stages 1-13 exactly as the Develop view runs them: the same
 *                                    base, tile cache, kernels and geometry; 16-bit output is not
 *                                    dithered, so strips tile exactly)
 *                   TIFF             the baseline TIFF reader (decode/tiffrgb.h), EXIF
 *                                    orientation applied, converted from its ICC profile
 *   resize        when the output is smaller: separable Lanczos-3 in linear light (stream.c),
 *                 horizontal per source row, vertical over a window of rows
 *   sharpen       stage 14 on the encoded rows of the output (sharpen.c), over a window of
 *                 2 taps + 1 rows
 *   quantise      8 bit: floor(v * 255 + dither(x, y)) with the dither of stage 13 at the output
 *                 pixel's position, so an unsharpened full-size JPEG matches okp_render's RGB8 of
 *                 the same view to the 16-bit rounding; 16 bit: round(v * 65535)
 *   sink          the JPEG encoder (A8a, streaming) or the TIFF writer, with ICC and EXIF
 *
 * Every stage works on a batch of rows at a time (at most BATCH) and keeps only the window of
 * rows the next stage reads, in ring buffers indexed by absolute row number. Within a batch,
 * rows are independent and run on the context's worker pool (okp__pool_ranges). Memory is
 * therefore a few windows of output-width rows, the render strip and the tile cache of the
 * export's own scale-1 base, whose bound is lowered to what one strip of the render reads.
 */
#include "encode/okp_export.h"
#include "encode/okp_jpeg.h"
#include "encode/okp_resize.h"

#include "base/base.h"
#include "geometry/export_gpu.h"
#include "container/container.h"
#include "decode/decode.h"
#include "decode/tiffrgb.h"
#include "pipeline/stages.h"
#include "profile/profile.h"
#include "util/pool.h"

#include <math.h>
#include <pthread.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

int okp__cap_export(void)
{
    return 1;
}

#define BATCH 128u /* rows a stage handles per round */

/* ---- small helpers ---- */

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline float clamp01(float v)
{
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

/* sRGB OETF of a linear value through the table of stage 13 (pipeline/output.c does the same). */
static inline float oetf(const float *lut, float x)
{
    float u = sqrtf(clamp01(x)) * (float)OKP__OETF_LUT_N;
    int k = (int)u;
    float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

static double eotf(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

/* Linear value of every 16-bit code (and, through index * 257, of every 8-bit one). */
static float g_lin16[65536];
static pthread_once_t g_lin_once = PTHREAD_ONCE_INIT;
static void lin16_init(void)
{
    for (uint32_t i = 0; i < 65536; i++) g_lin16[i] = (float)eotf(i / 65535.0);
}

/* A ring of rows indexed by absolute row number: row r lives in slot r % cap. */
typedef struct ring {
    float   *buf;
    uint32_t cap;
    size_t   stride; /* floats per row */
} ring;

static int ring_init(ring *g, uint32_t cap, size_t floats_per_row)
{
    g->cap = cap;
    g->stride = (floats_per_row + 15u) & ~(size_t)15u;
    g->buf = okp__aligned_alloc((size_t)cap * g->stride * sizeof(float));
    return g->buf ? OKP_OK : OKP_E_NOMEM;
}

static inline float *ring_row(const ring *g, uint32_t r)
{
    return g->buf + (size_t)(r % g->cap) * g->stride;
}

/* ---- the exporter ---- */

typedef struct exporter exporter;

enum { SRC_RENDER = 1, SRC_TIFF = 2 };
enum { CONV_SRGB = 0, CONV_MATRIX = 1, CONV_GREY_TRC = 2 };

struct exporter {
    okp_image               *img;
    const okp_export_opts   *opts;
    const okp_cancel        *cancel;
    uint32_t                 threads;
    okp__pool               *pool;   /* the context's worker pool (WP-A6) */
    uint32_t                 W0, H0; /* developed (source) size */
    uint32_t                 W, H;   /* output size             */
    int                      linear; /* the source delivers linear light (a resize follows) */
    const float             *oetf_lut;

    /* source: render */
    int          src;
    okp_base    *base;
    okp_params   rparams;
    okp__plan   *plan;     /* stages 7-13 of the params, built once                       */
    okp__geom    geom;
    float       *window;   /* the base pixels one strip reads (tile-based base)           */
    size_t       window_floats;
    uint16_t    *strip;    /* BATCH rows of W0 RGB16 */
    uint32_t     strip_y0, strip_n;

    /* source: TIFF */
    okp__tiffrgb tr;
    int          conv;             /* CONV_*                                             */
    float        conv_m[3][3];     /* source linear RGB -> linear Rec.2020 (CONV_MATRIX)  */
    float       *trc[3];           /* per channel: code -> linear (CONV_MATRIX, GREY_TRC) */
    uint8_t     *bands;            /* decoded bands [band0, band0 + nband)                */
    uint32_t     band0, nband, max_bands;
    size_t       band_bytes;       /* bytes of a full band                                */
    uint8_t     *whole;            /* orientations 5-8: the whole image                   */
    uint8_t     *tile_scratch;     /* per band of the cache: okp__tiffrgb_scratch_bytes   */
    size_t       tile_scratch_bytes;

    /* resize */
    int          resize;
    okp__axis    ax, ay;
    ring         hr;       /* horizontally resized source rows, linear, W wide */
    float       *srcbuf;   /* BATCH source rows of W0 (resize only)            */

    /* sharpen */
    int          sharpen;
    okp__sharpen sh;
    ring         enc, luma, hdiff; /* encoded output rows and their luma, horizontal differences */

    /* sink */
    uint8_t     *q;        /* BATCH quantised rows */
    size_t       q_stride;
    int          bits;     /* 8 or 16 */
    okp__jpeg_enc *jenc;
    okp__tiffw  *tw;

    okp_err     *err;
    okp__export_times tm;
};

/* ---- source: render strips ---- */

/*
 * A strip is the view {0, y0 / H0, 1, n / H0} of the developed image at 1:1, rendered to RGB16.
 * Axis-aligned views (no crop angle) run here: the plan is built once, the base pixels the
 * strip reads are developed and copied on the context's threads (okp__base_read_rect), and the
 * stage 7-13 kernels run over the strip's rows in parallel, each piece with its own scratch:
 * exactly what okp_render computes for the same view (pipeline/stages.h: rows are independent;
 * base/render_tiled.c reads the same window), only not on one thread. Anything else (a crop
 * angle, a developed image wider than OKP_MAX_OUT_DIM) goes through okp_render itself.
 */
typedef struct rows_job {
    okp__render_job job;
    size_t          scratch_floats;
} rows_job;

static int rows_range(void *arg, uint32_t b, uint32_t e)
{
    const rows_job *r = arg;
    float *scratch = okp__aligned_alloc(r->scratch_floats * sizeof(float));
    if (!scratch) return OKP_E_NOMEM;
    int rc = okp__render_rows(&r->job, b, e, scratch);
    okp__aligned_free(scratch);
    return rc;
}

static int render_view(exporter *x, uint32_t y0, uint32_t n, int *done)
{
    *done = 0;
    if (!x->plan || x->W0 > OKP_MAX_OUT_DIM) return OKP_OK;
    okp_view v;
    memset(&v, 0, sizeof v);
    v.y = (double)y0 / x->H0;
    v.w = 1.0;
    v.h = (double)n / x->H0;
    v.out_w = x->W0;
    v.out_h = n;
    v.colorspace = OKP_CS_SRGB;
    okp__sampler s;
    int rc = okp__sampler_init(&s, x->base, &x->geom, &v, x->err);
    if (rc != OKP_OK) return rc;
    if (s.mode == OKP__SAMPLE_AFFINE) {
        okp__sampler_free(&s);
        return OKP_OK;
    }
    if (!x->base->px) {
        uint32_t rect[4];
        okp__sampler_footprint(&s, 0, s.out_w, 0, n, rect);
        size_t stride = ((size_t)rect[2] * 3 + 15u) & ~(size_t)15u, need = stride * rect[3] + 16;
        if (need > x->window_floats) {
            okp__aligned_free(x->window);
            x->window = okp__aligned_alloc(need * sizeof(float));
            x->window_floats = x->window ? need : 0;
            if (!x->window) rc = okp__fail(x->err, OKP_E_NOMEM, "out of memory");
        }
        if (rc == OKP_OK && rect[2] && rect[3])
            rc = okp__base_read_rect(x->base, rect[0], rect[1], rect[2], rect[3], x->window, stride, x->threads,
                                     x->cancel, x->err);
        s.px = x->window;
        s.px_stride = stride;
        s.win_x = rect[0];
        s.win_y = rect[1];
    }
    if (rc == OKP_OK) {
        rows_job r;
        r.job.k = okp__render_kernels(x->img->ctx);
        r.job.plan = x->plan;
        r.job.sampler = &s;
        r.job.fmt = OKP_PIX_RGB16;
        r.job.dst = (uint8_t *)x->strip;
        r.job.stride = (size_t)x->W0 * 6;
        r.job.cancel = x->cancel;
        r.scratch_floats = okp__render_scratch_floats(&s, x->plan);
        rc = okp__pool_ranges(x->pool, n, 4, x->threads, rows_range, &r, x->cancel);
        if (rc == OKP_E_CANCELLED) okp__fail(x->err, rc, "cancelled");
        else if (rc != OKP_OK) okp__fail(x->err, rc, "out of memory");
        else *done = 1;
    }
    okp__sampler_free(&s);
    return rc;
}

static int render_strip(exporter *x, uint32_t y0)
{
    const double t0 = now();
    const uint32_t n = x->H0 - y0 < BATCH ? x->H0 - y0 : BATCH;
    const size_t stride = (size_t)x->W0 * 6;
    int done, rc = render_view(x, y0, n, &done);
    if (rc != OKP_OK) return rc;
    for (uint32_t bx = 0; !done && bx < x->W0; bx += OKP_MAX_OUT_DIM) {
        uint32_t bw = x->W0 - bx < OKP_MAX_OUT_DIM ? x->W0 - bx : OKP_MAX_OUT_DIM;
        okp_view v;
        memset(&v, 0, sizeof v);
        v.x = (double)bx / x->W0;
        v.w = (double)bw / x->W0;
        v.y = (double)y0 / x->H0;
        v.h = (double)n / x->H0;
        v.out_w = bw;
        v.out_h = n;
        v.colorspace = OKP_CS_SRGB;
        rc = okp_render(x->base, &x->rparams, &v, OKP_PIX_RGB16, (uint8_t *)x->strip + (size_t)bx * 6, stride,
                        x->cancel, x->err);
        if (rc != OKP_OK) return rc;
    }
    x->strip_y0 = y0;
    x->strip_n = n;
    x->tm.render += now() - t0;
    return OKP_OK;
}

typedef struct conv_job {
    exporter    *x;
    uint32_t     first;    /* first row of this run                               */
    const ring  *dst;      /* destination ring, or NULL: x->srcbuf rows           */
    uint32_t     buf_y0;   /* the row x->srcbuf row 0 holds                       */
} conv_job;

static float *src_dst_row(const conv_job *j, uint32_t y)
{
    if (j->dst) return ring_row(j->dst, y);
    return j->x->srcbuf + (size_t)(y - j->buf_y0) * 3 * j->x->W0;
}

static int render_conv_range(void *arg, uint32_t b, uint32_t e)
{
    const conv_job *j = arg;
    const exporter *x = j->x;
    const size_t n = (size_t)x->W0 * 3;
    for (uint32_t y = j->first + b; y < j->first + e; y++) {
        const uint16_t *s = x->strip + (size_t)(y - x->strip_y0) * n;
        float *d = src_dst_row(j, y);
        if (x->linear)
            for (size_t i = 0; i < n; i++) d[i] = g_lin16[s[i]];
        else
            for (size_t i = 0; i < n; i++) d[i] = (float)s[i] * (1.0f / 65535.0f);
    }
    return OKP_OK;
}

/* ---- source: TIFF ---- */

/* Pointer to the first sample of output row y and the byte step from one pixel to the next,
 * with the EXIF orientation applied (docs/PIPELINE.md section 6, table of step 4). */
static const uint8_t *tiff_row(const exporter *x, uint32_t y, ptrdiff_t *step)
{
    const okp__tiffrgb *t = &x->tr;
    const size_t px = (size_t)t->spp * (t->bits / 8);
    const uint32_t o = t->orientation;
    if (o >= 5) {
        /* Transposed: output row y is a source column, output x runs along source rows. */
        uint32_t col = (o == 5 || o == 6) ? y : t->width - 1 - y;
        int rev = o == 6 || o == 7; /* output x = 0 is the last source row */
        const uint8_t *p = x->whole + (size_t)col * px + (rev ? (size_t)(t->height - 1) * t->row_bytes : 0);
        *step = rev ? -(ptrdiff_t)t->row_bytes : (ptrdiff_t)t->row_bytes;
        return p;
    }
    uint32_t sy = (o == 3 || o == 4) ? t->height - 1 - y : y;
    int mirror = o == 2 || o == 3;
    const uint8_t *row = x->bands + (size_t)(sy / t->band_h - x->band0) * x->band_bytes +
                         (size_t)(sy % t->band_h) * t->row_bytes;
    *step = mirror ? -(ptrdiff_t)px : (ptrdiff_t)px;
    return mirror ? row + (size_t)(t->width - 1) * px : row;
}

static int tiff_conv_range(void *arg, uint32_t b, uint32_t e)
{
    const conv_job *j = arg;
    const exporter *x = j->x;
    const okp__tiffrgb *t = &x->tr;
    const uint32_t W = x->W0;
    const int sixteen = t->bits == 16, grey = t->grey;
    const uint32_t maxv = sixteen ? 65535u : 255u;
    const float inv = 1.0f / (float)maxv;
    float *plane = NULL;
    if (x->conv == CONV_MATRIX) {
        plane = malloc((size_t)3 * (W + OKP__ROW_PAD) * sizeof(float));
        if (!plane) return OKP_E_NOMEM;
    }
    for (uint32_t y = j->first + b; y < j->first + e; y++) {
        ptrdiff_t step;
        const uint8_t *p = tiff_row(x, y, &step);
        float *d = src_dst_row(j, y);
        for (uint32_t i = 0; i < W; i++, p += step) {
            uint32_t s[3];
            if (sixteen) {
                uint16_t v[3];
                memcpy(v, p, grey ? 2 : 6);
                s[0] = v[0];
                s[1] = grey ? v[0] : v[1];
                s[2] = grey ? v[0] : v[2];
            } else {
                s[0] = p[0];
                s[1] = grey ? p[0] : p[1];
                s[2] = grey ? p[0] : p[2];
            }
            if (t->invert) s[0] = s[1] = s[2] = maxv - s[0];
            if (x->conv == CONV_SRGB) {
                for (int c = 0; c < 3; c++)
                    d[3 * i + c] = x->linear ? g_lin16[sixteen ? s[c] : s[c] * 257u] : (float)s[c] * inv;
            } else if (x->conv == CONV_GREY_TRC) {
                float l = x->trc[0][s[0]];
                d[3 * i] = d[3 * i + 1] = d[3 * i + 2] = x->linear ? l : oetf(x->oetf_lut, l);
            } else {
                float r = x->trc[0][s[0]], g = x->trc[1][s[1]], bl = x->trc[2][s[2]];
                const float(*m)[3] = (const float(*)[3])x->conv_m;
                plane[i] = m[0][0] * r + m[0][1] * g + m[0][2] * bl;
                plane[W + OKP__ROW_PAD + i] = m[1][0] * r + m[1][1] * g + m[1][2] * bl;
                plane[2 * (W + OKP__ROW_PAD) + i] = m[2][0] * r + m[2][1] * g + m[2][2] * bl;
            }
        }
        if (x->conv == CONV_MATRIX) {
            float *r = plane, *g = plane + W + OKP__ROW_PAD, *bl = plane + 2 * (W + OKP__ROW_PAD);
            okp__k_to_display(r, g, bl, W); /* Rec.2020 -> linear sRGB, gamut mapped (stage 13a) */
            for (uint32_t i = 0; i < W; i++) {
                d[3 * i] = x->linear ? r[i] : oetf(x->oetf_lut, r[i]);
                d[3 * i + 1] = x->linear ? g[i] : oetf(x->oetf_lut, g[i]);
                d[3 * i + 2] = x->linear ? bl[i] : oetf(x->oetf_lut, bl[i]);
            }
        }
    }
    free(plane);
    return OKP_OK;
}

typedef struct band_job {
    exporter *x;
    uint32_t  first;  /* band index of slot 0 */
    uint8_t  *dst;
    okp_err   errs[1];
    pthread_mutex_t mu;
    int       status;
} band_job;

static int band_range(void *arg, uint32_t b, uint32_t e)
{
    band_job *j = arg;
    const exporter *x = j->x;
    for (uint32_t i = b; i < e; i++) {
        okp_err err;
        uint8_t *scratch = x->tile_scratch ? x->tile_scratch + (size_t)i * x->tile_scratch_bytes : NULL;
        int rc = okp__tiffrgb_band(&x->tr, j->first + i, j->dst + (size_t)i * x->band_bytes, scratch, &err);
        if (rc != OKP_OK) {
            pthread_mutex_lock(&j->mu);
            if (j->status == OKP_OK) {
                j->status = rc;
                j->errs[0] = err;
            }
            pthread_mutex_unlock(&j->mu);
            return rc;
        }
    }
    return OKP_OK;
}

/* Decodes bands [first, first + n) into dst (consecutive band_bytes slots), in parallel. */
static int decode_bands(exporter *x, uint32_t first, uint32_t n, uint8_t *dst)
{
    const double t0 = now();
    band_job j;
    memset(&j, 0, sizeof j);
    j.x = x;
    j.first = first;
    j.dst = dst;
    pthread_mutex_init(&j.mu, NULL);
    int rc = okp__pool_ranges(x->pool, n, 1, x->threads, band_range, &j, x->cancel);
    pthread_mutex_destroy(&j.mu);
    x->tm.render += now() - t0;
    if (rc == OKP_E_CANCELLED) return okp__fail(x->err, OKP_E_CANCELLED, "cancelled");
    if (rc != OKP_OK) {
        if (x->err) *x->err = j.errs[0];
        return j.status ? j.status : rc;
    }
    return OKP_OK;
}

/* Makes sure the bands under output rows [y0, y0 + n) are decoded; returns how many of the rows
 * (from y0) the band cache now covers (at least 1). */
static int tiff_prepare(exporter *x, uint32_t y0, uint32_t n, uint32_t *covered)
{
    const okp__tiffrgb *t = &x->tr;
    if (t->orientation >= 5) {
        *covered = n;
        return OKP_OK;
    }
    const int rev = t->orientation == 3 || t->orientation == 4;
    uint32_t sy0 = rev ? t->height - 1 - y0 : y0;
    uint32_t b0 = sy0 / t->band_h;
    if (!(x->nband && b0 >= x->band0 && b0 < x->band0 + x->nband)) {
        /* Decode max_bands bands starting at b0 in the direction rows are read. */
        uint32_t first, cnt = x->max_bands;
        if (rev) {
            first = b0 + 1 >= cnt ? b0 + 1 - cnt : 0;
            cnt = b0 + 1 - first;
        } else {
            first = b0;
            if (cnt > t->nbands - b0) cnt = t->nbands - b0;
        }
        int rc = decode_bands(x, first, cnt, x->bands);
        if (rc != OKP_OK) return rc;
        x->band0 = first;
        x->nband = cnt;
    }
    /* Rows inside the cached bands. */
    uint32_t k = 0;
    while (k < n) {
        uint32_t sy = rev ? t->height - 1 - (y0 + k) : y0 + k;
        uint32_t b = sy / t->band_h;
        if (b < x->band0 || b >= x->band0 + x->nband) break;
        k++;
    }
    *covered = k ? k : 1;
    return OKP_OK;
}

/* Fills source rows [y0, y0 + n) into `dst` (a ring) or, when it is NULL, x->srcbuf. */
static int source_rows(exporter *x, uint32_t y0, uint32_t n, const ring *dst)
{
    uint32_t done = 0;
    while (done < n) {
        if (okp__cancelled(x->cancel)) return okp__fail(x->err, OKP_E_CANCELLED, "cancelled");
        const uint32_t y = y0 + done;
        uint32_t k;
        int rc;
        conv_job j = {x, y, dst, y0};
        if (x->src == SRC_RENDER) {
            if (!(y >= x->strip_y0 && y < x->strip_y0 + x->strip_n) && (rc = render_strip(x, y)) != OKP_OK) return rc;
            k = x->strip_y0 + x->strip_n - y;
            if (k > n - done) k = n - done;
            const double t0 = now();
            rc = okp__pool_ranges(x->pool, k, 8, x->threads, render_conv_range, &j, x->cancel);
            x->tm.convert += now() - t0;
        } else {
            if ((rc = tiff_prepare(x, y, n - done, &k)) != OKP_OK) return rc;
            const double t0 = now();
            rc = okp__pool_ranges(x->pool, k, 4, x->threads, tiff_conv_range, &j, x->cancel);
            x->tm.convert += now() - t0;
        }
        if (rc == OKP_E_CANCELLED) return okp__fail(x->err, rc, "cancelled");
        if (rc != OKP_OK) return okp__fail(x->err, rc, "out of memory");
        done += k;
    }
    return OKP_OK;
}

/* ---- output rows: quantise and hand to the sink ---- */

typedef struct out_job {
    exporter *x;
    uint32_t  y0;
} out_job;

static int out_range(void *arg, uint32_t b, uint32_t e)
{
    const out_job *j = arg;
    const exporter *x = j->x;
    const uint32_t W = x->W;
    float *tmp = NULL;
    const float **rows = NULL, **hrows = NULL;
    if (x->sharpen) {
        tmp = malloc((size_t)W * 3 * sizeof(float));
        rows = malloc((2 * x->sh.taps + 1) * 2 * sizeof *rows);
        if (!tmp || !rows) {
            free(tmp);
            free(rows);
            return OKP_E_NOMEM;
        }
        hrows = rows + 2 * x->sh.taps + 1;
    }
    for (uint32_t y = j->y0 + b; y < j->y0 + e; y++) {
        const float *v = ring_row(&x->enc, y);
        if (x->sharpen) {
            const int64_t t = x->sh.taps;
            for (int64_t k = -t; k <= t; k++) {
                int64_t r = (int64_t)y + k;
                if (r < 0) r = 0;
                if (r > (int64_t)x->H - 1) r = x->H - 1;
                rows[k + t] = ring_row(&x->luma, (uint32_t)r);
                hrows[k + t] = ring_row(&x->hdiff, (uint32_t)r);
            }
            okp__sharpen_row(&x->sh, rows, hrows, v, tmp, W);
            v = tmp;
        }
        uint8_t *q = x->q + (size_t)(y - j->y0) * x->q_stride;
        if (x->bits == 8) {
            for (uint32_t i = 0; i < W; i++) {
                float d = okp__dither(i, y);
                q[3 * i] = (uint8_t)(int)(clamp01(v[3 * i]) * 255.0f + d);
                q[3 * i + 1] = (uint8_t)(int)(clamp01(v[3 * i + 1]) * 255.0f + d);
                q[3 * i + 2] = (uint8_t)(int)(clamp01(v[3 * i + 2]) * 255.0f + d);
            }
        } else {
            uint16_t *q16 = (uint16_t *)(void *)q;
            for (size_t i = 0; i < (size_t)W * 3; i++) q16[i] = (uint16_t)(int)(clamp01(v[i]) * 65535.0f + 0.5f);
        }
    }
    free(tmp);
    free(rows);
    return OKP_OK;
}

static int emit(exporter *x, uint32_t y0, uint32_t n)
{
    out_job j = {x, y0};
    double t0 = now();
    int rc = okp__pool_ranges(x->pool, n, 4, x->threads, out_range, &j, x->cancel);
    double t1 = now();
    x->tm.output += t1 - t0;
    if (rc == OKP_E_CANCELLED) return okp__fail(x->err, rc, "cancelled");
    if (rc != OKP_OK) return okp__fail(x->err, rc, "out of memory");
    if (x->jenc) rc = okp__jpeg_enc_rows(x->jenc, x->q, x->q_stride, OKP_PIX_RGB8, n, x->err);
    else rc = okp__tiffw_rows(x->tw, x->q, x->q_stride, n, x->err);
    x->tm.encode += now() - t1;
    return rc;
}

/* Luma and horizontal differences of new encoded rows (sharpening only). */
typedef struct luma_job {
    exporter *x;
    uint32_t  y0;
} luma_job;

static int luma_range(void *arg, uint32_t b, uint32_t e)
{
    const luma_job *j = arg;
    const exporter *x = j->x;
    for (uint32_t y = j->y0 + b; y < j->y0 + e; y++) {
        float *l = ring_row(&x->luma, y);
        okp__sharpen_luma(ring_row(&x->enc, y), l, x->W);
        okp__sharpen_hdiff(&x->sh, l, ring_row(&x->hdiff, y), x->W);
    }
    return OKP_OK;
}

static int encoded_ready(exporter *x, uint32_t y0, uint32_t n)
{
    if (!x->sharpen) return OKP_OK;
    luma_job j = {x, y0};
    const double t0 = now();
    int rc = okp__pool_ranges(x->pool, n, 4, x->threads, luma_range, &j, x->cancel);
    x->tm.sharpen += now() - t0;
    return rc == OKP_OK ? OKP_OK : okp__fail(x->err, rc, "cancelled");
}

/* ---- resize ---- */

typedef struct hjob {
    exporter *x;
    uint32_t  y0; /* source row of srcbuf row 0 */
} hjob;

static int h_range(void *arg, uint32_t b, uint32_t e)
{
    const hjob *j = arg;
    const exporter *x = j->x;
    for (uint32_t i = b; i < e; i++)
        okp__axis_row(&x->ax, x->srcbuf + (size_t)i * 3 * x->W0, ring_row(&x->hr, j->y0 + i));
    return OKP_OK;
}

typedef struct vjob {
    exporter *x;
    uint32_t  y0; /* first output row */
} vjob;

static int v_range(void *arg, uint32_t b, uint32_t e)
{
    const vjob *j = arg;
    const exporter *x = j->x;
    const size_t n = (size_t)x->W * 3;
    for (uint32_t y = j->y0 + b; y < j->y0 + e; y++) {
        float *d = ring_row(&x->enc, y);
        const float *w = x->ay.w + (size_t)y * x->ay.span;
        const uint32_t s0 = x->ay.start[y], cnt = x->ay.count[y];
        const float *r0 = ring_row(&x->hr, s0);
        for (size_t i = 0; i < n; i++) d[i] = w[0] * r0[i];
        for (uint32_t k = 1; k < cnt; k++) {
            const float *r = ring_row(&x->hr, s0 + k);
            const float wk = w[k];
            for (size_t i = 0; i < n; i++) d[i] += wk * r[i];
        }
        for (size_t i = 0; i < n; i++) d[i] = oetf(x->oetf_lut, d[i]);
    }
    return OKP_OK;
}

/* ---- the driver ---- */

static int run(exporter *x)
{
    const uint32_t t = x->sharpen ? x->sh.taps : 0;
    uint32_t next_src = 0, next_enc = 0, next_out = 0;
    while (next_out < x->H) {
        if (okp__cancelled(x->cancel)) return okp__fail(x->err, OKP_E_CANCELLED, "cancelled");
        /* 1. Output rows whose sharpening window is complete. */
        uint32_t ready = next_enc == x->H ? x->H : (next_enc > t ? next_enc - t : 0);
        if (ready > next_out) {
            uint32_t n = ready - next_out < BATCH ? ready - next_out : BATCH;
            int rc = emit(x, next_out, n);
            if (rc != OKP_OK) return rc;
            next_out += n;
            continue;
        }
        /* Room in the encoded ring: rows from next_out - t on are still read. */
        uint32_t keep_from = next_out > t ? next_out - t : 0;
        uint32_t room = x->enc.cap - (next_enc - keep_from);
        if (!x->resize) {
            uint32_t n = x->H - next_enc;
            if (n > BATCH) n = BATCH;
            if (n > room) n = room;
            if (n == 0) return okp__fail(x->err, OKP_E_INTERNAL, "export: encoded ring is full");
            int rc = source_rows(x, next_enc, n, &x->enc);
            if (rc == OKP_OK) rc = encoded_ready(x, next_enc, n);
            if (rc != OKP_OK) return rc;
            next_enc += n;
            continue;
        }
        /* 2. Resize: output rows whose vertical window is complete. */
        uint32_t n = 0;
        while (next_enc + n < x->H && n < BATCH && n < room &&
               x->ay.start[next_enc + n] + x->ay.count[next_enc + n] <= next_src)
            n++;
        if (n > 0) {
            vjob j = {x, next_enc};
            const double t0 = now();
            int rc = okp__pool_ranges(x->pool, n, 2, x->threads, v_range, &j, x->cancel);
            x->tm.resize += now() - t0;
            if (rc != OKP_OK) return okp__fail(x->err, rc, "cancelled");
            if ((rc = encoded_ready(x, next_enc, n)) != OKP_OK) return rc;
            next_enc += n;
            continue;
        }
        /* 3. More source rows, horizontally resized into the window. */
        uint32_t hr_keep = next_enc < x->H ? x->ay.start[next_enc] : next_src;
        uint32_t hroom = x->hr.cap - (next_src - hr_keep);
        uint32_t m = x->H0 - next_src;
        if (m > BATCH) m = BATCH;
        if (m > hroom) m = hroom;
        if (m == 0) return okp__fail(x->err, OKP_E_INTERNAL, "export: resize window is full");
        int rc = source_rows(x, next_src, m, NULL);
        if (rc != OKP_OK) return rc;
        hjob hj = {x, next_src};
        const double t0 = now();
        rc = okp__pool_ranges(x->pool, m, 2, x->threads, h_range, &hj, x->cancel);
        x->tm.resize += now() - t0;
        if (rc != OKP_OK) return okp__fail(x->err, rc, "cancelled");
        next_src += m;
    }
    return OKP_OK;
}

/* ---- setting up ---- */

static int check_opts(const okp_params *params, const okp_export_opts *o, okp_err *err)
{
    if (o->format < OKP_EXPORT_JPEG || o->format > OKP_EXPORT_TIFF16)
        return okp__fail(err, OKP_E_INVALID, "okp_export: unknown format %u", (unsigned)o->format);
    if (o->jpeg_quality < 0 || o->jpeg_quality > 100)
        return okp__fail(err, OKP_E_INVALID, "okp_export: JPEG quality %d is outside 0..100", (int)o->jpeg_quality);
    if (o->jpeg_subsampling > OKP_SS_420)
        return okp__fail(err, OKP_E_INVALID, "okp_export: unknown subsampling %u", (unsigned)o->jpeg_subsampling);
    if (o->flags & ~(uint32_t)(OKP_EXPORT_NO_EXIF | OKP_EXPORT_NO_GPS | OKP_EXPORT_NO_ICC | OKP_EXPORT_NO_SHARPEN | OKP_EXPORT_NO_GPU))
        return okp__fail(err, OKP_E_INVALID, "okp_export: unknown flag 0x%x", (unsigned)o->flags);
    if (o->colorspace == OKP_CS_DISPLAY_P3)
        return okp__fail(err, OKP_E_UNSUPPORTED, "okp_export: Display P3 output is not available yet");
    if (o->colorspace != OKP_CS_SRGB) return okp__fail(err, OKP_E_INVALID, "okp_export: unknown colour space %u", (unsigned)o->colorspace);
    if (!(params->sharpen_amount >= 0.0f && params->sharpen_amount <= 150.0f))
        return okp__fail_field(err, OKP_E_PARAMS, "sharpen.amount", "sharpen.amount must be 0 to 150");
    if (!(params->sharpen_radius >= 0.5f && params->sharpen_radius <= 3.0f))
        return okp__fail_field(err, OKP_E_PARAMS, "sharpen.radius", "sharpen.radius must be 0.5 to 3");
    return OKP_OK;
}

/* The tile cache of the export's own base holds what one strip of the render reads, not the
 * interactive bound: a little over two rows of tiles across the base (columns when the
 * developed image is turned a quarter, both with a crop angle), plus the scale-8 overview. */
static void limit_cache(exporter *x, const okp_params *p)
{
    okp__tiles *t = x->base->tiles;
    if (!t) return;
    const uint64_t tile = (uint64_t)OKP__TILE * OKP__TILE * 3 * sizeof(float);
    const int quarter = ((x->img->orientation >= 5) != (p->rotate == 90 || p->rotate == 270));
    uint64_t tiles = quarter ? t->ny : t->nx;
    if (p->crop_angle != 0.0f) tiles = (uint64_t)t->nx + t->ny;
    uint64_t want = 3 * tiles * tile + (uint64_t)t->width * t->height / 64 * 3 * sizeof(float) + 4 * tile;
    pthread_mutex_lock(&t->mu);
    if (want < t->st.limit) t->st.limit = want;
    pthread_mutex_unlock(&t->mu);
}

static int setup_tiff(exporter *x, okp_err *err)
{
    int rc = okp__tiffrgb_open(&x->tr, x->img, err);
    if (rc != OKP_OK) return rc;
    okp__tiffrgb *t = &x->tr;
    const int transposed = t->orientation >= 5;
    x->W0 = transposed ? t->height : t->width;
    x->H0 = transposed ? t->width : t->height;
    x->band_bytes = t->row_bytes * t->band_h;
    if (transposed) {
        /* Rows of the output are columns of the file: decode it whole (bounded). */
        if ((uint64_t)t->row_bytes * t->height > ((uint64_t)1 << 30))
            return okp__fail(err, OKP_E_LIMIT, "TIFF: a turned image larger than 1 GiB is not read");
        x->whole = malloc(t->row_bytes * t->height);
        x->tile_scratch_bytes = okp__tiffrgb_scratch_bytes(t);
        if (x->tile_scratch_bytes) x->tile_scratch = malloc(x->tile_scratch_bytes * t->nbands);
        if (!x->whole || (x->tile_scratch_bytes && !x->tile_scratch)) return okp__fail(err, OKP_E_NOMEM, "out of memory");
        x->err = err;
        rc = decode_bands(x, 0, t->nbands, x->whole);
        free(x->tile_scratch);
        x->tile_scratch = NULL;
        if (rc != OKP_OK) return rc;
    } else {
        /* A cache of a few bands: enough for every thread, at most 64 MiB (at least one band). */
        uint64_t mb = ((uint64_t)64 << 20) / x->band_bytes;
        uint32_t nb = x->threads * 2 > 8 ? x->threads * 2 : 8;
        if (mb < nb) nb = mb ? (uint32_t)mb : 1;
        if (nb > t->nbands) nb = t->nbands;
        x->max_bands = nb;
        x->bands = malloc(x->band_bytes * nb);
        x->tile_scratch_bytes = okp__tiffrgb_scratch_bytes(t);
        if (x->tile_scratch_bytes) x->tile_scratch = malloc(x->tile_scratch_bytes * nb);
        if (!x->bands || (x->tile_scratch_bytes && !x->tile_scratch)) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    /* Colour: the embedded profile when it is a matrix / TRC one that is not sRGB anyway. */
    okp__icc_info info;
    x->conv = CONV_SRGB;
    if (t->icc && okp__icc_parse(t->icc, t->icc_len, &info) == 0) {
        if (info.kind == OKP__ICC_RGB && !t->grey && !okp__icc_is_srgb(&info)) {
            double to_work[9], m[9];
            okp__xyz_d50_to_work(to_work);
            okp__m3_mul(to_work, info.colorant, m);
            for (int i = 0; i < 9; i++) x->conv_m[i / 3][i % 3] = (float)m[i];
            x->conv = CONV_MATRIX;
        } else if (info.kind == OKP__ICC_GREY && t->grey) {
            x->conv = CONV_GREY_TRC;
        }
    }
    if (x->conv != CONV_SRGB) {
        const uint32_t n = t->bits == 16 ? 65536u : 256u;
        for (int c = 0; c < (x->conv == CONV_MATRIX ? 3 : 1); c++) {
            x->trc[c] = malloc(n * sizeof(float));
            if (!x->trc[c]) return okp__fail(err, OKP_E_NOMEM, "out of memory");
            for (uint32_t i = 0; i < n; i++) x->trc[c][i] = (float)okp__icc_curve_eval(&info.trc[c], (double)i / (n - 1));
        }
    }
    x->src = SRC_TIFF;
    return OKP_OK;
}

static int setup_render(exporter *x, const okp_params *params, okp_err *err)
{
    int rc = okp_base_build(x->img, 1, okp_params_lens_flags(params), x->cancel, &x->base, err);
    if (rc != OKP_OK) return rc;
    if ((rc = okp_render_size(x->base, params, 0, &x->W0, &x->H0, err)) != OKP_OK) return rc;
    x->rparams = *params;
    x->rparams.sharpen_amount = 0.0f; /* stage 14 is the exporter's, never the render's */
    limit_cache(x, params);
    if ((rc = okp__geom_init(&x->geom, x->base->width, x->base->height, x->img->orientation, params, 0, err)) != OKP_OK)
        return rc;
    x->plan = okp__aligned_alloc(sizeof *x->plan);
    if (!x->plan) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    if ((rc = okp__plan_build_cancel(x->plan, x->base, &x->rparams, x->cancel, err)) != OKP_OK) return rc;
    x->strip = okp__aligned_alloc((size_t)x->W0 * BATCH * 6);
    if (!x->strip) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    x->strip_n = 0;
    x->src = SRC_RENDER;
    return OKP_OK;
}

static void teardown(exporter *x)
{
    okp__jpeg_enc_free(x->jenc);
    okp__tiffw_free(x->tw);
    okp__aligned_free(x->q);
    okp__aligned_free(x->enc.buf);
    okp__aligned_free(x->luma.buf);
    okp__aligned_free(x->hdiff.buf);
    okp__aligned_free(x->hr.buf);
    okp__aligned_free(x->srcbuf);
    okp__axis_free(&x->ax);
    okp__axis_free(&x->ay);
    okp__aligned_free(x->strip);
    okp__aligned_free(x->window);
    okp__plan_free(x->plan);
    okp__aligned_free(x->plan);
    okp_base_free(x->base);
    for (int c = 0; c < 3; c++) free(x->trc[c]);
    free(x->bands);
    free(x->whole);
    free(x->tile_scratch);
    okp__tiffrgb_free(&x->tr);
}

static int open_sink(exporter *x, const okp_params *params, okp_write_fn write, void *user, okp_err *err)
{
    const okp_export_opts *o = x->opts;
    size_t icc_len = 0;
    const uint8_t *icc = (o->flags & OKP_EXPORT_NO_ICC) ? NULL : okp__icc_profile(o->colorspace, &icc_len);
    okp__ifdset meta;
    int have_meta = 0, rc = OKP_OK;
    (void)params;
    if (!(o->flags & OKP_EXPORT_NO_EXIF)) {
        uint32_t f = (o->format == OKP_EXPORT_JPEG ? OKP__EXIF_JPEG : 0) | ((o->flags & OKP_EXPORT_NO_GPS) ? OKP__EXIF_NO_GPS : 0);
        rc = okp__exif_collect(x->img, x->W, x->H, f, &meta);
        have_meta = 1;
        if (rc != OKP_OK) {
            okp__ifdset_free(&meta);
            return okp__fail(err, rc, "out of memory");
        }
    }
    if (o->format == OKP_EXPORT_JPEG) {
        okp_buf exif = OKP_BUF_INIT;
        if (have_meta && (rc = okp__exif_blob(&meta, &exif)) != OKP_OK) okp__fail(err, rc, "the EXIF block does not fit");
        if (rc == OKP_OK) {
            okp__jpeg_cfg cfg;
            okp__jpeg_cfg_init(&cfg);
            cfg.quality = o->jpeg_quality;
            cfg.subsampling = o->jpeg_subsampling;
            cfg.icc = icc;
            cfg.icc_len = icc ? icc_len : 0;
            cfg.exif = have_meta ? exif.data : NULL;
            cfg.exif_len = have_meta ? exif.len : 0;
            cfg.cancel = x->cancel;
            cfg.threads = x->threads;
            rc = okp__jpeg_enc_new(&cfg, x->W, x->H, write, user, &x->jenc, err);
        }
        okp_buf_free(&exif);
        x->bits = 8;
    } else {
        x->bits = o->format == OKP_EXPORT_TIFF16 ? 16 : 8;
        rc = okp__tiffw_new(x->W, x->H, (uint32_t)x->bits, have_meta ? &meta : NULL, icc, icc ? icc_len : 0, write, user,
                            &x->tw, err);
    }
    if (have_meta) okp__ifdset_free(&meta);
    return rc;
}

int okp_export(okp_image *img, const okp_params *params, const okp_export_opts *opts, okp_write_fn write, void *user,
               okp_err *err)
{
    return okp__export_ex(img, params, opts, write, user, NULL, err);
}

int okp_export_report(okp_image *img, const okp_params *params, const okp_export_opts *opts,
                      okp_write_fn write, void *user, uint32_t *gpu_tiles, okp_err *err)
{
    okp__export_times times = {0};
    int rc = okp__export_ex(img, params, opts, write, user, &times, err);
    if (gpu_tiles) *gpu_tiles = rc == OKP_OK ? times.gpu_tiles : 0;
    return rc;
}

int okp__export_ex(okp_image *img, const okp_params *params, const okp_export_opts *opts, okp_write_fn write,
                   void *user, okp__export_times *times, okp_err *err)
{
    const double t_start = now();
    okp__err_clear(err);
    if (!img || !params || !opts || !write) return okp__fail(err, OKP_E_INVALID, "okp_export: NULL argument");
    int rc = check_opts(params, opts, err);
    if (rc != OKP_OK) return rc;
    if (okp__cancelled(opts->cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
    pthread_once(&g_lin_once, lin16_init);

    exporter *x = calloc(1, sizeof *x);
    if (!x) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    x->img = img;
    x->opts = opts;
    x->cancel = opts->cancel;
    x->err = err;
    x->threads = okp__ctx_threads(img->ctx);
    x->pool = okp__ctx_pool(img->ctx);
    x->oetf_lut = okp__cs()->oetf;

    const okp__container *ct = okp__image_container(img);
    if (ct && ct->format == OKP__FMT_TIFF && !ct->raw.present) rc = setup_tiff(x, err);
    else rc = setup_render(x, params, err);

    if (rc == OKP_OK) {
        okp__fit_size(x->W0, x->H0, opts->max_width, opts->max_height, &x->W, &x->H);
        if (opts->format == OKP_EXPORT_JPEG && (x->W > 65535 || x->H > 65535))
            rc = okp__fail(err, OKP_E_LIMIT, "a JPEG cannot be %ux%u pixels", (unsigned)x->W, (unsigned)x->H);
    }
    okp__lens *lens = x->base && x->base->tiles ? x->base->tiles->dv.lc : NULL;
    if (rc == OKP_OK && lens && opts->format == OKP_EXPORT_JPEG && !(opts->flags & OKP_EXPORT_NO_GPU) &&
        (uint64_t)x->W0 * x->H0 >= 4000000)
        lens->gpu = okp__gpu_new(lens, x->threads);
    if (rc == OKP_OK) {
        x->resize = x->W != x->W0 || x->H != x->H0;
        x->linear = x->resize;
        /* TIFF sources: stage 14 applies to them as to any export (params come from the caller). */
        x->sharpen = !(opts->flags & OKP_EXPORT_NO_SHARPEN) &&
                     okp__sharpen_init(&x->sh, params->sharpen_amount, params->sharpen_radius);
        const uint32_t t = x->sharpen ? x->sh.taps : 0;
        if (ring_init(&x->enc, 2 * t + BATCH + 2, (size_t)x->W * 3) != OKP_OK) rc = OKP_E_NOMEM;
        if (rc == OKP_OK && x->sharpen &&
            (ring_init(&x->luma, x->enc.cap, x->W) != OKP_OK || ring_init(&x->hdiff, x->enc.cap, x->W) != OKP_OK))
            rc = OKP_E_NOMEM;
        if (rc == OKP_OK && x->resize) {
            if (okp__axis_init(&x->ax, x->W0, x->W) != OKP_OK || okp__axis_init(&x->ay, x->H0, x->H) != OKP_OK ||
                ring_init(&x->hr, x->ay.span + BATCH + 2, (size_t)x->W * 3) != OKP_OK)
                rc = OKP_E_NOMEM;
            if (rc == OKP_OK && !(x->srcbuf = okp__aligned_alloc((size_t)BATCH * 3 * x->W0 * sizeof(float))))
                rc = OKP_E_NOMEM;
        }
        x->q_stride = (size_t)x->W * 3 * 2;
        if (rc == OKP_OK && !(x->q = okp__aligned_alloc(x->q_stride * BATCH))) rc = OKP_E_NOMEM;
        if (rc != OKP_OK) okp__fail(err, rc, "out of memory");
    }
    if (rc == OKP_OK) rc = open_sink(x, params, write, user, err);
    x->tm.setup = now() - t_start - x->tm.render;
    if (rc == OKP_OK) rc = run(x);
    double t_fin = now();
    if (rc == OKP_OK) rc = x->jenc ? okp__jpeg_enc_finish(x->jenc, err) : okp__tiffw_finish(x->tw, err);
    x->tm.encode += now() - t_fin;
    if (lens) x->tm.gpu_tiles = okp__gpu_tiles(lens->gpu);
    teardown(x);
    x->tm.total = now() - t_start;
    x->tm.width = x->W;
    x->tm.height = x->H;
    x->tm.threads = x->threads;
    if (times) *times = x->tm;
    free(x);
    return rc;
}
