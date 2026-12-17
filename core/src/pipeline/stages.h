/*
 * stages.h - pipeline stages 7-13 (docs/PIPELINE.md sections 3 and 16): the render plan, the
 * per-stage kernels and the strip driver. WP-A5 owns this header and the scalar reference
 * implementation; WP-A6 adds SIMD kernels and a thread pool against it; WP-A8b drives the same
 * kernels from okp_export.
 *
 * HOW A RENDER RUNS
 * -----------------
 *   okp_render
 *     okp__plan_build      params -> okp__plan: one 3x3 matrix and the lookup tables of stages
 *                          9, 10 and 11. No pixels.
 *     okp__sampler_init    geometry + view -> okp__sampler: the affine map from output pixels to
 *                          the base, tap counts and (axis-aligned case) the column weights.
 *     okp__render_rows     for every output row: the kernels below, in this order, on one row of
 *                          planar float32 scratch (r[], g[], b[], n = out_w).
 *
 *   order  kernel       stage  input -> output of the row
 *   1      resample     12     base (interleaved RGB) -> planar scene-linear Rec.2020
 *   2      matrix       7 + 8  white-balance delta and exposure folded into one 3x3 matrix
 *   3      tone_local   9      highlights, shadows: a gain by the local base of log luminance
 *          tone         9      whites, blacks: gain and offset by luminance
 *   4      curve        10     look curve, clamp to 0..1, contrast, curve.rgb: one table, applied
 *                              to the smallest and largest channel of each pixel so hue is kept.
 *                              From here on the row is display-referred, linear, 0..1.
 *          (clamp01)           what `curve` reduces to for look "linear", no contrast, no curve
 *   5      channel_curves 10   curve.r / g / b (only when one is set). They act on the channels of
 *                              the sRGB primaries, the ones the histogram shows, so this step is
 *                              three kernels: to_display, channel_curves, matrix (back to Rec.2020)
 *   6      colour       11     HSL bands, vibrance, saturation in Oklab
 *   7      to_display   13a    Rec.2020 -> linear sRGB, gamut mapped into 0..1
 *   8      encode8/16   13b    sRGB transfer curve, dither (8 bit), pack into the destination
 *
 * Stage 12 runs FIRST: resampling is done once, in scene-linear light, and every later stage
 * touches output pixels only. Stages 7 and 8 are linear and commute with it exactly; for the
 * non-linear stages this is the same order a preview base already implies (it is a reduction of
 * the full-resolution image).
 *
 * THE KERNEL BOUNDARY (for WP-A6)
 * -------------------------------
 *  - A kernel is a pure function of its table and one row. Rows are independent, so any split of
 *    [0, out_h) into strips may run in parallel: call okp__render_rows once per strip with a
 *    scratch buffer of its own. Nothing in the job is written during a render.
 *  - Scratch rows are 64-byte aligned and padded: a kernel may read and write up to
 *    OKP__ROW_PAD floats past n (the values there are unspecified and never used). The resample
 *    kernel gets a fourth block, okp__sampler.tmp_floats long, for its intermediate line.
 *  - Point kernels work in place on planar r, g, b. They must accept any float input, including
 *    negative values, values above 1, Inf and NaN, and must not trap. The curve kernel (or
 *    clamp01) is the point where everything is forced into 0..1 and NaN becomes 0.
 *  - A kernel is skipped when its bit is clear in okp__plan.stages (the stage is the identity for
 *    these params). to_display and encode always run.
 *  - Table lookups are "index = x * N, linear interpolation between entries i and i + 1"; every
 *    table has N + 2 entries so that index N needs no special case. The index domains:
 *      tone    u = sqrt(sqrt(min(Y, OKP__TONE_Y_MAX) / OKP__TONE_Y_MAX))  (Y = Rec.2020 luminance)
 *      curve, channel_curves   u = sqrt(clamp(x, 0, 1))
 *      oetf    u = sqrt(clamp(x, 0, 1))
 *      cbrt    u = sqrt(clamp(x, 0, 1))   (the cube roots of Oklab, stage 11)
 *      hue     the diamond angle of Oklab (a, b), no trigonometry: okp__hue_index
 *  - Dither is a pure function of the output pixel position (okp__dither), so strips and SIMD
 *    lanes agree without shared state.
 *  - Neutrals are exact, not approximate: the colour and to_display kernels evaluate their
 *    matrices in "first channel plus weighted differences" form (their rows sum to 1 or 0), and
 *    the curve kernel maps min and max, so r == g == b in gives r == g == b out, bit for bit.
 *    Tests rely on it (saturation -100 gives R == G == B in every pixel); a SIMD kernel must
 *    keep the same form.
 *  - A SIMD build fills an okp__kernels of its own and returns it from okp__render_kernels
 *    (render.c); every entry it leaves pointing at the scalar function stays correct.
 *    Scalar and SIMD output may differ by at most one 8-bit code value (docs/PIPELINE.md 7).
 *    WP-A6's AVX2 and NEON sets do better: each kernel is bit-identical to the scalar one
 *    (see "SIMD kernel sets" below).
 */
#ifndef OKP_PIPELINE_STAGES_H
#define OKP_PIPELINE_STAGES_H

#include "okp_internal.h"

#define OKP__TONE_LUT_N  2048
#define OKP__TONE_Y_MAX  16.0f
#define OKP__CURVE_LUT_N 4096
#define OKP__OETF_LUT_N  4096
#define OKP__HUE_LUT_N   1024
#define OKP__CBRT_LUT_N  4096
#define OKP__MAX_TAPS    8u  /* resampling taps per axis; reductions beyond 8x undersample */
#define OKP__ROW_PAD     16u /* floats a kernel may touch past the end of a row */

#define OKP__MID_GREY 0.18

/* Rec.2020 luminance weights (ITU-R BT.2020-2, table 4). */
#define OKP__LUMA_R 0.2627f
#define OKP__LUMA_G 0.6780f
#define OKP__LUMA_B 0.0593f

