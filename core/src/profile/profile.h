/*
 * profile.h - camera profiles and the colour maths built on them (WP-A3).
 *
 * Internal to libokphoto. Three layers, each usable on its own:
 *
 *   1. Colour science with no camera in it (cie.c, temp.c): 3 x 3 helpers, standard
 *      illuminants, linear Bradford adaptation, XYZ <-> the working space, and the
 *      temperature / tint scale of docs/PARAMS.md.
 *   2. The camera colour model (camera.c): the DNG model of a camera (ColorMatrix,
 *      ForwardMatrix, CameraCalibration, AnalogBalance for one or two calibration
 *      illuminants), dual-illuminant interpolation, camera neutral <-> white point, and the
 *      camera -> XYZ (D50) -> working space matrix.
 *   3. Profiles and images (profile.c, profile_table.c): the compiled profile table, lookup by
 *      model or id, and okp__img_color, which resolves profile + file data for one image and
 *      answers the questions the pipeline asks.
 *
 * WHAT THE OTHER PACKAGES CALL
 *
 *   A4 (stages 2, 3, 6)   okp__img_color_init(&ic, img, params_profile, err), then
 *                           ic.wb_mul[3]        stage 3: as-shot multipliers R, G, B (G = 1)
 *                           ic.cam_to_work[9]   stage 6: white-balanced camera RGB -> linear
 *                                               Rec.2020 (D65); (1,1,1) maps to (1,1,1)
 *                           ic.levels           black / white / linear_max with the profile's
 *                                               fallbacks applied
 *   A5 / C3 (stage 7)     okp__image_wb_as_shot(img, id, &temp, &tint)   the reported as-shot
 *                         okp__image_stage7(img, id, as_shot, temp, tint, m)  the matrix
 *                         okp__cct_to_xy(temp, tint, xy)                 the scale itself
 *                         (these are what okp__wb_as_shot / okp__wb_matrix /
 *                         okp__wb_illuminant_xy of pipeline/wb.c call)
 *   A5 (stage 8, 10)      ic.baseline_exposure (EV, added to the exposure of stage 8),
 *                         ic.tone_curve (OKP_LOOK_*: which built-in base curve "standard" means
 *                         for this profile)
 *   A1 (metadata JSON)    okp__profile_for_container, okp__ct_color_init
 *
 * Conventions: matrices are double[9], row-major, and multiply column vectors. "Neutral" is the
 * camera's response to the scene white, normalised to G = 1; white-balance multipliers are its
 * reciprocal. All functions are pure (no global state, no allocation) and thread-safe.
 *
 * Sources (formulas and constants; no code from other raw converters, PLAN.md section 4):
 *   - Digital Negative (DNG) Specification 1.4 / 1.6, chapter 6 "Mapping Camera Color Space to
 *     CIE XYZ Space": the camera model, interpolation by inverse correlated colour temperature,
 *     the neutral <-> xy translation, the ForwardMatrix path.
 *   - A. R. Robertson, "Computation of Correlated Color Temperature and Distribution
 *     Temperature", J. Opt. Soc. Am. 58 (1968) 1528-1535; table as printed in Wyszecki and
 *     Stiles, "Color Science", 2nd ed. (2000), Table 1(3.11), p. 228.
 *   - K. M. Lam, "Metamerism and colour constancy" (1985): the Bradford transform; linear form
 *     as in ICC.1:2010 annex E.
 *   - Rec. ITU-R BT.2020-2: primaries and white of the working space. CIE 15:2004: chromaticity
 *     of the standard illuminants.
 */
#ifndef OKP_PROFILE_H
#define OKP_PROFILE_H

#include "container/container.h"

/* ---------------------------------------------------------------------------------------- */
/* 1. Colour science                                                                         */
/* ---------------------------------------------------------------------------------------- */

