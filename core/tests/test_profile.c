/*
 * test_profile.c - camera profiles and the camera colour model (WP-A3).
 *
 *   - the compiled table against profiles/<id>.json, value by value, and provenance on every
 *     number (the test-time half of the stale check; the build-time half is profilegen --check);
 *   - matrix sanity: invertible, white maps to white;
 *   - a neutral patch stays neutral, for every profile, over the whole temp / tint range;
 *   - multipliers -> temp / tint -> multipliers round trips over the range;
 *   - dual-illuminant interpolation: continuous, and exactly each calibration matrix at its
 *     illuminant;
 *   - the camera-recorded white balances of the Sony profiles land near the temperatures the
 *     camera labels them with;
 *   - images: metadata JSON fields, the "unsupported_camera" reason, forced profiles, the
 *     ForwardMatrix / CameraCalibration / AnalogBalance paths, level fallbacks, stage 7.
 *
 * Synthetic input only (core/tests/tiff_build.h); the real samples are covered by the Go tests
 * in core/tests/profinspect. Run from the repository root (as `make test` does), or point
 * OKPHOTOS_PROFILES at the profiles directory.
 */
#include "okp_test.h"
#include "tiff_build.h"
#include "profile/profile.h"

#include <dirent.h>
#include <math.h>
#include <stdlib.h>

static okp_ctx *ctx;

/* Tolerances, stated once.
 * NEUTRAL_D: |R - G|, |B - G| of a neutral in double precision, relative to the grey level.
 * NEUTRAL_F: the same when the stage 6 matrix and the pixel are float32, as in the pipeline
 *            (three products and two sums of values near 1: a few ulp of 6e-8).
 * These are far below one 16-bit code value (1.5e-5), let alone an 8-bit one. */
#define NEUTRAL_D 1e-12
#define NEUTRAL_F 1e-6

static const char *profiles_dir(void)
{
    const char *d = getenv("OKPHOTOS_PROFILES");
    return d && *d ? d : "profiles";
}

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *p = malloc(1 << 20);
    *n = p ? fread(p, 1, 1 << 20, f) : 0;
    fclose(f);
    return p;
}

/* ---- the table ---- */

static void test_table(void)
{
    static const struct {
        const char *id, *model;
    } want[] = {
        {"leica_q2", "LEICA Q2"},
        {"sony_dsc-rx100m7", "DSC-RX100M7"},
        {"sony_ilce-7cm2", "ILCE-7CM2"},
        {"sony_ilce-7m4", "ILCE-7M4"},
    };
    CHECK_EQ_INT(okp__profile_table_n, 4);
    CHECK(okp_capabilities() & OKP_CAP_PROFILES);
    for (uint32_t i = 0; i < okp__profile_table_n && i < 4; i++) {
        const okp__profile *p = &okp__profile_table[i];
        CHECK_STR(p->id, want[i].id); /* sorted by id */
        CHECK(strlen(p->id) < OKP_PROFILE_ID_MAX);
        CHECK(okp__profile_find_id(want[i].id) == p);
        CHECK(okp__profile_find_model(want[i].model) == p);
        CHECK(p->nmatrices >= 1 && p->nmatrices <= 2);
        CHECK(p->name && *p->name);
        CHECK_EQ_INT(p->tone_curve, OKP_LOOK_STANDARD);
    }
    /* matching is exact: the string as the camera writes it, nothing else */
    CHECK(okp__profile_find_model("leica q2") == NULL);
    CHECK(okp__profile_find_model("LEICA Q2 ") == NULL);
    CHECK(okp__profile_find_model("Q2") == NULL);
    CHECK(okp__profile_find_model("ILCE-7M3") == NULL);
    CHECK(okp__profile_find_model("") == NULL);
    CHECK(okp__profile_find_model(NULL) == NULL);
    CHECK(okp__profile_find_id("auto") == NULL);
    CHECK(okp__profile_find_id("LEICA_Q2") == NULL);
    CHECK(okp__profile_find_id(NULL) == NULL);
    CHECK(okp__profile_for_container(NULL) == NULL);
}

/* ---- the table against the JSON, and provenance ---- */

