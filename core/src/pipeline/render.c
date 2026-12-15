/*
 * render.c - okp_render, okp_render_size and okp_histogram: pipeline stages 7-13.
 *
 * This file is the driver only. The maths of each stage lives in its own file (wb.c, tone.c,
 * curves.c, colour.c, resample.c, output.c); pipeline/stages.h describes how they fit together
 * and where the kernel boundary for SIMD and threading (WP-A6) is. The argument checks at the top
 * of the public functions are part of the contract (core/tests/test_api.c, test_render.c).
 */
#include "pipeline/stages.h"
#include "simd/okp_simd.h"
#include "util/pool.h"

#include <stdlib.h>
#include <string.h>

int okp__cap_render(void)
{
    return 1;
}

const okp__kernels okp__kernels_scalar = {
    okp__k_resample,       okp__k_matrix, okp__k_tone,       okp__k_curve,   okp__k_clamp01,
    okp__k_channel_curves, okp__k_colour, okp__k_to_display, okp__k_encode8, okp__k_encode16,
    okp__k_tone_local,     okp__k_dehaze, okp__k_presence,
};

const okp__kernels *okp__render_kernels_isa(int isa)
{
    if (isa == OKP__ISA_SCALAR) return &okp__kernels_scalar;
    if (!okp__simd_isa_available((okp__isa)isa)) return NULL;
#if defined(__x86_64__) || defined(_M_X64)
    if (isa == OKP__ISA_AVX2) return &okp__kernels_avx2;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    if (isa == OKP__ISA_NEON) return &okp__kernels_neon;
#endif
    return NULL;
}

const okp__kernels *okp__render_kernels(const okp_ctx *ctx)
{
    /* okp__simd_isa() is the CPU's best set unless OKPHOTOS_SIMD=scalar forces the reference
     * for the whole process (simd/okp_simd.h); OKP_CTX_NO_SIMD does it for one context. */
    if (ctx && (ctx->opts.flags & OKP_CTX_NO_SIMD)) return &okp__kernels_scalar;
    const okp__kernels *k = okp__render_kernels_isa(okp__simd_isa());
    return k ? k : &okp__kernels_scalar;
}

static size_t row_floats(uint32_t out_w)
{
    /* One planar row, padded for kernels that overrun (OKP__ROW_PAD), a whole number of 64-byte
     * lines so the three rows of a strip all start aligned. */
    return (((size_t)out_w + OKP__ROW_PAD) + 15u) & ~(size_t)15u;
}

size_t okp__render_scratch_floats(const okp__sampler *s, const okp__plan *plan)
{
    const size_t len = row_floats(s->out_w);
    const size_t tmp = (s->tmp_floats + 15u) & ~(size_t)15u;
    size_t layer_rows = 0;
    if (plan && plan->layers) layer_rows = okp__layers_needs_ref_luma(plan->layers) ? 6u : 5u;
    return 3 * len + tmp + layer_rows * len;
}