/* ---- small matrix helpers and colour tables (colourspace.c) ---- */

void okp__mat3_mul(const double a[3][3], const double b[3][3], double out[3][3]);
/* Returns 0 when the matrix is singular (out is then untouched). */
int  okp__mat3_inv(const double m[3][3], double out[3][3]);
void okp__mat3_apply(const double m[3][3], const double v[3], double out[3]);

/* sRGB transfer curve (IEC 61966-2-1). Both clamp nothing: callers pass 0..1. */
double okp__srgb_oetf(double linear);
double okp__srgb_eotf(double encoded);

/* Tables that depend on nothing but constants. Built once (pthread_once). */
typedef struct okp__cs_tables {
    double work_to_xyz[3][3], xyz_to_work[3][3]; /* linear Rec.2020 <-> CIE XYZ, D65           */
    double work_to_lms[3][3], lms_to_work[3][3]; /* Oklab M1 composed with the working space   */
    double lms_to_lab[3][3], lab_to_lms[3][3];   /* Oklab M2 and its inverse                   */
    double band_hue[OKP_HSL_BANDS];              /* Oklch hue of each HSL band centre, radians,
                                                    ascending from red, all inside [0, 2 pi)   */
    float  oetf[OKP__OETF_LUT_N + 2];            /* sRGB OETF over u = sqrt(linear)            */
    float  cbrt[OKP__CBRT_LUT_N + 2];            /* cube root of x in 0..1 over u = sqrt(x)    */
} okp__cs_tables;

const okp__cs_tables *okp__cs(void);

/* Linear Rec.2020 -> Oklab and back (Bjorn Ottosson, "A perceptual color space for image
 * processing", 2020), in double precision; the kernels use float copies of the same matrices. */
void okp__work_to_oklab(const double rgb[3], double lab[3]);
void okp__oklab_to_work(const double lab[3], double rgb[3]);

/* ---- stage 7: white balance delta (wb.c) ---- */

/*
 * Everything the renderer knows about white balance goes through these three functions. Since
 * WP-A3 they are thin: the maths is the camera profile's (profile/profile.h).
 */

/* The as-shot white balance of an image on the scales of docs/PARAMS.md: what the metadata JSON
 * reports as wb_as_shot. An image without a camera (the synthetic chart) counts as shot at
 * 5500 K, tint 0, so "custom 5500 / 0" is the identity for it. */
void okp__wb_as_shot(const okp_image *img, double *temp, double *tint);
/* CIE 1931 xy chromaticity of the light described by (temp, tint): Robertson's isotherm for
 * `temp`, moved by tint / 3000 in CIE 1960 uv along it, towards green for a positive tint (so
 * a positive tint renders the picture more magenta). Towards green the offset is rolled off so
 * the light keeps z = 1 - x - y above 0.02; this only bites at low temperatures, where the locus
 * is close to the edge of the diagram (okp__cct_to_xy). */
void okp__wb_illuminant_xy(double temp, double tint, double xy[2]);
/* The stage 7 matrix in the working space for these params: maps the base (balanced for the
 * as-shot light, converted with the automatic profile) to the picture balanced for the light
 * the params name, with the profile they name. Returns 1 when it is the identity (m is then
 * exactly the unit matrix). */
int okp__wb_matrix(const okp_base *base, const okp_params *params, double m[3][3]);

/* ---- stage 9: tone (tone.c) ---- */

typedef struct okp__tone {
    float lut[OKP__TONE_LUT_N + 2][2]; /* [i][0] gain, [i][1] offset: out = in * gain + offset */
} okp__tone;

/* Sliders are -100..100. The four maps are composed: highlights, shadows, whites, blacks. */
void okp__tone_build(okp__tone *t, double highlights, double shadows, double whites, double blacks);
/* The map itself for one luminance (the exact function the table samples): returns the gain and
 * writes the additive offset. New luminance of a neutral pixel = y * gain + offset. */
double okp__tone_eval(double y, double highlights, double shadows, double whites, double blacks,
                      double *offset);

/* ---- stage 9, locally adaptive part: highlights and shadows (tone_local.c) ----
 *
 * docs/PIPELINE.md 16.3. Highlights and shadows act on a BASE/DETAIL split of log2 luminance:
 *
 *     L = log2(Y)                 the pixel (Y after stages 7 + 8, clamped to OKP__TONE_Y_LO..16)
 *     B = a(x) * L + b(x)         its base: an edge-aware local mean of L (below)
 *     rgb' = rgb * k(B)           k = the gain the highlights and shadows maps of tone.c give a
 *                                 luminance of 2^B (okp__tone_eval with whites = blacks = 0)
 *
 * so the detail L - B keeps its contrast, where the global curve k(L) compressed it. `a` and `b`
 * are the coefficients of a guided filter (He, Sun and Tang, "Guided image filtering", ECCV
 * 2010) of L guided by itself, computed on a small grid of the WHOLE base image and applied to
 * the full-resolution pixel (He and Sun, "Fast guided filter", arXiv:1505.00996): near a strong
 * edge a -> 1 and the base follows the pixel across the edge (no halo); in flat and textured
 * areas a -> 0 and the base is the local mean (the texture is detail). With a = 1, b = 0 the
 * stage is exactly the global curve it replaces; a flat area gets exactly the global curve's
 * value, so the reach of the sliders (docs/PARAMS.md) is unchanged.
 *
 * THE GRID (the scale-consistency rule). One grid per base image, in base coordinates, sensor
 * orientation, independent of crop, rotation, view and output size: OKP__TONE_GRID cells along
 * the long edge (fewer for a base smaller than that), each the exact area mean of linear RGB
 * of the base pixels under it. A tile-based scale-1 base takes it from its scale-8 overview
 * (okp__base_overview), so a 1:1 view and an export read the same grid a preview reads, up to
 * the difference between the reductions. The window radius is OKP__TONE_RADIUS cells: a
 * fraction of the image, never a number of output pixels. The RGB grid is built once per base
 * and kept with it (okp_base.tone_grid); the coefficients depend on the luminance weights of
 * stages 7 + 8 only and are kept until those change. One render per base at a time
 * (okphoto.h) is what makes the cache safe.
 *
 * A render samples (a, b) bilinearly at the base position of each output pixel, which the
 * sampler's affine map gives: any view, tile or strip of the same picture reads the same
 * coefficients.
 */