static int is_hex64(const char *s)
{
    if (strlen(s) != 64) return 0;
    for (int i = 0; i < 64; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

static int provenance_ok(const okp__json *pv)
{
    static const char *const need[] = {"sample_sha256", "tool", "libraw", "source", "date"};
    if (!pv || pv->type != OKP__JSON_OBJECT) return 0;
    for (int i = 0; i < 5; i++) {
        const okp__json *v = okp__json_get(pv, need[i]);
        if (!v || v->type != OKP__JSON_STRING || v->len == 0) return 0;
    }
    const char *date = okp__json_get(pv, "date")->str;
    return is_hex64(okp__json_get(pv, "sample_sha256")->str) && strlen(date) == 10 && date[4] == '-' && date[7] == '-'
           && strncmp(okp__json_get(pv, "tool")->str, "profile-dump/", 13) == 0;
}

/* Counts the numbers under v; *bare counts those with no provenance record around them. */
static void count_numbers(const okp__json *v, int covered, int *total, int *bare)
{
    if (v->type == OKP__JSON_NUMBER) {
        (*total)++;
        if (!covered) (*bare)++;
        return;
    }
    if (v->type == OKP__JSON_OBJECT && okp__json_get(v, "provenance")) {
        covered = provenance_ok(okp__json_get(v, "provenance"));
        CHECK(covered);
    }
    if (v->type == OKP__JSON_OBJECT || v->type == OKP__JSON_ARRAY)
        for (const okp__json *c = v->child; c; c = c->next) count_numbers(c, covered, total, bare);
}

static void check_array(const okp__json *arr, const double *want, size_t n)
{
    CHECK(arr && arr->type == OKP__JSON_ARRAY && arr->len == n);
    if (!arr || arr->type != OKP__JSON_ARRAY || arr->len != n) return;
    size_t i = 0;
    for (const okp__json *c = arr->child; c; c = c->next, i++) CHECK_NEAR(c->number, want[i], 0);
}

static void test_table_matches_json(void)
{
    /* every profile of the table has its JSON, with the same values */
    for (uint32_t i = 0; i < okp__profile_table_n; i++) {
        const okp__profile *p = &okp__profile_table[i];
        char path[512];
        size_t n = 0;
        snprintf(path, sizeof path, "%s/%s.json", profiles_dir(), p->id);
        char *text = slurp(path, &n);
        CHECK(text != NULL);
        if (!text) {
            fprintf(stderr, "cannot read %s (run from the repository root or set OKPHOTOS_PROFILES)\n", path);
            continue;
        }
        okp__json_doc *doc = NULL;
        okp__json *root = NULL;
        okp_err err;
        CHECK_EQ_INT(okp__json_parse(text, n, &doc, &root, &err), OKP_OK);
        free(text);
        if (!root) continue;

        CHECK_STR(okp__json_get(root, "format")->str, "okphotos-profile/1");
        CHECK_STR(okp__json_get(root, "id")->str, p->id);
        CHECK_STR(okp__json_get(root, "name")->str, p->name);
        const okp__json *models = okp__json_get(root, "models");
        CHECK_EQ_INT(models->len, p->nmodels);
        uint32_t k = 0;
        for (const okp__json *c = models->child; c && k < p->nmodels; c = c->next, k++) CHECK_STR(c->str, p->models[k]);

        const okp__json *color = okp__json_get(root, "color");
        CHECK_EQ_INT(okp__json_get(color, "prefer_file")->boolean, p->prefer_file);
        const okp__json *mats = okp__json_get(color, "matrices");
        CHECK_EQ_INT(mats->len, p->nmatrices);
        k = 0;
        for (const okp__json *c = mats->child; c && k < p->nmatrices; c = c->next, k++) {
            CHECK_NEAR(okp__json_get(c, "illuminant")->number, p->matrix[k].illuminant, 0);
            check_array(okp__json_get(c, "color_matrix"), p->matrix[k].cm, 9);
            const okp__json *fm = okp__json_get(c, "forward_matrix");
            CHECK_EQ_INT(fm->type != OKP__JSON_NULL, p->matrix[k].has_fm);
            if (fm->type != OKP__JSON_NULL) check_array(fm, p->matrix[k].fm, 9);
            CHECK(provenance_ok(okp__json_get(c, "provenance")));
        }
        const okp__json *levels = okp__json_get(root, "levels");
        check_array(okp__json_get(levels, "black"), p->black, 4);
        CHECK_NEAR(okp__json_get(levels, "white")->number, p->white, 0);
        if (okp__json_get(levels, "linear_max")->type != OKP__JSON_NULL)
            check_array(okp__json_get(levels, "linear_max"), p->linear_max, 4);
        else
            for (int j = 0; j < 4; j++) CHECK_NEAR(p->linear_max[j], 0, 0);
        CHECK(provenance_ok(okp__json_get(levels, "provenance")));

        const okp__json *look = okp__json_get(root, "look");
        const okp__json *be = okp__json_get(look, "baseline_exposure");
        CHECK_EQ_INT(be->type != OKP__JSON_NULL, p->has_baseline_exposure);
        if (be->type != OKP__JSON_NULL) {
            CHECK_NEAR(okp__json_get(be, "ev")->number, p->baseline_exposure, 0);
            CHECK(provenance_ok(okp__json_get(be, "provenance")));
        }
        CHECK_STR(okp__json_get(look, "tone_curve")->str, "standard");

        const okp__json *wr = okp__json_get(root, "wb_reference");
        if (wr->type == OKP__JSON_NULL) {
            CHECK_EQ_INT(p->nwbref, 0);
        } else {
            const okp__json *pts = okp__json_get(wr, "points");
            CHECK_EQ_INT(pts->len, p->nwbref);
            k = 0;
            for (const okp__json *c = pts->child; c && k < p->nwbref; c = c->next, k++) {
                CHECK_NEAR(okp__json_get(c, "kelvin")->number, p->wbref[k].kelvin, 0);
                check_array(okp__json_get(c, "mul"), p->wbref[k].mul, 3);
            }
            CHECK(provenance_ok(okp__json_get(wr, "provenance")));
        }

        /* no number anywhere in the file without provenance */
        int total = 0, bare = 0;
        count_numbers(root, 0, &total, &bare);
        CHECK(total >= 9 + 4 + 1);
        CHECK_EQ_INT(bare, 0);
        okp__json_free(doc);
    }

    /* and every JSON in the directory is in the table */
    DIR *d = opendir(profiles_dir());
    CHECK(d != NULL);
    uint32_t files = 0;
    for (struct dirent *e = d ? readdir(d) : NULL; e; e = readdir(d)) {
        size_t n = strlen(e->d_name);
        if (n > 5 && strcmp(e->d_name + n - 5, ".json") == 0) {
            char id[64];
            snprintf(id, sizeof id, "%.*s", (int)(n - 5 < 63 ? n - 5 : 63), e->d_name);
            CHECK(okp__profile_find_id(id) != NULL);
            files++;
        }
    }
    if (d) closedir(d);
    CHECK_EQ_INT(files, okp__profile_table_n);
}

/* ---- matrix sanity ---- */

static void test_matrix_sanity(void)
{
    for (uint32_t i = 0; i < okp__profile_table_n; i++) {
        const okp__profile *p = &okp__profile_table[i];
        okp__cam_color cam;
        okp_err err;
        CHECK_EQ_INT(okp__profile_cam_color(p, &cam, &err), OKP_OK);
        CHECK_EQ_INT(cam.n, (int)p->nmatrices);
        for (uint32_t k = 0; k < p->nmatrices; k++) {
            double inv[9], prod[9], xy[2], xyz[3], camv[3], n[3], m[9], one[3] = {1, 1, 1}, out[3], d50[3], back[2];
            /* invertible, and reasonably conditioned */
            CHECK_EQ_INT(okp__m3_inv(p->matrix[k].cm, inv), 0);
            okp__m3_mul(p->matrix[k].cm, inv, prod);
            for (int j = 0; j < 9; j++) CHECK_NEAR(prod[j], j % 4 == 0 ? 1.0 : 0.0, 1e-12);
            /* the calibration illuminant is one this library knows */
            CHECK_EQ_INT(okp__illuminant_xy(p->matrix[k].illuminant, xy), 0);
            /* the camera sees its calibration white with three positive channels; in daylight
               (D50 .. D75, codes 20 .. 23) green is the strongest, as on every Bayer sensor:
               red and blue need a gain above 1. Under tungsten (A) red may lead. */
            okp__xy_to_xyz(xy, xyz);
            okp__m3_vec(p->matrix[k].cm, xyz, camv);
            CHECK(camv[0] > 0 && camv[1] > 0 && camv[2] > 0);
            CHECK_EQ_INT(okp__cam_xy_to_neutral(&cam, xy, n), 0);
            CHECK_NEAR(n[1], 1.0, 0);
            if (p->matrix[k].illuminant >= 20) CHECK(n[0] > 0.25 && n[0] < 1.0 && n[2] > 0.25 && n[2] < 1.0);
            else CHECK(n[0] > 0.25 && n[0] < 2.0 && n[2] > 0.1 && n[2] < 1.0);
            CHECK(okp__cam_white_usable(n, xy));
            /* white maps to white: camera white -> D50 in the connection space ... */
            CHECK_EQ_INT(okp__cam_to_xyz_d50(&cam, n, xy, m), 0);
            okp__m3_vec(m, one, out);
            okp__xy_to_xyz(okp__xy_d50, d50);
            for (int j = 0; j < 3; j++) CHECK_NEAR(out[j], d50[j], 1e-12);
            /* ... and (1,1,1) in the working space */
            CHECK_EQ_INT(okp__cam_to_work(&cam, n, xy, m), 0);
            okp__m3_vec(m, one, out);
            for (int j = 0; j < 3; j++) CHECK_NEAR(out[j], 1.0, 1e-14);
            /* and the neutral leads back to the illuminant */
            CHECK_EQ_INT(okp__cam_neutral_to_xy(&cam, n, back), 0);
            CHECK_NEAR(back[0], xy[0], 1e-10);
            CHECK_NEAR(back[1], xy[1], 1e-10);
            /* The stage 6 matrix is a colour matrix, not a blur: a strong positive diagonal.
               (Rec.2020 is wide, so diagonals are smaller than for sRGB.) */
            CHECK(m[0] > 0.4 && m[4] > 0.6 && m[8] > 0.6);
            for (int j = 0; j < 9; j++) CHECK(fabs(m[j]) < 3.0);
        }
        /* levels */
        for (int j = 0; j < 4; j++) {
            CHECK(p->black[j] >= 0 && p->black[j] < p->white);
            CHECK(p->linear_max[j] == 0 || (p->linear_max[j] > p->black[j] && p->linear_max[j] <= p->white));
        }
        CHECK(p->white > 4000 && p->white <= 65535);
    }
}

/* ---- a neutral patch stays neutral; round trips ---- */

/* Applies stage 3 and stage 6 to a camera-space grey as the pipeline does (float32). */
static double neutral_error_f(const double m[9], const double wb[3], const double cam_grey[3])
{
    float mf[9], px[3], out[3];
    for (int i = 0; i < 9; i++) mf[i] = (float)m[i];
    for (int i = 0; i < 3; i++) px[i] = (float)cam_grey[i] * (float)wb[i];
    for (int i = 0; i < 3; i++) out[i] = mf[i * 3] * px[0] + mf[i * 3 + 1] * px[1] + mf[i * 3 + 2] * px[2];
    return fmax(fabs((double)out[0] - (double)out[1]), fabs((double)out[2] - (double)out[1])) / (double)out[1];
}

static void test_neutral_and_round_trip(void)
{
    for (uint32_t i = 0; i < okp__profile_table_n; i++) {
        const okp__profile *p = &okp__profile_table[i];
        okp__cam_color cam;
        CHECK_EQ_INT(okp__profile_cam_color(p, &cam, NULL), OKP_OK);
        double worst_d = 0, worst_f = 0, worst_f_ordinary = 0, worst_t = 0, worst_tint = 0, worst_tint_squeezed = 0,
               worst_mul = 0, max_mul = 0;
        int n = 0, pulled = 0;
        /* the whole range of docs/PARAMS.md: 2000 .. 50000 K, tint -150 .. 150 */
        for (int a = 0; a <= 120; a++) {
            double temp = 2000.0 * pow(25.0, a / 120.0);
            for (int b = -10; b <= 10; b++) {
                double tint = 15.0 * b, used, xy[2], neutral[3], m[9], wb[3];
                /* user temp / tint -> camera multipliers */
                int rc = okp__cam_white(&cam, temp, tint, xy, neutral, &used);
                CHECK(rc == 0 || rc == 1);
                if (rc < 0) continue;
                n++;
                /* The safety net of okp__cam_white (a camera channel at or below zero) is
                   never needed with these profiles: the roll-off of the scale keeps every pair
                   of the range a light the camera sees with three positive channels. */
                if (rc == 1) pulled++;
                CHECK_NEAR(used, tint, 0);
                double rowabs = 0;
                for (int c = 0; c < 3; c++) {
                    wb[c] = 1.0 / neutral[c];
                    CHECK(wb[c] >= OKP__WHITE_FLOOR * 0.999 && wb[c] <= 1.001 / OKP__WHITE_FLOOR);
                    max_mul = fmax(max_mul, wb[c]);
                }
                CHECK_EQ_INT(okp__cam_to_work(&cam, neutral, xy, m), 0);
                for (int r = 0; r < 3; r++) rowabs = fmax(rowabs, fabs(m[r * 3]) + fabs(m[r * 3 + 1]) + fabs(m[r * 3 + 2]));

                /* neutral patch: camera-space greys at this white, dark to above white */
                static const double levels[] = {0.002, 0.18, 0.75, 1.0, 3.5};
                for (int l = 0; l < 5; l++) {
                    double grey[3], out[3], bal[3];
                    for (int c = 0; c < 3; c++) {
                        grey[c] = levels[l] * neutral[c];
                        bal[c] = grey[c] * wb[c];
                    }
                    okp__m3_vec(m, bal, out);
                    double ed = fmax(fabs(out[0] - out[1]), fabs(out[2] - out[1])) / levels[l];
                    if (ed > worst_d) worst_d = ed;
                    CHECK_NEAR(out[1], levels[l], levels[l] * NEUTRAL_D); /* and the level is kept */
                    double ef = neutral_error_f(m, wb, grey);
                    /* float32: rounding grows with the size of the matrix entries that cancel,
                       and those grow towards the green edge of the scale at low temperatures */
                    CHECK(ef <= NEUTRAL_F * fmax(1.0, rowabs / 4.0));
                    if (ef > worst_f) worst_f = ef;
                    if (temp >= 2800.0 && temp <= 12000.0 && fabs(tint) <= 30.0 && ef > worst_f_ordinary) worst_f_ordinary = ef;
                }

                /* multipliers -> temp / tint -> multipliers */
                double back[2], t2, tint2, neutral2[3], xy2[2];
                CHECK_EQ_INT(okp__cam_neutral_to_xy(&cam, neutral, back), 0);
                okp__cct_from_xy(back, &t2, &tint2);
                CHECK(okp__cam_white(&cam, t2, tint2, xy2, neutral2, NULL) >= 0);
                worst_t = fmax(worst_t, fabs(t2 - temp) / temp);
                if (temp < 4500.0 && tint > 60.0) worst_tint_squeezed = fmax(worst_tint_squeezed, fabs(tint2 - used));
                else worst_tint = fmax(worst_tint, fabs(tint2 - used));
                for (int c = 0; c < 3; c++) worst_mul = fmax(worst_mul, fabs(neutral[c] / neutral2[c] - 1.0));
            }
        }
        printf("     %-17s %d whites, multipliers up to %.1f:\n"
               "       neutral %.1e (double), %.1e (float32; %.1e for ordinary light)\n"
               "       round trip: temp %.1e relative, tint %.1e (%.1e squeezed), multipliers %.1e relative\n",
               p->id, n, max_mul, worst_d, worst_f, worst_f_ordinary, worst_t, worst_tint, worst_tint_squeezed, worst_mul);
        CHECK_EQ_INT(n, 121 * 21); /* every point of the range gives usable multipliers ... */
        CHECK_EQ_INT(pulled, 0);   /* ... for the light exactly as asked                    */
        CHECK(worst_d <= NEUTRAL_D);
        /* ordinary light (2800 .. 12000 K, |tint| <= 30, which holds every preset of
           docs/PARAMS.md): the float32 pipeline tolerance */
        CHECK(worst_f_ordinary <= NEUTRAL_F);
        /* Round trip over the whole range: 1e-8 relative in temperature (5e-4 K at 50000 K)
           and in the multipliers. The tint comes back within 1e-5 units, except where the green
           roll-off of the scale has squeezed it (low temperature, tint far beyond the knee):
           there many tints are nearly the same light, the multipliers still agree to 1e-8, and
           the tint is recovered to 0.01 units. */
        CHECK(worst_t <= 1e-8);
        CHECK(worst_tint <= 1e-5);
        CHECK(worst_tint_squeezed <= 1e-2);
        CHECK(worst_mul <= 1e-8);
    }
}

/* ---- dual-illuminant interpolation ---- */

static void test_dual_illuminant(void)
{
    const okp__profile *p = okp__profile_find_id("leica_q2");
    CHECK(p != NULL && p->nmatrices == 2);
    if (!p) return;
    okp__cam_color cam;
    CHECK_EQ_INT(okp__profile_cam_color(p, &cam, NULL), OKP_OK);
    CHECK_EQ_INT(cam.n, 2);
    CHECK(cam.temp[0] < cam.temp[1]);
    CHECK_EQ_INT(cam.illuminant[0], 17);
    CHECK_EQ_INT(cam.illuminant[1], 23);

    /* exactly each calibration matrix at its illuminant, and beyond it */
    for (int k = 0; k < 2; k++) {
        double xy[2], m[9];
        CHECK_EQ_INT(okp__illuminant_xy(cam.illuminant[k], xy), 0);
        CHECK_NEAR(okp__cam_weight(&cam, cam.temp[k]), k == 0 ? 1.0 : 0.0, 0);
        okp__cam_xyz_to_camera(&cam, xy, m);
        for (int j = 0; j < 9; j++) CHECK_NEAR(m[j], p->matrix[k].cm[j], 0);
    }
    CHECK_NEAR(okp__cam_weight(&cam, 1000.0), 1.0, 0);
    CHECK_NEAR(okp__cam_weight(&cam, 2000.0), 1.0, 0);
    CHECK_NEAR(okp__cam_weight(&cam, 6500.0), 0.0, 0);
    CHECK_NEAR(okp__cam_weight(&cam, 50000.0), 0.0, 0);
    CHECK_NEAR(okp__cam_weight(&cam, NAN), 1.0, 0);
    /* linear in 1 / T: the midpoint in mired is the mean of the two matrices */
    double tmid = 2.0 / (1.0 / cam.temp[0] + 1.0 / cam.temp[1]);
    CHECK_NEAR(okp__cam_weight(&cam, tmid), 0.5, 1e-14);
    {
        double xy[2], m[9], t, tint;
        okp__cct_to_xy(tmid, 0.0, xy);
        okp__cct_from_xy(xy, &t, &tint);
        okp__cam_xyz_to_camera(&cam, xy, m);
        for (int j = 0; j < 9; j++) CHECK_NEAR(m[j], 0.5 * (p->matrix[0].cm[j] + p->matrix[1].cm[j]), 1e-9);
    }

    /* Continuous and monotone: sweep the white along the locus in steps of 0.25 mired. The
       weight never rises with temperature and never jumps (the whole 0..1 travel takes 150
       mired, so one step is at most 0.25 / 150), and the matrix moves with it. */
    double prev_w = 1.0, prev_m[9], max_step = 0, max_dm = 0;
    int first = 1;
    for (double mired = 520.0; mired >= 19.0; mired -= 0.25) {
        double xy[2], m[9], w = okp__cam_weight(&cam, 1e6 / mired);
        okp__cct_to_xy(1e6 / mired, 0.0, xy);
        okp__cam_xyz_to_camera(&cam, xy, m);
        CHECK(w >= 0.0 && w <= 1.0 && w <= prev_w);
        if (!first) {
            max_step = fmax(max_step, prev_w - w);
            for (int j = 0; j < 9; j++) max_dm = fmax(max_dm, fabs(m[j] - prev_m[j]));
        }
        prev_w = w;
        memcpy(prev_m, m, sizeof m);
        first = 0;
    }
    double span = 1e6 / cam.temp[0] - 1e6 / cam.temp[1];
    CHECK(max_step <= 0.25 / span * 1.0001);
    CHECK(max_step > 0.0);
    /* largest difference between the two matrices is 0.42 (the first entry) */
    CHECK(max_dm <= 0.42 * 0.25 / span * 1.01);
    /* tint does not enter the weight: same isotherm, same matrix */
    {
        double a[2], b[2], ma[9], mb[9];
        okp__cct_to_xy(3800.0, -80.0, a);
        okp__cct_to_xy(3800.0, 80.0, b);
        okp__cam_xyz_to_camera(&cam, a, ma);
        okp__cam_xyz_to_camera(&cam, b, mb);
        for (int j = 0; j < 9; j++) CHECK_NEAR(ma[j], mb[j], 1e-9);
    }

    /* neutral -> white converges across the kinks of the weight, from both sides */
    for (int k = 0; k < 2; k++) {
        for (double dt = -40.0; dt <= 40.0; dt += 8.0) {
            double xy[2], n[3], back[2];
            okp__cct_to_xy(cam.temp[k] + dt, 5.0, xy);
            CHECK_EQ_INT(okp__cam_xy_to_neutral(&cam, xy, n), 0);
            CHECK_EQ_INT(okp__cam_neutral_to_xy(&cam, n, back), 0);
            CHECK_NEAR(back[0], xy[0], 1e-10);
            CHECK_NEAR(back[1], xy[1], 1e-10);
        }
    }
}

/* Model building: which matrices are used, in which order, and what is refused. */
static void test_cam_init(void)
{
    const okp__profile *q2 = okp__profile_find_id("leica_q2");
    okp__cam_input in;
    okp__cam_color cam;
    okp_err err;
    memset(&in, 0, sizeof in);
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_E_FORMAT); /* nothing */
    CHECK(err.msg[0] != 0);

    /* daylight first, tungsten second: sorted by temperature whatever the order */
    in.has_cm[0] = in.has_cm[1] = 1;
    in.illuminant[0] = 23;
    in.illuminant[1] = 17;
    memcpy(in.cm[0], q2->matrix[1].cm, sizeof in.cm[0]);
    memcpy(in.cm[1], q2->matrix[0].cm, sizeof in.cm[1]);
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_OK);
    CHECK_EQ_INT(cam.n, 2);
    CHECK_EQ_INT(cam.illuminant[0], 17);
    CHECK_NEAR(cam.cm[0][0], q2->matrix[0].cm[0], 0);
    CHECK_EQ_INT(cam.has_fm, 0);

    /* an illuminant without a defined chromaticity (2 = fluorescent): no interpolation, the
       matrix with the known illuminant is used */
    in.illuminant[1] = 2;
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_OK);
    CHECK_EQ_INT(cam.n, 1);
    CHECK_EQ_INT(cam.illuminant[0], 23);
    CHECK_NEAR(okp__cam_weight(&cam, 3000.0), 1.0, 0);
    /* both unknown: the second (daylight by DNG convention) */
    in.illuminant[0] = 3;
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_OK);
    CHECK_EQ_INT(cam.n, 1);
    CHECK_NEAR(cam.cm[0][0], q2->matrix[0].cm[0], 0);
    /* the same illuminant twice */
    in.illuminant[0] = in.illuminant[1] = 21;
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_OK);
    CHECK_EQ_INT(cam.n, 1);

    /* a singular or non-finite matrix is as good as absent */
    in.illuminant[0] = 23;
    in.illuminant[1] = 17;
    memset(in.cm[1], 0, sizeof in.cm[1]);
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_OK);
    CHECK_EQ_INT(cam.n, 1);
    CHECK_EQ_INT(cam.illuminant[0], 23);
    in.cm[0][4] = NAN;
    CHECK_EQ_INT(okp__cam_color_init(&cam, &in, &err), OKP_E_FORMAT);

    /* nonsense neutrals are refused without touching memory */
    CHECK_EQ_INT(okp__profile_cam_color(q2, &cam, NULL), OKP_OK);
    static const double bad[][3] = {{0, 1, 1}, {-1, 1, 1}, {1, 1, NAN}, {1, INFINITY, 1}, {1e9, 1, 1}};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        double xy[2], m[9];
        CHECK_EQ_INT(okp__cam_neutral_to_xy(&cam, bad[i], xy), -1);
        CHECK(isfinite(xy[0]) && isfinite(xy[1]));
        CHECK_EQ_INT(okp__cam_to_work(&cam, bad[i], okp__xy_d50, m), -1);
        CHECK_NEAR(m[0], 1.0, 0);
        CHECK_NEAR(m[1], 0.0, 0);
    }
}

