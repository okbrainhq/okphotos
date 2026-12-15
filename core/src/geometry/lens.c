/*
 * lens.c - lens corrections (WP-A7): DNG opcode lists, Sony's embedded lens tables, pipeline
 * stage 5 (distortion and lateral chromatic aberration as one warp, vignetting gain), the
 * GainMap of stage 3 and the bad-pixel opcode of stage 1. lens.h states the rules.
 *
 * SOURCES
 *
 * DNG: Digital Negative Specification 1.4, chapter 7 ("Opcode List Processing"): the list
 * layout, the three lists and where they apply, WarpRectilinear, FixVignetteRadial,
 * FixBadPixelsConstant, GainMap. Implemented from the specification; no code of another raw
 * converter was read or used.
 *
 * Sony: the raw-IFD tags 0x7031-0x7037 are not documented by Sony. What they mean was DERIVED
 * FROM THE SAMPLE SET (docs/SAMPLES.md; tools/corpus/REPORT.md has the census) and is tested
 * against it by core/tests/lenscheck (make test-samples). The measurements, 2026-12-10:
 *
 *  - Distortion (0x7037: 11 values on the RX100 VII, 16 on the A7C II with an FE 35mm F2.8 ZA).
 *    Model fitted against the camera's own JPEG (the embedded preview), which the RX100 VII
 *    always corrects: value i belongs to the radius i / (n - 1) of the half diagonal of the
 *    default crop, is worth the factor 1 + v / 2^14, and a point of the corrected picture at
 *    radius r reads the sensor at r * factor(r). With that model the render of all 12 RX100
 *    VII samples (9, 12.8, 15.9, 19.4, 22.9, 34, 66 and 72 mm) lies on the preview within
 *    0.01 % of the half diagonal in the median and 0.05 % at the 90th percentile; uncorrected
 *    it is off by up to 13 %. Knots at (i + 0.5) / (n - 1), the other reading one meets, miss
 *    by 0.6 % in the median and 1.5 % at the worst patch. Linear and Catmull-Rom interpolation
 *    between the knots cannot be told apart against the preview (both 0.01 %); the spline is
 *    used because it has no kink in its slope, which a straight edge would show.
 *  - The status tag 0x7036: 17 on every RX100 VII file (corrected by the camera); 0 on the
 *    A7C II files with a table, and there the camera's JPEG matches the UNCORRECTED render
 *    within 0.005 % while the table would move it by up to 1 %: the camera was set not to
 *    correct. Such a file is rendered as the camera rendered it, so status 0 counts as "no
 *    distortion data" (lens_data.distortion false). 255: no table (adapted manual lenses).
 *  - Chromatic aberration (0x7035: 2 n values): the first n are red, the second n blue, same
 *    radii, factor 1 + v / 2^21 on the source radius. Measured as the radial offset between
 *    the red (blue) and the green photosites of the raw data itself: sign and size follow the
 *    table (66 mm: red -0.6 to -1.7 px measured at r 0.45 to 0.85, -0.6 to -1.7 px predicted;
 *    9 mm: blue +0.9 to +1.3 px measured, +0.9 to +1.2 px predicted), which a correction baked
 *    into the raw data would not show. The measurement is good to a few tenths of a pixel.
 *  - Vignetting (0x7032, 16 values, status 257 on the RX100 VII and 272 on the A7C II). The
 *    raw data ALREADY CONTAINS the compensation: the ratio of the camera's JPEG to the
 *    uncorrected render is flat over the radius (within 0.02 stops for the 35 mm lens at
 *    f/2.8, whose table asks for 1.9 stops at the corner), and the noise of the raw data at
 *    equal signal grows towards the corners as a digital gain makes it grow (1.2 to 1.7 times,
 *    following 2^(2^(v / 8192) - 1) where it could be measured), while it stays flat for a
 *    file without a table. Applying the table again would double the correction, so it is
 *    never applied and lens_data.vignette is false for Sony files.
 *
 * Not exercised by any sample, and therefore implemented from the specification alone:
 * tangential terms, FixVignetteRadial, GainMap, a WarpRectilinear with one plane, Sony status
 * values other than 0, 1, 17 and 255.
 */
#include "base/fp_exact.h"

#include "geometry/lens.h"
#include "geometry/export_gpu.h"
#include "util/pool.h"

#include "base/base.h"
#include "decode/decode.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int okp__cap_geometry(void)
{
    return 1;
}

/* ---- big-endian readers ---- */

static uint32_t be32(const uint8_t *q)
{
    return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
}

static double be_f64(const uint8_t *q)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | q[i];
    double d;
    memcpy(&d, &v, sizeof d);
    return d;
}

static float be_f32(const uint8_t *q)
{
    const uint32_t v = be32(q);
    float f;
    memcpy(&f, &v, sizeof f);
    return f;
}

/* ---- opcode parameters ---- */

int okp__op_parse_warp(const okp__opcode *op, okp__op_warp *out)
{
    if (!op || !op->params || op->len < 4) return -1;
    const uint32_t n = be32(op->params);
    /* One coefficient set for all planes, or one per colour plane (three for RGB). */
    if (n != 1 && n != 3) return -1;
    if (op->len != 4 + 48 * n + 16) return -1;
    const uint8_t *q = op->params + 4;
    for (uint32_t p = 0; p < n; p++, q += 48) {
        for (int k = 0; k < 4; k++) out->kr[p][k] = be_f64(q + 8 * k);
        for (int k = 0; k < 2; k++) out->kt[p][k] = be_f64(q + 32 + 8 * k);
    }
    out->cx = be_f64(q);
    out->cy = be_f64(q + 8);
    out->planes = n;
    if (n == 1) {
        memcpy(out->kr[1], out->kr[0], sizeof out->kr[0]);
        memcpy(out->kr[2], out->kr[0], sizeof out->kr[0]);
        memcpy(out->kt[1], out->kt[0], sizeof out->kt[0]);
        memcpy(out->kt[2], out->kt[0], sizeof out->kt[0]);
    }
    for (int p = 0; p < 3; p++) {
        for (int k = 0; k < 4; k++)
            if (!isfinite(out->kr[p][k])) return -1;
        for (int k = 0; k < 2; k++)
            if (!isfinite(out->kt[p][k])) return -1;
    }
    if (!(out->cx >= 0.0 && out->cx <= 1.0 && out->cy >= 0.0 && out->cy <= 1.0)) return -1;
    return 0;
}

int okp__op_parse_radial(const okp__opcode *op, okp__op_radial *out)
{
    if (!op || !op->params || op->len != 56) return -1;
    for (int k = 0; k < 5; k++) {
        out->k[k] = be_f64(op->params + 8 * k);
        if (!isfinite(out->k[k])) return -1;
    }
    out->cx = be_f64(op->params + 40);
    out->cy = be_f64(op->params + 48);
    if (!(out->cx >= 0.0 && out->cx <= 1.0 && out->cy >= 0.0 && out->cy <= 1.0)) return -1;
    return 0;
}

#define GAINMAP_HEADER 76u   /* 4 + 6 LONG, 4 DOUBLE, 1 LONG */
#define GAINMAP_MAX_POINTS 65536u
#define GAIN_MIN (1.0 / 1024.0)
#define GAIN_MAX 1024.0