#define OKP__TONE_GRID      256u   /* grid cells along the long edge of the base                 */
#define OKP__TONE_RADIUS    10u    /* window radius in cells of a full grid: 3.9 % of the edge   */
#define OKP__TONE_EPS       0.25   /* guided-filter epsilon, stops^2: edges above ~0.5 stop stay */
#define OKP__TONE_Y_LO      (0.18 / 256.0) /* 8 stops under middle grey: below it both maps are flat */
#define OKP__TONE_LOCAL_LUT_N 1024
#define OKP__TONE_B_LO      (-10.473931188332413) /* log2(OKP__TONE_Y_LO) */
#define OKP__TONE_B_HI      4.0                   /* log2(OKP__TONE_Y_MAX) */

typedef struct okp__tone_local {
    const float *ab;      /* (a, b) pairs, rows of `row` floats; one column and one row of padding */
    size_t       row;     /* floats per grid row: 2 * (gw + 1)                                    */
    float        gx_max, gy_max; /* gw - 1, gh - 1                                                */
    double       kx, ky;  /* grid cells per pixel of the render's base                            */
    const float *log2y;   /* log2(max(Y, Y_LO)) over the index domain of the tone table           */
    float        lut[OKP__TONE_LOCAL_LUT_N + 2]; /* gain over B in OKP__TONE_B_LO..OKP__TONE_B_HI */
    float        fallback[8]; /* a 1 x 1 grid with a = 1, b = 0 (the global curve): a base with no
                                 pixels to build a grid from                                      */
} okp__tone_local;

/* log2(max(y, OKP__TONE_Y_LO)) over u = sqrt(sqrt(min(y, 16) / 16)), OKP__TONE_LUT_N + 2 entries. */
const float *okp__tone_log2_table(void);
/* Fills `t` for a render of `base`: the gain table for the two sliders and the coefficient grid
 * for the luminance weights of `matrix` (stages 7 + 8), built or taken from the base's cache.
 * OKP_OK or OKP_E_NOMEM. */
int okp__tone_local_build(okp__tone_local *t, const okp_base *base, const float matrix[3][3], double highlights,
                          double shadows, okp_err *err);
struct okp__tone_grid;
void okp__tone_grid_free(struct okp__tone_grid *g);
/* Grid size for a base of w x h pixels, and the window radius in cells. */
void okp__tone_grid_size(uint32_t w, uint32_t h, uint32_t *gw, uint32_t *gh, uint32_t *radius);
/* The guided filter itself (the scalar reference; runs when the grid or the weights change):
 * `lum` holds gw * gh log2 luminances; ab gets (gh + 1) rows of 2 * (gw + 1) floats.
 * Returns 0 when out of memory. */
int okp__tone_guided(const float *lum, uint32_t gw, uint32_t gh, uint32_t radius, double eps, float *ab);

/* The gain of one pixel: luminance `lum`, grid position (gx, gy). THE definition of the kernel;
 * the SIMD versions perform the same operations in the same order. */
static inline float okp__tone_local_gain(const okp__tone_local *t, float lum, float gx, float gy)
{
    lum = lum > 0.0f ? (lum < OKP__TONE_Y_MAX ? lum : OKP__TONE_Y_MAX) : 0.0f;
    /* The builtin, not <math.h>: this header is also compiled freestanding (core-neon-check).
     * It is the correctly rounded square root, as sqrtf and the vector instructions are. */
    const float u = __builtin_sqrtf(__builtin_sqrtf(lum * (1.0f / OKP__TONE_Y_MAX))) * (float)OKP__TONE_LUT_N;
    const int k = (int)u;
    const float f = u - (float)k;
    const float l = t->log2y[k] + f * (t->log2y[k + 1] - t->log2y[k]);
    gx = gx > 0.0f ? (gx < t->gx_max ? gx : t->gx_max) : 0.0f;
    gy = gy > 0.0f ? (gy < t->gy_max ? gy : t->gy_max) : 0.0f;
    const int ix = (int)gx, iy = (int)gy;
    const float fx = gx - (float)ix, fy = gy - (float)iy;
    const float *p = t->ab + (size_t)iy * t->row + (size_t)ix * 2, *q = p + t->row;
    const float a0 = p[0] + fx * (p[2] - p[0]), b0 = p[1] + fx * (p[3] - p[1]);
    const float a1 = q[0] + fx * (q[2] - q[0]), b1 = q[1] + fx * (q[3] - q[1]);
    const float a = a0 + fy * (a1 - a0), b = b0 + fy * (b1 - b0);
    const float base = a * l + b;
    float v = (base - (float)OKP__TONE_B_LO) * (float)(OKP__TONE_LOCAL_LUT_N / (OKP__TONE_B_HI - OKP__TONE_B_LO));
    v = v > 0.0f ? (v < (float)OKP__TONE_LOCAL_LUT_N ? v : (float)OKP__TONE_LOCAL_LUT_N) : 0.0f;
    const int m = (int)v;
    const float fm = v - (float)m;
    return t->lut[m] + fm * (t->lut[m + 1] - t->lut[m]);
}

/* ---- stage 10: look curve, contrast, user curves (curves.c) ---- */

/* The base curve of a look: scene-linear in, display-linear out; 0 -> 0, 0.18 -> 0.18, 1 -> 1.
 * THE HOOK FOR WP-A3: a profile's own curve replaces OKP_LOOK_STANDARD here. */
double okp__look_curve(uint32_t look, double x);
/* Contrast -100..100 on an sRGB-encoded value 0..1; pivots on encoded middle grey. */
double okp__contrast_curve(double contrast, double encoded);