/* ---- the camera's own white balances ---- */

/* Sony files list the multipliers the camera uses at 2500, 3200, 4500, 6000 and 8500 K.
 * Mapped through the profile, each must come out near the temperature the camera names.
 * Tolerance 13 %: the camera's Kelvin scale is its maker's, the profile holds one D65 matrix
 * (so the tungsten end is the least accurate), and Sony's scale assumes its own tint. Measured
 * on the four profiles: +11.4 % at 2500 K falling to -5.4 % at 8500 K. A wrong matrix, a
 * transposed one or swapped channels are off by far more than that. */
static void test_camera_white_balances(void)
{
    int profiles_with_points = 0;
    for (uint32_t i = 0; i < okp__profile_table_n; i++) {
        const okp__profile *p = &okp__profile_table[i];
        if (!p->nwbref) continue;
        profiles_with_points++;
        okp__cam_color cam;
        CHECK_EQ_INT(okp__profile_cam_color(p, &cam, NULL), OKP_OK);
        double prev = 0;
        for (uint32_t k = 0; k < p->nwbref; k++) {
            const okp__profile_wbref *r = &p->wbref[k];
            double n[3] = {r->mul[1] / r->mul[0], 1.0, r->mul[1] / r->mul[2]}, xy[2], temp, tint;
            CHECK_EQ_INT(okp__cam_neutral_to_xy(&cam, n, xy), 0);
            okp__cct_from_xy(xy, &temp, &tint);
            CHECK(fabs(temp / r->kelvin - 1.0) < 0.13);
            CHECK(fabs(tint) < 40.0);
            CHECK(temp > prev); /* a hotter label is a hotter result */
            prev = temp;
        }
    }
    CHECK_EQ_INT(profiles_with_points, 3); /* the three Sony bodies */
}