int okp__op_parse_gainmap(const okp__opcode *op, okp__op_gainmap *out)
{
    if (!op || !op->params || op->len < GAINMAP_HEADER) return -1;
    const uint8_t *q = op->params;
    out->top = be32(q);
    out->left = be32(q + 4);
    out->bottom = be32(q + 8);
    out->right = be32(q + 12);
    out->plane = be32(q + 16);
    out->planes = be32(q + 20);
    out->row_pitch = be32(q + 24);
    out->col_pitch = be32(q + 28);
    out->points_v = be32(q + 32);
    out->points_h = be32(q + 36);
    out->spacing_v = be_f64(q + 40);
    out->spacing_h = be_f64(q + 48);
    out->origin_v = be_f64(q + 56);
    out->origin_h = be_f64(q + 64);
    out->map_planes = be32(q + 72);
    out->gains = q + GAINMAP_HEADER;
    if (out->bottom <= out->top || out->right <= out->left || out->bottom > 0x7fffffffu || out->right > 0x7fffffffu)
        return -1;
    if (out->planes < 1 || out->row_pitch < 1 || out->col_pitch < 1 || out->map_planes < 1) return -1;
    if (out->points_v < 1 || out->points_h < 1 || out->points_v > GAINMAP_MAX_POINTS || out->points_h > GAINMAP_MAX_POINTS)
        return -1;
    if (!isfinite(out->spacing_v) || !isfinite(out->spacing_h) || !isfinite(out->origin_v) || !isfinite(out->origin_h))
        return -1;
    if (out->spacing_v < 0.0 || out->spacing_h < 0.0) return -1;
    if ((out->points_v > 1 && !(out->spacing_v > 0.0)) || (out->points_h > 1 && !(out->spacing_h > 0.0))) return -1;
    const uint32_t rest = op->len - GAINMAP_HEADER;
    const uint64_t count = (uint64_t)out->points_v * out->points_h * out->map_planes;
    if (rest % 4 != 0 || count != rest / 4) return -1;
    for (uint64_t i = 0; i < count; i++) {
        const double g = (double)be_f32(out->gains + 4 * i);
        if (!(g >= GAIN_MIN && g <= GAIN_MAX)) return -1; /* also NaN */
    }
    return 0;
}

int okp__op_parse_bad_constant(const okp__opcode *op, uint32_t *constant, uint32_t *bayer_phase)
{
    if (!op || !op->params || op->len != 8) return -1;
    *constant = be32(op->params);
    *bayer_phase = be32(op->params + 4);
    return *bayer_phase <= 3 ? 0 : -1;
}

static const char *op_name(uint32_t id)
{
    switch (id) {
    case OKP__OP_WARP_RECTILINEAR: return "WarpRectilinear";
    case OKP__OP_WARP_FISHEYE: return "WarpFisheye";
    case OKP__OP_FIX_VIGNETTE_RADIAL: return "FixVignetteRadial";
    case OKP__OP_FIX_BAD_PIXELS_CONSTANT: return "FixBadPixelsConstant";
    case OKP__OP_FIX_BAD_PIXELS_LIST: return "FixBadPixelsList";
    case OKP__OP_TRIM_BOUNDS: return "TrimBounds";
    case OKP__OP_MAP_TABLE: return "MapTable";
    case OKP__OP_MAP_POLYNOMIAL: return "MapPolynomial";
    case OKP__OP_GAIN_MAP: return "GainMap";
    case OKP__OP_DELTA_PER_ROW: return "DeltaPerRow";
    case OKP__OP_DELTA_PER_COLUMN: return "DeltaPerColumn";
    case OKP__OP_SCALE_PER_ROW: return "ScalePerRow";
    case OKP__OP_SCALE_PER_COLUMN: return "ScalePerColumn";
    case OKP__OP_WARP_RECTILINEAR2: return "WarpRectilinear2";
    default: return "unknown";
    }
}

/* ---- the radial model ---- */

typedef struct lens_model {
    int      dng;                               /* 1: WarpRectilinear; 0: Sony tables          */
    double   kr[3][4];
    uint32_t nd;                                /* Sony distortion knots (0: none)             */
    double   d[OKP__LENS_MAX_KNOTS];
    uint32_t nc;                                /* Sony CA knots per colour (0: none)          */
    double   c[2][OKP__LENS_MAX_KNOTS];         /* red, blue                                   */
} lens_model;

/* Catmull-Rom spline through n >= 2 values at the radii i / (n - 1); flat beyond the ends of
 * the table, with one-sided slopes at its first and last knot. */
static double spline(const double *v, uint32_t n, double r)
{
    double t = r * (double)(n - 1);
    if (!(t > 0.0)) t = 0.0;
    if (t > (double)(n - 1)) t = (double)(n - 1);
    uint32_t i = (uint32_t)t;
    if (i > n - 2) i = n - 2;
    const double f = t - (double)i;
    const double p1 = v[i], p2 = v[i + 1];
    const double p0 = i > 0 ? v[i - 1] : 2.0 * p1 - p2;
    const double p3 = i + 2 < n ? v[i + 2] : 2.0 * p2 - p1;
    const double m1 = 0.5 * (p2 - p0), m2 = 0.5 * (p3 - p1);
    const double f2 = f * f, f3 = f2 * f;
    return (2.0 * f3 - 3.0 * f2 + 1.0) * p1 + (f3 - 2.0 * f2 + f) * m1 + (-2.0 * f3 + 3.0 * f2) * p2 + (f3 - f2) * m2;
}

/* F of plane c (0 red, 1 green, 2 blue) at the normalised radius r, all corrections on. */
static double model_full(const lens_model *m, int plane, double r)
{
    if (m->dng) {
        const double r2 = r * r;
        const double *k = m->kr[plane];
        return k[0] + r2 * (k[1] + r2 * (k[2] + r2 * k[3]));
    }
    double f = m->nd ? spline(m->d, m->nd, r) : 1.0;
    if (m->nc && plane != 1) f *= spline(m->c[plane == 0 ? 0 : 1], m->nc, r);
    return f;
}

#define FACTOR_MIN 0.25
#define FACTOR_MAX 4.0
#define TANGENT_MAX 0.25

/* A warp this package applies keeps the picture a picture: every plane's factor stays inside
 * FACTOR_MIN .. FACTOR_MAX and the radius r F(r) grows with r, over the radii of the base. */
static int model_plausible(const lens_model *m, double r_ext)
{
    for (int p = 0; p < 3; p++) {
        double prev = -1.0;
        for (int i = 0; i <= 256; i++) {
            const double r = r_ext * (double)i / 256.0, f = model_full(m, p, r);
            if (!(f >= FACTOR_MIN && f <= FACTOR_MAX)) return 0;
            const double h = r * f;
            if (!(h > prev)) return 0;
            prev = h;
        }
    }
    return 1;
}

static int radial_plausible(const okp__op_radial *g, double r_ext)
{
    for (int i = 0; i <= 256; i++) {
        const double r = r_ext * (double)i / 256.0, r2 = r * r;
        const double v = 1.0 + r2 * (g->k[0] + r2 * (g->k[1] + r2 * (g->k[2] + r2 * (g->k[3] + r2 * g->k[4]))));
        if (!(v >= 1.0 / 64.0 && v <= 64.0)) return 0;
    }
    return 1;
}

/* Geometry of an opcode of OpcodeList2 / 3: the centre in pixels relative to (ox, oy) and the
 * normalising radius, for the active area as the image the list applies to. */
static void dng_geometry(const okp__container *ct, double cxn, double cyn, double ox, double oy, double *cx,
                         double *cy, double *m)
{
    const double aw = ct->raw.active[2], ah = ct->raw.active[3];
    const double ax = cxn * aw, ay = cyn * ah;
    double far = 0.0;
    for (int k = 0; k < 4; k++) {
        const double dx = (k & 1 ? aw : 0.0) - ax, dy = (k & 2 ? ah : 0.0) - ay;
        const double d = sqrt(dx * dx + dy * dy);
        if (d > far) far = d;
    }
    *cx = ax - ox;
    *cy = ay - oy;
    *m = far > 1.0 ? far : 1.0;
}