int okp__render_rows(const okp__render_job *job, uint32_t y0, uint32_t y1, float *scratch)
{
    const okp__kernels *k = job->k;
    const okp__plan *plan = job->plan;
    const okp__sampler *s = job->sampler;
    const size_t n = s->out_w, len = row_floats(s->out_w);
    const size_t tmp_aligned = (s->tmp_floats + 15u) & ~(size_t)15u;
    float *r = scratch, *g = scratch + len, *b = scratch + 2 * len, *tmp = scratch + 3 * len;
    float *layer_scratch = plan->layers ? tmp + tmp_aligned : NULL;
    const int sixteen = job->fmt == OKP_PIX_RGBA16 || job->fmt == OKP_PIX_RGB16;
    const int channels = job->fmt == OKP_PIX_RGBA8 || job->fmt == OKP_PIX_RGBA16 ? 4 : 3;

    for (uint32_t oy = y0; oy < y1; oy++) {
        /* A row costs well under a millisecond, so one check per row meets the 10 ms target. */
        if (okp__cancelled(job->cancel)) return OKP_E_CANCELLED;
        k->resample(s, oy, r, g, b, tmp);
        if (plan->stages & OKP__ST_MATRIX) k->matrix(plan->matrix, r, g, b, n);
        uint32_t in_lo = 0, in_hi = (uint32_t)n;
        int have_in = 1;
        if (plan->stages & (OKP__ST_DEHAZE | OKP__ST_PRESENCE)) have_in = okp__row_in_base(s, oy, &in_lo, &in_hi);
        if ((plan->stages & OKP__ST_DEHAZE) && have_in) {
            float pos[4];
            okp__grid_pos(plan->dehaze.kx, plan->dehaze.ky, s, in_lo, oy, pos);
            k->dehaze(&plan->dehaze, pos, NULL, r + in_lo, g + in_lo, b + in_lo, (size_t)(in_hi - in_lo));
        }
        if (plan->stages & OKP__ST_TONE_LOCAL) {
            float pos[4];
            okp__tone_local_pos(&plan->tone_local, s, oy, pos);
            k->tone_local(&plan->tone_local, pos, r, g, b, n);
        }
        if (plan->stages & OKP__ST_TONE) k->tone(&plan->tone, r, g, b, n);
        if (plan->stages & OKP__ST_CURVE) k->curve(&plan->curve, r, g, b, n);
        else k->clamp01(r, g, b, n);
        if ((plan->stages & OKP__ST_PRESENCE) && have_in) {
            float tpos[4], cpos[4];
            okp__grid_pos(plan->presence.tkx, plan->presence.tky, s, in_lo, oy, tpos);
            okp__grid_pos(plan->presence.ckx, plan->presence.cky, s, in_lo, oy, cpos);
            k->presence(&plan->presence, tpos, cpos, NULL, r + in_lo, g + in_lo, b + in_lo, (size_t)(in_hi - in_lo));
        }
        if (plan->stages & OKP__ST_CHANNEL_CURVES) {
            /* curve.r / g / b act on sRGB-primaries channels (curves.c): there and back. */
            k->to_display(r, g, b, n);
            k->channel_curves(&plan->channel_curves, r, g, b, n);
            k->matrix(okp__srgb_to_rec2020, r, g, b, n);
        }
        if (plan->stages & OKP__ST_COLOUR) k->colour(&plan->colour, r, g, b, n);
        if (plan->layers) okp__layers_apply_row(k, plan->layers, s, oy, r, g, b, layer_scratch, len);
        k->to_display(r, g, b, n);
        uint8_t *dst = job->dst + (size_t)oy * job->stride;
        if (sixteen) k->encode16(r, g, b, n, channels, dst);
        else k->encode8(r, g, b, n, 0, oy, channels, dst);
    }
    return OKP_OK;
}

/* ---- rows on the worker pool (WP-A6) ---- */

/* Pixels below which a render runs on the calling thread alone: waking workers costs more
 * than it saves for a thumbnail-sized strip. */
#define MT_MIN_PIXELS 16384u

typedef struct rows_mt {
    const okp__render_job *job;
    uint32_t               y0;      /* piece i covers rows y0 + [begin, end) */
    float                **scratch; /* per slot; [0] may be the caller's */
    size_t                 floats;
} rows_mt;

static int rows_piece(void *arg, uint32_t begin, uint32_t end, uint32_t slot)
{
    rows_mt *m = arg;
    if (!m->scratch[slot]) {
        /* Each slot is used by one thread at a time, so this needs no lock. */
        m->scratch[slot] = okp__aligned_alloc(m->floats * sizeof(float));
        if (!m->scratch[slot]) return OKP_E_NOMEM;
    }
    return okp__render_rows(m->job, m->y0 + begin, m->y0 + end, m->scratch[slot]);
}

