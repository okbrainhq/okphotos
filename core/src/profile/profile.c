/*
 * profile.c - camera profiles: lookup in the compiled table, and the colour data of one image
 * resolved from its profile and its file (WP-A3). Declarations: profile/profile.h.
 */
#include "profile/profile.h"

#include <math.h>
#include <string.h>

int okp__cap_profiles(void)
{
    return 1;
}

/* ---- lookup ---- */

const okp__profile *okp__profile_find_model(const char *model)
{
    if (!model || !*model) return NULL;
    for (uint32_t i = 0; i < okp__profile_table_n; i++) {
        const okp__profile *p = &okp__profile_table[i];
        for (uint32_t k = 0; k < p->nmodels; k++)
            if (strcmp(p->models[k], model) == 0) return p;
    }
    return NULL;
}

const okp__profile *okp__profile_find_id(const char *id)
{
    if (!id || !*id) return NULL;
    for (uint32_t i = 0; i < okp__profile_table_n; i++)
        if (strcmp(okp__profile_table[i].id, id) == 0) return &okp__profile_table[i];
    return NULL;
}

const okp__profile *okp__profile_for_container(const okp__container *ct)
{
    if (!ct || !ct->raw.present) return NULL;
    return okp__profile_find_model(ct->exif.model);
}

static int container_is_leica_q2(const okp__container *ct)
{
    const okp__profile *p = okp__profile_for_container(ct);
    return p && strcmp(p->id, "leica_q2") == 0;
}

int okp__profile_is_leica_q2_color(const okp_image *img, const char *profile_id)
{
    if (!img || !profile_id || strcmp(profile_id, OKP__PROFILE_LEICA_Q2_COLOR) != 0) return 0;
    return container_is_leica_q2(okp__image_container(img));
}

/*
 * Builds a DNG ForwardMatrix pair for "leica-q2-color" directly from the resolved dual-illuminant
 * ColorMatrix1/2 (keeping ColorMatrix1/2 unchanged so white-balance temp/tint and WB picking
 * match leica_q2 identically):
 *   - D50 calibration (index 1, higher CCT): exact colorimetric ForwardMatrix from ColorMatrix2.
 *   - Illum A calibration (index 0, lower CCT): 45% exact Illum A ForwardMatrix + 55% D50
 *     ForwardMatrix, taming the tungsten CM1 red-to-blue crosstalk (+0.43 R->B in Rec.2020)
 *     while keeping white -> D50 exact and preserving warm-light skin/orange calibration.
 */
#define Q2_COLOR_ILLUM_A_BLEND 0.45

static int fm_from_cm_at(const double cm[9], uint32_t illum_code, double fm[9])
{
    double xy[2], xyz[3], cam[3], rn[3], inv_cm[9], ca[9], d50[3], w[3];
    if (okp__illuminant_xy(illum_code, xy) != 0) return -1;
    okp__xy_to_xyz(xy, xyz);
    okp__m3_vec(cm, xyz, cam);
    if (!(cam[0] > 0.0 && cam[1] > 0.0 && cam[2] > 0.0) || !isfinite(cam[0] + cam[1] + cam[2])) return -1;
    rn[0] = cam[0] / cam[1];
    rn[1] = 1.0;
    rn[2] = cam[2] / cam[1];
    if (okp__m3_inv(cm, inv_cm) != 0) return -1;
    okp__bradford(xy, okp__xy_d50, ca);
    okp__m3_mul(ca, inv_cm, fm);
    okp__m3_scale_cols(fm, rn, fm);
    double one[3] = {1.0, 1.0, 1.0};
    okp__m3_vec(fm, one, w);
    if (!(w[0] > 0.0 && w[1] > 0.0 && w[2] > 0.0) || !isfinite(w[0] + w[1] + w[2])) return -1;
    okp__xy_to_xyz(okp__xy_d50, d50);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) fm[i * 3 + j] *= d50[i] / w[i];
    return 0;
}