void okp__m3_identity(double m[9]);
void okp__m3_mul(const double a[9], const double b[9], double out[9]); /* out may alias a or b */
void okp__m3_vec(const double a[9], const double v[3], double out[3]); /* out may alias v      */
/* Inverse by cofactors. Returns 0, or -1 (out = identity) when the matrix is singular, has a
   non-finite entry, or is so badly conditioned that the result would mean nothing. */
int  okp__m3_inv(const double a[9], double out[9]);
/* a * diag(d): scales column j by d[j]. */
void okp__m3_scale_cols(const double a[9], const double d[3], double out[9]);

/* CIE 1931 xy <-> XYZ with Y = 1. */
void okp__xy_to_xyz(const double xy[2], double xyz[3]);
int  okp__xyz_to_xy(const double xyz[3], double xy[2]); /* -1 when X + Y + Z is not positive */

/* White points. D50 is the profile connection space white of the DNG model; D65 is the white
   of the working space (BT.2020) and of sRGB. */
extern const double okp__xy_d50[2]; /* 0.3457, 0.3585 */
extern const double okp__xy_d65[2]; /* 0.3127, 0.3290 */

/*
 * Standard illuminants by EXIF LightSource code, the values of DNG CalibrationIlluminant1/2.
 * Supported: 17 standard light A, 20 D55, 21 D65, 22 D75, 23 D50 (the CIE illuminants, whose
 * chromaticities are defined exactly). Returns 0 and the chromaticity, or -1 for any other code.
 */
int    okp__illuminant_xy(uint32_t code, double xy[2]);
/* Its correlated colour temperature on the scale of okp__cct_from_xy; 0 for an unknown code. */
double okp__illuminant_temp(uint32_t code);

/* Linear Bradford chromatic adaptation from white `from` to white `to`, as a matrix on XYZ. */
void okp__bradford(const double from_xy[2], const double to_xy[2], double m[9]);

/* XYZ (D65) <-> linear Rec.2020, from the BT.2020 primaries and white. */
void okp__xyz_to_work(double m[9]);
void okp__work_to_xyz(double m[9]);
/* XYZ relative to D50 -> linear Rec.2020 (D65): Bradford to D65, then okp__xyz_to_work. */
void okp__xyz_d50_to_work(double m[9]);

/*
 * The temperature / tint scale of docs/PARAMS.md ("temp" in kelvin, "tint" green - to
 * magenta +): Robertson's isotemperature lines in CIE 1960 uv. `temp` picks the isotherm,
 * `tint` moves along it away from the Planckian locus, 3000 units per unit of uv; a positive
 * tint describes a greener light, so correcting for it renders the picture more magenta. This
 * is the scale DNG-based raw converters use, so the numbers read like theirs.
 *
 * Towards green the offset is rolled off so that no (temp, tint) leaves the chromaticity
 * diagram: it is the plain tint / 3000 up to half the distance at which z = 1 - x - y would
 * reach OKP__CCT_MIN_Z, and approaches that distance exponentially beyond (temp.c; the rule of
 * docs/PIPELINE.md 16.1). It acts below about 5800 K only, on tints above +10 at 2000 K, +30
 * at 2750 K, +65 at 3800 K.
 *
 * okp__cct_to_xy accepts any finite input: temp is clamped to OKP__CCT_MIN .. OKP__CCT_MAX (the
 * extent of Robertson's table; docs/PARAMS.md allows 2000 .. 50000). okp__cct_from_xy is its
 * exact inverse (closed form, no iteration) wherever the isotherms do not cross, which covers
 * the whole parameter range with |tint| <= 150; a chromaticity beyond the ends of the table
 * comes back with the end temperature, one with z below OKP__CCT_MIN_Z with a tint of 1e6.
 */
#define OKP__CCT_MIN (1.0e6 / 600.0) /* 1666.67 K */
#define OKP__CCT_MAX 1.0e6
#define OKP__CCT_MIN_Z 0.02
void okp__cct_to_xy(double temp, double tint, double xy[2]);
void okp__cct_from_xy(const double xy[2], double *temp, double *tint);

