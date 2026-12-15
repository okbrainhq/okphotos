/*
 * layers.c - non-destructive Develop brush layers: compilation, mask rasterisation and
 * sequential post-global layer blending (docs/PARAMS.md, docs/PIPELINE.md).
 *
 * Geometry:
 *   Stroke points live in uncropped upright normalised space [0, 1]^2; stroke `size` is the
 *   brush diameter as a fraction of the shorter uncropped upright side. Both stroke geometry and
 *   output pixel centres are mapped into isotropic shorter-side coordinates [0, ax] x [0, ay]
 *   where ax = up_w / min(up_w, up_h), ay = up_h / min(up_w, up_h), so every dab is a true circle
 *   and stays locked to the image through crop, straighten, rotate, flip, zoom, tiling and export.
 *
 * Mask math:
 *   - Single point: distance to the point. 2+ points: minimum distance to the connected polyline
 *     segments (exact continuous envelope / max over infinitely many dabs along each segment).
 *   - Feather in [0, 1]: soft outer band of width R * feather with cubic smoothstep falloff from
 *     1 at R * (1 - feather) to 0 at R; feather == 0 is a hard disk (d <= R ? 1 : 0).
 *   - Sequential stroke combination per layer: paint -> mask = max(mask, alpha);
 *     erase -> mask *= (1 - alpha).
 *
 * Rendering:
 *   Active layers (visible, with at least one paint stroke and non-neutral adjustments) are
 *   applied in bottom-to-top stack order to the current underlying display-linear Rec.2020 row,
 *   using the context's SIMD/scalar kernels, and blended strictly where mask > 0.
 */
#include "pipeline/stages.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SEG_CHUNK_SIZE 16u
#define AABB_PAD       1e-5f

typedef struct layer_seg {
    float ax, ay;
    float dx, dy;
    float inv_len2; /* 0 for a single-point dab or degenerate zero-length segment */
    float min_x, max_x, min_y, max_y;
} layer_seg;

typedef struct layer_chunk {
    uint32_t seg_start, seg_count;
    float    min_x, max_x, min_y, max_y;
} layer_chunk;

typedef struct layer_stroke {
    uint8_t  erase;
    uint8_t  hard;
    float    R, R2, R_inner2, inv_band;
    float    min_x, max_x, min_y, max_y;
    uint32_t chunk_start, chunk_count;
} layer_stroke;

typedef struct compiled_layer {
    uint32_t            stages;
    float               matrix[3][3];
    okp__dehaze         dehaze;
    okp__tone           tone;
    okp__curve          curve;
    okp__presence       presence;
    okp__channel_curves channel_curves;
    okp__colour         colour;
    float               min_x, max_x, min_y, max_y; /* union AABB of paint strokes */
    uint32_t            stroke_start, stroke_count;
} compiled_layer;

struct okp__layers_plan {
    compiled_layer *layers;
    uint32_t        layer_count;
    int             needs_ref_luma;
    layer_stroke   *strokes;
    uint32_t        stroke_count;
    layer_chunk    *chunks;
    uint32_t        chunk_count;
    layer_seg      *segs;
    uint32_t        seg_count;
};

int okp__layers_needs_ref_luma(const struct okp__layers_plan *lp)
{
    return lp ? lp->needs_ref_luma : 0;
}

void okp__layers_plan_free(struct okp__layers_plan *lp)
{
    if (!lp) return;
    okp__aligned_free(lp->layers);
    free(lp->strokes);
    free(lp->chunks);
    free(lp->segs);
    free(lp);
}

static int mat3_is_identity(const double m[3][3])
{
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            double want = (i == j) ? 1.0 : 0.0;
            if (fabs(m[i][j] - want) > 1e-6) return 0;
        }
    }
    return 1;
}