/* ---- images ---- */

static okp_image *open_fixture(int arw, uint8_t **buf, size_t *len)
{
    tb_fixture *x = calloc(1, sizeof *x);
    *buf = arw ? tb_make_arw(x, 1, len) : tb_make_dng(x, 0, len);
    free(x);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, *buf, *len, &img, &err), OKP_OK);
    return img;
}

/* The file offset of the IFD entry for `tag`, so a test can rename the tag in the buffer.
   tiff_build writes entries sorted by tag, which is also the order of the parsed table. */
static size_t entry_pos(const okp__container *ct, int ifd, uint16_t tag)
{
    const okp__tiff_entry *e = okp__tiff_find(&ct->tiff, ifd, tag);
    if (!e) return 0;
    size_t k = (size_t)(e - &ct->tiff.entries[ct->tiff.ifd[ifd].first]);
    return (size_t)ct->tiff.ifd[ifd].offset + 2 + 12 * k;
}

static okp__json_doc *meta_of(okp_image *img, okp__json **root)
{
    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    okp__json_doc *doc = NULL;
    *root = NULL;
    CHECK_EQ_INT(okp_meta_json(img, &b, &err), OKP_OK);
    CHECK_EQ_INT(okp__json_parse((const char *)b.data, b.len, &doc, root, &err), OKP_OK);
    okp_buf_free(&b);
    return doc;
}