/* The ranges of docs/PARAMS.md, to which a reported as-shot white balance is clamped. */
#define OKP__WB_TEMP_MIN 2000.0
#define OKP__WB_TEMP_MAX 50000.0
#define OKP__WB_TINT_MIN (-150.0)
#define OKP__WB_TINT_MAX 150.0
/* What a file with no recorded white balance counts as shot at: the generic default. */
#define OKP__WB_DEFAULT_TEMP 5500.0
#define OKP__WB_DEFAULT_TINT 0.0

/* ---------------------------------------------------------------------------------------- */
/* 2. Camera colour model                                                                    */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__cam_color {
    int      n;             /* calibration illuminants in use: 1 or 2                          */
    uint32_t illuminant[2]; /* EXIF LightSource codes; with n == 2 sorted so temp[0] < temp[1] */
    double   temp[2];       /* their correlated colour temperatures, kelvin (0 when unknown
                               and n == 1: a single matrix needs no temperature)               */
    double   cm[2][9];      /* ColorMatrix: XYZ -> reference camera                            */
    double   cc[2][9];      /* CameraCalibration: reference -> this camera (identity if none)  */
    double   ab[3];         /* AnalogBalance (ones if none)                                    */
    int      has_fm;        /* ForwardMatrix known for every illuminant in use                 */
    double   fm[2][9];      /* white-balanced reference camera -> XYZ D50                      */
} okp__cam_color;

/* What a camera model is built from: the DNG colour tags of a file, or a profile's matrices. */
typedef struct okp__cam_input {
    int      has_cm[2];     /* pair i is present                                               */
    uint32_t illuminant[2]; /* CalibrationIlluminant1/2                                        */
    double   cm[2][9];      /* ColorMatrix1/2                                                  */
    int      has_fm[2];
    double   fm[2][9];      /* ForwardMatrix1/2                                                */
    int      has_cc[2];
    double   cc[2][9];      /* CameraCalibration1/2                                            */
    int      has_ab;
    double   ab[3];         /* AnalogBalance                                                   */
} okp__cam_input;

/*
 * Builds a camera model. With two matrices whose illuminants are both supported and differ in
 * temperature the model is dual-illuminant; otherwise it uses one matrix (the second one when
 * both exist, which by DNG convention is the daylight one). A ForwardMatrix or
 * CameraCalibration that is missing for an illuminant in use, singular or not finite is left
 * out as a whole.
 * Returns OKP_OK, or OKP_E_FORMAT when no usable (invertible, finite) ColorMatrix is given.
 */
int okp__cam_color_init(okp__cam_color *c, const okp__cam_input *in, okp_err *err);

/*
 * The interpolation weight of matrix 0 (the lower-temperature illuminant) for a scene white of
 * correlated colour temperature `temp`: 1 at and below temp[0], 0 at and above temp[1], linear
 * in 1 / temp between (DNG 1.4, chapter 6). Always 1 for a single-illuminant model.
 */
double okp__cam_weight(const okp__cam_color *c, double temp);
/* XYZ -> camera for the scene white `xy`: AnalogBalance * CameraCalibration * ColorMatrix,
   the two calibrations interpolated with okp__cam_weight. */
void okp__cam_xyz_to_camera(const okp__cam_color *c, const double white_xy[2], double m[9]);

/* The camera neutral (G = 1) of a scene white. -1 when the model gives a non-positive
   response, which no real camera matrix does for a white on the temp / tint scales. */
int okp__cam_xy_to_neutral(const okp__cam_color *c, const double white_xy[2], double neutral[3]);
/*
 * The scene white of a camera neutral: the fixed point xy = xy(inverse(XYZ->camera at xy) *
 * neutral) (DNG 1.4, chapter 6, "Translating Camera Neutral Coordinates to White Balance xy
 * Coordinates"), iterated to 1e-13 with damping, so it inverts okp__cam_xy_to_neutral to
 * rounding. Returns 0, or -1 (xy = D50) for a neutral that is not positive and finite.
 */
int okp__cam_neutral_to_xy(const okp__cam_color *c, const double neutral[3], double xy[2]);