static int apply_q2_color_fm(okp__img_color *out, okp_err *err)
{
    if (out->cam.n != 2 || out->cam.has_fm) return OKP_OK;
    double fm0[9], fm1[9], blend[9], inv[9];
    if (fm_from_cm_at(out->cam.cm[0], out->cam.illuminant[0], fm0) != 0
        || fm_from_cm_at(out->cam.cm[1], out->cam.illuminant[1], fm1) != 0)
        return OKP_OK;
    for (int k = 0; k < 9; k++)
        blend[k] = (1.0 - Q2_COLOR_ILLUM_A_BLEND) * fm1[k] + Q2_COLOR_ILLUM_A_BLEND * fm0[k];
    if (okp__m3_inv(blend, inv) != 0 || okp__m3_inv(fm1, inv) != 0) return OKP_OK;

    memcpy(out->cam.fm[0], blend, sizeof out->cam.fm[0]);
    memcpy(out->cam.fm[1], fm1, sizeof out->cam.fm[1]);
    out->cam.has_fm = 1;

    if (okp__cam_to_xyz_d50(&out->cam, out->neutral, out->white_xy, out->cam_to_xyz_d50) != 0
        || okp__cam_to_work(&out->cam, out->neutral, out->white_xy, out->cam_to_work) != 0)
        return okp__fail(err, OKP_E_FORMAT, "the colour matrices cannot be inverted (profile \"%s\")",
                         OKP__PROFILE_LEICA_Q2_COLOR);
    for (int i = 0; i < 3; i++) {
        double sum = out->cam_to_work[i * 3] + out->cam_to_work[i * 3 + 1] + out->cam_to_work[i * 3 + 2];
        if (!(fabs(sum - 1.0) < 1e-9))
            return okp__fail(err, OKP_E_FORMAT, "the colour matrices do not map white to white (profile \"%s\")",
                             OKP__PROFILE_LEICA_Q2_COLOR);
    }
    double ref_xy[2], ref_work[9];
    if (okp__cam_white(&out->cam, out->temp, out->tint, ref_xy, out->ref_neutral, NULL) < 0
        || okp__cam_to_work(&out->cam, out->ref_neutral, ref_xy, ref_work) != 0
        || okp__m3_inv(ref_work, out->ref_work_to_cam) != 0)
        return okp__fail(err, OKP_E_FORMAT, "the colour matrices cannot be inverted (profile \"%s\")",
                         OKP__PROFILE_LEICA_Q2_COLOR);
    return OKP_OK;
}

/* ---- levels ---- */

static void resolve_levels(okp__levels *lv, const okp__profile *p, const okp__container *ct)
{
    const okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    /* The tags A1 reads levels from (container/parse.c): DNG BlackLevel 0xC61A or Sony 0x7310,
       and WhiteLevel 0xC61D, in the raw IFD or IFD0. Without the tag A1 holds a neutral default
       (0, or the largest value of the bit depth), and the profile's fallback is better. */
    int has_black = okp__tiff_find(t, r->ifd, 0xC61A) || okp__tiff_find(t, ct->ifd0, 0xC61A)
                    || okp__tiff_find(t, r->ifd, 0x7310);
    int has_white = okp__tiff_find(t, r->ifd, 0xC61D) || okp__tiff_find(t, ct->ifd0, 0xC61D);
    lv->black_from_file = has_black;
    lv->white_from_file = has_white;
    for (uint32_t i = 0; i < 4; i++)
        lv->black[i] = has_black ? okp__raw_black_at(r, r->active[0] + i % 2, r->active[1] + i / 2) : p->black[i];
    lv->white = has_white && r->white[0] > 0 ? r->white[0] : p->white;
    /* linear_max is never in the file (Sony keeps it in the encrypted SR2 block, which A1 does
       not read). One number for the pipeline: the lowest of the four colours, capped at white. */
    double lm = 0.0;
    for (int i = 0; i < 4; i++)
        if (p->linear_max[i] > 0.0 && (lm == 0.0 || p->linear_max[i] < lm)) lm = p->linear_max[i];
    lv->linear_max = lm > 0.0 && lm < lv->white ? lm : lv->white;
}

/* ---- the colour data of one image ---- */

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* The model without a camera: the base already is in the working space, shot at the default. */
static void init_generic(okp__img_color *ic)
{
    memset(ic, 0, sizeof *ic);
    ic->generic = 1;
    for (int i = 0; i < 3; i++) ic->neutral[i] = ic->wb_mul[i] = ic->ref_neutral[i] = 1.0;
    ic->temp = OKP__WB_DEFAULT_TEMP;
    ic->tint = OKP__WB_DEFAULT_TINT;
    okp__cct_to_xy(ic->temp, ic->tint, ic->white_xy);
    okp__m3_identity(ic->cam_to_work);
    okp__m3_identity(ic->ref_work_to_cam);
    okp__work_to_xyz(ic->cam_to_xyz_d50);
    double a[9];
    okp__bradford(okp__xy_d65, okp__xy_d50, a);
    okp__m3_mul(a, ic->cam_to_xyz_d50, ic->cam_to_xyz_d50);
    ic->tone_curve = OKP_LOOK_STANDARD;
    ic->levels.white = ic->levels.linear_max = 1.0;
}