/* Monotone cubic interpolation of curve points (Fritsch and Carlson 1980): no overshoot between
 * points, flat outside the first and last point. */
typedef struct okp__spline {
    uint32_t n;
    double   x[OKP_CURVE_MAX_POINTS], y[OKP_CURVE_MAX_POINTS], m[OKP_CURVE_MAX_POINTS];
} okp__spline;
void   okp__spline_init(okp__spline *s, const okp_curve *curve); /* n == 0: identity */
double okp__spline_eval(const okp__spline *s, double x);

/* The master curve: look curve -> clamp -> sRGB encode -> contrast -> curve.rgb -> decode, as a
 * table over u = sqrt(scene value clamped to 0..1). */
typedef struct okp__curve {
    float lut[OKP__CURVE_LUT_N + 2];
} okp__curve;
/* curve.r, curve.g, curve.b on display-linear values: decode(curve(encode(x))) per channel, over
 * u = sqrt(x). The channels are those of the sRGB primaries (see okp__render_rows). */
typedef struct okp__channel_curves {
    float lut[3][OKP__CURVE_LUT_N + 2];
} okp__channel_curves;

/* Returns 1 when the master curve is the identity on 0..1 (look linear, contrast 0, no
 * curve.rgb): stage 10 is then the clamp kernel and the table is not filled. */
int okp__curve_build(okp__curve *c, const okp_params *params);
/* Same for a single layer's contrast and RGB curve (look is always OKP_LOOK_LINEAR). */
int okp__curve_build_raw(okp__curve *c, uint32_t look, float contrast, const okp_curve *curve_rgb);
/* Returns 1 when no channel has a curve (the table is then not filled). */
int okp__channel_curves_build(okp__channel_curves *c, const okp_params *params);
int okp__channel_curves_build_raw(okp__channel_curves *c, const okp_curve *cr, const okp_curve *cg,
                                  const okp_curve *cb);

/* ---- stage 11: colour in Oklab (colour.c) ---- */

#define OKP__COLOUR_HSL        0x1u
#define OKP__COLOUR_VIBRANCE   0x2u
#define OKP__COLOUR_SATURATION 0x4u
#define OKP__COLOUR_Q2_LOOK    0x8u

#define OKP__VIBRANCE_C0  0.10f /* chroma at which vibrance has half its effect      */
#define OKP__HSL_L_C0     0.04f /* chroma at which HSL lightness has half its effect */
#define OKP__Q2_LOOK_C0   0.14f /* chroma half-point for Q2 Color high-chroma red    */
#define OKP__Q2_LOOK_LC0  0.05f /* chroma half-point for Q2 Color band lightness     */
#define OKP__HSL_L_RANGE  0.40  /* l = +-100 scales Oklab L by 1 +- this             */
#define OKP__HSL_H_RANGE  30.0  /* h = +-100 turns the hue by this many degrees      */

/* Constant hue tables for profile "leica-q2-color" (built once, thread-safe): chroma-weighted
 * red hue/chroma/lightness correction plus band chroma and lightness balance in Oklab. */
typedef struct okp__q2_look_tables {
    float t_lo[OKP__HUE_LUT_N + 2]; /* tan(theta_lo(h) / 2), gentle base hue trim              */
    float t_hi[OKP__HUE_LUT_N + 2]; /* tan(theta_hi(h) / 2), multiplied by wc = C^2/(C^2+c0^2) */
    float c_lo[OKP__HUE_LUT_N + 2]; /* base band chroma scale                                  */
    float c_hi[OKP__HUE_LUT_N + 2]; /* high-chroma red chroma delta (* wc)                     */
    float l_lo[OKP__HUE_LUT_N + 2]; /* band lightness delta (* C^2/(C^2+lc0^2))                */
    float l_hi[OKP__HUE_LUT_N + 2]; /* high-chroma red lightness delta (* wc)                  */
} okp__q2_look_tables;

const okp__q2_look_tables *okp__q2_look(void);

typedef struct okp__colour {
    uint32_t flags;                     /* OKP__COLOUR_*                                        */
    float    to_lms[3][3], from_lms[3][3];
    float    to_lab[3][3], from_lab[3][3];
    float    vibrance;                  /* -1..1                                                */
    float    saturation;                /* chroma factor, 0..2                                  */
    float    hue[OKP__HUE_LUT_N + 2][3]; /* per hue: s * cos(dh), s * sin(dh), lightness coeff. */
} okp__colour;

/* Returns 1 when stage 11 is the identity. */
int okp__colour_build(okp__colour *c, const okp_params *params);
int okp__colour_build_for_base(okp__colour *c, const okp_base *base, const okp_params *params);
int okp__colour_build_raw(okp__colour *c, float vibrance, float saturation,
                          const float hsl_h[OKP_HSL_BANDS], const float hsl_s[OKP_HSL_BANDS],
                          const float hsl_l[OKP_HSL_BANDS]);
/* Weights of the eight HSL bands at an Oklch hue (radians, any value); they sum to 1. */
void okp__hsl_band_weights(double hue, double w[OKP_HSL_BANDS]);

/* Position on the hue table for an Oklab (a, b): the "diamond angle", a monotone function of the
 * true angle that needs one division and no trigonometry. Returns 0..OKP__HUE_LUT_N. */
static inline float okp__hue_index(float a, float b)
{
    float d = (a < 0.0f ? -a : a) + (b < 0.0f ? -b : b);
    if (!(d > 1e-20f)) return 0.0f;
    float q = a / d;                             /* -1..1                        */
    float p = b >= 0.0f ? 1.0f - q : 3.0f + q;   /* 0..4 for an angle of 0..2 pi */
    return p * (float)(OKP__HUE_LUT_N / 4);
}
/* The Oklch hue (radians, 0..2 pi) that table position i (0..OKP__HUE_LUT_N) stands for. */
double okp__hue_of_index(double i);