/*
 * The white and camera neutral for a light given as (temp, tint): what "user temp / tint ->
 * camera multipliers" means: okp__cct_to_xy followed by okp__cam_xy_to_neutral, plus a safety
 * net. A white is USABLE when
 *   - no channel of its camera neutral is below OKP__WHITE_FLOOR times the largest one, and
 *   - its Bradford cone responses are within a factor 1 / OKP__WHITE_FLOOR of those of D50
 *     (okp__white_adaptable).
 * The roll-off of the scale keeps every (temp, tint) of the parameter range adaptable, and
 * with the four v1 profiles every one of them has a usable neutral (tested). Should a camera
 * matrix still answer some corner with a channel at or below zero, the tint is pulled back
 * along the isotherm, towards 0, to the last usable value, so the result is always a usable,
 * continuous function of temp and tint and multipliers never exceed 1 / OKP__WHITE_FLOOR
 * relative to each other.
 * c == NULL is the camera-less (generic) model: only the second condition, neutral = ones.
 * Returns 0 (the light as asked), 1 (tint pulled back; *tint_used, if not NULL, receives the
 * value used in both cases), or -1 when even the black body at `temp` is not usable (a broken
 * matrix; xy and neutral are then D50 and ones).
 */
#define OKP__WHITE_FLOOR 0.01
int okp__white_adaptable(const double xy[2]);
int okp__cam_white(const okp__cam_color *c, double temp, double tint, double xy[2], double neutral[3],
                   double *tint_used);
/* Whether a camera neutral and the white that belongs to it are usable in the sense above. */
int okp__cam_white_usable(const double neutral[3], const double white_xy[2]);

/*
 * The matrix from white-balanced camera RGB (camera RGB times the multipliers 1 / neutral, so
 * the scene white is (1,1,1)) to XYZ relative to D50, for the scene white `white_xy`:
 *   - with ForwardMatrix:  FM * inverse(diag(reference neutral)) * inverse(AB * CC) * diag(neutral)
 *     (FM interpolated, and normalised so that it sends (1,1,1) to D50 exactly);
 *   - otherwise:  Bradford(white -> D50) * inverse(AB * CC * CM) * diag(neutral).
 * Scaled so that (1,1,1) maps to the D50 white with Y = 1. Returns 0 or -1 (m = identity).
 */
int okp__cam_to_xyz_d50(const okp__cam_color *c, const double neutral[3], const double white_xy[2],
                        double m[9]);
/* The same, continued into the working space: stage 6. Each row sums to exactly 1 up to one
   rounding step, so a camera-space grey at the scene white comes out with R = G = B. */
int okp__cam_to_work(const okp__cam_color *c, const double neutral[3], const double white_xy[2],
                     double m[9]);

/* ---------------------------------------------------------------------------------------- */
/* 3. Profiles and images                                                                    */
/* ---------------------------------------------------------------------------------------- */

#define OKP__PROFILE_MAX_MODELS 4
#define OKP__PROFILE_MAX_WBREF  8

typedef struct okp__profile_matrix {
    uint32_t illuminant; /* EXIF LightSource code                 */
    double   cm[9];      /* ColorMatrix: XYZ -> camera            */
    int      has_fm;
    double   fm[9];      /* ForwardMatrix, zeros when has_fm == 0 */
} okp__profile_matrix;

/* One camera-recorded white balance: the multipliers the camera itself uses for a light it
   labels with a colour temperature. Test reference for the temperature scale, never applied. */
typedef struct okp__profile_wbref {
    double kelvin;
    double mul[3]; /* R, G, B as recorded (not normalised) */
} okp__profile_wbref;