/* The largest normalised radius of a w x h rectangle at the origin, seen from a centre. */
static double rect_extent(double cx, double cy, double inv_m, double w, double h)
{
    double far = 0.0;
    for (int k = 0; k < 4; k++) {
        const double dx = (k & 1 ? w : 0.0) - cx, dy = (k & 2 ? h : 0.0) - cy;
        const double d = sqrt(dx * dx + dy * dy) * inv_m;
        if (d > far) far = d;
    }
    return far;
}

/* Where the base sits inside the active area. */
static void base_offset(const okp__container *ct, double *ox, double *oy)
{
    *ox = (double)ct->img_rect[0] - (double)ct->raw.active[0];
    *oy = (double)ct->img_rect[1] - (double)ct->raw.active[1];
}

static void model_from_plan(const okp__container *ct, const okp__lens_plan *plan, lens_model *m, double *cx, double *cy,
                            double *norm)
{
    memset(m, 0, sizeof *m);
    const double W = ct->img_rect[2], H = ct->img_rect[3];
    if (plan->has_warp) {
        double ox, oy;
        base_offset(ct, &ox, &oy);
        m->dng = 1;
        memcpy(m->kr, plan->warp.kr, sizeof m->kr);
        dng_geometry(ct, plan->warp.cx, plan->warp.cy, ox, oy, cx, cy, norm);
        return;
    }
    const okp__sony_lens *s = &ct->sony_lens;
    if (plan->sony_distortion) {
        m->nd = s->n_distortion;
        for (uint32_t i = 0; i < m->nd; i++) m->d[i] = 1.0 + (double)s->distortion[i] / 16384.0;
    }
    if (plan->sony_ca) {
        m->nc = s->n_ca / 2;
        for (uint32_t i = 0; i < m->nc; i++) {
            m->c[0][i] = 1.0 + (double)s->ca[i] / 2097152.0;
            m->c[1][i] = 1.0 + (double)s->ca[m->nc + i] / 2097152.0;
        }
    }
    *cx = 0.5 * W;
    *cy = 0.5 * H;
    *norm = 0.5 * sqrt(W * W + H * H);
    if (!(*norm > 1.0)) *norm = 1.0;
}

/* ---- the plan ---- */

static int any_nonzero(const int16_t *v, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (v[i]) return 1;
    return 0;
}

static void plan_cannot(okp__lens_plan *plan, int list, const okp__opcode *op, const char *why)
{
    if (op->flags & 1u) { /* optional: a reader that cannot apply it may skip it */
        plan->skipped++;
        return;
    }
    if (!plan->unsupported[0])
        snprintf(plan->unsupported, sizeof plan->unsupported, "OpcodeList%d needs opcode %u (%s), %s", list + 1,
                 (unsigned)op->id, op_name(op->id), why);
}

static int planes_differ(const okp__op_warp *w)
{
    if (w->planes != 3) return 0;
    for (int p = 0; p < 3; p += 2) {
        for (int k = 0; k < 4; k++)
            if (w->kr[p][k] != w->kr[1][k]) return 1;
        for (int k = 0; k < 2; k++)
            if (w->kt[p][k] != w->kt[1][k]) return 1;
    }
    return 0;
}

void okp__lens_plan_build(const okp__container *ct, okp__lens_plan *plan)
{
    memset(plan, 0, sizeof *plan);
    if (!ct || !ct->raw.present) return;
    const double W = ct->img_rect[2], H = ct->img_rect[3];
    const char *const not_here = "which is not supported in this list";
    const char *const bad = "whose parameters cannot be used";

    for (int l = 0; l < 3; l++) {
        const okp__opcode_list *ol = &ct->opcodes[l];
        if (!ol->present) continue;
        if (!ol->valid) {
            if (!plan->unsupported[0])
                snprintf(plan->unsupported, sizeof plan->unsupported, "OpcodeList%d is damaged or too long to read", l + 1);
            continue;
        }
        for (uint32_t i = 0; i < ol->n; i++) {
            const okp__opcode *op = &ol->op[i];
            if (l == 0 && op->id == OKP__OP_FIX_BAD_PIXELS_CONSTANT) {
                uint32_t constant, phase;
                if (okp__op_parse_bad_constant(op, &constant, &phase) != 0) {
                    plan_cannot(plan, l, op, bad);
                } else if (plan->bad_constant && plan->bad_value != constant) {
                    plan_cannot(plan, l, op, "a second time with another constant");
                } else {
                    plan->bad_constant = 1;
                    plan->bad_value = constant;
                }
            } else if (l == 1 && op->id == OKP__OP_GAIN_MAP) {
                okp__op_gainmap g;
                if (okp__op_parse_gainmap(op, &g) != 0) plan_cannot(plan, l, op, bad);
                else if (plan->n_gainmap >= OKP__LENS_MAX_GAINMAPS) plan_cannot(plan, l, op, "too many times");
                else plan->gainmap[plan->n_gainmap++] = g;
            } else if ((l == 1 || l == 2) && op->id == OKP__OP_FIX_VIGNETTE_RADIAL) {
                okp__op_radial g;
                uint32_t *n = l == 1 ? &plan->n_radial2 : &plan->n_radial3;
                /* The radii of the active area (list 2 reaches its corners: 1.0). */
                if (okp__op_parse_radial(op, &g) != 0 || !radial_plausible(&g, 1.0)) {
                    plan_cannot(plan, l, op, bad);
                } else if (*n >= OKP__LENS_MAX_RADIAL) {
                    plan_cannot(plan, l, op, "too many times");
                } else if (l == 1) {
                    plan->radial2[(*n)++] = g;
                } else {
                    plan->radial3_after_warp[*n] = (uint8_t)plan->has_warp;
                    plan->radial3[(*n)++] = g;
                }
            } else if (l == 2 && op->id == OKP__OP_WARP_RECTILINEAR) {
                okp__op_warp w;
                int ok = okp__op_parse_warp(op, &w) == 0;
                for (int p = 0; ok && p < 3; p++) ok = fabs(w.kt[p][0]) <= TANGENT_MAX && fabs(w.kt[p][1]) <= TANGENT_MAX;
                if (ok) {
                    lens_model m;
                    double ox, oy, cx, cy, norm;
                    memset(&m, 0, sizeof m);
                    m.dng = 1;
                    memcpy(m.kr, w.kr, sizeof m.kr);
                    base_offset(ct, &ox, &oy);
                    dng_geometry(ct, w.cx, w.cy, ox, oy, &cx, &cy, &norm);
                    ok = model_plausible(&m, rect_extent(cx, cy, 1.0 / norm, W, H));
                }
                if (!ok) plan_cannot(plan, l, op, bad);
                else if (plan->has_warp) plan_cannot(plan, l, op, "a second time");
                else {
                    plan->has_warp = 1;
                    plan->warp = w;
                }
            } else {
                int known = op->id >= 1 && op->id <= 14;
                plan_cannot(plan, l, op, known ? not_here : "which this version does not know");
            }
        }
    }
    if (plan->unsupported[0]) {
        /* Nothing is applied half: the file is not developable. */
        plan->bad_constant = 0;
        plan->n_gainmap = plan->n_radial2 = plan->n_radial3 = 0;
        plan->has_warp = 0;
        return;
    }

    /* Sony's tables (ARW only; a DNG speaks through its opcode lists). */
    if (ct->format == OKP__FMT_ARW && !plan->has_warp && W >= 1.0 && H >= 1.0) {
        const okp__sony_lens *s = &ct->sony_lens;
        const int d_on = s->status_distortion > 0 && s->status_distortion != 255;
        const int c_on = s->status_ca > 0 && s->status_ca != 255;
        if (d_on && s->n_distortion >= 2 && s->n_distortion <= OKP__LENS_MAX_KNOTS && any_nonzero(s->distortion, s->n_distortion))
            plan->sony_distortion = 1;
        if (c_on && s->n_ca >= 4 && s->n_ca % 2 == 0 && s->n_ca / 2 <= OKP__LENS_MAX_KNOTS && any_nonzero(s->ca, s->n_ca))
            plan->sony_ca = 1;
        if (plan->sony_distortion || plan->sony_ca) {
            lens_model m;
            double cx, cy, norm;
            model_from_plan(ct, plan, &m, &cx, &cy, &norm);
            if (!model_plausible(&m, rect_extent(cx, cy, 1.0 / norm, W, H))) plan->sony_distortion = plan->sony_ca = 0;
        }
    }

    if (plan->has_warp || plan->sony_distortion) plan->data |= OKP_IMG_LENS_DISTORTION;
    if ((plan->has_warp && planes_differ(&plan->warp)) || plan->sony_ca) plan->data |= OKP_IMG_LENS_CA;
    if (plan->n_gainmap || plan->n_radial2 || plan->n_radial3) plan->data |= OKP_IMG_LENS_VIGNETTE;
}