static void test_image_dng(void)
{
    uint8_t *buf;
    size_t len;
    okp_image *img = open_fixture(0, &buf, &len);
    if (!img) return;
    const okp__container *ct = okp__image_container(img);
    okp__img_color ic;
    okp_err err;
    CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
    CHECK(ic.profile == okp__profile_find_id("leica_q2"));
    CHECK_EQ_INT(ic.generic, 0);
    /* the file's own matrices (illuminants 17 and 21 in the fixture) win over the profile's */
    CHECK_EQ_INT(ic.file_color, 1);
    CHECK_EQ_INT(ic.cam.n, 2);
    CHECK_EQ_INT(ic.cam.illuminant[1], 21);
    CHECK_NEAR(ic.cam.cm[0][0], 1.2, 1e-12);
    /* AsShotNeutral 5/8, 1, 1/2 */
    CHECK_EQ_INT(ic.wb_from_file, 1);
    CHECK_NEAR(ic.neutral[0], 0.625, 1e-15);
    CHECK_NEAR(ic.wb_mul[0], 1.6, 1e-15);
    CHECK_NEAR(ic.wb_mul[1], 1.0, 0);
    CHECK_NEAR(ic.wb_mul[2], 2.0, 1e-15);
    /* the file's BaselineExposure (-1/2) wins over the profile's 0 */
    CHECK_NEAR(ic.baseline_exposure, -0.5, 1e-15);
    CHECK_EQ_INT(ic.tone_curve, OKP_LOOK_STANDARD);
    /* levels from the file's tags */
    CHECK_EQ_INT(ic.levels.black_from_file, 1);
    CHECK_EQ_INT(ic.levels.white_from_file, 1);
    CHECK_NEAR(ic.levels.white, 16383, 0);
    CHECK_NEAR(ic.levels.black[1], 513, 0);
    CHECK_NEAR(ic.levels.linear_max, 16383, 0);

    /* stage 3 + 6: a camera grey at the as-shot white is neutral */
    double one[3] = {1, 1, 1}, out[3];
    okp__m3_vec(ic.cam_to_work, one, out);
    for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
    CHECK(neutral_error_f(ic.cam_to_work, ic.wb_mul, ic.neutral) <= NEUTRAL_F);
    /* the reported white balance is the white of that neutral, in float32 */
    double temp, tint;
    okp__cct_from_xy(ic.white_xy, &temp, &tint);
    CHECK_NEAR(ic.temp, (double)(float)temp, 0);
    CHECK_NEAR(ic.tint, (double)(float)tint, 0);
    CHECK(ic.temp > 2500 && ic.temp < 9000);

    /* metadata JSON: profile, wb_as_shot, developable */
    okp__json *m;
    okp__json_doc *doc = meta_of(img, &m);
    if (doc) {
        CHECK_STR(okp__json_get(m, "profile")->str, "leica_q2");
        const okp__json *wb = okp__json_get(m, "wb_as_shot");
        CHECK(wb && wb->type == OKP__JSON_OBJECT && wb->len == 2);
        if (wb && wb->type == OKP__JSON_OBJECT) {
            /* printed in the shortest form that reads back as the same float32 */
            CHECK((float)okp__json_get(wb, "temp")->number == (float)ic.temp);
            CHECK((float)okp__json_get(wb, "tint")->number == (float)ic.tint);
        }
        CHECK_EQ_INT(okp__json_get(m, "developable")->boolean, 1);
        CHECK(okp__json_get(m, "reason")->type == OKP__JSON_NULL);
        okp__json_free(doc);
    }
    double t2, tint2;
    CHECK_EQ_INT(okp__image_wb_as_shot(img, NULL, &t2, &tint2), 1);
    CHECK_NEAR(t2, ic.temp, 0);
    CHECK_NEAR(tint2, ic.tint, 0);

    /* forcing another profile uses that profile's matrices (it does not prefer the file) */
    okp__img_color forced;
    CHECK_EQ_INT(okp__img_color_init(&forced, img, "sony_ilce-7m4", &err), OKP_OK);
    CHECK(forced.profile == okp__profile_find_id("sony_ilce-7m4"));
    CHECK_EQ_INT(forced.file_color, 0);
    CHECK_EQ_INT(forced.cam.n, 1);
    CHECK_NEAR(forced.baseline_exposure, 0.0, 0);
    okp__m3_vec(forced.cam_to_work, one, out);
    for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
    /* "auto" and NULL are the same; an unknown id is an error and leaves a usable struct */
    okp__img_color again;
    CHECK_EQ_INT(okp__img_color_init(&again, img, "auto", &err), OKP_OK);
    CHECK(again.profile == ic.profile && again.temp == ic.temp);
    CHECK_EQ_INT(okp__img_color_init(&again, img, "no_such_profile", &err), OKP_E_NOT_FOUND);
    CHECK(strstr(err.msg, "no_such_profile") != NULL);
    CHECK_EQ_INT(again.generic, 1);

    /* a file that records no white balance: the default light, and wb_as_shot null */
    okp__container nowb = *ct; /* shallow copy: read-only use */
    nowb.color.has_wb = nowb.color.has_neutral = 0;
    okp__img_color d;
    CHECK_EQ_INT(okp__ct_color_init(&d, &nowb, NULL, &err), OKP_OK);
    CHECK_EQ_INT(d.wb_from_file, 0);
    CHECK_NEAR(d.temp, OKP__WB_DEFAULT_TEMP, 1e-3);
    CHECK_NEAR(d.tint, OKP__WB_DEFAULT_TINT, 1e-3);
    okp__m3_vec(d.cam_to_work, one, out);
    for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
    {
        okp_buf b = OKP_BUF_INIT;
        CHECK_EQ_INT(okp__container_meta_json(&nowb, &b), OKP_OK);
        CHECK(b.data && strstr((const char *)b.data, "\"profile\":\"leica_q2\",\"wb_as_shot\":null") != NULL);
        okp_buf_free(&b);
    }
    /* AsShotWhiteXY in place of AsShotNeutral */
    nowb.color.has_white_xy = 1;
    nowb.color.as_shot_white_xy[0] = 0.3457;
    nowb.color.as_shot_white_xy[1] = 0.3585;
    CHECK_EQ_INT(okp__ct_color_init(&d, &nowb, NULL, &err), OKP_OK);
    CHECK_EQ_INT(d.wb_from_file, 1);
    CHECK_NEAR(d.temp, 5000.7, 1.0);
    /* a neutral that is not a colour is treated as absent, not trusted */
    nowb.color.has_white_xy = 0;
    nowb.color.has_wb = 1;
    nowb.color.wb_mul[0] = 0.0;
    CHECK_EQ_INT(okp__ct_color_init(&d, &nowb, NULL, &err), OKP_OK);
    CHECK_EQ_INT(d.wb_from_file, 0);
    /* a file whose own matrices are broken falls back to the profile's */
    okp__container broken = *ct;
    memset(broken.color.cm, 0, sizeof broken.color.cm);
    CHECK_EQ_INT(okp__ct_color_init(&d, &broken, NULL, &err), OKP_OK);
    CHECK_EQ_INT(d.file_color, 0);
    CHECK_EQ_INT(d.cam.illuminant[1], 23);
    CHECK_NEAR(d.cam.cm[1][0], 0.8389, 1e-12);
    /* ... and so does one whose matrices invert but describe no camera (a hostile file): a
       mirror of XYZ, absurd magnitudes, a near-singular mix. Stage 6 is still a matrix that
       keeps white white. */
    static const double hostile[][9] = {
        {-1, 0, 0, 0, -1, 0, 0, 0, -1},
        {1e200, 0, 0, 0, 1e200, 0, 0, 0, 1e200},
        {1e-200, 0, 0, 0, 1, 0, 0, 0, 1e200},
        {1, 1, 1, 1, 1, 1.0000001, 1, 1.0000001, 1},
        {0, 0, 1, 0, 1, 0, 1, 0, 0},
    };
    for (size_t i = 0; i < sizeof hostile / sizeof hostile[0]; i++) {
        broken = *ct;
        memcpy(broken.color.cm[0], hostile[i], sizeof hostile[i]);
        memcpy(broken.color.cm[1], hostile[i], sizeof hostile[i]);
        CHECK_EQ_INT(okp__ct_color_init(&d, &broken, NULL, &err), OKP_OK);
        okp__m3_vec(d.cam_to_work, one, out);
        for (int k = 0; k < 3; k++) CHECK_NEAR(out[k], 1.0, 1e-9);
        for (int k = 0; k < 9; k++) CHECK(isfinite(d.cam_to_work[k]) && fabs(d.cam_to_work[k]) < 200.0);
        CHECK(isfinite(d.temp) && isfinite(d.tint) && d.wb_mul[0] > 0 && d.wb_mul[2] > 0);
        double m7[9];
        okp__img_color_wb(&d, 3200.0, 10.0, m7, NULL);
        for (int k = 0; k < 9; k++) CHECK(isfinite(m7[k]));
    }
    /* hostile white balance and baseline exposure values */
    broken = *ct;
    broken.color.wb_mul[0] = 1e300;
    broken.color.wb_mul[2] = 1e-300;
    broken.color.baseline_exposure = 1e300;
    CHECK_EQ_INT(okp__ct_color_init(&d, &broken, NULL, &err), OKP_OK);
    CHECK_EQ_INT(d.wb_from_file, 0);
    CHECK_NEAR(d.baseline_exposure, 0.0, 0);

    okp_close(img);
    free(buf);
}

/* ForwardMatrix, CameraCalibration and AnalogBalance: none of the v1 cameras writes them, the
 * DNG model has them, so they are exercised on the fixture. */
static void test_forward_matrix_and_calibration(void)
{
    uint8_t *buf;
    size_t len;
    okp_image *img = open_fixture(0, &buf, &len);
    if (!img) return;
    const okp__container *ct = okp__image_container(img);
    okp__img_color base;
    okp_err err;
    CHECK_EQ_INT(okp__img_color_init(&base, img, NULL, &err), OKP_OK);
    double one[3] = {1, 1, 1}, out[3];

    /* A forward matrix is, by definition, the white-balanced-camera -> XYZ D50 matrix at the
       calibration illuminant. Build both from the ColorMatrix path and hand them in. */
    okp__container fmct = *ct;
    for (int k = 0; k < 2; k++) {
        double xy[2], n[3];
        /* fixture order: matrix 1 is illuminant 17, matrix 2 is illuminant 21 */
        CHECK_EQ_INT(okp__illuminant_xy(fmct.color.illuminant[k], xy), 0);
        CHECK_EQ_INT(okp__cam_xy_to_neutral(&base.cam, xy, n), 0);
        CHECK_EQ_INT(okp__cam_to_xyz_d50(&base.cam, n, xy, fmct.color.fm[k]), 0);
        /* files carry four decimals */
        for (int j = 0; j < 9; j++) fmct.color.fm[k][j] = round(fmct.color.fm[k][j] * 1e4) / 1e4;
        fmct.color.has_fm[k] = 1;
    }
    okp__img_color f;
    CHECK_EQ_INT(okp__ct_color_init(&f, &fmct, NULL, &err), OKP_OK);
    CHECK_EQ_INT(f.cam.has_fm, 1);
    /* neutral stays neutral through the ForwardMatrix path, despite the rounding */
    okp__m3_vec(f.cam_to_work, one, out);
    for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
    CHECK(neutral_error_f(f.cam_to_work, f.wb_mul, f.neutral) <= NEUTRAL_F);
    /* the as-shot white does not depend on the forward matrix */
    CHECK_NEAR(f.temp, base.temp, 0);
    /* and at a calibration illuminant both paths give the same matrix, to the four decimals */
    {
        double xy[2], n[3], a[9], b[9];
        CHECK_EQ_INT(okp__illuminant_xy(21, xy), 0);
        CHECK_EQ_INT(okp__cam_xy_to_neutral(&f.cam, xy, n), 0);
        CHECK_EQ_INT(okp__cam_to_xyz_d50(&f.cam, n, xy, a), 0);
        CHECK_EQ_INT(okp__cam_to_xyz_d50(&base.cam, n, xy, b), 0);
        for (int j = 0; j < 9; j++) CHECK_NEAR(a[j], b[j], 2e-4);
    }
    /* only one forward matrix for two illuminants: the path is not used */
    fmct.color.has_fm[0] = 0;
    CHECK_EQ_INT(okp__ct_color_init(&f, &fmct, NULL, &err), OKP_OK);
    CHECK_EQ_INT(f.cam.has_fm, 0);
    fmct.color.has_fm[0] = 1;

    /* CameraCalibration and AnalogBalance scale the camera channels: with diagonal ones the
       neutral of a white scales by their product. */
    okp__container cal = fmct;
    static const double cc[9] = {1.02, 0, 0, 0, 1, 0, 0, 0, 0.97};
    for (int k = 0; k < 2; k++) {
        memcpy(cal.color.cc[k], cc, sizeof cc);
        cal.color.has_cc[k] = 1;
    }
    cal.color.has_analog_balance = 1;
    cal.color.analog_balance[0] = 1.1;
    cal.color.analog_balance[1] = 1.0;
    cal.color.analog_balance[2] = 0.9;
    for (int with_fm = 0; with_fm < 2; with_fm++) {
        cal.color.has_fm[0] = cal.color.has_fm[1] = with_fm;
        okp__img_color c;
        CHECK_EQ_INT(okp__ct_color_init(&c, &cal, NULL, &err), OKP_OK);
        CHECK_EQ_INT(c.cam.has_fm, with_fm);
        double xy[2], n0[3], n1[3];
        okp__cct_to_xy(4300.0, 12.0, xy);
        CHECK_EQ_INT(okp__cam_xy_to_neutral(&base.cam, xy, n0), 0);
        CHECK_EQ_INT(okp__cam_xy_to_neutral(&c.cam, xy, n1), 0);
        CHECK_NEAR(n1[0], n0[0] * 1.02 * 1.1, 1e-12);
        CHECK_NEAR(n1[2], n0[2] * 0.97 * 0.9, 1e-12);
        /* the same file neutral now means another white, and it still renders neutral */
        okp__m3_vec(c.cam_to_work, one, out);
        for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
        CHECK(fabs(c.temp - base.temp) > 50.0);
        /* over the range, through whichever path is active */
        for (double temp = 2000.0; temp <= 50000.0; temp *= 1.31) {
            for (double tint = -150.0; tint <= 150.0; tint += 75.0) {
                double w[2], n[3], m[9], back[2];
                CHECK(okp__cam_white(&c.cam, temp, tint, w, n, NULL) >= 0);
                CHECK_EQ_INT(okp__cam_to_work(&c.cam, n, w, m), 0);
                okp__m3_vec(m, one, out);
                for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-13);
                CHECK_EQ_INT(okp__cam_neutral_to_xy(&c.cam, n, back), 0);
                CHECK_NEAR(back[0], w[0], 1e-10);
                CHECK_NEAR(back[1], w[1], 1e-10);
            }
        }
    }
    okp_close(img);
    free(buf);
}