/* One compiled profile: profiles/<id>.json (schema in profiles/README.md). */
typedef struct okp__profile {
    const char         *id;   /* "leica_q2": the value of the `profile` parameter            */
    const char         *name; /* for people                                                   */
    uint32_t            nmodels;
    const char         *models[OKP__PROFILE_MAX_MODELS]; /* exact EXIF Model strings          */
    int                 prefer_file; /* 1: the file's own DNG colour tags and BaselineExposure
                                        win, the values here are fallbacks                    */
    uint32_t            nmatrices;   /* 1 or 2 */
    okp__profile_matrix matrix[2];
    double              black[4];      /* per position of the 2 x 2 CFA at the active area's
                                          origin, row-major (the order of "raw.black")        */
    double              white;         /* saturation level                                    */
    double              linear_max[4]; /* R, G, B, G2: where the response stops being linear
                                          (LibRaw's linear_max); 0 = not known                */
    int                 has_baseline_exposure;
    double              baseline_exposure; /* EV */
    uint32_t            tone_curve;        /* OKP_LOOK_*: the built-in base curve the profile's
                                              look "standard" refers to                       */
    uint32_t            nwbref;
    okp__profile_wbref  wbref[OKP__PROFILE_MAX_WBREF];
} okp__profile;

/* The table, generated from profiles/ by profiles/gen/profilegen.c, sorted by id. */
extern const okp__profile okp__profile_table[];
extern const uint32_t     okp__profile_table_n;

/* Built-in Leica Q2 Color profile id: DNG ForwardMatrix (damped tungsten excursion) + stage 11
 * chroma-weighted Oklab colour look, active on Leica Q2 RAW images without rebuilding the base. */
#define OKP__PROFILE_LEICA_Q2_COLOR "leica-q2-color"

/* Exact match of the EXIF Model string; NULL when no profile lists it (or model is NULL). */
const okp__profile *okp__profile_find_model(const char *model);
const okp__profile *okp__profile_find_id(const char *id);
/* 1 when profile_id is OKP__PROFILE_LEICA_Q2_COLOR and img is a Leica Q2 RAW (live or proxy). */
int okp__profile_is_leica_q2_color(const okp_image *img, const char *profile_id);
/* The camera model of a profile's own matrices (what a file without colour tags gets). */
int okp__profile_cam_color(const okp__profile *p, okp__cam_color *c, okp_err *err);
/* The profile `auto` selects for a parsed file: by model, and only for a file with raw data
   (a TIFF scan written by a known camera has no camera profile). */
const okp__profile *okp__profile_for_container(const okp__container *ct);

typedef struct okp__levels {
    double black[4];    /* per position of the 2 x 2 CFA at the active area's origin            */
    double white;       /* saturation level: what stage 2 normalises to 1.0                     */
    double linear_max;  /* lowest level at which a photosite may already be clipped, <= white
                           (Sony sensors clip below their nominal white level); equals white
                           when the profile knows nothing better                                */
    int    black_from_file, white_from_file; /* 0: the profile's fallback was used              */
} okp__levels;

/* Everything colour-related about one image, resolved from its profile and its file. */
typedef struct okp__img_color {
    const okp__profile *profile; /* NULL exactly when `generic` is set                          */
    int            generic;      /* no camera: a synthetic image or a file without raw data. The
                                    base is taken to be in the working space already, shot at
                                    OKP__WB_DEFAULT_TEMP / TINT; stage 7 is a Bradford adaptation */
    int            file_color;   /* the matrices come from the file's DNG tags, not the profile */
    okp__cam_color cam;
    int            wb_from_file; /* 0: no white balance recorded; the default light was assumed */
    double         neutral[3];   /* as-shot camera neutral, G = 1                               */
    double         wb_mul[3];    /* STAGE 3: as-shot multipliers R, G, B = 1 / neutral          */
    double         white_xy[2];  /* as-shot scene white                                         */
    double         temp, tint;   /* as-shot white balance as reported (metadata JSON): on the
                                    scales of docs/PARAMS.md, clamped to their ranges and held
                                    as float32 values, so that sending them back as wb.temp /
                                    wb.tint with mode "custom" is the identity                  */
    double         cam_to_xyz_d50[9]; /* white-balanced camera RGB -> XYZ (D50)                 */
    double         cam_to_work[9];    /* STAGE 6: white-balanced camera RGB -> linear Rec.2020  */
    okp__levels    levels;
    double         baseline_exposure; /* EV; the file's BaselineExposure when the profile
                                         prefers the file and the tag exists, else the profile's */
    uint32_t       tone_curve;        /* OKP_LOOK_* */
    /* The reference of stage 7: neutral and stage 6 matrix (inverted) for the light named by
       (temp, tint) above. They equal the as-shot ones up to the float32 rounding of temp and
       tint (and differ only when the as-shot white lies outside the ranges). */
    double         ref_neutral[3];
    double         ref_work_to_cam[9];
} okp__img_color;