/* ---- the lens state ---- */

void okp__lens_free(okp__lens *L)
{
    if (!L) return;
    for (uint32_t i = 0; i < L->n_gainmap; i++) free(L->gainmap[i].gain);
    okp__gpu_free(L->gpu);
    free(L->fac[0]);
    free(L);
}

/* The corrected radius whose green image lies at the sensor radius `target`: the inverse of
 * h(r) = r F_green(r) on [0, r_hi], where h grows. */
static double invert_green(const lens_model *m, double target, double r_hi)
{
    double lo = 0.0, hi = r_hi;
    if (target >= r_hi * model_full(m, 1, r_hi)) return r_hi;
    for (int i = 0; i < 60; i++) {
        const double mid = 0.5 * (lo + hi);
        if (mid * model_full(m, 1, mid) < target) lo = mid;
        else hi = mid;
    }
    return 0.5 * (lo + hi);
}

static int build_warp(okp__lens *L, const okp__container *ct, const okp__lens_plan *plan, int want_d, int want_c)
{
    lens_model m;
    double norm;
    model_from_plan(ct, plan, &m, &L->cx, &L->cy, &norm);
    L->m = norm;
    L->inv_m = 1.0 / norm;
    const double r_ext = rect_extent(L->cx, L->cy, L->inv_m, ct->img_rect[2], ct->img_rect[3]);
    const double r_max = r_ext > 1e-9 ? r_ext : 1e-9;
    const size_t n = OKP__LENS_LUT_N + 2;
    double *lut = malloc(3 * n * sizeof *lut);
    if (!lut) return -1;
    for (int p = 0; p < 3; p++) L->fac[p] = lut + (size_t)p * n;
    L->lut_scale = (double)OKP__LENS_LUT_N / r_max;

    /* For CA alone: how far the inverse of the green radius may look, while every plane stays
     * plausible (within FACTOR_MIN..FACTOR_MAX and radially monotone). */
    double r_hi = r_max;
    if (want_c && !want_d) {
        double prev[3];
        for (int p = 0; p < 3; p++) prev[p] = r_max * model_full(&m, p, r_max);
        for (int i = 1; i <= 64; i++) {
            const double r = r_max * (1.0 + (double)i / 64.0);
            double h[3];
            int ok = 1;
            for (int p = 0; p < 3; p++) {
                const double f = model_full(&m, p, r);
                h[p] = r * f;
                if (!(f >= FACTOR_MIN && f <= FACTOR_MAX) || !(h[p] > prev[p])) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) break;
            for (int p = 0; p < 3; p++) prev[p] = h[p];
            r_hi = r;
        }
    }
    for (size_t i = 0; i < n; i++) {
        const double r = (double)i / L->lut_scale;
        if (want_d && want_c) {
            for (int p = 0; p < 3; p++) L->fac[p][i] = model_full(&m, p, r);
        } else if (want_d) {
            const double f = model_full(&m, 1, r);
            for (int p = 0; p < 3; p++) L->fac[p][i] = f;
        } else {
            const double q = invert_green(&m, r, r_hi), g = model_full(&m, 1, q);
            L->fac[0][i] = model_full(&m, 0, q) / g;
            L->fac[1][i] = 1.0;
            L->fac[2][i] = model_full(&m, 2, q) / g;
        }
    }
    /* Tangential terms (DNG only): with both switches each plane's own, for distortion alone
     * green's, for CA alone what a plane has beyond green (first order). */
    if (plan->has_warp) {
        for (int p = 0; p < 3; p++) {
            for (int k = 0; k < 2; k++) {
                const double own = plan->warp.kt[p][k], green = plan->warp.kt[1][k];
                L->kt[p][k] = want_d && want_c ? own : (want_d ? green : own - green);
                if (L->kt[p][k] != 0.0) L->tangential = 1;
            }
        }
    }
    L->warp = 1;
    L->per_plane = want_c;
    return 0;
}

static void radial_init(okp__lens_radial *r, const okp__container *ct, const okp__op_radial *op, double ox, double oy,
                        int after_warp)
{
    double m;
    dng_geometry(ct, op->cx, op->cy, ox, oy, &r->cx, &r->cy, &m);
    r->inv_m = 1.0 / m;
    memcpy(r->k, op->k, sizeof r->k);
    r->after_warp = after_warp;
}