/* ---- presence: Dehaze, Clarity and Texture (presence.c) ----
 *
 * docs/PIPELINE.md section 16.3a / 23. Three distinct spatial signed controls (-100..100, 0
 * bit-exact no-op), anchored to the uncropped base image (or scale-8 overview for tile-based
 * scale-1 bases) through a shared bounded cache on okp_base (okp_base.presence_cache):
 *   - Dehaze: physical atmospheric scattering model with neighborhood dark channel + guided-filter
 *     transmission refinement on the coarse grid (<= 256 long edge) and robust neutral scalar
 *     airlight in linear RGB after WB (scene-linear globally; display-linear in brush layers).
 *   - Clarity: wider edge-aware midtone local contrast via a self-guided filter on the coarse grid
 *     (<= 256 long edge, ~3.5% radius) with midtone bell taper and edge/highlight protection.
 *   - Texture: luminance-only band-pass from two edge-protected guided scales on the fine grid
 *     (<= 1024 long edge) with smooth coring to suppress fine noise while preserving coarse edges
 *     and colour/tonality.
 */
#define OKP__PRESENCE_COARSE 256u  /* coarse grid long edge: Dehaze and Clarity                  */
#define OKP__PRESENCE_FINE   1024u /* fine grid long edge: Texture band-pass                     */

#define OKP__PRESENCE_TEXTURE 0x1u
#define OKP__PRESENCE_CLARITY 0x2u

typedef struct okp__dehaze {
    const float *ab;            /* (a, b) transmission guided coeffs, rows of `row` floats       */
    size_t       row;           /* floats per grid row: 2 * (cw + 1)                             */
    float        gx_max, gy_max;/* cw - 1, ch - 1                                                */
    double       kx, ky;        /* grid cells per pixel of the render's base                     */
    float        strength;      /* dehaze / 100.0f, in -1..1 (0 = inactive)                      */
    float        airlight;      /* robust neutral airlight A for positive inverse scattering     */
    float        airlight_veil; /* robust neutral airlight for negative forward scattering       */
} okp__dehaze;

typedef struct okp__presence {
    uint32_t     flags;         /* OKP__PRESENCE_*                                               */
    float        texture;       /* texture / 100.0f, in -1..1                                    */
    float        clarity;       /* clarity / 100.0f, in -1..1                                    */
    const float *tex_band;      /* cored edge-protected band-pass field, rows of `tex_row`       */
    size_t       tex_row;       /* fw + 1                                                        */
    float        tx_max, ty_max;/* fw - 1, fh - 1                                                */
    double       tkx, tky;      /* fine grid cells per pixel of the render's base                */
    const float *clar_ab;       /* (a, b) clarity self-guided coeffs, rows of `clar_row`         */
    size_t       clar_row;      /* 2 * (cw + 1)                                                  */
    float        cx_max, cy_max;/* cw - 1, ch - 1                                                */
    double       ckx, cky;      /* coarse grid cells per pixel of the render's base              */
} okp__presence;

/* ---- the plan: everything a render needs that depends on params only (plan.c) ---- */

#define OKP__ST_MATRIX 0x01u /* stages 7 + 8 */
#define OKP__ST_TONE   0x02u /* stage 9      */
#define OKP__ST_CURVE  0x04u /* stage 10 master curve through the table; clear = clamp01 */
#define OKP__ST_COLOUR 0x08u /* stage 11     */
#define OKP__ST_CHANNEL_CURVES 0x10u /* stage 10, curve.r / g / b */
#define OKP__ST_TONE_LOCAL 0x20u /* stage 9, highlights and shadows (locally adaptive); runs
                                    before OKP__ST_TONE, which then holds whites and blacks only */
#define OKP__ST_DEHAZE   0x40u /* atmospheric dehaze (after matrix, before tone_local/tone)      */
#define OKP__ST_PRESENCE 0x80u /* Texture and Clarity (after curve/clamp01, before channel/colour) */

struct okp__layers_plan;

typedef struct okp__plan {
    uint32_t    stages;       /* OKP__ST_* : kernels that are not the identity */
    float       matrix[3][3]; /* stage 7 (white balance) times stage 8 (2^exposure) */
    okp__dehaze dehaze;
    okp__tone   tone;
    okp__curve  curve;
    okp__channel_curves channel_curves;
    okp__colour colour;
    okp__tone_local tone_local;
    okp__presence presence;
    struct okp__layers_plan *layers; /* NULL when no active brush layers; freed by okp__plan_free */
} okp__plan;

/* Presence plan builders (presence.c). All point into base's shared okp__presence_cache. */
int okp__dehaze_build(okp__dehaze *d, const okp_base *base, const float matrix[3][3], float dehaze,
                      const okp_cancel *cancel, okp_err *err);
int okp__presence_build(okp__presence *pr, const okp_base *base, const okp__plan *plan, const okp_params *params,
                        float texture, float clarity, const okp_cancel *cancel, okp_err *err);
int okp__dehaze_layer_build(okp__dehaze *d, const okp_base *base, const okp__plan *global_plan,
                            const okp_params *params, float dehaze, float layer_exp_gain,
                            const okp_cancel *cancel, okp_err *err);

/* Fills a plan (about 95 KB: allocate it, do not put it on the stack of a small thread). `base`
 * supplies the as-shot white balance and the pixels for wb.mode "auto". Call okp__plan_free to
 * release any compiled brush layers before freeing the plan itself. */
int  okp__plan_build_cancel(okp__plan *plan, const okp_base *base, const okp_params *params,
                            const okp_cancel *cancel, okp_err *err);
int  okp__plan_build(okp__plan *plan, const okp_base *base, const okp_params *params, okp_err *err);
void okp__plan_free(okp__plan *plan);

/* Builds compiled brush layers for `params` (layers.c). Sets *out = NULL when no active layers. */
int  okp__layers_plan_build(struct okp__layers_plan **out, const okp_base *base, const okp_params *params,
                            const okp__plan *global_plan, const double global_wb[3][3],
                            const okp_cancel *cancel, okp_err *err);
