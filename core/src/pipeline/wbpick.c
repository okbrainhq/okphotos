/*
 * wbpick.c - okp_base_wb_pick: the white-balance picker (docs/PIPELINE.md section 16.10).
 *
 * Stage 7 (wb.c, profile/profile.c) turns a light (temp, tint) into a matrix on the base. The
 * picker runs it backwards: given a patch of the base, which light makes that matrix send the
 * patch to R = G = B?
 *
 *  - Image with a camera profile. The stage 7 matrix is
 *        m = cam_to_work(light) * diag(g / n(light)) * W
 *    where W undoes the base's stage 6 conversion and g is the reference neutral it pairs with
 *    (okp__image_stage7: the reference light of the automatic profile, or the as-shot neutral
 *    when another profile is named). cam_to_work sends (1,1,1) to (1,1,1) and is invertible,
 *    so m b is neutral exactly when g * (W b) is proportional to n(light): the camera RGB behind
 *    the patch IS the camera neutral of the light. The profile maths turn a neutral into a
 *    white (okp__cam_neutral_to_xy, DNG 1.4 chapter 6) and a white into temp / tint
 *    (okp__cct_from_xy, the exact inverse of the scale).
 *  - Image without a camera (generic: the synthetic chart). m = Bradford(light -> as-shot) in
 *    the working space, so m b is neutral (D65) exactly when the light's white is
 *    Bradford(D65 -> as-shot) applied to the XYZ of b.
 *
 * Reads the base through okp__base_read_rect (base/base.h), which serves bases held whole and
 * the tile-based scale-1 base of a file alike, and maps the point with the renderer's geometry
 * (okp__geom_*), so the picked pixel is the one the user sees. Pure function of its inputs; no
 * allocation of its own (a tile that is not resident is developed into the tile cache).
 */
#include "okp_internal.h"
#include "base/base.h"
#include "profile/profile.h"

#include <math.h>
#include <string.h>

/* A pixel of a base without a camera (the synthetic chart) is clipped when a channel reaches
   this fraction of 1.0, the white level. */
#define WB_PICK_CLIP_FRACTION 0.98
/* A pixel of a file's base is clipped when a channel of its camera RGB reaches the knee of
   the highlight rule of stage 3 (OKP__HL_KNEE of the level at which the sensor may clip,
   base/base.h, docs/PIPELINE.md 17.3). From the knee on stage 3 may have put an estimate from
   the other two colours in the place of what the sensor measured, and an estimate made with
   the as-shot multipliers says nothing about the light. Below the knee a photosite is exactly
   what was measured. (Measured on the overexposed samples, WP-A4: with 0.98 of the clip level
   here, the rule had moved R/G or B/G of accepted scale-2 samples by up to 3 %. A preview
   base cannot show a few clipped photosites inside a block: docs/PIPELINE.md 16.10.) */
#define WB_PICK_KNEE ((double)OKP__HL_KNEE)
/* The sample is too dark when a channel of its mean camera RGB is below this, in units of the
   white level: ten stops down, where noise and black-level error dominate the colour. */
#define WB_PICK_DARK (1.0 / 1024.0)

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* The colour model a pick needs: how to get from a base pixel to camera RGB, and to a light. */
typedef struct pick_model {
    int                   generic;
    double                ref_temp, ref_tint; /* generic: the light the base counts as shot at */
    double                raw[9];      /* base pixel -> camera RGB before the as-shot multipliers,
                                          in units of the white level (generic: identity)      */
    double                limit;       /* a camera RGB channel at or above it: clipped         */
    double                neutral[9];  /* base pixel -> camera neutral of the light the stage 7
                                          matrix of the chosen profile makes it neutral under   */
    const okp__cam_color *cam;         /* camera model of the chosen profile                    */
} pick_model;

static void make_generic(pick_model *pm)
{
    memset(pm, 0, sizeof *pm);
    pm->generic = 1;
    pm->ref_temp = OKP__WB_DEFAULT_TEMP;
    pm->ref_tint = OKP__WB_DEFAULT_TINT;
    okp__m3_identity(pm->raw);
    okp__m3_identity(pm->neutral);
    pm->limit = WB_PICK_CLIP_FRACTION;
}