static int validate_params_layers(const okp_params *p, okp_err *err)
{
    if (p->layer_count > OKP_MAX_LAYERS || p->stroke_count > OKP_MAX_STROKES ||
        p->point_count > OKP_MAX_STROKE_POINTS)
        return okp__fail(err, OKP_E_INVALID, "render plan: layer/stroke/point counts exceed limits");
    for (uint32_t li = 0; li < p->layer_count; li++) {
        const okp_layer *l = &p->layers[li];
        if (l->adj.wb_mode > OKP_WB_FLASH)
            return okp__fail(err, OKP_E_INVALID, "render plan: layer %u unknown white balance mode %u",
                             (unsigned)li, (unsigned)l->adj.wb_mode);
        if (!isfinite(l->adj.exposure) || !isfinite(exp2((double)l->adj.exposure)))
            return okp__fail(err, OKP_E_INVALID, "render plan: layer %u exposure is not finite", (unsigned)li);
        if (!(l->adj.texture >= -100.0f && l->adj.texture <= 100.0f) ||
            !(l->adj.clarity >= -100.0f && l->adj.clarity <= 100.0f) ||
            !(l->adj.dehaze >= -100.0f && l->adj.dehaze <= 100.0f))
            return okp__fail(err, OKP_E_INVALID, "render plan: layer %u presence slider out of range", (unsigned)li);
        if (l->stroke_count > 0 &&
            (l->stroke_start > p->stroke_count || l->stroke_count > p->stroke_count - l->stroke_start))
            return okp__fail(err, OKP_E_INVALID, "render plan: layer %u stroke range out of bounds", (unsigned)li);
        for (uint32_t si = 0; si < l->stroke_count; si++) {
            const okp_stroke *st = &p->strokes[l->stroke_start + si];
            if (st->point_count == 0 || st->point_start > p->point_count ||
                st->point_count > p->point_count - st->point_start)
                return okp__fail(err, OKP_E_INVALID, "render plan: layer %u stroke %u point range out of bounds",
                                 (unsigned)li, (unsigned)si);
            if (!(st->size >= 0.001f && st->size <= 1.0f) || !(st->feather >= 0.0f && st->feather <= 1.0f))
                return okp__fail(err, OKP_E_INVALID, "render plan: layer %u stroke %u size/feather out of range",
                                 (unsigned)li, (unsigned)si);
            for (uint32_t pi = 0; pi < st->point_count; pi++) {
                float px = p->stroke_points[st->point_start + pi][0];
                float py = p->stroke_points[st->point_start + pi][1];
                if (!(px >= 0.0f && px <= 1.0f && py >= 0.0f && py <= 1.0f))
                    return okp__fail(err, OKP_E_INVALID, "render plan: layer %u stroke %u point out of range",
                                     (unsigned)li, (unsigned)si);
            }
        }
    }
    return OKP_OK;
}

static int build_layer_stages(compiled_layer *cl, const okp_base *base, const okp_params *p,
                              const okp__plan *global_plan, const okp_layer_adjustments *adj,
                              const double global_wb[3][3], int *active, const okp_cancel *cancel, okp_err *err)
{
    cl->stages = 0;

    /* Stages 7 + 8: white balance (as_shot = inherit) and exposure. */
    double wb[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
    int wb_identity = 1;
    if (adj->wb_mode != OKP_WB_AS_SHOT) {
        double lw[3][3], ginv[3][3];
        okp__wb_matrix_ex(base, p->profile, adj->wb_mode, adj->wb_temp, adj->wb_tint, lw);
        if (okp__mat3_inv(global_wb, ginv)) okp__mat3_mul(lw, ginv, wb);
        else memcpy(wb, lw, sizeof wb);
        if (mat3_is_identity(wb)) {
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) wb[r][c] = (r == c) ? 1.0 : 0.0;
            wb_identity = 1;
        } else {
            wb_identity = 0;
        }
    }
    double gain = exp2((double)adj->exposure);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) cl->matrix[r][c] = (float)(wb[r][c] * gain);
    if (!wb_identity || adj->exposure != 0.0f) cl->stages |= OKP__ST_MATRIX;

    /* Dehaze: shares base's cached post-global display-linear coarse grid (no per-layer copy). */
    if (adj->dehaze != 0.0f) {
        int rc = okp__dehaze_layer_build(&cl->dehaze, base, global_plan, p, adj->dehaze, (float)gain, cancel, err);
        if (rc != OKP_OK) return rc;
        cl->stages |= OKP__ST_DEHAZE;
    }

    /* Stage 9: tone curve on current underlying luminance. */
    if (adj->highlights != 0.0f || adj->shadows != 0.0f || adj->whites != 0.0f || adj->blacks != 0.0f) {
        okp__tone_build(&cl->tone, adj->highlights, adj->shadows, adj->whites, adj->blacks);
        cl->stages |= OKP__ST_TONE;
    }

    /* Stage 10: contrast + user curves (look is global, so always OKP_LOOK_LINEAR here). */
    if (!okp__curve_build_raw(&cl->curve, OKP_LOOK_LINEAR, adj->contrast, &adj->curve_rgb))
        cl->stages |= OKP__ST_CURVE;

    /* Texture & Clarity: shares base's cached post-global fine/coarse grids. */
    if (adj->texture != 0.0f || adj->clarity != 0.0f) {
        int rc = okp__presence_build(&cl->presence, base, global_plan, p, adj->texture, adj->clarity, cancel, err);
        if (rc != OKP_OK) return rc;
        cl->stages |= OKP__ST_PRESENCE;
    }

    if (!okp__channel_curves_build_raw(&cl->channel_curves, &adj->curve_r, &adj->curve_g, &adj->curve_b))
        cl->stages |= OKP__ST_CHANNEL_CURVES;

    /* Stage 11: HSL, vibrance, saturation in Oklab. */
    if (!okp__colour_build_raw(&cl->colour, adj->vibrance, adj->saturation, adj->hsl_h, adj->hsl_s, adj->hsl_l))
        cl->stages |= OKP__ST_COLOUR;

    *active = cl->stages != 0;
    return OKP_OK;
}