int okp__render_rows_mt(const okp__render_job *job, uint32_t y0, uint32_t y1, const okp_ctx *ctx, float *scratch0,
                        okp_err *err)
{
    if (y1 <= y0) return OKP_OK;
    const uint32_t rows = y1 - y0;
    uint32_t threads = okp__ctx_threads(ctx);
    if ((uint64_t)rows * job->sampler->out_w < MT_MIN_PIXELS) threads = 1;
    /* About four strips per thread, so that slower cores (and other work on the machine) even
     * out; a strip of a 2048 px frame is then 10-20 rows, well under a millisecond. */
    uint32_t grain = (uint32_t)(((uint64_t)rows + 4u * threads - 1) / (4u * threads));
    if (grain < 1) grain = 1;
    if (grain > 64) grain = 64;
    okp__pool *pool = okp__ctx_pool(ctx);
    const uint32_t slots = okp__pool_slots(pool, rows, grain, threads);
    float *local[64] = {0};
    float **scratch = slots <= 64 ? local : calloc(slots, sizeof *scratch);
    if (!scratch) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    scratch[0] = scratch0;
    rows_mt m = {job, y0, scratch, okp__render_scratch_floats(job->sampler, job->plan)};
    int rc = okp__pool_run(pool, rows, grain, threads, rows_piece, &m, job->cancel);
    for (uint32_t i = 1; i < slots; i++) okp__aligned_free(scratch[i]);
    if (!scratch0) okp__aligned_free(scratch[0]);
    if (scratch != local) free(scratch);
    if (rc == OKP_E_CANCELLED) return okp__fail(err, rc, "cancelled");
    if (rc == OKP_E_NOMEM) return okp__fail(err, rc, "out of memory for render scratch");
    if (rc != OKP_OK) return okp__fail(err, rc, "render failed");
    return OKP_OK;
}

static int check_view(const okp_view *view, okp_err *err)
{
    if (!(view->w > 0.0) || !(view->h > 0.0) || !(view->x >= -1e-6) || !(view->y >= -1e-6) ||
        !(view->x + view->w <= 1.0 + 1e-6) || !(view->y + view->h <= 1.0 + 1e-6))
        return okp__fail(err, OKP_E_INVALID, "okp_render: view rectangle is outside the image");
    if (view->out_w < 1 || view->out_h < 1 || view->out_w > OKP_MAX_OUT_DIM || view->out_h > OKP_MAX_OUT_DIM)
        return okp__fail(err, OKP_E_INVALID, "okp_render: output size %ux%u is outside 1..%u",
                         (unsigned)view->out_w, (unsigned)view->out_h, OKP_MAX_OUT_DIM);
    if (view->flags & ~(uint32_t)OKP_VIEW_NO_CROP) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown view flag");
    if (view->colorspace == OKP_CS_DISPLAY_P3)
        return okp__fail(err, OKP_E_UNSUPPORTED, "okp_render: Display P3 output is not available yet");
    if (view->colorspace != OKP_CS_SRGB) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown colour space");
    return OKP_OK;
}

int okp_render_size(const okp_base *base, const okp_params *params, uint32_t view_flags, uint32_t *w,
                    uint32_t *h, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !w || !h) return okp__fail(err, OKP_E_INVALID, "okp_render_size: NULL argument");
    okp__geom g;
    int rc = okp__geom_init(&g, base->width, base->height, base->img->orientation, params, view_flags, err);
    if (rc != OKP_OK) return rc;
    *w = g.dev_w;
    *h = g.dev_h;
    return OKP_OK;
}