/*
 * Resolves the colour data of a parsed container. profile_id is "auto", NULL (the same) or a
 * profile id, which forces that profile. ct == NULL, or a container without raw data, gives the
 * generic model. Errors: OKP_E_NOT_FOUND (a named profile does not exist), OKP_E_UNSUPPORTED
 * (auto, and no profile lists the camera model: the "unsupported_camera" case), OKP_E_FORMAT
 * (no usable colour matrix).
 */
int okp__ct_color_init(okp__img_color *ic, const okp__container *ct, const char *profile_id,
                       okp_err *err);
/* The same for an open image (synthetic images are generic). */
int okp__img_color_init(okp__img_color *ic, const okp_image *img, const char *profile_id,
                        okp_err *err);

/*
 * STAGE 7: the white-balance delta for the light (temp, tint), as a matrix on working-space
 * RGB applied to the base image (which is balanced for the as-shot light):
 *
 *     m = cam_to_work(user light) * diag(reference neutral / user neutral) * work_to_cam(reference)
 *
 * i.e. the as-shot conversion undone, the camera multipliers changed by the relative gain
 * user / as-shot, and the conversion redone with the matrices interpolated for the new light.
 * A camera-space grey shot under (temp, tint) therefore renders with R = G = B, and the green
 * multiplier stays 1, so exposure does not move. cam_gain (may be NULL) receives that relative
 * gain of the camera multipliers, R, G, B with G = 1.
 * Returns 1 when m is exactly the identity (temp and tint equal the reported as-shot values as
 * float32), else 0. Never fails: inputs outside the ranges are clamped, and okp__cam_white
 * keeps the light usable.
 */
int okp__img_color_wb(const okp__img_color *ic, double temp, double tint, double m[9],
                      double cam_gain[3]);

/*
 * One-call forms for the renderer (stage 7 runs on every slider change; each call costs a few
 * microseconds). They never fail: an image without a camera, or whose camera has no profile,
 * gets the generic model.
 *
 * okp__image_wb_as_shot: the reported as-shot white balance of the image (the profile `auto`
 * selects). Returns 1 when it is the file's, 0 when it is the generic default.
 *
 * okp__image_stage7: THE STAGE 7 MATRIX for a base that was built by okp_base_build, i.e.
 * with the profile `auto` selects and the as-shot white balance.
 *   as_shot != 0   the as-shot white balance (temp and tint are ignored)
 *   as_shot == 0   the light (temp, tint)
 *   profile_id     "auto" / NULL, or a profile id from the `profile` parameter. A named
 *                  profile that differs from the automatic one is honoured here, without
 *                  rebuilding the base: the automatic stage 6 matrix is undone and the named
 *                  profile's applied (for its own reading of the as-shot neutral, or for the
 *                  light asked for). An id that names no profile counts as "auto"; callers
 *                  that want an error check okp__profile_find_id first.
 * Returns 1 when m is exactly the identity, else 0.
 */
int okp__image_wb_as_shot(const okp_image *img, const char *profile_id, double *temp, double *tint);
int okp__image_stage7(const okp_image *img, const char *profile_id, int as_shot, double temp, double tint,
                      double m[9]);
/* okp__image_stage7 with as_shot == 0. */
int okp__image_wb_matrix(const okp_image *img, const char *profile_id, double temp, double tint,
                         double m[9]);

#endif /* OKP_PROFILE_H */