int okp__layers_plan_build(struct okp__layers_plan **out, const okp_base *base, const okp_params *p,
                           const okp__plan *global_plan, const double global_wb[3][3],
                           const okp_cancel *cancel, okp_err *err)
{
    *out = NULL;
    if (p->layer_count == 0) {
        /* Still reject impossible counts on hand-built structs. */
        if (p->stroke_count > OKP_MAX_STROKES || p->point_count > OKP_MAX_STROKE_POINTS)
            return okp__fail(err, OKP_E_INVALID, "render plan: stroke/point counts exceed limits");
        return OKP_OK;
    }
    int rc = validate_params_layers(p, err);
    if (rc != OKP_OK) return rc;

    /* Pass 1: determine which layers are active and count strokes, chunks and segments. */
    uint32_t first_paint[OKP_MAX_LAYERS];
    uint8_t active_mask[OKP_MAX_LAYERS] = {0};
    uint32_t active_layers = 0, total_strokes = 0, total_chunks = 0, total_segs = 0;
    int needs_ref_luma = 0;

    compiled_layer *tmp_layers = okp__aligned_alloc(OKP_MAX_LAYERS * sizeof *tmp_layers);
    if (!tmp_layers) return okp__fail(err, OKP_E_NOMEM, "out of memory");

    for (uint32_t li = 0; li < p->layer_count; li++) {
        const okp_layer *l = &p->layers[li];
        if (!l->visible || l->stroke_count == 0) continue;
        /* Leading erase strokes before any paint stroke operate on an empty mask (no-op). */
        uint32_t fp = l->stroke_count;
        for (uint32_t si = 0; si < l->stroke_count; si++) {
            if (!p->strokes[l->stroke_start + si].erase) {
                fp = si;
                break;
            }
        }
        if (fp == l->stroke_count) continue; /* no paint strokes: empty mask */

        int is_active = 0;
        rc = build_layer_stages(&tmp_layers[active_layers], base, p, global_plan, &l->adj, global_wb, &is_active,
                                cancel, err);
        if (rc != OKP_OK) {
            okp__aligned_free(tmp_layers);
            return rc;
        }
        if (!is_active) continue; /* neutral adjustments: no-op */

        if ((tmp_layers[active_layers].stages & OKP__ST_DEHAZE) ||
            ((tmp_layers[active_layers].stages & OKP__ST_PRESENCE) &&
             (tmp_layers[active_layers].presence.flags & OKP__PRESENCE_CLARITY)))
            needs_ref_luma = 1;

        active_mask[li] = 1;
        first_paint[li] = fp;
        for (uint32_t si = fp; si < l->stroke_count; si++) {
            const okp_stroke *st = &p->strokes[l->stroke_start + si];
            uint32_t nseg = st->point_count > 1 ? st->point_count - 1 : 1;
            uint32_t nchk = (nseg + SEG_CHUNK_SIZE - 1) / SEG_CHUNK_SIZE;
            total_strokes++;
            total_segs += nseg;
            total_chunks += nchk;
        }
        active_layers++;
    }

    if (active_layers == 0) {
        okp__aligned_free(tmp_layers);
        return OKP_OK;
    }

    struct okp__layers_plan *lp = calloc(1, sizeof *lp);
    if (!lp) {
        okp__aligned_free(tmp_layers);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    lp->layers = okp__aligned_alloc((size_t)active_layers * sizeof *lp->layers);
    lp->strokes = malloc((size_t)total_strokes * sizeof *lp->strokes);
    lp->chunks = malloc((size_t)total_chunks * sizeof *lp->chunks);
    lp->segs = malloc((size_t)total_segs * sizeof *lp->segs);
    if (!lp->layers || !lp->strokes || !lp->chunks || !lp->segs) {
        okp__aligned_free(tmp_layers);
        okp__layers_plan_free(lp);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    memcpy(lp->layers, tmp_layers, (size_t)active_layers * sizeof *lp->layers);
    okp__aligned_free(tmp_layers);

    /* Metric scale: shorter uncropped upright side = 1.0. */
    const int transposed = base->img->orientation >= 5;
    const uint32_t up_w = transposed ? base->height : base->width;
    const uint32_t up_h = transposed ? base->width : base->height;
    const double S = (double)(up_w < up_h ? up_w : up_h);
    const double sx_scale = (double)up_w / S;
    const double sy_scale = (double)up_h / S;

    /* Pass 2: compile strokes, chunks and segments into isotropic metric coordinates. */
    uint32_t out_li = 0, out_si = 0, out_ci = 0, out_gi = 0;
    for (uint32_t li = 0; li < p->layer_count; li++) {
        if (!active_mask[li]) continue;
        const okp_layer *l = &p->layers[li];
        compiled_layer *cl = &lp->layers[out_li++];
        cl->stroke_start = out_si;
        cl->stroke_count = 0;
        cl->min_x = cl->min_y = 1e30f;
        cl->max_x = cl->max_y = -1e30f;

        for (uint32_t si = first_paint[li]; si < l->stroke_count; si++) {
            const okp_stroke *st = &p->strokes[l->stroke_start + si];
            layer_stroke *cs = &lp->strokes[out_si++];
            cl->stroke_count++;

            const float R = 0.5f * st->size;
            const float band = R * st->feather;
            const int hard = band <= 1e-12f;
            const float R_inner = hard ? R : (R - band);
            const float pad = R + AABB_PAD;

            cs->erase = st->erase ? 1 : 0;
            cs->hard = hard ? 1 : 0;
            cs->R = R;
            cs->R2 = R * R;
            cs->R_inner2 = R_inner * R_inner;
            cs->inv_band = hard ? 0.0f : (1.0f / band);
            cs->min_x = cs->min_y = 1e30f;
            cs->max_x = cs->max_y = -1e30f;
            cs->chunk_start = out_ci;
            cs->chunk_count = 0;

            const uint32_t nseg = st->point_count > 1 ? st->point_count - 1 : 1;
            const uint32_t seg_base = out_gi;
            for (uint32_t k = 0; k < nseg; k++) {
                const float *p0 = p->stroke_points[st->point_start + k];
                const float *p1 = st->point_count > 1 ? p->stroke_points[st->point_start + k + 1] : p0;
                const float ax = (float)((double)p0[0] * sx_scale);
                const float ay = (float)((double)p0[1] * sy_scale);
                const float bx = (float)((double)p1[0] * sx_scale);
                const float by = (float)((double)p1[1] * sy_scale);
                const float dx = bx - ax;
                const float dy = by - ay;
                const float len2 = dx * dx + dy * dy;

                layer_seg *sg = &lp->segs[out_gi++];
                sg->ax = ax;
                sg->ay = ay;
                sg->dx = dx;
                sg->dy = dy;
                sg->inv_len2 = len2 > 1e-20f ? (1.0f / len2) : 0.0f;
                sg->min_x = (ax < bx ? ax : bx) - pad;
                sg->max_x = (ax > bx ? ax : bx) + pad;
                sg->min_y = (ay < by ? ay : by) - pad;
                sg->max_y = (ay > by ? ay : by) + pad;
            }

            for (uint32_t k = 0; k < nseg; k += SEG_CHUNK_SIZE) {
                const uint32_t cnt = (nseg - k < SEG_CHUNK_SIZE) ? (nseg - k) : SEG_CHUNK_SIZE;
                layer_chunk *ch = &lp->chunks[out_ci++];
                cs->chunk_count++;
                ch->seg_start = seg_base + k;
                ch->seg_count = cnt;
                ch->min_x = ch->min_y = 1e30f;
                ch->max_x = ch->max_y = -1e30f;
                for (uint32_t m = 0; m < cnt; m++) {
                    const layer_seg *sg = &lp->segs[ch->seg_start + m];
                    if (sg->min_x < ch->min_x) ch->min_x = sg->min_x;
                    if (sg->max_x > ch->max_x) ch->max_x = sg->max_x;
                    if (sg->min_y < ch->min_y) ch->min_y = sg->min_y;
                    if (sg->max_y > ch->max_y) ch->max_y = sg->max_y;
                }
                if (ch->min_x < cs->min_x) cs->min_x = ch->min_x;
                if (ch->max_x > cs->max_x) cs->max_x = ch->max_x;
                if (ch->min_y < cs->min_y) cs->min_y = ch->min_y;
                if (ch->max_y > cs->max_y) cs->max_y = ch->max_y;
            }

            /* Only paint strokes expand the layer's overall non-zero mask AABB. */
            if (!cs->erase) {
                if (cs->min_x < cl->min_x) cl->min_x = cs->min_x;
                if (cs->max_x > cl->max_x) cl->max_x = cs->max_x;
                if (cs->min_y < cl->min_y) cl->min_y = cs->min_y;
                if (cs->max_y > cl->max_y) cl->max_y = cs->max_y;
            }
        }
    }

    lp->layer_count = active_layers;
    lp->needs_ref_luma = needs_ref_luma;
    lp->stroke_count = out_si;
    lp->chunk_count = out_ci;
    lp->seg_count = out_gi;
    *out = lp;
    return OKP_OK;
}

/* Clips integer column range [*lo, *hi) to columns ox where
 * (qx0 + ox * dqx, qy0 + ox * dqy) lies inside [bx0, bx1] x [by0, by1]. */
static inline int clip_row_box(double qx0, double qy0, double dqx, double dqy,
                               double bx0, double bx1, double by0, double by1,
                               uint32_t *lo, uint32_t *hi)
{
    if (*lo >= *hi) return 0;
    double t0 = (double)*lo;
    double t1 = (double)(*hi - 1u);

    if (fabs(dqx) < 1e-15) {
        if (qx0 < bx0 || qx0 > bx1) return 0;
    } else {
        double a = (bx0 - qx0) / dqx;
        double b = (bx1 - qx0) / dqx;
        if (a > b) {
            double sw = a;
            a = b;
            b = sw;
        }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
        if (t0 > t1) return 0;
    }

    if (fabs(dqy) < 1e-15) {
        if (qy0 < by0 || qy0 > by1) return 0;
    } else {
        double a = (by0 - qy0) / dqy;
        double b = (by1 - qy0) / dqy;
        if (a > b) {
            double sw = a;
            a = b;
            b = sw;
        }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
        if (t0 > t1) return 0;
    }

    double c0 = ceil(t0 - 1e-9);
    double c1 = floor(t1 + 1e-9) + 1.0;
    if (c0 < (double)*lo) c0 = (double)*lo;
    if (c1 > (double)*hi) c1 = (double)*hi;
    if (!(c0 < c1)) return 0;
    *lo = (uint32_t)c0;
    *hi = (uint32_t)c1;
    return 1;
}

static inline float stroke_alpha(const layer_stroke *st, float dist2)
{
    if (st->hard) return dist2 <= st->R2 ? 1.0f : 0.0f;
    if (dist2 >= st->R2) return 0.0f;
    if (dist2 <= st->R_inner2) return 1.0f;
    float u = (st->R - sqrtf(dist2)) * st->inv_band;
    u = u > 0.0f ? (u < 1.0f ? u : 1.0f) : 0.0f;
    return u * u * (3.0f - 2.0f * u);
}

void okp__layers_apply_row(const okp__kernels *k, const struct okp__layers_plan *lp,
                           const okp__sampler *s, uint32_t oy, float *r, float *g, float *b,
                           float *layer_scratch, size_t row_len)
{
    if (!lp || lp->layer_count == 0 || s->out_w == 0) return;

    const double qx0 = s->mx0 + (double)oy * s->mdyx;
    const double qy0 = s->my0 + (double)oy * s->mdyy;
    const double dqx = s->mdxx;
    const double dqy = s->mdxy;
    const float fdqx = (float)dqx;
    const float fdqy = (float)dqy;

    /* Restrict brush masks to pixels inside the uncropped upright image (keeps straighten borders black). */
    uint32_t img_lo = 0, img_hi = s->out_w;
    if (!clip_row_box(qx0, qy0, dqx, dqy, -1e-6, s->metric_w + 1e-6, -1e-6, s->metric_h + 1e-6,
                      &img_lo, &img_hi))
        return;

    float *lr = layer_scratch;
    float *lg = layer_scratch + row_len;
    float *lb = layer_scratch + 2 * row_len;
    float *mask = layer_scratch + 3 * row_len;
    float *d2 = layer_scratch + 4 * row_len;
    float *ref_luma = lp->needs_ref_luma ? layer_scratch + 5 * row_len : NULL;

    if (ref_luma) {
        for (uint32_t ox = img_lo; ox < img_hi; ox++)
            ref_luma[ox] = OKP__LUMA_R * r[ox] + OKP__LUMA_G * g[ox] + OKP__LUMA_B * b[ox];
    }

    for (uint32_t li = 0; li < lp->layer_count; li++) {
        const compiled_layer *cl = &lp->layers[li];
        uint32_t x_lo = img_lo, x_hi = img_hi;
        if (!clip_row_box(qx0, qy0, dqx, dqy, cl->min_x, cl->max_x, cl->min_y, cl->max_y, &x_lo, &x_hi))
            continue;

        memset(mask + x_lo, 0, (size_t)(x_hi - x_lo) * sizeof(float));

        for (uint32_t si = 0; si < cl->stroke_count; si++) {
            const layer_stroke *st = &lp->strokes[cl->stroke_start + si];
            uint32_t sx0 = x_lo, sx1 = x_hi;
            if (!clip_row_box(qx0, qy0, dqx, dqy, st->min_x, st->max_x, st->min_y, st->max_y, &sx0, &sx1))
                continue;

            /* An erase stroke over an empty span does nothing. */
            if (st->erase) {
                while (sx0 < sx1 && !(mask[sx0] > 0.0f)) sx0++;
                while (sx1 > sx0 && !(mask[sx1 - 1] > 0.0f)) sx1--;
                if (sx0 >= sx1) continue;
            }

            for (uint32_t ox = sx0; ox < sx1; ox++) d2[ox] = 1e30f;

            int touched = 0;
            for (uint32_t ci = 0; ci < st->chunk_count; ci++) {
                const layer_chunk *ch = &lp->chunks[st->chunk_start + ci];
                uint32_t cx0 = sx0, cx1 = sx1;
                if (!clip_row_box(qx0, qy0, dqx, dqy, ch->min_x, ch->max_x, ch->min_y, ch->max_y, &cx0, &cx1))
                    continue;

                for (uint32_t gi = 0; gi < ch->seg_count; gi++) {
                    const layer_seg *sg = &lp->segs[ch->seg_start + gi];
                    uint32_t px0 = cx0, px1 = cx1;
                    if (!clip_row_box(qx0, qy0, dqx, dqy, sg->min_x, sg->max_x, sg->min_y, sg->max_y, &px0, &px1))
                        continue;

                    touched = 1;
                    const float base_vx = (float)(qx0 + (double)px0 * dqx) - sg->ax;
                    const float base_vy = (float)(qy0 + (double)px0 * dqy) - sg->ay;
                    const uint32_t cnt = px1 - px0;
                    float *dst = d2 + px0;

                    if (sg->inv_len2 == 0.0f) {
                        for (uint32_t idx = 0; idx < cnt; idx++) {
                            const float vx = base_vx + (float)idx * fdqx;
                            const float vy = base_vy + (float)idx * fdqy;
                            const float dist2 = vx * vx + vy * vy;
                            if (dist2 < dst[idx]) dst[idx] = dist2;
                        }
                    } else {
                        const float dx = sg->dx, dy = sg->dy, inv = sg->inv_len2;
                        for (uint32_t idx = 0; idx < cnt; idx++) {
                            const float vx = base_vx + (float)idx * fdqx;
                            const float vy = base_vy + (float)idx * fdqy;
                            float t = (vx * dx + vy * dy) * inv;
                            t = t > 0.0f ? (t < 1.0f ? t : 1.0f) : 0.0f;
                            const float ex = vx - t * dx;
                            const float ey = vy - t * dy;
                            const float dist2 = ex * ex + ey * ey;
                            if (dist2 < dst[idx]) dst[idx] = dist2;
                        }
                    }
                }
            }

            if (!touched) continue;

            if (!st->erase) {
                for (uint32_t ox = sx0; ox < sx1; ox++) {
                    const float a = stroke_alpha(st, d2[ox]);
                    if (a > mask[ox]) mask[ox] = a;
                }
            } else {
                for (uint32_t ox = sx0; ox < sx1; ox++) {
                    if (!(mask[ox] > 0.0f)) continue;
                    const float a = stroke_alpha(st, d2[ox]);
                    if (a > 0.0f) mask[ox] *= (1.0f - a);
                }
            }
        }

        uint32_t nz0 = x_lo;
        while (nz0 < x_hi && !(mask[nz0] > 0.0f)) nz0++;
        if (nz0 >= x_hi) continue;
        uint32_t nz1 = x_hi;
        while (nz1 > nz0 && !(mask[nz1 - 1] > 0.0f)) nz1--;

        const size_t m = (size_t)(nz1 - nz0);
        memcpy(lr, r + nz0, m * sizeof(float));
        memcpy(lg, g + nz0, m * sizeof(float));
        memcpy(lb, b + nz0, m * sizeof(float));

        if (cl->stages & OKP__ST_MATRIX) k->matrix(cl->matrix, lr, lg, lb, m);
        if (cl->stages & OKP__ST_DEHAZE) {
            float dpos[4];
            okp__grid_pos(cl->dehaze.kx, cl->dehaze.ky, s, nz0, oy, dpos);
            k->dehaze(&cl->dehaze, dpos, ref_luma ? ref_luma + nz0 : NULL, lr, lg, lb, m);
        }
        if (cl->stages & OKP__ST_TONE) k->tone(&cl->tone, lr, lg, lb, m);
        if (cl->stages & OKP__ST_CURVE) k->curve(&cl->curve, lr, lg, lb, m);
        else k->clamp01(lr, lg, lb, m);
        if (cl->stages & OKP__ST_PRESENCE) {
            float tpos[4], cpos[4];
            okp__grid_pos(cl->presence.tkx, cl->presence.tky, s, nz0, oy, tpos);
            okp__grid_pos(cl->presence.ckx, cl->presence.cky, s, nz0, oy, cpos);
            k->presence(&cl->presence, tpos, cpos, ref_luma ? ref_luma + nz0 : NULL, lr, lg, lb, m);
        }
        if (cl->stages & OKP__ST_CHANNEL_CURVES) {
            k->to_display(lr, lg, lb, m);
            k->channel_curves(&cl->channel_curves, lr, lg, lb, m);
            k->matrix(okp__srgb_to_rec2020, lr, lg, lb, m);
        }
        if (cl->stages & OKP__ST_COLOUR) k->colour(&cl->colour, lr, lg, lb, m);

        const float *mp = mask + nz0;
        float *dr = r + nz0, *dg = g + nz0, *db = b + nz0;
        for (size_t idx = 0; idx < m; idx++) {
            const float a = mp[idx];
            if (!(a > 0.0f)) continue;
            if (a >= 1.0f) {
                dr[idx] = lr[idx];
                dg[idx] = lg[idx];
                db[idx] = lb[idx];
            } else {
                dr[idx] += a * (lr[idx] - dr[idx]);
                dg[idx] += a * (lg[idx] - dg[idx]);
                db[idx] += a * (lb[idx] - db[idx]);
            }
        }
    }
}