void okp__layers_plan_free(struct okp__layers_plan *lp);
int  okp__layers_needs_ref_luma(const struct okp__layers_plan *lp);

/* Same white-balance matrix helper as okp__wb_matrix, taking explicit profile and wb fields. */
int  okp__wb_matrix_ex(const okp_base *base, const char *profile, uint32_t wb_mode, float wb_temp,
                       float wb_tint, double m[3][3]);

/* ---- stage 12: geometry and resampling (resample.c) ---- */

#define OKP__SAMPLE_AXIS   1 /* output x runs along base x                              */
#define OKP__SAMPLE_AXIS_T 2 /* output x runs along base y (transposed: 90 / 270 turns) */
#define OKP__SAMPLE_AFFINE 3 /* crop angle (or a reduction beyond OKP__MAX_TAPS):
                                per-pixel affine map, black outside the image           */

/*
 * The map from output pixels to the base. Output pixel centre (ox, oy) shows base point
 *   (bx, by) = (ox0, oy0) + ox * (dxx, dxy) + oy * (dyx, dyy)        (docs/PIPELINE.md 6 and 7)
 * in continuous base coordinates. Filter: when one output pixel covers f > 1 base pixels along
 * an axis, n = ceil(f) bilinear taps are spread over (f - 1) base pixels and averaged, which is
 * the exact box filter for whole-number reductions and plain bilinear interpolation for f <= 1.
 *
 * In the two axis-aligned modes the filter is separable and the taps along the output x axis are
 * folded, once per render, into `col_span` weights per output column over consecutive base
 * positions (base x for AXIS, base y for AXIS_T). A row then needs one weighted sum of a few base
 * lines into `tmp` and one short weighted sum per output pixel.
 */
typedef struct okp__sampler {
    const okp_base *base;
    uint32_t  out_w, out_h;
    int       mode;           /* OKP__SAMPLE_* */
    double    ox0, oy0;
    double    dxx, dxy, dyx, dyy;
    uint32_t  nx, ny;         /* taps along output x and y, 1..OKP__MAX_TAPS */
    double    sx, sy;         /* tap spacing as a fraction of one output pixel */
    /* Axis-aligned modes only. */
    uint32_t  col_first;      /* first base position (along the axis output x runs on) any column reads */
    uint32_t  col_count;      /* how many consecutive positions from col_first are read                  */
    uint32_t  col_span;       /* weights per output column, 1..OKP__MAX_TAPS + 1                         */
    uint32_t *col_start;      /* [out_w] first position of a column's weights, relative to col_first     */
    float    *col_w;          /* [out_w * col_span] the weights; each column's sum to 1                  */
    int       col_exact;      /* col_span == 1: every column is one base position with weight 1          */
    size_t    tmp_floats;     /* scratch the resample kernel needs for one row (0 for AFFINE)            */
    /*
     * Where the pixels are (WP-A4). Base pixel (x, y) is px[(y - win_y) * px_stride + (x - win_x) * 3].
     * A base held whole: its own buffer, window origin (0, 0); okp__sampler_init sets that.
     * A tile-based base (scale 1 of a file): px is NULL after okp__sampler_init, and
     * okp__render_tiled gives each strip of output rows a copy of the sampler that points at a
     * window of the base it has read for that strip; the kernel reads inside the rectangle
     * okp__sampler_footprint reports and nowhere else.
     */
    const float *px;
    size_t    px_stride;      /* floats per row of px                                                    */
    uint32_t  win_x, win_y;   /* base pixel at px[0]                                                     */
    uint32_t  x_begin;        /* AFFINE: the output column r[0], g[0], b[0] belong to (a strip may be
                                 resampled in column segments); 0 otherwise                              */
    /* Uncropped upright isotropic metric map for brush layers: output pixel (ox, oy) maps to
     * (mx0 + ox * mdxx + oy * mdyx, my0 + ox * mdxy + oy * mdyy) in units of the shorter
     * uncropped upright side; the uncropped upright image covers [0, metric_w] x [0, metric_h]. */
    double    mx0, my0;
    double    mdxx, mdxy, mdyx, mdyy;
    double    metric_w, metric_h;
} okp__sampler;

int  okp__sampler_init(okp__sampler *s, const okp_base *base, const okp__geom *g, const okp_view *view,
                       okp_err *err);
void okp__sampler_free(okp__sampler *s);
/*
 * The base pixels the resample kernel reads for output rows [y0, y1) (AFFINE: and output
 * columns [x0, x1); the axis-aligned modes always read whole rows): rect = x, y, w, h, clipped
 * to the base. w == 0 or h == 0 when nothing is read (the rows lie outside the image).
 */
void okp__sampler_footprint(const okp__sampler *s, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                            uint32_t rect[4]);

/* ---- stage 13 helpers (output.c) ---- */

/* Ordered dither value for an output pixel, in [1/64, 63/64): the R2 low-discrepancy sequence
 * (Roberts 2018) in exact 32-bit integer arithmetic. 8-bit code = floor(encoded * 255 + d). */
static inline float okp__dither(uint32_t ox, uint32_t oy)
{
    uint32_t h = ox * 3242174889u + oy * 2447445413u; /* 2^32 / 1.3247..., 2^32 / 1.3247...^2 */
    return 0.015625f + (float)(h >> 8) * (0.96875f / 16777216.0f);
}

/* ---- kernels ---- */