static void test_image_arw_and_levels(void)
{
    uint8_t *buf;
    size_t len;
    okp_image *img = open_fixture(1, &buf, &len);
    if (!img) return;
    const okp__container *ct = okp__image_container(img);
    const okp__profile *p = okp__profile_find_id("sony_dsc-rx100m7");
    okp__img_color ic;
    okp_err err;
    CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
    CHECK(ic.profile == p);
    CHECK_EQ_INT(ic.file_color, 0);
    CHECK_EQ_INT(ic.cam.n, 1);
    /* Sony WB levels 2028, 1024, 1024, 1904 */
    CHECK_NEAR(ic.wb_mul[0], 2028.0 / 1024.0, 1e-15);
    CHECK_NEAR(ic.wb_mul[2], 1904.0 / 1024.0, 1e-15);
    CHECK_NEAR(ic.baseline_exposure, 0.0, 0);
    /* levels: the file's tags, and linear_max from the profile (it is in no tag) */
    CHECK_EQ_INT(ic.levels.black_from_file, 1);
    CHECK_EQ_INT(ic.levels.white_from_file, 1);
    CHECK_NEAR(ic.levels.black[0], 800, 0);
    CHECK_NEAR(ic.levels.black[3], 803, 0);
    CHECK_NEAR(ic.levels.white, 16380, 0);
    CHECK_NEAR(ic.levels.linear_max, 15360, 0);
    double one[3] = {1, 1, 1}, out[3];
    okp__m3_vec(ic.cam_to_work, one, out);
    for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
    okp_close(img);

    /* the same file without its level tags: the profile's fallbacks */
    size_t pb = 0, pw = 0;
    img = NULL;
    CHECK_EQ_INT(okp_open_mem(ctx, buf, len, &img, &err), OKP_OK);
    if (img) {
        ct = okp__image_container(img);
        pb = entry_pos(ct, ct->raw.ifd, 0x7310); /* Sony BlackLevel */
        pw = entry_pos(ct, ct->raw.ifd, 0xC61D); /* WhiteLevel      */
        CHECK(pb != 0 && pw != 0);
        okp_close(img);
        img = NULL;
        if (pb && pw) {
            /* rename the tags to neighbours nothing reads (the order of the IFD is kept) */
            CHECK(buf[pb] == 0x10 && buf[pb + 1] == 0x73 && buf[pw] == 0x1D && buf[pw + 1] == 0xC6);
            buf[pb] = 0x11;
            buf[pw] = 0x1E;
            CHECK_EQ_INT(okp_open_mem(ctx, buf, len, &img, &err), OKP_OK);
        }
    }
    if (img) {
        CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
        CHECK_EQ_INT(ic.levels.black_from_file, 0);
        CHECK_EQ_INT(ic.levels.white_from_file, 0);
        for (int i = 0; i < 4; i++) CHECK_NEAR(ic.levels.black[i], p->black[i], 0);
        CHECK_NEAR(ic.levels.white, p->white, 0);
        CHECK_NEAR(ic.levels.linear_max, 15360, 0);
        okp_close(img);
    }
    free(buf);
}

static void test_unsupported_camera(void)
{
    uint8_t *buf;
    size_t len;
    okp_image *img = open_fixture(0, &buf, &len);
    if (!img) return;
    const okp__container *ct = okp__image_container(img);
    const okp__tiff_entry *e = okp__tiff_find(&ct->tiff, 0, 0x0110);
    size_t off = e ? (size_t)e->off : 0;
    okp_close(img);
    CHECK(off != 0 && memcmp(buf + off, "LEICA Q2", 8) == 0);
    if (!off) { free(buf); return; }
    memcpy(buf + off, "LEICA Q9", 8); /* a camera no profile lists */

    okp_err err;
    img = NULL;
    CHECK_EQ_INT(okp_open_mem(ctx, buf, len, &img, &err), OKP_OK); /* it still opens */
    if (!img) { free(buf); return; }
    okp_image_info info;
    CHECK_EQ_INT(okp_image_get_info(img, &info, &err), OKP_OK);
    CHECK_EQ_INT(info.flags & OKP_IMG_DEVELOPABLE, 0);
    CHECK(info.flags & OKP_IMG_HAS_PREVIEW); /* metadata and preview stay usable */
    okp__json *m;
    okp__json_doc *doc = meta_of(img, &m);
    if (doc) {
        CHECK_STR(okp__json_get(m, "model")->str, "LEICA Q9");
        CHECK(okp__json_get(m, "profile")->type == OKP__JSON_NULL);
        CHECK(okp__json_get(m, "wb_as_shot")->type == OKP__JSON_NULL);
        CHECK_EQ_INT(okp__json_get(m, "developable")->boolean, 0);
        CHECK_STR(okp__json_get(m, "reason")->str, "unsupported_camera");
        okp__json_free(doc);
    }
    /* the reason, clearly, from the colour API too */
    okp__img_color ic;
    CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_E_UNSUPPORTED);
    CHECK(strstr(err.msg, "LEICA Q9") != NULL);
    CHECK_EQ_INT(ic.generic, 1);
    /* ... unless a profile is named */
    CHECK_EQ_INT(okp__img_color_init(&ic, img, "leica_q2", &err), OKP_OK);
    CHECK_EQ_INT(ic.file_color, 1);
    /* the one-call forms never fail: generic answers */
    double temp, tint, mm[9];
    CHECK_EQ_INT(okp__image_wb_as_shot(img, NULL, &temp, &tint), 0);
    CHECK_NEAR(temp, OKP__WB_DEFAULT_TEMP, 0);
    CHECK_EQ_INT(okp__image_wb_matrix(img, NULL, OKP__WB_DEFAULT_TEMP, OKP__WB_DEFAULT_TINT, mm), 1);
    okp_base *base = NULL;
    CHECK(okp_base_build(img, 4, 0, NULL, &base, &err) != OKP_OK); /* never developed */
    okp_close(img);
    free(buf);

    /* a truncated file of a known camera keeps its profile and its own reason */
    img = open_fixture(0, &buf, &len);
    if (img) {
        ct = okp__image_container(img);
        size_t cut = (size_t)ct->raw.chunk_off[0] + 10;
        okp_close(img);
        img = NULL;
        CHECK_EQ_INT(okp_open_mem(ctx, buf, cut, &img, &err), OKP_OK);
        if (img) {
            doc = meta_of(img, &m);
            if (doc) {
                CHECK_STR(okp__json_get(m, "profile")->str, "leica_q2");
                CHECK_STR(okp__json_get(m, "reason")->str, "truncated");
                CHECK(okp__json_get(m, "wb_as_shot")->type == OKP__JSON_OBJECT);
                okp__json_free(doc);
            }
            okp_close(img);
        }
        free(buf);
    }

    /* a TIFF written by a camera that has a profile is still not a raw file: no profile */
    tb_fixture *x = calloc(1, sizeof *x);
    buf = tb_make_tiff(x, &len);
    free(x);
    img = NULL;
    CHECK_EQ_INT(okp_open_mem(ctx, buf, len, &img, &err), OKP_OK);
    if (img) {
        doc = meta_of(img, &m);
        if (doc) {
            CHECK(okp__json_get(m, "profile")->type == OKP__JSON_NULL);
            CHECK(okp__json_get(m, "wb_as_shot")->type == OKP__JSON_NULL);
            CHECK_STR(okp__json_get(m, "reason")->str, "not_raw");
            okp__json_free(doc);
        }
        CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
        CHECK_EQ_INT(ic.generic, 1);
        okp_close(img);
    }
    free(buf);
}

/* ---- stage 7 ---- */

static void check_identity(const double m[9], double tol)
{
    for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], i % 4 == 0 ? 1.0 : 0.0, tol);
}