static void input_from_profile(okp__cam_input *in, const okp__profile *p)
{
    memset(in, 0, sizeof *in);
    for (uint32_t i = 0; i < p->nmatrices && i < 2; i++) {
        in->has_cm[i] = 1;
        in->illuminant[i] = p->matrix[i].illuminant;
        memcpy(in->cm[i], p->matrix[i].cm, sizeof in->cm[i]);
        in->has_fm[i] = p->matrix[i].has_fm;
        memcpy(in->fm[i], p->matrix[i].fm, sizeof in->fm[i]);
    }
}

int okp__profile_cam_color(const okp__profile *p, okp__cam_color *c, okp_err *err)
{
    okp__cam_input in;
    input_from_profile(&in, p);
    return okp__cam_color_init(c, &in, err);
}

static void input_from_file(okp__cam_input *in, const okp__color *c)
{
    memset(in, 0, sizeof *in);
    for (int i = 0; i < 2; i++) {
        in->has_cm[i] = c->has_cm[i];
        in->illuminant[i] = c->illuminant[i];
        memcpy(in->cm[i], c->cm[i], sizeof in->cm[i]);
        in->has_fm[i] = c->has_fm[i];
        memcpy(in->fm[i], c->fm[i], sizeof in->fm[i]);
        in->has_cc[i] = c->has_cc[i];
        memcpy(in->cc[i], c->cc[i], sizeof in->cc[i]);
    }
    in->has_ab = c->has_analog_balance;
    memcpy(in->ab, c->analog_balance, sizeof in->ab);
}

/*
 * Everything that depends on the colour matrices, for one choice of them: the file's own DNG
 * tags (use_file) or the profile's. Fails with OKP_E_FORMAT when those matrices give no usable
 * result, which for the file's tags means "fall back to the profile".
 */
static int resolve(okp__img_color *out, const okp__container *ct, const okp__profile *p, int use_file, okp_err *err)
{
    const okp__color *fc = &ct->color;
    memset(out, 0, sizeof *out);
    out->profile = p;
    out->file_color = use_file;
    if (use_file) {
        okp__cam_input in;
        input_from_file(&in, fc);
        int rc = okp__cam_color_init(&out->cam, &in, err);
        if (rc != OKP_OK) return rc;
    } else {
        int rc = okp__profile_cam_color(p, &out->cam, err);
        if (rc != OKP_OK) return rc;
    }

    /* As-shot neutral: the file's multipliers (AsShotNeutral or the Sony levels, as A1
       normalised them), else AsShotWhiteXY, else the default light. A recorded white balance
       that is not a usable white (okp__cam_white: no light a camera can meet gives one) counts
       as not recorded. */
    int have = 0;
    if (fc->has_wb && fc->wb_mul[0] > 0 && fc->wb_mul[1] > 0 && fc->wb_mul[2] > 0) {
        for (int i = 0; i < 3; i++) out->neutral[i] = fc->wb_mul[1] / fc->wb_mul[i];
        have = okp__cam_neutral_to_xy(&out->cam, out->neutral, out->white_xy) == 0
               && okp__cam_white_usable(out->neutral, out->white_xy);
    }
    if (!have && fc->has_white_xy && fc->as_shot_white_xy[0] > 0 && fc->as_shot_white_xy[1] > 0) {
        out->white_xy[0] = fc->as_shot_white_xy[0];
        out->white_xy[1] = fc->as_shot_white_xy[1];
        have = okp__cam_xy_to_neutral(&out->cam, out->white_xy, out->neutral) == 0
               && okp__cam_white_usable(out->neutral, out->white_xy);
    }
    out->wb_from_file = have;
    if (!have && okp__cam_white(&out->cam, OKP__WB_DEFAULT_TEMP, OKP__WB_DEFAULT_TINT, out->white_xy, out->neutral, NULL) < 0)
        return okp__fail(err, OKP_E_FORMAT, "the colour matrices give no usable white (profile \"%s\")", p->id);
    for (int i = 0; i < 3; i++) out->wb_mul[i] = 1.0 / out->neutral[i];
    if (okp__cam_to_xyz_d50(&out->cam, out->neutral, out->white_xy, out->cam_to_xyz_d50) != 0
        || okp__cam_to_work(&out->cam, out->neutral, out->white_xy, out->cam_to_work) != 0)
        return okp__fail(err, OKP_E_FORMAT, "the colour matrices cannot be inverted (profile \"%s\")", p->id);
    /* The promise of stage 6, checked rather than assumed: white comes out white. */
    for (int i = 0; i < 3; i++) {
        double sum = out->cam_to_work[i * 3] + out->cam_to_work[i * 3 + 1] + out->cam_to_work[i * 3 + 2];
        if (!(fabs(sum - 1.0) < 1e-9))
            return okp__fail(err, OKP_E_FORMAT, "the colour matrices do not map white to white (profile \"%s\")", p->id);
    }

    /* Reported white balance: on the scales of docs/PARAMS.md, inside their ranges, as the
       float32 values a params document can hold. */
    double temp, tint;
    okp__cct_from_xy(out->white_xy, &temp, &tint);
    out->temp = (double)(float)clampd(temp, OKP__WB_TEMP_MIN, OKP__WB_TEMP_MAX);
    out->tint = (double)(float)clampd(tint, OKP__WB_TINT_MIN, OKP__WB_TINT_MAX);

    /* Stage 7 reference: the light those reported numbers name. */
    double ref_xy[2], ref_work[9];
    if (okp__cam_white(&out->cam, out->temp, out->tint, ref_xy, out->ref_neutral, NULL) < 0
        || okp__cam_to_work(&out->cam, out->ref_neutral, ref_xy, ref_work) != 0
        || okp__m3_inv(ref_work, out->ref_work_to_cam) != 0)
        return okp__fail(err, OKP_E_FORMAT, "the colour matrices cannot be inverted (profile \"%s\")", p->id);

    resolve_levels(&out->levels, p, ct);
    out->tone_curve = p->tone_curve;
    out->baseline_exposure = p->has_baseline_exposure ? p->baseline_exposure : 0.0;
    if (p->prefer_file && fc->has_baseline_exposure && isfinite(fc->baseline_exposure)
        && fabs(fc->baseline_exposure) <= 16.0)
        out->baseline_exposure = fc->baseline_exposure;
    return OKP_OK;
}