/* Mirrors okp__image_stage7 case by case, so that the pick is the inverse of what renders. */
static void model_init(pick_model *pm, const okp_image *img, const char *profile_id, okp__img_color *base,
                       okp__img_color *other)
{
    if (okp__img_color_init(base, img, NULL, NULL) != OKP_OK || base->generic) {
        make_generic(pm);
        if (base->generic) { /* e.g. a camera-less image: its own reference light */
            pm->ref_temp = base->temp;
            pm->ref_tint = base->tint;
        }
        return;
    }
    memset(pm, 0, sizeof *pm);

    /* Camera RGB behind a base pixel b: neutral * (inverse(stage 6) b). This is what stage 3
       saw before its as-shot multipliers 1 / neutral, in units of the white level. */
    double w2c[9];
    if (okp__m3_inv(base->cam_to_work, w2c) != 0) {
        make_generic(pm);
        return;
    }
    double d[9] = {base->neutral[0], 0, 0, 0, base->neutral[1], 0, 0, 0, base->neutral[2]};
    okp__m3_mul(d, w2c, pm->raw);
    double black = 0.0;
    for (int i = 0; i < 4; i++)
        if (base->levels.black[i] > black) black = base->levels.black[i];
    const okp__levels *lv = &base->levels;
    double clip = lv->white > black && lv->linear_max > black ? (lv->linear_max - black) / (lv->white - black) : 1.0;
    if (!(clip > 0.0 && clip <= 1.0)) clip = 1.0;
    pm->limit = WB_PICK_KNEE * clip;

    const int q2_color = okp__profile_is_leica_q2_color(img, profile_id);
    const okp__profile *named = NULL;
    if (!q2_color && profile_id && *profile_id && strcmp(profile_id, "auto") != 0)
        named = okp__profile_find_id(profile_id);
    if ((q2_color || (named && named != base->profile)) && okp__img_color_init(other, img, profile_id, NULL) == OKP_OK
        && !other->generic) {
        /* stage 7: m = c2w_named(n) * diag(base neutral / n) * inverse(base stage 6) */
        memcpy(pm->neutral, pm->raw, sizeof pm->neutral);
        pm->cam = &other->cam;
        return;
    }
    /* stage 7: m = c2w(n) * diag(reference neutral / n) * reference work_to_cam */
    double r[9] = {base->ref_neutral[0], 0, 0, 0, base->ref_neutral[1], 0, 0, 0, base->ref_neutral[2]};
    okp__m3_mul(r, base->ref_work_to_cam, pm->neutral);
    pm->cam = &base->cam;
}

/* The light under which the base colour `b` (the sample mean) is neutral. 0, or -1 when the
   colour does not name a light (a channel without light). */
static int light_of(const pick_model *pm, const double b[3], double *temp, double *tint)
{
    double xy[2];
    if (pm->generic) {
        double w2x[9], a[9], xyz[3], ref_xy[2];
        okp__work_to_xyz(w2x);
        okp__m3_vec(w2x, b, xyz);
        okp__cct_to_xy(pm->ref_temp, pm->ref_tint, ref_xy);
        okp__bradford(okp__xy_d65, ref_xy, a);
        okp__m3_vec(a, xyz, xyz);
        if (okp__xyz_to_xy(xyz, xy) != 0) return -1;
    } else {
        double n[3];
        okp__m3_vec(pm->neutral, b, n);
        if (!(n[0] > 0.0 && n[1] > 0.0 && n[2] > 0.0) || !isfinite(n[0] + n[1] + n[2])) return -1;
        n[0] /= n[1];
        n[2] /= n[1];
        n[1] = 1.0;
        if (okp__cam_neutral_to_xy(pm->cam, n, xy) != 0) return -1;
    }
    okp__cct_from_xy(xy, temp, tint);
    if (!isfinite(*temp) || !isfinite(*tint)) return -1;
    return 0;
}