static void stage7_checks(const okp__img_color *ic, const char *what)
{
    double m[9], gain[3], one[3] = {1, 1, 1};
    /* the reported as-shot values are the identity, exactly */
    CHECK_EQ_INT(okp__img_color_wb(ic, ic->temp, ic->tint, m, gain), 1);
    check_identity(m, 0);
    CHECK_NEAR(gain[0], 1.0, 0);
    /* and continuously so: one float32 step away the matrix is the identity to 1e-5 */
    CHECK_EQ_INT(okp__img_color_wb(ic, (double)nextafterf((float)ic->temp, 1e9f), ic->tint, m, NULL), 0);
    check_identity(m, 1e-5);
    CHECK_EQ_INT(okp__img_color_wb(ic, ic->temp, (double)nextafterf((float)ic->tint, 1e9f), m, NULL), 0);
    check_identity(m, 1e-5);
    /* non-finite input changes nothing */
    CHECK_EQ_INT(okp__img_color_wb(ic, NAN, 0, m, NULL), 1);
    check_identity(m, 0);

    double worst = 0, prev_rb = 0;
    for (int a = 0; a <= 48; a++) {
        double temp = 2000.0 * pow(25.0, a / 48.0);
        for (int b = -5; b <= 5; b++) {
            double tint = 30.0 * b, xy[2], base[3], out[3], n[3];
            CHECK_EQ_INT(okp__img_color_wb(ic, temp, tint, m, gain), 0);
            CHECK_NEAR(gain[1], 1.0, 0);
            okp__cct_to_xy(temp, tint, xy);
            /* the light the camera model makes of (temp, tint): the same, except in the
               corners that are no light at all */
            CHECK(okp__cam_white(ic->generic ? NULL : &ic->cam, temp, tint, xy, n, NULL) >= 0);
            /* A grey patch lit by (temp, tint), as it sits in the base image, which was
               balanced for the as-shot light: */
            if (ic->generic) {
                double shot[2], ad[9], x2w[9], xyz[3];
                okp__cct_to_xy(ic->temp, ic->tint, shot);
                okp__bradford(shot, okp__xy_d65, ad);
                okp__xyz_to_work(x2w);
                okp__xy_to_xyz(xy, xyz);
                okp__m3_vec(ad, xyz, xyz);
                okp__m3_vec(x2w, xyz, base);
            } else {
                double bal[3];
                for (int c = 0; c < 3; c++) bal[c] = n[c] * ic->wb_mul[c];
                okp__m3_vec(ic->cam_to_work, bal, base);
            }
            okp__m3_vec(m, base, out);
            double e = fmax(fabs(out[0] - out[1]), fabs(out[2] - out[1])) / out[1];
            if (e > worst) worst = e;
            if (b == 0) {
                /* a higher temperature renders warmer: on a grey of the base, red rises against
                   blue, monotonically over the whole range */
                okp__m3_vec(m, one, out);
                double rb = out[0] / out[2];
                if (a > 0) CHECK(rb > prev_rb);
                prev_rb = rb;
            }
        }
        /* a higher tint renders more magenta: green falls against red and blue */
        double lo[9], hi[9], ol[3], oh[3];
        okp__img_color_wb(ic, temp, -60.0, lo, NULL);
        okp__img_color_wb(ic, temp, 60.0, hi, NULL);
        okp__m3_vec(lo, one, ol);
        okp__m3_vec(hi, one, oh);
        CHECK(oh[1] / (oh[0] + oh[2]) < ol[1] / (ol[0] + ol[2]));
    }
    /* Tolerance 2e-6: the reference of stage 7 is the as-shot white rounded to float32 temp
       and tint (so that sending the reported numbers back is the exact identity); that
       rounding is 6e-8 relative in temp and 4e-7 in a tint near 10. */
    printf("     stage 7, %-22s neutral under the chosen light within %.1e\n", what, worst);
    CHECK(worst <= 2e-6);
    /* out-of-range input is clamped to the range of docs/PARAMS.md */
    double a[9], b[9];
    okp__img_color_wb(ic, 100.0, -500.0, a, NULL);
    okp__img_color_wb(ic, OKP__WB_TEMP_MIN, OKP__WB_TINT_MIN, b, NULL);
    for (int i = 0; i < 9; i++) CHECK_NEAR(a[i], b[i], 0);
}

static void test_stage7(void)
{
    uint8_t *buf;
    size_t len;
    okp_err err;
    okp__img_color ic;
    /* dual-illuminant file matrices */
    okp_image *img = open_fixture(0, &buf, &len);
    if (img) {
        CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
        stage7_checks(&ic, "DNG, file matrices");
        /* the one-call form agrees */
        double m[9], m2[9];
        okp__img_color_wb(&ic, 4000.0, 20.0, m, NULL);
        CHECK_EQ_INT(okp__image_wb_matrix(img, NULL, 4000.0, 20.0, m2), 0);
        for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], m2[i], 0);
        CHECK_EQ_INT(okp__image_wb_matrix(img, "auto", ic.temp, ic.tint, m2), 1);
        /* every profile forced on the same file */
        for (uint32_t i = 0; i < okp__profile_table_n; i++) {
            CHECK_EQ_INT(okp__img_color_init(&ic, img, okp__profile_table[i].id, &err), OKP_OK);
            stage7_checks(&ic, okp__profile_table[i].id);
        }
        okp_close(img);
        free(buf);
    }
    img = open_fixture(1, &buf, &len);
    if (img) {
        CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
        stage7_checks(&ic, "ARW, profile matrix");
        okp_close(img);
        free(buf);
    }
    /* no camera: the synthetic chart */
    img = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    if (img) {
        CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
        CHECK_EQ_INT(ic.generic, 1);
        CHECK(ic.profile == NULL);
        CHECK_NEAR(ic.temp, OKP__WB_DEFAULT_TEMP, 0);
        CHECK_NEAR(ic.tint, OKP__WB_DEFAULT_TINT, 0);
        check_identity(ic.cam_to_work, 0);
        stage7_checks(&ic, "synthetic (generic)");
        double temp, tint;
        CHECK_EQ_INT(okp__image_wb_as_shot(img, NULL, &temp, &tint), 0);
        CHECK_NEAR(temp, OKP__WB_DEFAULT_TEMP, 0);
        /* a named profile means nothing without a camera */
        CHECK_EQ_INT(okp__img_color_init(&ic, img, "leica_q2", &err), OKP_OK);
        CHECK_EQ_INT(ic.generic, 1);
        okp_close(img);
    }
    /* The `profile` parameter: a named profile on a base that was built with the automatic
       one is applied by the stage 7 matrix. */
    img = open_fixture(0, &buf, &len);
    if (img) {
        okp__img_color base, named;
        double m[9], want[9], w2c[9], one[3] = {1, 1, 1}, out[3];
        CHECK_EQ_INT(okp__img_color_init(&base, img, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp__img_color_init(&named, img, "sony_ilce-7m4", &err), OKP_OK);
        /* as shot: identity with the automatic profile, however it is spelled ... */
        CHECK_EQ_INT(okp__image_stage7(img, NULL, 1, 0, 0, m), 1);
        check_identity(m, 0);
        CHECK_EQ_INT(okp__image_stage7(img, "auto", 1, 0, 0, m), 1);
        CHECK_EQ_INT(okp__image_stage7(img, "leica_q2", 1, 0, 0, m), 1);
        /* ... and with an id that names no profile (it counts as auto) */
        CHECK_EQ_INT(okp__image_stage7(img, "no_such_profile", 1, 0, 0, m), 1);
        check_identity(m, 0);
        /* as shot with another profile: its stage 6 matrix in place of the automatic one */
        CHECK_EQ_INT(okp__image_stage7(img, "sony_ilce-7m4", 1, 0, 0, m), 0);
        CHECK_EQ_INT(okp__m3_inv(base.cam_to_work, w2c), 0);
        okp__m3_mul(named.cam_to_work, w2c, want);
        for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], want[i], 1e-12);
        okp__m3_vec(m, one, out); /* the as-shot neutral stays neutral */
        for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-12);
        CHECK(fabs(m[1] - 0.0) > 1e-3); /* and it is a real change of colour */
        /* a light with another profile: a grey shot under that light, as that profile's
           camera sees it, is in the base as base.cam_to_work * (n * as-shot multipliers), and
           comes out neutral */
        for (double temp = 2500.0; temp <= 12000.0; temp *= 1.3) {
            for (double tint = -40.0; tint <= 40.0; tint += 40.0) {
                double xy[2], n[3], bal[3], b[3];
                CHECK_EQ_INT(okp__image_stage7(img, "sony_ilce-7m4", 0, temp, tint, m), 0);
                CHECK_EQ_INT(okp__cam_white(&named.cam, temp, tint, xy, n, NULL), 0);
                for (int c = 0; c < 3; c++) bal[c] = n[c] * base.wb_mul[c];
                okp__m3_vec(base.cam_to_work, bal, b);
                okp__m3_vec(m, b, out);
                CHECK_NEAR(out[0], out[1], 1e-11);
                CHECK_NEAR(out[2], out[1], 1e-11);
                CHECK_NEAR(out[1], 1.0, 1e-11);
            }
        }
        /* the short form is the same thing */
        double m2[9];
        okp__image_stage7(img, "sony_ilce-7m4", 0, 4000.0, 20.0, m);
        okp__image_wb_matrix(img, "sony_ilce-7m4", 4000.0, 20.0, m2);
        for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], m2[i], 0);
        CHECK_EQ_INT(okp__image_stage7(img, "sony_ilce-7m4", 0, NAN, 0, m), 1);
        okp_close(img);
        free(buf);
    }
    /* an as-shot white outside the range of the parameters is reported clamped, and the
       clamped numbers are still the identity */
    img = open_fixture(0, &buf, &len);
    if (img) {
        okp__container odd = *okp__image_container(img);
        odd.color.wb_mul[0] = 0.6; /* far redder than any real light */
        odd.color.wb_mul[2] = 6.0;
        CHECK_EQ_INT(okp__ct_color_init(&ic, &odd, NULL, &err), OKP_OK);
        CHECK(ic.temp >= OKP__WB_TEMP_MIN && ic.temp <= OKP__WB_TEMP_MAX);
        CHECK(ic.tint >= OKP__WB_TINT_MIN && ic.tint <= OKP__WB_TINT_MAX);
        CHECK(ic.temp == OKP__WB_TEMP_MIN || fabs(ic.tint) == OKP__WB_TINT_MAX);
        double m[9], one[3] = {1, 1, 1}, out[3];
        CHECK_EQ_INT(okp__img_color_wb(&ic, ic.temp, ic.tint, m, NULL), 1);
        /* stage 3 and 6 use the file's real neutral, clamped report or not */
        okp__m3_vec(ic.cam_to_work, one, out);
        for (int i = 0; i < 3; i++) CHECK_NEAR(out[i], 1.0, 1e-14);
        okp_close(img);
        free(buf);
    }
}