int okp__ct_color_init(okp__img_color *ic, const okp__container *ct, const char *profile_id, okp_err *err)
{
    init_generic(ic);
    if (!ct || !ct->raw.present) return OKP_OK;

    const int q2_color = profile_id && strcmp(profile_id, OKP__PROFILE_LEICA_Q2_COLOR) == 0;
    const okp__profile *p;
    if (q2_color) {
        if (!container_is_leica_q2(ct))
            return okp__fail(err, OKP_E_NOT_FOUND, "no camera profile with the id \"%s\"", profile_id);
        p = okp__profile_for_container(ct);
    } else if (profile_id && *profile_id && strcmp(profile_id, "auto") != 0) {
        p = okp__profile_find_id(profile_id);
        if (!p) return okp__fail(err, OKP_E_NOT_FOUND, "no camera profile with the id \"%s\"", profile_id);
    } else {
        p = okp__profile_for_container(ct);
        if (!p)
            return okp__fail(err, OKP_E_UNSUPPORTED, "unsupported camera: no profile for the model \"%s\"",
                             ct->exif.model);
    }

    /* The file's own calibration wins when the profile says so (DNG: the camera maker's
       matrices for this very unit). If the file has none, or they are unusable (a damaged or
       hostile file), the profile's matrices are the fallback. */
    okp__img_color out;
    const okp__color *fc = &ct->color;
    int rc = OKP_E_FORMAT;
    if (p->prefer_file && fc->colors == 3 && (fc->has_cm[0] || fc->has_cm[1])) rc = resolve(&out, ct, p, 1, NULL);
    if (rc != OKP_OK && (rc = resolve(&out, ct, p, 0, err)) != OKP_OK) return rc;
    if (q2_color && (rc = apply_q2_color_fm(&out, err)) != OKP_OK) return rc;
    *ic = out;
    return OKP_OK;
}

int okp__img_color_init(okp__img_color *ic, const okp_image *img, const char *profile_id, okp_err *err)
{
    return okp__ct_color_init(ic, okp__image_container(img), profile_id, err);
}

/* ---- stage 7 ---- */