int okp_base_wb_pick(okp_base *base, const okp_params *params, double x, double y, uint32_t view_flags,
                     okp_wb_pick *out, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !params || !out) return okp__fail(err, OKP_E_INVALID, "okp_base_wb_pick: NULL argument");
    if (!(x >= -1e-6 && x <= 1.0 + 1e-6) || !(y >= -1e-6 && y <= 1.0 + 1e-6))
        return okp__fail(err, OKP_E_INVALID, "okp_base_wb_pick: the point must lie in 0..1");
    if (view_flags & ~(uint32_t)OKP_VIEW_NO_CROP)
        return okp__fail(err, OKP_E_INVALID, "okp_base_wb_pick: unknown view flag");
    okp__geom g;
    int rc = okp__geom_init(&g, base->width, base->height, base->img->orientation, params, view_flags, err);
    if (rc != OKP_OK) return rc;

    okp_wb_pick res = {OKP_WB_PICK_TOO_DARK, 0.0f, 0.0f};
    x = clampd(x, 0.0, 1.0);
    y = clampd(y, 0.0, 1.0);
    double bx, by;
    okp__geom_dev_to_base(&g, x, y, &bx, &by);
    const double W = base->width, H = base->height, tol = 1e-6;
    if (!(bx >= -tol && bx <= W + tol && by >= -tol && by <= H + tol)) {
        /* Outside the base: the crop angle shows black there. */
        *out = res;
        return OKP_OK;
    }
    long cx = (long)floor(bx), cy = (long)floor(by);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx > (long)base->width - 1) cx = (long)base->width - 1;
    if (cy > (long)base->height - 1) cy = (long)base->height - 1;
    const long half = OKP_WB_PICK_SIZE / 2;
    long x0 = cx - half, x1 = cx + half, y0 = cy - half, y1 = cy + half;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (long)base->width - 1) x1 = (long)base->width - 1;
    if (y1 > (long)base->height - 1) y1 = (long)base->height - 1;

    pick_model pm;
    okp__img_color ic_base, ic_other;
    model_init(&pm, base->img, params->profile, &ic_base, &ic_other);

    const double clip = pm.limit;
    double sum[3] = {0, 0, 0};
    int clipped = 0;
    /* The window, copied out: a base held whole or the tiles of a scale-1 base (WP-A4), which
     * are developed here when they are not resident, so the decoder's errors can surface. */
    float win[OKP_WB_PICK_SIZE * OKP_WB_PICK_SIZE * 3];
    const uint32_t ww = (uint32_t)(x1 - x0 + 1), wh = (uint32_t)(y1 - y0 + 1);
    rc = okp__base_read_rect(base, (uint32_t)x0, (uint32_t)y0, ww, wh, win, (size_t)OKP_WB_PICK_SIZE * 3, 1, NULL, err);
    if (rc != OKP_OK) return rc;
    for (long j = y0; j <= y1; j++) {
        const float *row = win + (size_t)(j - y0) * OKP_WB_PICK_SIZE * 3;
        for (long i = x0; i <= x1; i++) {
            const float *p = row + (size_t)(i - x0) * 3;
            double v[3] = {p[0], p[1], p[2]}, c[3];
            okp__m3_vec(pm.raw, v, c);
            /* NaN reads as no light (below), +Inf as clipped. */
            if (c[0] >= clip || c[1] >= clip || c[2] >= clip) clipped = 1;
            sum[0] += v[0];
            sum[1] += v[1];
            sum[2] += v[2];
        }
    }
    if (clipped) {
        res.status = OKP_WB_PICK_CLIPPED;
        *out = res;
        return OKP_OK;
    }
    const double n = (double)((x1 - x0 + 1) * (y1 - y0 + 1));
    double mean[3] = {sum[0] / n, sum[1] / n, sum[2] / n}, cam[3];
    okp__m3_vec(pm.raw, mean, cam);
    double temp, tint;
    if (!(cam[0] >= WB_PICK_DARK && cam[1] >= WB_PICK_DARK && cam[2] >= WB_PICK_DARK)
        || light_of(&pm, mean, &temp, &tint) != 0) {
        *out = res; /* too dark */
        return OKP_OK;
    }
    res.status = OKP_WB_PICK_OK;
    res.temp = (float)clampd(temp, OKP__WB_TEMP_MIN, OKP__WB_TEMP_MAX);
    res.tint = (float)clampd(tint, OKP__WB_TINT_MIN, OKP__WB_TINT_MAX);
    *out = res;
    return OKP_OK;
}