static void test_leica_q2_color(void)
{
    /* NULL image is never Leica Q2 Color. */
    CHECK(!okp__profile_is_leica_q2_color(NULL, OKP__PROFILE_LEICA_Q2_COLOR));
    CHECK(!okp__profile_is_leica_q2_color(NULL, NULL));

    /* Synthetic Leica Q2 DNG: derives dual-illuminant ForwardMatrix from CM1/CM2, preserves
       as-shot WB identically to leica_q2, and stays neutral over the full temp/tint range. */
    uint8_t *buf;
    size_t len;
    okp_err err;
    okp_image *img = open_fixture(0, &buf, &len);
    if (img) {
        CHECK(okp__profile_is_leica_q2_color(img, OKP__PROFILE_LEICA_Q2_COLOR));
        CHECK(okp__profile_is_leica_q2_color(img, "leica-q2-color"));
        CHECK(!okp__profile_is_leica_q2_color(img, NULL));
        CHECK(!okp__profile_is_leica_q2_color(img, "auto"));
        CHECK(!okp__profile_is_leica_q2_color(img, "leica_q2"));
        CHECK(!okp__profile_is_leica_q2_color(img, "LEICA-Q2-COLOR"));

        okp__img_color base, q2c;
        CHECK_EQ_INT(okp__img_color_init(&base, img, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp__img_color_init(&q2c, img, OKP__PROFILE_LEICA_Q2_COLOR, &err), OKP_OK);
        CHECK_EQ_INT(q2c.generic, 0);
        CHECK(q2c.profile == okp__profile_find_id("leica_q2"));
        CHECK_EQ_INT(q2c.cam.n, 2);
        CHECK_EQ_INT(q2c.cam.has_fm, 1);
        CHECK_EQ_INT(base.cam.has_fm, 0);
        /* As-shot white balance and camera multipliers match leica_q2 identically. */
        CHECK_NEAR(q2c.temp, base.temp, 0);
        CHECK_NEAR(q2c.tint, base.tint, 0);
        for (int c = 0; c < 3; c++) CHECK_NEAR(q2c.wb_mul[c], base.wb_mul[c], 0);
        /* Stage 7 neutrality, monotonicity, continuity over 2000..50000 K and -150..+150 tint. */
        stage7_checks(&q2c, "leica-q2-color");
        /* Stage 7 on a base built with auto: maps as-shot white to (1,1,1) and neutralizes any
           custom-WB grey across the full illuminant range. */
        double m[9], one[3] = {1, 1, 1}, out[3];
        CHECK_EQ_INT(okp__image_stage7(img, OKP__PROFILE_LEICA_Q2_COLOR, 1, 0, 0, m), 0);
        okp__m3_vec(m, one, out);
        for (int c = 0; c < 3; c++) CHECK_NEAR(out[c], 1.0, 1e-12);
        for (double temp = 2500.0; temp <= 12000.0; temp *= 1.35) {
            for (double tint = -40.0; tint <= 40.0; tint += 40.0) {
                double xy[2], n[3], bal[3], b[3];
                CHECK_EQ_INT(okp__image_stage7(img, OKP__PROFILE_LEICA_Q2_COLOR, 0, temp, tint, m), 0);
                CHECK_EQ_INT(okp__cam_white(&q2c.cam, temp, tint, xy, n, NULL), 0);
                for (int c = 0; c < 3; c++) bal[c] = n[c] * base.wb_mul[c];
                okp__m3_vec(base.cam_to_work, bal, b);
                okp__m3_vec(m, b, out);
                CHECK_NEAR(out[0], out[1], 1e-11);
                CHECK_NEAR(out[2], out[1], 1e-11);
                CHECK_NEAR(out[1], 1.0, 1e-11);
            }
        }
        /* With Leica Q2's real profile matrices under warm tungsten light (3000 K), damping
           the Illum A matrix reduces Rec.2020 blue contamination on a pure camera red. */
        okp__container q2ct = *okp__image_container(img);
        q2ct.color.has_cm[0] = 0;
        q2ct.color.has_cm[1] = 0;
        q2ct.color.has_fm[0] = 0;
        q2ct.color.has_fm[1] = 0;
        okp__img_color ic_std, ic_col;
        CHECK_EQ_INT(okp__ct_color_init(&ic_std, &q2ct, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp__ct_color_init(&ic_col, &q2ct, OKP__PROFILE_LEICA_Q2_COLOR, &err), OKP_OK);
        double xy[2], n[3], m_std[9], m_col[9], red_cam[3] = {1.0, 0.1, 0.05}, o_std[3], o_col[3];
        CHECK_EQ_INT(okp__cam_white(&ic_std.cam, 3000.0, 0.0, xy, n, NULL), 0);
        CHECK_EQ_INT(okp__cam_to_work(&ic_std.cam, n, xy, m_std), 0);
        CHECK_EQ_INT(okp__cam_to_work(&ic_col.cam, n, xy, m_col), 0);
        okp__m3_vec(m_std, red_cam, o_std);
        okp__m3_vec(m_col, red_cam, o_col);
        CHECK(o_std[0] > 0.5 && o_col[0] > 0.5);
        CHECK(o_col[2] / o_col[0] < o_std[2] / o_std[0] - 0.05);
        okp_close(img);
        free(buf);
    }

    /* Non-Q2 camera (Sony ARW): leica-q2-color is not applicable (OKP_E_NOT_FOUND from
       img_color_init, and stage 7 safely falls back to auto with zero effect). */
    img = open_fixture(1, &buf, &len);
    if (img) {
        CHECK(!okp__profile_is_leica_q2_color(img, OKP__PROFILE_LEICA_Q2_COLOR));
        okp__img_color ic_q2c;
        CHECK_EQ_INT(okp__img_color_init(&ic_q2c, img, OKP__PROFILE_LEICA_Q2_COLOR, &err), OKP_E_NOT_FOUND);
        double m[9], m_auto[9];
        CHECK_EQ_INT(okp__image_stage7(img, OKP__PROFILE_LEICA_Q2_COLOR, 1, 0, 0, m), 1);
        check_identity(m, 0);
        CHECK_EQ_INT(okp__image_stage7(img, OKP__PROFILE_LEICA_Q2_COLOR, 0, 4000.0, 10.0, m), 0);
        CHECK_EQ_INT(okp__image_stage7(img, "auto", 0, 4000.0, 10.0, m_auto), 0);
        for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], m_auto[i], 0);
        okp_close(img);
        free(buf);
    }

    /* Synthetic chart (no camera): stays generic. */
    img = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    if (img) {
        CHECK(!okp__profile_is_leica_q2_color(img, OKP__PROFILE_LEICA_Q2_COLOR));
        okp__img_color ic;
        CHECK_EQ_INT(okp__img_color_init(&ic, img, OKP__PROFILE_LEICA_Q2_COLOR, &err), OKP_OK);
        CHECK_EQ_INT(ic.generic, 1);
        double m[9];
        CHECK_EQ_INT(okp__image_stage7(img, OKP__PROFILE_LEICA_Q2_COLOR, 1, 0, 0, m), 1);
        check_identity(m, 0);
        okp_close(img);
    }
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    RUN(test_table);
    RUN(test_table_matches_json);
    RUN(test_matrix_sanity);
    RUN(test_neutral_and_round_trip);
    RUN(test_dual_illuminant);
    RUN(test_cam_init);
    RUN(test_camera_white_balances);
    RUN(test_image_dng);
    RUN(test_forward_matrix_and_calibration);
    RUN(test_image_arw_and_levels);
    RUN(test_unsupported_camera);
    RUN(test_stage7);
    RUN(test_leica_q2_color);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