typedef struct okp__kernels {
    /* Stage 12. Fills r, g, b [0, s->out_w) for output row oy. `tmp` is s->tmp_floats floats of
     * 64-byte aligned scratch private to the caller. */
    void (*resample)(const okp__sampler *s, uint32_t oy, float *r, float *g, float *b, float *tmp);
    /* Stages 7 + 8. */
    void (*matrix)(const float m[3][3], float *r, float *g, float *b, size_t n);
    /* Stage 9. */
    void (*tone)(const okp__tone *t, float *r, float *g, float *b, size_t n);
    /* Stage 10. Exactly one of curve and clamp01 runs. Both leave every value in 0..1
     * (NaN -> 0) and keep the hue of the pixel: the table (or the clamp) is applied to the
     * smallest and the largest channel and the middle one keeps its relative position. */
    void (*curve)(const okp__curve *c, float *r, float *g, float *b, size_t n);
    void (*clamp01)(float *r, float *g, float *b, size_t n);
    /* Stage 10, per-channel user curves. Input and output 0..1, linear sRGB primaries. */
    void (*channel_curves)(const okp__channel_curves *c, float *r, float *g, float *b, size_t n);
    /* Stage 11. Input 0..1; output is not clamped. */
    void (*colour)(const okp__colour *c, float *r, float *g, float *b, size_t n);
    /* Stage 13a. Display-linear Rec.2020 -> linear sRGB inside 0..1. */
    void (*to_display)(float *r, float *g, float *b, size_t n);
    /* Stage 13b. `channels` is 3 or 4 (alpha written opaque). (ox, oy) is the output position of
     * the first pixel (dither phase). dst may be unaligned. */
    void (*encode8)(const float *r, const float *g, const float *b, size_t n, uint32_t ox, uint32_t oy,
                    int channels, uint8_t *dst);
    void (*encode16)(const float *r, const float *g, const float *b, size_t n, int channels, uint8_t *dst);
    /* Stage 9, highlights and shadows (runs after matrix, before tone). Pixel i of the row sits
     * at grid position (pos[0] + i * pos[1], pos[2] + i * pos[3]): okp__tone_local_pos. */
    void (*tone_local)(const okp__tone_local *t, const float pos[4], float *r, float *g, float *b, size_t n);
    /* Presence: Dehaze (linear RGB) and Texture+Clarity (display-linear Rec.2020).
     * ref_luma is NULL for global stages; layers pass post-global luminance when needed. */
    void (*dehaze)(const okp__dehaze *d, const float pos[4], const float *ref_luma, float *r, float *g, float *b,
                   size_t n);
    void (*presence)(const okp__presence *p, const float tex_pos[4], const float clar_pos[4], const float *ref_luma,
                     float *r, float *g, float *b, size_t n);
} okp__kernels;

extern const okp__kernels okp__kernels_scalar;

/* The scalar reference kernels, one per file, also callable directly (tests, export). */
void okp__k_resample(const okp__sampler *s, uint32_t oy, float *r, float *g, float *b, float *tmp);
void okp__k_matrix(const float m[3][3], float *r, float *g, float *b, size_t n);
void okp__k_tone(const okp__tone *t, float *r, float *g, float *b, size_t n);
void okp__k_curve(const okp__curve *c, float *r, float *g, float *b, size_t n);
void okp__k_clamp01(float *r, float *g, float *b, size_t n);
void okp__k_channel_curves(const okp__channel_curves *c, float *r, float *g, float *b, size_t n);
void okp__k_colour(const okp__colour *c, float *r, float *g, float *b, size_t n);
void okp__k_to_display(float *r, float *g, float *b, size_t n);
void okp__k_encode8(const float *r, const float *g, const float *b, size_t n, uint32_t ox, uint32_t oy,
                    int channels, uint8_t *dst);
void okp__k_encode16(const float *r, const float *g, const float *b, size_t n, int channels, uint8_t *dst);
void okp__k_tone_local(const okp__tone_local *t, const float pos[4], float *r, float *g, float *b, size_t n);
void okp__k_dehaze(const okp__dehaze *d, const float pos[4], const float *ref_luma, float *r, float *g, float *b,
                   size_t n);
void okp__k_presence(const okp__presence *p, const float tex_pos[4], const float clar_pos[4], const float *ref_luma,
                     float *r, float *g, float *b, size_t n);

/* ---- SIMD kernel sets (WP-A6) ----
 *
 * Per-ISA versions of the kernels above, in <file>_avx2.c / <file>_neon.c beside the scalar
 * file of the stage (core/core.mk compiles them with their own flags; the rest of the library
 * runs on any CPU of the architecture). Each one is BIT-IDENTICAL to its scalar reference: the
 * same IEEE operations in the same order, no fused multiply-add (simd/okp_avx2.h,
 * simd/okp_neon.h), the tail of a row done by the scalar function. core/tests/test_simd.c
 * compares them bit for bit over random and edge inputs, every row width up to several
 * vectors and unaligned buffers. (On arm64 a compiler may fuse multiply-adds in the scalar
 * files, which have no fp_exact.h; there the comparison allows the last bit and the documented
 * tolerance of the whole pipeline, 1 code value in 8-bit output, still holds.)
 * Not vectorised: resample (stage 12; WP-A7 owns its filter), which the sets take from the
 * scalar code. */
#if defined(__x86_64__) || defined(_M_X64)
void okp__k_matrix_avx2(const float m[3][3], float *r, float *g, float *b, size_t n);
void okp__k_tone_avx2(const okp__tone *t, float *r, float *g, float *b, size_t n);
void okp__k_curve_avx2(const okp__curve *c, float *r, float *g, float *b, size_t n);
void okp__k_clamp01_avx2(float *r, float *g, float *b, size_t n);
void okp__k_channel_curves_avx2(const okp__channel_curves *c, float *r, float *g, float *b, size_t n);
void okp__k_colour_avx2(const okp__colour *c, float *r, float *g, float *b, size_t n);
void okp__k_to_display_avx2(float *r, float *g, float *b, size_t n);
void okp__k_encode8_avx2(const float *r, const float *g, const float *b, size_t n, uint32_t ox, uint32_t oy,
                         int channels, uint8_t *dst);