int okp_render(okp_base *base, const okp_params *params, const okp_view *view, okp_pixfmt fmt,
               uint8_t *dst, size_t stride, const okp_cancel *cancel, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !view || !dst) return okp__fail(err, OKP_E_INVALID, "okp_render: NULL argument");
    size_t bpp = okp_pixfmt_bytes(fmt);
    if (bpp == 0) return okp__fail(err, OKP_E_INVALID, "okp_render: unknown pixel format %d", (int)fmt);
    int rc = check_view(view, err);
    if (rc != OKP_OK) return rc;
    if (stride < (size_t)view->out_w * bpp)
        return okp__fail(err, OKP_E_INVALID, "okp_render: stride %zu is smaller than a row (%zu bytes)", stride,
                         (size_t)view->out_w * bpp);
    okp__geom g;
    rc = okp__geom_init(&g, base->width, base->height, base->img->orientation, params, view->flags, err);
    if (rc != OKP_OK) return rc;
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");

    /* Per-render scratch: the plan, then one strip's rows once the sampler says how many. */
    okp__plan *plan = okp__aligned_alloc(sizeof *plan);
    if (!plan) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    float *scratch = NULL;
    okp__sampler sampler;
    memset(&sampler, 0, sizeof sampler);

    rc = okp__plan_build_cancel(plan, base, params, cancel, err);
    if (rc == OKP_OK) rc = okp__sampler_init(&sampler, base, &g, view, err);
    if (rc == OKP_OK) {
        scratch = okp__aligned_alloc(okp__render_scratch_floats(&sampler, plan) * sizeof(float));
        if (!scratch) rc = okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    if (rc == OKP_OK) {
        okp__render_job job;
        job.k = okp__render_kernels(base->img->ctx);
        job.plan = plan;
        job.sampler = &sampler;
        job.fmt = fmt;
        job.dst = dst;
        job.stride = stride;
        job.cancel = cancel;
        if (base->px) {
            /* Strips of rows on the context's worker pool, one scratch block per thread. */
            rc = okp__render_rows_mt(&job, 0, view->out_h, base->img->ctx, scratch, err);
        } else {
            /* A tile-based base (scale 1 of a file, WP-A4): strip by strip from windows of it. */
            rc = okp__render_tiled(&job, view->out_h, scratch, err);
        }
    }
    okp__aligned_free(scratch);
    okp__sampler_free(&sampler);
    okp__plan_free(plan);
    okp__aligned_free(plan);
    return rc;
}

int okp_histogram(okp_base *base, const okp_params *params, uint32_t hist[4][256], okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !hist) return okp__fail(err, OKP_E_INVALID, "okp_histogram: NULL argument");
    uint32_t w, h;
    int rc = okp_render_size(base, params, 0, &w, &h, err);
    if (rc != OKP_OK) return rc;
    /* Reduce so that the long edge is at most 1024 pixels. */
    uint32_t longest = w > h ? w : h;
    if (longest > 1024) {
        w = (uint32_t)((uint64_t)w * 1024 / longest);
        h = (uint32_t)((uint64_t)h * 1024 / longest);
        if (w == 0) w = 1;
        if (h == 0) h = 1;
    }
    size_t stride = (size_t)w * 4;
    uint8_t *px = okp_pixels_alloc(stride * h);
    if (!px) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    okp_view view = {0.0, 0.0, 1.0, 1.0, w, h, 0, OKP_CS_SRGB};
    rc = okp_render(base, params, &view, OKP_PIX_RGBA8, px, stride, NULL, err);
    if (rc == OKP_OK) {
        memset(hist, 0, 4 * 256 * sizeof(uint32_t));
        for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
            const uint8_t *p = px + i * 4;
            hist[0][p[0]]++;
            hist[1][p[1]]++;
            hist[2][p[2]]++;
            /* round(0.2126 R + 0.7152 G + 0.0722 B) of the encoded values, in integers:
             * the weights times 10000 sum to exactly 10000, so the result cannot pass 255. */
            uint32_t luma = (2126u * p[0] + 7152u * p[1] + 722u * p[2] + 5000u) / 10000u;
            hist[3][luma]++;
        }
    }
    okp_pixels_free(px);
    return rc;
}