int okp__img_color_wb(const okp__img_color *ic, double temp, double tint, double m[9], double cam_gain[3])
{
    okp__m3_identity(m);
    if (cam_gain) cam_gain[0] = cam_gain[1] = cam_gain[2] = 1.0;
    if (!isfinite(temp) || !isfinite(tint)) return 1;
    temp = clampd(temp, OKP__WB_TEMP_MIN, OKP__WB_TEMP_MAX);
    tint = clampd(tint, OKP__WB_TINT_MIN, OKP__WB_TINT_MAX);
    if ((float)temp == (float)ic->temp && (float)tint == (float)ic->tint) return 1;

    double xy[2];
    if (ic->generic) {
        /* The base shows the scene adapted from the as-shot white to the working white.
           Naming another light means adapting from that light instead: in cone space a
           diagonal of as-shot / named. */
        double ref_xy[2], a[9], w2x[9], x2w[9], ones[3];
        if (okp__cam_white(NULL, temp, tint, xy, ones, NULL) < 0) return 0;
        okp__cct_to_xy(ic->temp, ic->tint, ref_xy);
        okp__bradford(xy, ref_xy, a);
        okp__work_to_xyz(w2x);
        okp__xyz_to_work(x2w);
        okp__m3_mul(a, w2x, m);
        okp__m3_mul(x2w, m, m);
        return 0;
    }

    double n[3], c2w[9], gain[3];
    if (okp__cam_white(&ic->cam, temp, tint, xy, n, NULL) < 0 || okp__cam_to_work(&ic->cam, n, xy, c2w) != 0) {
        okp__m3_identity(m);
        return 0;
    }
    /* White-balanced for the user light = white-balanced for the reference light times
       (reference neutral / user neutral), channel by channel; G stays 1. */
    for (int i = 0; i < 3; i++) gain[i] = ic->ref_neutral[i] / n[i];
    okp__m3_scale_cols(c2w, gain, m);
    okp__m3_mul(m, ic->ref_work_to_cam, m);
    if (cam_gain) memcpy(cam_gain, gain, 3 * sizeof gain[0]);
    return 0;
}

int okp__image_wb_as_shot(const okp_image *img, const char *profile_id, double *temp, double *tint)
{
    okp__img_color ic;
    if (okp__img_color_init(&ic, img, profile_id, NULL) != OKP_OK) init_generic(&ic);
    *temp = ic.temp;
    *tint = ic.tint;
    return !ic.generic && ic.wb_from_file;
}

int okp__image_stage7(const okp_image *img, const char *profile_id, int as_shot, double temp, double tint, double m[9])
{
    okp__img_color base; /* what the base image was built with */
    okp__m3_identity(m);
    if (okp__img_color_init(&base, img, NULL, NULL) != OKP_OK) init_generic(&base);

    const int q2_color = okp__profile_is_leica_q2_color(img, profile_id);
    const okp__profile *named = NULL;
    if (!q2_color && profile_id && *profile_id && strcmp(profile_id, "auto") != 0)
        named = okp__profile_find_id(profile_id);
    if (base.generic || (!q2_color && (!named || named == base.profile))) {
        if (as_shot) return 1;
        return okp__img_color_wb(&base, temp, tint, m, NULL);
    }

    /*
     * A named profile on a base built with another one. The camera RGB behind a base pixel b is
     * neutral_base * (work_to_cam_base b), channel by channel; the named profile then sees it
     * balanced for its own neutral n and converted with its own matrix:
     *     m = cam_to_work_named(n) * diag(neutral_base / n) * inverse(cam_to_work_base)
     */
    okp__img_color other;
    double w2c[9], n[3], xy[2], c2w[9], gain[3];
    if (okp__img_color_init(&other, img, profile_id, NULL) != OKP_OK || other.generic
        || okp__m3_inv(base.cam_to_work, w2c) != 0)
        return as_shot ? 1 : okp__img_color_wb(&base, temp, tint, m, NULL);
    if (as_shot) {
        memcpy(n, other.neutral, sizeof n);
        memcpy(c2w, other.cam_to_work, sizeof c2w);
    } else {
        if (!isfinite(temp) || !isfinite(tint)) return 1;
        temp = clampd(temp, OKP__WB_TEMP_MIN, OKP__WB_TEMP_MAX);
        tint = clampd(tint, OKP__WB_TINT_MIN, OKP__WB_TINT_MAX);
        if (okp__cam_white(&other.cam, temp, tint, xy, n, NULL) < 0 || okp__cam_to_work(&other.cam, n, xy, c2w) != 0)
            return 1;
    }
    for (int i = 0; i < 3; i++) gain[i] = base.neutral[i] / n[i];
    okp__m3_scale_cols(c2w, gain, m);
    okp__m3_mul(m, w2c, m);
    return 0;
}

int okp__image_wb_matrix(const okp_image *img, const char *profile_id, double temp, double tint, double m[9])
{
    return okp__image_stage7(img, profile_id, 0, temp, tint, m);
}