int okp__lens_new(okp__lens **out, const okp__container *ct, uint32_t flags, float white_out, okp_err *err)
{
    *out = NULL;
    okp__lens_plan *plan = malloc(sizeof *plan);
    okp__lens *L = calloc(1, sizeof *L);
    if (!plan || !L) {
        free(plan);
        free(L);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    okp__lens_plan_build(ct, plan);
    if (plan->unsupported[0]) {
        int rc = okp__fail(err, OKP_E_UNSUPPORTED, "%s", plan->unsupported);
        free(plan);
        free(L);
        return rc;
    }
    const okp__raw *r = &ct->raw;
    L->white_out = white_out;
    L->bad_constant = plan->bad_constant && plan->bad_value <= 65535u;
    L->bad_value = plan->bad_value;
    L->area[0] = r->active[0];
    L->area[1] = r->active[1];
    L->area[2] = (int64_t)r->active[0] + r->active[2];
    L->area[3] = (int64_t)r->active[1] + r->active[3];
    if (L->area[2] > r->width) L->area[2] = r->width;
    if (L->area[3] > r->height) L->area[3] = r->height;

    int rc = OKP_OK;
    if (flags & OKP_LENS_VIGNETTE) {
        /* List 2: coordinates in stored raw pixels (the active area starts at active[0, 1]). */
        for (uint32_t i = 0; i < plan->n_gainmap && rc == OKP_OK; i++) {
            const okp__op_gainmap *g = &plan->gainmap[i];
            const size_t count = (size_t)g->points_v * g->points_h * g->map_planes;
            float *gain = malloc(count * sizeof *gain);
            if (!gain) {
                rc = okp__fail(err, OKP_E_NOMEM, "out of memory for a gain map");
                break;
            }
            for (size_t k = 0; k < count; k++) gain[k] = be_f32(g->gains + 4 * k);
            L->gainmap[L->n_gainmap].op = *g;
            L->gainmap[L->n_gainmap++].gain = gain;
        }
        for (uint32_t i = 0; i < plan->n_radial2; i++)
            radial_init(&L->radial2[L->n_radial2++], ct, &plan->radial2[i], -(double)r->active[0], -(double)r->active[1], 0);
        double ox, oy;
        base_offset(ct, &ox, &oy);
        for (uint32_t i = 0; i < plan->n_radial3; i++)
            radial_init(&L->radial3[L->n_radial3++], ct, &plan->radial3[i], ox, oy, plan->radial3_after_warp[i]);
        if (L->n_gainmap || L->n_radial2 || L->n_radial3) L->active |= OKP_LENS_VIGNETTE;
    }
    const int want_d = (flags & OKP_LENS_DISTORTION) && (plan->data & OKP_IMG_LENS_DISTORTION);
    const int want_c = (flags & OKP_LENS_CA) && (plan->data & OKP_IMG_LENS_CA);
    if (rc == OKP_OK && (want_d || want_c)) {
        if (build_warp(L, ct, plan, want_d, want_c) != 0) rc = okp__fail(err, OKP_E_NOMEM, "out of memory");
        else L->active |= (want_d ? OKP_LENS_DISTORTION : 0u) | (want_c ? OKP_LENS_CA : 0u);
    }
    free(plan);
    if (rc != OKP_OK) {
        okp__lens_free(L);
        return rc;
    }
    *out = L;
    return OKP_OK;
}

/* ---- stage 1: FixBadPixelsConstant ---- */

typedef struct bad_ctx {
    const okp__container *ct;
    const uint16_t       *cfa;
    size_t                stride;
    int64_t               x, y, w, h;     /* the decoded rectangle           */
    int64_t               area[4];        /* the valid CFA: x0, y0, x1, y1   */
    uint16_t              bad;
} bad_ctx;

/* The value of photosite (nx, ny) when it is a measurement: inside the valid CFA and not bad. */
static int bad_neighbour(const bad_ctx *c, int64_t nx, int64_t ny, uint32_t *v)
{
    if (nx < c->area[0] || ny < c->area[1] || nx >= c->area[2] || ny >= c->area[3]) return 0;
    uint16_t val;
    if (nx >= c->x && ny >= c->y && nx < c->x + c->w && ny < c->y + c->h) {
        val = c->cfa[(size_t)(ny - c->y) * c->stride + (size_t)(nx - c->x)];
    } else if (okp__decode_region(c->ct, (uint32_t)nx, (uint32_t)ny, 1, 1, &val, 1, 1, NULL, NULL) != OKP_OK) {
        return 0;
    }
    *v = val;
    return val != c->bad;
}

/*
 * The estimate for a bad photosite: of the two pairs of nearest photosites of its colour (the
 * diagonals for green, left-right and up-down two sites away for red and blue) the pair that
 * agrees better, averaged; when a pair is incomplete, whatever of the four is a measurement;
 * then the next ring; and when nothing around it measures, the site keeps its value.
 */
static uint16_t bad_estimate(const bad_ctx *c, int64_t x, int64_t y)
{
    static const int8_t near_g[4][2] = {{-1, -1}, {1, 1}, {1, -1}, {-1, 1}};
    static const int8_t near_rb[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
    static const int8_t far_g[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
    static const int8_t far_rb[4][2] = {{-2, -2}, {2, 2}, {2, -2}, {-2, 2}};
    const int green = okp__raw_cfa_color(&c->ct->raw, (uint32_t)x, (uint32_t)y) == OKP__CFA_G;
    const int8_t (*near)[2] = green ? near_g : near_rb, (*far)[2] = green ? far_g : far_rb;
    uint32_t v[4] = {0, 0, 0, 0};
    int ok[4];
    for (int k = 0; k < 4; k++) ok[k] = bad_neighbour(c, x + near[k][0], y + near[k][1], &v[k]);
    const int a = ok[0] && ok[1], b = ok[2] && ok[3];
    if (a && b) {
        const uint32_t da = v[0] > v[1] ? v[0] - v[1] : v[1] - v[0], db = v[2] > v[3] ? v[2] - v[3] : v[3] - v[2];
        return (uint16_t)(da <= db ? (v[0] + v[1] + 1) / 2 : (v[2] + v[3] + 1) / 2);
    }
    if (a) return (uint16_t)((v[0] + v[1] + 1) / 2);
    if (b) return (uint16_t)((v[2] + v[3] + 1) / 2);
    uint32_t sum = 0, n = 0;
    for (int k = 0; k < 4; k++) {
        if (!ok[k]) continue;
        sum += v[k];
        n++;
    }
    if (!n) {
        for (int k = 0; k < 4; k++) {
            uint32_t f;
            if (!bad_neighbour(c, x + far[k][0], y + far[k][1], &f)) continue;
            sum += f;
            n++;
        }
    }
    return n ? (uint16_t)((sum + n / 2) / n) : c->bad;
}

int okp__lens_fix_bad(const okp__lens *L, const okp__container *ct, uint16_t *cfa, size_t stride, uint32_t x,
                      uint32_t y, uint32_t w, uint32_t h, okp_err *err)
{
    if (!okp__lens_has_bad(L)) return OKP_OK;
    bad_ctx c;
    c.ct = ct;
    c.cfa = cfa;
    c.stride = stride;
    c.x = x;
    c.y = y;
    c.w = w;
    c.h = h;
    memcpy(c.area, L->area, sizeof c.area);
    c.bad = (uint16_t)L->bad_value;
    /* Estimates are made from the values as decoded, so they are collected first and written
     * afterwards: a repaired site must not pass as a measurement for its neighbour. */
    struct fix {
        size_t   at;
        uint16_t v;
    } *fixes = NULL;
    size_t n = 0, cap = 0;
    for (uint32_t j = 0; j < h; j++) {
        const uint16_t *row = cfa + (size_t)j * stride;
        unsigned any = 0;
        for (uint32_t i = 0; i < w; i++) any |= row[i] == c.bad;
        if (!any) continue;
        for (uint32_t i = 0; i < w; i++) {
            if (row[i] != c.bad) continue;
            if (n == cap) {
                const size_t grown = cap ? cap * 2 : 256;
                void *p = realloc(fixes, grown * sizeof *fixes);
                if (!p) {
                    free(fixes);
                    return okp__fail(err, OKP_E_NOMEM, "out of memory");
                }
                fixes = p;
                cap = grown;
            }
            fixes[n].at = (size_t)j * stride + i;
            fixes[n++].v = bad_estimate(&c, (int64_t)x + i, (int64_t)y + j);
        }
    }
    for (size_t k = 0; k < n; k++) cfa[fixes[k].at] = fixes[k].v;
    free(fixes);
    return OKP_OK;
}

/* ---- stage 3: gains on the linear CFA ---- */

static inline double radial_gain(const okp__lens_radial *g, double x, double y)
{
    const double dx = (x - g->cx) * g->inv_m, dy = (y - g->cy) * g->inv_m, r2 = dx * dx + dy * dy;
    return 1.0 + r2 * (g->k[0] + r2 * (g->k[1] + r2 * (g->k[2] + r2 * (g->k[3] + r2 * g->k[4]))));
}

/* A position on one axis of a gain map: the cell and the weight of its far end. `rel` is the
 * relative coordinate (0..1 across the image) of a pixel centre. */
static inline void map_axis(double rel, double origin, double spacing, uint32_t points, uint32_t *i0, uint32_t *i1,
                            float *w)
{
    double t = points > 1 ? (rel - origin) / spacing : 0.0;
    if (!(t > 0.0)) t = 0.0;
    if (t > (double)(points - 1)) t = (double)(points - 1);
    uint32_t i = (uint32_t)t;
    if (i + 1 >= points) i = points > 1 ? points - 2 : 0;
    *i0 = i;
    *i1 = points > 1 ? i + 1 : i;
    *w = (float)(t - (double)i);
}

#define CFA_GAIN_LIMIT 1.0e6f

void okp__lens_cfa_gain(const okp__lens *L, int64_t x0, int64_t y0, size_t w, size_t h, float *lin, size_t stride)
{
    if (!okp__lens_has_cfa_gain(L)) return;
    const int64_t ax0 = L->area[0], ay0 = L->area[1], ax1 = L->area[2], ay1 = L->area[3];
    const double aw = (double)(ax1 - ax0), ah = (double)(ay1 - ay0);
    for (size_t j = 0; j < h; j++) {
        /* A mirrored photosite takes the gain of the photosite it mirrors. */
        const int64_t ya = okp__mirror_index(y0 + (int64_t)j, ay0, ay1) - ay0;
        float *restrict row = lin + j * stride;
        for (uint32_t k = 0; k < L->n_gainmap; k++) {
            const okp__op_gainmap *g = &L->gainmap[k].op;
            /* CFA data is one plane: a map for another plane touches nothing here. */
            if (g->plane != 0 || ya < (int64_t)g->top || ya >= (int64_t)g->bottom || (ya - (int64_t)g->top) % g->row_pitch != 0)
                continue;
            uint32_t r0, r1;
            float wv;
            map_axis(((double)ya + 0.5) / ah, g->origin_v, g->spacing_v, g->points_v, &r0, &r1, &wv);
            const float *m0 = L->gainmap[k].gain + (size_t)r0 * g->points_h * g->map_planes;
            const float *m1 = L->gainmap[k].gain + (size_t)r1 * g->points_h * g->map_planes;
            for (size_t i = 0; i < w; i++) {
                const int64_t xa = okp__mirror_index(x0 + (int64_t)i, ax0, ax1) - ax0;
                if (xa < (int64_t)g->left || xa >= (int64_t)g->right || (xa - (int64_t)g->left) % g->col_pitch != 0) continue;
                uint32_t c0, c1;
                float wh;
                map_axis(((double)xa + 0.5) / aw, g->origin_h, g->spacing_h, g->points_h, &c0, &c1, &wh);
                const size_t o0 = (size_t)c0 * g->map_planes, o1 = (size_t)c1 * g->map_planes;
                const float top = m0[o0] + wh * (m0[o1] - m0[o0]), bottom = m1[o0] + wh * (m1[o1] - m1[o0]);
                row[i] *= top + wv * (bottom - top);
            }
        }
        for (uint32_t k = 0; k < L->n_radial2; k++) {
            const double yc = (double)(ya + ay0) + 0.5;
            for (size_t i = 0; i < w; i++) {
                const int64_t xr = okp__mirror_index(x0 + (int64_t)i, ax0, ax1);
                row[i] *= (float)radial_gain(&L->radial2[k], (double)xr + 0.5, yc);
            }
        }
        /* Sixteen maps of the largest gain each would leave the range of a float: keep what
         * stage 3 receives a number (a linear value is of the order of 1). */
        for (size_t i = 0; i < w; i++) {
            const float v = row[i];
            row[i] = v > -CFA_GAIN_LIMIT ? (v < CFA_GAIN_LIMIT ? v : CFA_GAIN_LIMIT) : -CFA_GAIN_LIMIT;
        }
    }
}

/* ---- stage 5 ---- */

static inline void cubic_weights(float t, float w[4])
{
    /* Catmull-Rom: Keys' cubic convolution kernel with a = -1/2. w = (0, 1, 0, 0) at t = 0. */
    const float t2 = t * t, t3 = t2 * t;
    w[0] = 0.5f * (2.0f * t2 - t3 - t);
    w[1] = 0.5f * (3.0f * t3 - 5.0f * t2 + 2.0f);
    w[2] = 0.5f * (4.0f * t2 - 3.0f * t3 + t);
    w[3] = 0.5f * (t3 - t2);
}

static inline int32_t clampi(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

void okp__k_warp_row(const float *restrict src, size_t stride, const int32_t win[4], int32_t bw, int32_t bh,
                     const float *restrict xy, int planes, float *restrict dst, size_t n)
{
    const int32_t wx0 = win[0], wy0 = win[1], wx1 = win[0] + win[2] - 1, wy1 = win[1] + win[3] - 1;
    const float lo = -2.0f, uhi = (float)bw + 1.0f, vhi = (float)bh + 1.0f;
    for (size_t i = 0; i < n; i++) {
        for (int p = 0; p < planes; p++) {
            float u = xy[(i * (size_t)planes + (size_t)p) * 2], v = xy[(i * (size_t)planes + (size_t)p) * 2 + 1];
            /* Far outside the image every tap is the edge pixel anyway; the clamp also turns a
             * NaN into a position and keeps the conversion to an integer defined. */
            u = u >= lo ? u : lo;
            u = u <= uhi ? u : uhi;
            v = v >= lo ? v : lo;
            v = v <= vhi ? v : vhi;
            const float fu = floorf(u), fv = floorf(v);
            const int32_t ix = (int32_t)fu, iy = (int32_t)fv;
            float wx[4], wy[4];
            cubic_weights(u - fu, wx);
            cubic_weights(v - fv, wy);
            size_t xo[4];
            const float *row[4];
            /* A complete 4x4 footprint inside the source window needs no edge clamps. */
            if (ix > wx0 && ix + 2 <= wx1 && iy > wy0 && iy + 2 <= wy1) {
                const float *q = src + (size_t)(iy - 1 - wy0) * stride + (size_t)(ix - 1 - wx0) * 3;
                for (int k = 0; k < 4; k++) {
                    xo[k] = (size_t)k * 3;
                    row[k] = q + (size_t)k * stride;
                }
            } else {
                for (int k = 0; k < 4; k++) {
                    xo[k] = (size_t)(clampi(clampi(ix - 1 + k, 0, bw - 1), wx0, wx1) - wx0) * 3;
                    row[k] = src + (size_t)(clampi(clampi(iy - 1 + k, 0, bh - 1), wy0, wy1) - wy0) * stride;
                }
            }
            const int c0 = planes == 1 ? 0 : p, c1 = planes == 1 ? 3 : p + 1;
            for (int c = c0; c < c1; c++) {
                float line[4];
                for (int k = 0; k < 4; k++) {
                    const float *q = row[k] + c;
                    line[k] = wx[0] * q[xo[0]] + wx[1] * q[xo[1]] + wx[2] * q[xo[2]] + wx[3] * q[xo[3]];
                }
                float val = wy[0] * line[0] + wy[1] * line[1] + wy[2] * line[2] + wy[3] * line[3];
                /* Limit the overshoot: stay inside the range of the four pixels around the
                 * position, widened by an eighth of its ends. In scene-linear light the lobes
                 * of the cubic would otherwise draw a dark line beside every blown highlight
                 * (a step from 2.0 to 0.1 undershoots to -0.04); an eighth is 0.2 stops, and
                 * leaves the cubic free to rebuild a peak that lies between two pixels. */
                const float a = row[1][xo[1] + (size_t)c], b = row[1][xo[2] + (size_t)c];
                const float d = row[2][xo[1] + (size_t)c], e = row[2][xo[2] + (size_t)c];
                float lo4 = a < b ? a : b, hi4 = a > b ? a : b;
                const float lo5 = d < e ? d : e, hi5 = d > e ? d : e;
                lo4 = lo4 < lo5 ? lo4 : lo5;
                hi4 = hi4 > hi5 ? hi4 : hi5;
                lo4 -= OKP__LENS_OVERSHOOT * fabsf(lo4);
                hi4 += OKP__LENS_OVERSHOOT * fabsf(hi4);
                val = val < lo4 ? lo4 : (val > hi4 ? hi4 : val);
                dst[i * 3 + (size_t)c] = val;
            }
        }
    }
}

void okp__k_gain_row(float *restrict rgb, const float *restrict gain, size_t n, float cap)
{
    for (size_t i = 0; i < n * 3; i++) {
        const float v = rgb[i] * gain[i];
        rgb[i] = v < cap ? v : cap; /* a blown area stays one white (and a NaN is one) */
    }
}

/* Source positions of one row of destination pixels (see okp__k_warp_row). The arithmetic is
 * in double and depends on the pixel's position in the base only. */
void okp__lens_row_coords(const okp__lens *L, uint32_t scale, uint32_t x0, uint32_t y, uint32_t n, float *restrict xy)
{
    const double s = (double)scale, inv_s = 1.0 / s;
    const double py = ((double)y + 0.5) * s - L->cy, dy = py * L->inv_m;
    const int planes = L->per_plane ? 3 : 1;
    const double last = (double)OKP__LENS_LUT_N;
    for (uint32_t i = 0; i < n; i++) {
        const double px = ((double)(x0 + i) + 0.5) * s - L->cx, dx = px * L->inv_m;
        const double r2 = dx * dx + dy * dy;
        double t = sqrt(r2) * L->lut_scale;
        if (!(t < last)) t = last; /* also NaN */
        const uint32_t k = (uint32_t)t;
        const double f = t - (double)k;
        for (int p = 0; p < planes; p++) {
            const int plane = planes == 3 ? p : 1;
            const double *lut = L->fac[plane];
            const double F = lut[k] + f * (lut[k + 1] - lut[k]);
            double sx = px * F, sy = py * F;
            if (L->tangential) {
                const double *kt = L->kt[plane];
                sx += L->m * (kt[0] * (2.0 * dx * dy) + kt[1] * (r2 + 2.0 * dx * dx));
                sy += L->m * (kt[1] * (2.0 * dx * dy) + kt[0] * (r2 + 2.0 * dy * dy));
            }
            xy[((size_t)i * (size_t)planes + (size_t)p) * 2] = (float)((L->cx + sx) * inv_s - 0.5);
            xy[((size_t)i * (size_t)planes + (size_t)p) * 2 + 1] = (float)((L->cy + sy) * inv_s - 0.5);
        }
    }
}

/* The vignetting gains of one row of destination pixels, one per channel. A gain that follows
 * the warp in the list is a function of the corrected position; one that precedes it, of the
 * position on the sensor, which is where each plane is read from (xy; NULL when the picture
 * is not warped), clamped to the base so edge-repeated taps keep the edge pixel's gain. */
static void lens_row_gain(const okp__lens *L, uint32_t scale, uint32_t bw, uint32_t bh, uint32_t x0, uint32_t y,
                          uint32_t n, const float *xy, float *restrict gain)
{
    const double s = (double)scale;
    const double umax = bw > 0 ? (double)(bw - 1) : 0.0, vmax = bh > 0 ? (double)(bh - 1) : 0.0;
    const int planes = L->per_plane ? 3 : 1;
    const double py = ((double)y + 0.5) * s;
    for (uint32_t i = 0; i < n; i++) {
        const double px = ((double)(x0 + i) + 0.5) * s;
        double after = 1.0, before[3] = {1.0, 1.0, 1.0};
        for (uint32_t k = 0; k < L->n_radial3; k++) {
            const okp__lens_radial *g = &L->radial3[k];
            if (g->after_warp || !xy) {
                after *= radial_gain(g, px, py);
                continue;
            }
            for (int p = 0; p < planes; p++) {
                const float *q = xy + ((size_t)i * (size_t)planes + (size_t)p) * 2;
                const double u = q[0] > 0.0f ? ((double)q[0] < umax ? (double)q[0] : umax) : 0.0;
                const double v = q[1] > 0.0f ? ((double)q[1] < vmax ? (double)q[1] : vmax) : 0.0;
                before[p] *= radial_gain(g, (u + 0.5) * s, (v + 0.5) * s);
            }
            if (planes == 1) before[1] = before[2] = before[0];
        }
        for (int c = 0; c < 3; c++) gain[(size_t)i * 3 + (size_t)c] = (float)(after * before[c]);
    }
}

size_t okp__lens_scratch_floats(const okp__lens *L, uint32_t w)
{
    /* The positions of a row (2 floats per plane and pixel) and its gains (3 per pixel). */
    return (size_t)w * (L && L->per_plane ? 6u : 2u) + (size_t)w * 3u + 16u;
}

void okp__lens_window(const okp__lens *L, uint32_t scale, uint32_t bw, uint32_t bh, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, float *scratch, int32_t win[4])
{
    const int planes = L->per_plane ? 3 : 1;
    const int32_t maxx = (int32_t)bw - 1, maxy = (int32_t)bh - 1;
    const float lo = -2.0f, uhi = (float)bw + 1.0f, vhi = (float)bh + 1.0f;
    /* Floor, tap offsets and edge clamping are monotone. Reduce the coordinates
     * first, then do the integer work just once per window, not per channel/tap. */
    float xmin = uhi, xmax = lo, ymin = vhi, ymax = lo;
    for (uint32_t j = 0; j < h; j++) {
        okp__lens_row_coords(L, scale, x, y + j, w, scratch);
        const size_t count = (size_t)w * (size_t)planes;
        for (size_t i = 0; i < count; i++) {
            /* Map NaN to the low edge just as the sampler does. */
            const float u = scratch[2 * i] >= lo ? scratch[2 * i] : lo;
            const float v = scratch[2 * i + 1] >= lo ? scratch[2 * i + 1] : lo;
            if (u < xmin) xmin = u;
            if (u > xmax) xmax = u;
            if (v < ymin) ymin = v;
            if (v > ymax) ymax = v;
        }
    }
    const int32_t x0 = clampi((int32_t)floorf(xmin) - 1, 0, maxx);
    const int32_t y0 = clampi((int32_t)floorf(ymin) - 1, 0, maxy);
    const int32_t x1 = clampi((int32_t)floorf(xmax <= uhi ? xmax : uhi) + 2, 0, maxx);
    const int32_t y1 = clampi((int32_t)floorf(ymax <= vhi ? ymax : vhi) + 2, 0, maxy);
    win[0] = x0;
    win[1] = y0;
    win[2] = x1 - x0 + 1;
    win[3] = y1 - y0 + 1;
}

void okp__lens_rows(const okp__lens *L, uint32_t scale, uint32_t bw, uint32_t bh, const float *src,
                    size_t src_stride, const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    float *dst, size_t dst_stride, float *scratch)
{
    const int planes = L->per_plane ? 3 : 1;
    if (L->gpu && scale == 1 && okp__gpu_warp(L, bw, bh, src, src_stride, win, x, y, w, h, dst, dst_stride)) return;
    float *xy = scratch, *gain = scratch + (size_t)w * (size_t)planes * 2;
    for (uint32_t j = 0; j < h; j++) {
        float *out = dst + (size_t)j * dst_stride;
        if (L->warp) {
            okp__lens_row_coords(L, scale, x, y + j, w, xy);
            okp__k_warp_row(src, src_stride, win, (int32_t)bw, (int32_t)bh, xy, planes, out, w);
        } else {
            const float *in = src + (size_t)((int32_t)(y + j) - win[1]) * src_stride + (size_t)((int32_t)x - win[0]) * 3;
            if (in != out) memcpy(out, in, (size_t)w * 3 * sizeof(float));
        }
        if (L->n_radial3) {
            lens_row_gain(L, scale, bw, bh, x, y + j, w, L->warp ? xy : NULL, gain);
            okp__k_gain_row(out, gain, w, L->white_out);
        }
    }
}

/* ---- drivers ---- */

int okp__lens_develop_rect(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err)
{
    if (!dv || !dv->ct || !dst) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    const okp__lens *L = dv->lc;
    if (!okp__lens_has_stage5(L)) return okp__develop_camera_rect(dv, scale, x, y, w, h, dst, dst_stride, cancel, err);
    if (scale != 1 && scale != 2 && scale != 4 && scale != 8) return okp__fail(err, OKP_E_INVALID, "scale must be 1, 2, 4 or 8");
    uint32_t bw, bh;
    okp__base_size(dv->rect[2], dv->rect[3], scale, &bw, &bh);
    if (w == 0 || h == 0 || (uint64_t)x + w > bw || (uint64_t)y + h > bh || dst_stride < (size_t)w * 3)
        return okp__fail(err, OKP_E_INVALID, "rectangle %u,%u %ux%u is not inside the %ux%u base", (unsigned)x,
                         (unsigned)y, (unsigned)w, (unsigned)h, (unsigned)bw, (unsigned)bh);

    const uint32_t bmax = w < OKP__LENS_BLOCK ? w : OKP__LENS_BLOCK;
    float *scratch = okp__aligned_alloc(okp__lens_scratch_floats(L, L->warp ? bmax : w) * sizeof(float));
    if (!scratch) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = OKP_OK;
    if (!L->warp) {
        /* Gain only: the rectangle itself, in place. */
        rc = okp__develop_camera_rect(dv, scale, x, y, w, h, dst, dst_stride, cancel, err);
        if (rc == OKP_OK) {
            const int32_t win[4] = {(int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h};
            okp__lens_rows(L, scale, bw, bh, dst, dst_stride, win, x, y, w, h, dst, dst_stride, scratch);
        }
        okp__aligned_free(scratch);
        return rc;
    }
    float *src = NULL;
    size_t src_floats = 0;
    for (uint32_t by = 0; rc == OKP_OK && by < h; by += OKP__LENS_BLOCK) {
        const uint32_t ch = h - by < OKP__LENS_BLOCK ? h - by : OKP__LENS_BLOCK;
        for (uint32_t bx = 0; rc == OKP_OK && bx < w; bx += OKP__LENS_BLOCK) {
            const uint32_t cw = w - bx < OKP__LENS_BLOCK ? w - bx : OKP__LENS_BLOCK;
            int32_t win[4];
            okp__lens_window(L, scale, bw, bh, x + bx, y + by, cw, ch, scratch, win);
            /* A plausible warp (model_plausible) reads little more than the block; this bound
             * is a guard for memory, never reached by one. */
            if ((uint64_t)win[2] * (uint64_t)win[3] > 64u * (uint64_t)(OKP__LENS_BLOCK + 8u) * (OKP__LENS_BLOCK + 8u)) {
                rc = okp__fail(err, OKP_E_FORMAT, "the lens correction of the file reads too far");
                break;
            }
            const size_t stride = ((size_t)win[2] * 3 + 15u) & ~(size_t)15u, need = stride * (size_t)win[3];
            if (need > src_floats) {
                okp__aligned_free(src);
                src = okp__aligned_alloc(need * sizeof(float));
                src_floats = src ? need : 0;
                if (!src) {
                    rc = okp__fail(err, OKP_E_NOMEM, "out of memory for %zu bytes of the camera image", need * sizeof(float));
                    break;
                }
            }
            rc = okp__develop_camera_rect(dv, scale, (uint32_t)win[0], (uint32_t)win[1], (uint32_t)win[2], (uint32_t)win[3],
                                          src, stride, cancel, err);
            if (rc != OKP_OK) break;
            okp__lens_rows(L, scale, bw, bh, src, stride, win, x + bx, y + by, cw, ch,
                           dst + (size_t)by * dst_stride + (size_t)bx * 3, dst_stride, scratch);
        }
    }
    okp__aligned_free(src);
    okp__aligned_free(scratch);
    return rc;
}

#define PREVIEW_ROWS 16u /* rows per piece of the preview builder's two passes */

typedef struct preview_job {
    okp__develop     *dv;
    uint32_t          scale, w, h;
    float            *cam;
    size_t            cam_stride;
    float            *px;
    size_t            stride;
    const okp_cancel *cancel;
    pthread_mutex_t   err_mu;
    okp_err           err;
} preview_job;

static void preview_fail(preview_job *j, const okp_err *local)
{
    pthread_mutex_lock(&j->err_mu);
    if (j->err.status == OKP_OK) j->err = *local;
    pthread_mutex_unlock(&j->err_mu);
}

static int preview_develop(void *arg, uint32_t begin, uint32_t end)
{
    preview_job *j = arg;
    okp_err local;
    memset(&local, 0, sizeof local);
    int rc = okp__develop_camera_rect(j->dv, j->scale, 0, begin, j->w, end - begin, j->cam + (size_t)begin * j->cam_stride,
                                      j->cam_stride, j->cancel, &local);
    if (rc != OKP_OK) preview_fail(j, &local);
    return rc;
}

static int preview_warp(void *arg, uint32_t begin, uint32_t end)
{
    preview_job *j = arg;
    const okp__lens *L = j->dv->lc;
    float *scratch = okp__aligned_alloc(okp__lens_scratch_floats(L, j->w) * sizeof(float));
    if (!scratch) {
        okp_err local;
        okp__fail(&local, OKP_E_NOMEM, "out of memory");
        preview_fail(j, &local);
        return OKP_E_NOMEM;
    }
    const int32_t win[4] = {0, 0, (int32_t)j->w, (int32_t)j->h};
    okp__lens_rows(L, j->scale, j->w, j->h, j->cam, j->cam_stride, win, 0, begin, j->w, end - begin,
                   j->px + (size_t)begin * j->stride, j->stride, scratch);
    for (uint32_t y = begin; y < end; y++) okp__k_cam_to_work(j->px + (size_t)y * j->stride, j->w, j->dv->cam);
    okp__aligned_free(scratch);
    return OKP_OK;
}

int okp__lens_preview_build(okp__develop *dv, uint32_t scale, uint32_t w, uint32_t h, float *px, size_t stride,
                            const okp_cancel *cancel, okp_err *err)
{
    preview_job j;
    memset(&j, 0, sizeof j);
    j.dv = dv;
    j.scale = scale;
    j.w = w;
    j.h = h;
    j.px = px;
    j.stride = stride;
    j.cancel = cancel;
    j.cam_stride = ((size_t)w * 3 + 15u) & ~(size_t)15u;
    j.cam = okp__aligned_alloc(j.cam_stride * h * sizeof(float));
    if (!j.cam) return okp__fail(err, OKP_E_NOMEM, "out of memory for the %ux%u camera image", (unsigned)w, (unsigned)h);
    pthread_mutex_init(&j.err_mu, NULL);
    const uint32_t grain = PREVIEW_ROWS / scale ? PREVIEW_ROWS / scale : 1;
    okp__pool *pool = okp__ctx_pool(dv->img->ctx);
    int rc = okp__pool_ranges(pool, h, grain, dv->threads, preview_develop, &j, cancel);
    if (rc == OKP_OK) rc = okp__pool_ranges(pool, h, PREVIEW_ROWS, dv->threads, preview_warp, &j, cancel);
    pthread_mutex_destroy(&j.err_mu);
    okp__aligned_free(j.cam);
    if (rc != OKP_OK) {
        if (j.err.status == rc && err) *err = j.err;
        else okp__fail(err, rc, rc == OKP_E_CANCELLED ? "cancelled" : "cannot develop the image");
    }
    return rc;
}