void okp__k_encode16_avx2(const float *r, const float *g, const float *b, size_t n, int channels, uint8_t *dst);
void okp__k_tone_local_avx2(const okp__tone_local *t, const float pos[4], float *r, float *g, float *b, size_t n);
extern const okp__kernels okp__kernels_avx2;
#endif
/* OKP_TEST_NEON_EMUL: make core-neon-emul builds these on another machine (core/core.mk). */
#if defined(__aarch64__) || defined(_M_ARM64) || defined(OKP_TEST_NEON_EMUL)
void okp__k_matrix_neon(const float m[3][3], float *r, float *g, float *b, size_t n);
void okp__k_tone_neon(const okp__tone *t, float *r, float *g, float *b, size_t n);
void okp__k_curve_neon(const okp__curve *c, float *r, float *g, float *b, size_t n);
void okp__k_clamp01_neon(float *r, float *g, float *b, size_t n);
void okp__k_channel_curves_neon(const okp__channel_curves *c, float *r, float *g, float *b, size_t n);
void okp__k_colour_neon(const okp__colour *c, float *r, float *g, float *b, size_t n);
void okp__k_to_display_neon(float *r, float *g, float *b, size_t n);
void okp__k_encode8_neon(const float *r, const float *g, const float *b, size_t n, uint32_t ox, uint32_t oy,
                         int channels, uint8_t *dst);
void okp__k_encode16_neon(const float *r, const float *g, const float *b, size_t n, int channels, uint8_t *dst);
void okp__k_tone_local_neon(const okp__tone_local *t, const float pos[4], float *r, float *g, float *b, size_t n);
extern const okp__kernels okp__kernels_neon;
#endif
/* The kernel set of an instruction set (an okp__isa of simd/okp_simd.h): the scalar set for
 * OKP__ISA_SCALAR, NULL when this build or this CPU lacks the ISA. */
const okp__kernels *okp__render_kernels_isa(int isa);

/* ---- the strip driver (render.c) ---- */

typedef struct okp__render_job {
    const okp__kernels *k;
    const okp__plan    *plan;
    const okp__sampler *sampler;
    okp_pixfmt          fmt;
    uint8_t            *dst;
    size_t              stride; /* bytes */
    const okp_cancel   *cancel;
} okp__render_job;

/* The grid position of the pixels of output row oy for the tone_local kernel: pixel ox shows
 * base point (ox0 + ox dxx + oy dyx, oy0 + ox dxy + oy dyy), and base pixel x is grid cell
 * x * kx - 0.5 (cell centres). */
static inline void okp__tone_local_pos(const okp__tone_local *t, const okp__sampler *s, uint32_t oy, float pos[4])
{
    pos[0] = (float)((s->ox0 + (double)oy * s->dyx) * t->kx - 0.5);
    pos[1] = (float)(s->dxx * t->kx);
    pos[2] = (float)((s->oy0 + (double)oy * s->dyy) * t->ky - 0.5);
    pos[3] = (float)(s->dxy * t->ky);
}

/* Grid position for row oy starting at column x0, with grid scale (kx, ky) cells per base pixel. */
static inline void okp__grid_pos(double kx, double ky, const okp__sampler *s, uint32_t x0, uint32_t oy, float pos[4])
{
    pos[0] = (float)((s->ox0 + (double)x0 * s->dxx + (double)oy * s->dyx) * kx - 0.5);
    pos[1] = (float)(s->dxx * kx);
    pos[2] = (float)((s->oy0 + (double)x0 * s->dxy + (double)oy * s->dyy) * ky - 0.5);
    pos[3] = (float)(s->dxy * ky);
}

/* Clips output columns [*lo, *hi) of row oy to pixels whose base centre lies inside the base
 * image (keeps straightened black corners outside the image untouched). Returns 1 if non-empty. */
int okp__row_in_base(const okp__sampler *s, uint32_t oy, uint32_t *lo, uint32_t *hi);

/* Floats of scratch one strip needs: three padded planar rows of out_w pixels plus the
 * resampler's own (s->tmp_floats), plus layer scratch when plan->layers is non-NULL. */
size_t okp__render_scratch_floats(const okp__sampler *s, const okp__plan *plan);
/* Applies all active brush layers to one rendered row in display-linear Rec.2020 (layers.c). */
void   okp__layers_apply_row(const okp__kernels *k, const struct okp__layers_plan *lp,
                             const okp__sampler *s, uint32_t oy, float *r, float *g, float *b,
                             float *layer_scratch, size_t row_len);
/* Renders output rows [y0, y1). `scratch` is 64-byte aligned, okp__render_scratch_floats long
 * and private to the caller. Returns OKP_OK or OKP_E_CANCELLED; checks the flag once per row. */
int okp__render_rows(const okp__render_job *job, uint32_t y0, uint32_t y1, float *scratch);
/*
 * okp__render_rows over output rows [y0, y1) on the context's worker pool (WP-A6): strips of a
 * few rows, one scratch block per thread. `scratch0` (okp__render_scratch_floats long, or
 * NULL) serves the calling thread; the others are allocated here and freed before it returns.
 * Rows are independent, so the bytes do not depend on the thread count. Returns OKP_OK,
 * OKP_E_CANCELLED or OKP_E_NOMEM with `err` filled.
 */
int okp__render_rows_mt(const okp__render_job *job, uint32_t y0, uint32_t y1, const okp_ctx *ctx, float *scratch0,
                        okp_err *err);
/* The kernel set for a context: the best SIMD set of this CPU (simd/okp_simd.h), or the scalar
 * reference when the context has OKP_CTX_NO_SIMD or the process forces scalar (WP-A6). */
const okp__kernels *okp__render_kernels(const okp_ctx *ctx);
/*
 * okp__render_rows for a tile-based base (base/render_tiled.c, WP-A4): for one strip of output
 * rows after the other it reads the window of the base the resampler needs (developing tiles
 * on the context's threads), points a copy of the sampler at it and renders the strip. Same
 * pixels as a render from the same base held whole. Returns OKP_OK or an error with `err`
 * filled (OKP_E_CANCELLED, OKP_E_NOMEM, a decoder error).
 */
int okp__render_tiled(const okp__render_job *job, uint32_t out_h, float *scratch, okp_err *err);

#endif /* OKP_PIPELINE_STAGES_H */
