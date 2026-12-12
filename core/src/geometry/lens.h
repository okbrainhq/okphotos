/*
 * lens.h - lens corrections and the sensor defect opcodes of a RAW file (WP-A7): DNG opcode
 * lists, Sony's embedded lens tables, and the kernels of pipeline stage 5. docs/PIPELINE.md
 * section 18 is the contract; this header states the rules next to the declarations.
 *
 * Internal to libokphoto. The container parser (WP-A1) has already located the opcode lists
 * and copied Sony's tables out of the raw IFD, bounds-checked against the mapped file; this
 * package gives them a meaning.
 *
 * WHAT IS APPLIED WHERE
 *
 *   stage 1  FixBadPixelsConstant (OpcodeList1)  raw CFA values equal to the constant are
 *            rebuilt from the nearest photosites of their own colour. Not a lens switch: it
 *            repairs the sensor and always runs.
 *   stage 3  GainMap, FixVignetteRadial (OpcodeList2)  gains on the linear CFA, before white
 *            balance. Switch: lens.vignette.
 *   stage 5  WarpRectilinear (OpcodeList3) or Sony's distortion and chromatic aberration
 *            tables: ONE resampling of white-balanced camera RGB, each colour plane at its own
 *            source position. Switches: lens.distortion, lens.ca.
 *            FixVignetteRadial (OpcodeList3): a radial gain. Switch: lens.vignette.
 *
 * A list is respected: an opcode this package knows, but in a list where it is not applied
 * (a warp of CFA data, a gain map after demosaicing), counts as not supported there.
 *
 * EVERY OTHER OPCODE (and a known one whose parameters do not parse or are not plausible):
 * skipped when its "optional" flag (bit 0) is set, as the DNG specification allows; otherwise
 * the file cannot be rendered correctly, and it is not developable: okp__container.reason is
 * "unsupported_opcode", okp_base_build answers OKP_E_UNSUPPORTED. An opcode list that does not
 * parse to its end counts the same way. Nothing is ever applied half.
 *
 * THE WARP MODEL
 *
 * With C the optical centre and m the normalising radius, both in pixels of the scale-1 base,
 * a destination point P of the corrected picture reads plane c of the camera image at
 *
 *     S_c = C + (P - C) * F_c(r) + m * T_c(d)            d = (P - C) / m,  r = |d|
 *
 *   DNG    F_c(r) = kr0 + kr1 r^2 + kr2 r^4 + kr3 r^6 of plane c, T_c the tangential terms
 *          (DNG 1.4, chapter 7, WarpRectilinear). C is the opcode's centre and m the largest
 *          distance from C to a corner, both of the ACTIVE AREA, which is the image OpcodeList3
 *          applies to; the base is the default crop inside it.
 *   Sony   F_c(r) = D(r) * A_c(r), T = 0. D is the distortion table and A_red, A_blue the two
 *          halves of the chromatic aberration table (A_green = 1): n values v_i at the radii
 *          r_i = i / (n - 1), worth 1 + v_i / 2^14 (distortion) and 1 + v_i / 2^21 (CA), joined
 *          by a Catmull-Rom spline. C is the centre of the base and m its half diagonal.
 *          Derived from the sample set, not from documentation: lens.c has the measurements.
 *
 * The three switches work on their own. Distortion without CA: every plane uses F_green.
 * CA without distortion: green is not resampled at all and plane c reads the camera image at
 * C + (P - C) * F_c(q) / F_green(q), where q is the corrected radius whose green image is P
 * (the inverse of r F_green(r), found numerically): the plane is registered to green and the
 * picture keeps its distortion.
 *
 * THE KERNEL
 *
 * Catmull-Rom cubic convolution (Keys 1981, a = -1/2), 4 x 4 taps, on the camera image at the
 * base's own scale, limited to the range of the four pixels around the source position
 * widened by an eighth (OKP__LENS_OVERSHOOT): the cubic keeps the detail a bilinear kernel
 * would blur and rebuilds a peak that lies between two pixels, and the limit bounds its
 * overshoot to 0.2 stops, which in scene-linear light would otherwise draw a dark line beside
 * every blown highlight. It interpolates:
 * a source position on a pixel centre returns that pixel bit for bit, so a plane that does not
 * move is not resampled in effect. Taps past the edge of the base repeat the edge pixel. The
 * result for a pixel depends on its position in the base only, never on the rectangle it was
 * computed in: tiles equal the whole image bit for bit.
 */
#ifndef OKP_GEOMETRY_LENS_H
#define OKP_GEOMETRY_LENS_H

#include "container/container.h"

struct okp__develop;

#define OKP__LENS_LUT_N        4096u /* cells of the radial factor tables                       */
#define OKP__LENS_MAX_GAINMAPS 16u   /* GainMap opcodes applied per file                        */
#define OKP__LENS_MAX_RADIAL   4u    /* FixVignetteRadial opcodes applied per list              */
#define OKP__LENS_MAX_KNOTS    32u   /* values of a Sony table (per colour, for the CA table)   */
#define OKP__LENS_BLOCK        256u  /* a rectangle is warped in blocks of at most this edge     */
#define OKP__LENS_OVERSHOOT    0.125f /* how far a cubic tap may leave the range of its four
                                         nearest pixels, as a fraction of the range's ends       */

/* DNG opcode ids beyond those container.h names (DNG 1.4 chapter 7; 14 is DNG 1.6). */
enum { OKP__OP_FIX_BAD_PIXELS_LIST = 5, OKP__OP_TRIM_BOUNDS = 6, OKP__OP_MAP_TABLE = 7, OKP__OP_MAP_POLYNOMIAL = 8,
       OKP__OP_DELTA_PER_ROW = 10, OKP__OP_DELTA_PER_COLUMN = 11, OKP__OP_SCALE_PER_ROW = 12,
       OKP__OP_SCALE_PER_COLUMN = 13 };

/* ---------------------------------------------------------------------------------------- */
/* Opcode parameters (big-endian, bounds-checked against okp__opcode.len)                    */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__op_warp {
    uint32_t planes;    /* 1 or 3 as stored; kr and kt are filled for all three planes        */
    double   kr[3][4];  /* radial terms of r^0, r^2, r^4, r^6                                  */
    double   kt[3][2];  /* tangential terms                                                    */
    double   cx, cy;    /* optical centre, 0..1 of the image the list applies to              */
} okp__op_warp;

typedef struct okp__op_radial {
    double k[5];        /* gain = 1 + k0 r^2 + k1 r^4 + k2 r^6 + k3 r^8 + k4 r^10              */
    double cx, cy;
} okp__op_radial;

typedef struct okp__op_gainmap {
    uint32_t top, left, bottom, right; /* the area, in pixels of the image the list applies to */
    uint32_t plane, planes, row_pitch, col_pitch;
    uint32_t points_v, points_h, map_planes;
    double   spacing_v, spacing_h, origin_v, origin_h; /* relative coordinates, 1 = the image   */
    const uint8_t *gains;              /* points_v * points_h * map_planes big-endian float32  */
} okp__op_gainmap;

/* Each returns 0 and fills *out when the parameters have the right length and hold finite,
 * usable numbers; -1 otherwise (out is then unspecified). They read op->params[0, op->len). */
int okp__op_parse_warp(const okp__opcode *op, okp__op_warp *out);
int okp__op_parse_radial(const okp__opcode *op, okp__op_radial *out);
int okp__op_parse_gainmap(const okp__opcode *op, okp__op_gainmap *out);
int okp__op_parse_bad_constant(const okp__opcode *op, uint32_t *constant, uint32_t *bayer_phase);

/* ---------------------------------------------------------------------------------------- */
/* The plan: what a file's lens data amounts to, whatever the switches say                   */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__lens_plan {
    char     unsupported[160]; /* "" or why the file cannot be developed (a mandatory opcode)  */
    uint32_t data;             /* OKP_IMG_LENS_*: corrections the file carries usable data for  */
    uint32_t skipped;          /* optional opcodes passed over                                  */
    int      bad_constant;     /* FixBadPixelsConstant in OpcodeList1                           */
    uint32_t bad_value;
    uint32_t n_gainmap;
    okp__op_gainmap gainmap[OKP__LENS_MAX_GAINMAPS];
    uint32_t n_radial2;        /* FixVignetteRadial of OpcodeList2                              */
    okp__op_radial radial2[OKP__LENS_MAX_RADIAL];
    int      has_warp;         /* WarpRectilinear of OpcodeList3                                */
    okp__op_warp warp;
    uint32_t n_radial3;        /* FixVignetteRadial of OpcodeList3 ...                          */
    okp__op_radial radial3[OKP__LENS_MAX_RADIAL];
    uint8_t  radial3_after_warp[OKP__LENS_MAX_RADIAL]; /* ... and whether it follows the warp   */
    int      sony_distortion;  /* Sony's distortion table is to be applied                      */
    int      sony_ca;          /* Sony's chromatic aberration table is to be applied            */
} okp__lens_plan;

/*
 * Reads the opcode lists and Sony tables of a parsed container (ct->img_rect must be set).
 * Never fails: what cannot be used is either skipped or named in plan->unsupported.
 *
 * Sony status tags, as the sample set shows them (lens.c): distortion 17 = applied by the
 * camera, 0 = the camera left the picture uncorrected (its JPEG is not corrected either),
 * 255 = no table. Distortion and CA are used when the status is neither 0 nor 255 and the
 * table is not all zero. Sony's vignetting table is never applied: with status 257 / 272 the
 * raw data already contains the compensation.
 */
void okp__lens_plan_build(const okp__container *ct, okp__lens_plan *plan);

/* ---------------------------------------------------------------------------------------- */
/* The lens state of one develop state (one base)                                            */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__lens_radial {
    double cx, cy, inv_m; /* centre and 1 / normalising radius, in the pixels of its stage     */
    double k[5];
    int    after_warp;
} okp__lens_radial;

typedef struct okp__lens_gainmap {
    okp__op_gainmap op;
    float *gain;          /* malloc: op.points_v * op.points_h * op.map_planes, native floats  */
} okp__lens_gainmap;

typedef struct okp__lens {
    struct okp__export_gpu *gpu; /* only set on a JPEG export's private scale-1 base */
    uint32_t active;      /* OKP_LENS_* that change pixels for this file and these switches    */
    /* stage 1 */
    int      bad_constant;
    uint32_t bad_value;
    /* stage 3: coordinates are stored raw pixels; `area` is the valid CFA x0, y0, x1, y1 */
    int64_t  area[4];
    uint32_t n_gainmap;
    okp__lens_gainmap gainmap[OKP__LENS_MAX_GAINMAPS];
    uint32_t n_radial2;
    okp__lens_radial radial2[OKP__LENS_MAX_RADIAL];
    /* stage 5 warp: coordinates are pixels of the scale-1 base */
    int      warp;        /* the picture is resampled                                          */
    int      per_plane;   /* the three planes have source positions of their own               */
    int      tangential;
    double   cx, cy, m, inv_m;
    double   lut_scale;   /* table index = r * lut_scale, at most OKP__LENS_LUT_N              */
    double  *fac[3];      /* F of each plane over r: OKP__LENS_LUT_N + 2 entries each          */
    double   kt[3][2];
    /* stage 5 gain */
    uint32_t n_radial3;
    okp__lens_radial radial3[OKP__LENS_MAX_RADIAL];
    float    white_out;   /* the largest value a base holds (okp__pregain.white_out)           */
} okp__lens;

/*
 * Builds the lens state of an image for the switches `flags` (OKP_LENS_*). A switch without
 * data is a no-op. Errors: OKP_E_UNSUPPORTED (a mandatory opcode cannot be applied),
 * OKP_E_NOMEM. Free with okp__lens_free (NULL allowed).
 */
int  okp__lens_new(okp__lens **out, const okp__container *ct, uint32_t flags, float white_out, okp_err *err);
void okp__lens_free(okp__lens *L);

/* Stage 1, in place on a decoded rectangle x, y, w, h of the stored raw image that lies inside
 * the valid CFA: photosites equal to the bad-pixel constant are rebuilt. A neighbour outside
 * the rectangle is decoded on its own, so the result does not depend on the rectangle. */
int okp__lens_fix_bad(const okp__lens *L, const okp__container *ct, uint16_t *cfa, size_t stride, uint32_t x,
                      uint32_t y, uint32_t w, uint32_t h, okp_err *err);

/* Stage 3, in place on linear CFA values of the raw rectangle x0, y0, w, h, which may reach
 * past the valid CFA (mirrored photosites take the gain of the photosite they mirror). */
void okp__lens_cfa_gain(const okp__lens *L, int64_t x0, int64_t y0, size_t w, size_t h, float *lin, size_t stride);

static inline int okp__lens_has_bad(const okp__lens *L) { return L && L->bad_constant; }
static inline int okp__lens_has_cfa_gain(const okp__lens *L) { return L && (L->n_gainmap || L->n_radial2); }
static inline int okp__lens_has_stage5(const okp__lens *L) { return L && (L->warp || L->n_radial3); }
static inline int okp__lens_warps(const okp__lens *L) { return L && L->warp; }

/*
 * Stage 5 kernels (scalar reference; one row in, one row out, no allocation).
 *
 * okp__k_warp_row: n destination pixels. xy holds, per pixel, `planes` (1 or 3) source
 * positions (u, v) as continuous pixel indices of the camera image at this scale (pixel i has
 * its centre at index i): planes == 1 moves the three channels together, planes == 3 gives
 * red, green and blue a position each. src is a window of that image: its pixel (win[0],
 * win[1]) is src[0], it is win[2] x win[3] pixels, rows `stride` floats apart. Taps are
 * clamped to the image (bw x bh) and, for memory safety only, to the window.
 *
 * okp__k_gain_row: n pixels, three channels and three gains each: rgb[i] = min(rgb[i] *
 * gain[i], cap) for i < 3 n.
 */
void okp__k_warp_row(const float *restrict src, size_t stride, const int32_t win[4], int32_t bw, int32_t bh,
                     const float *restrict xy, int planes, float *restrict dst, size_t n);
void okp__k_gain_row(float *restrict rgb, const float *restrict gain, size_t n, float cap);

/* Float XY pairs computed in double at absolute positions, shared by the
 * source window, the scalar sampler and Metal (which has no double). */
void okp__lens_row_coords(const okp__lens *L, uint32_t scale, uint32_t x0, uint32_t y, uint32_t n, float *xy);

/* Floats of scratch okp__lens_window and okp__lens_rows need for rows of w pixels. */
size_t okp__lens_scratch_floats(const okp__lens *L, uint32_t w);
/*
 * The window of the camera image at `scale` (bw x bh pixels) that warping the rectangle
 * x, y, w, h of the base reads: win = x, y, w, h. Exact: every tap of every pixel is counted.
 */
void okp__lens_window(const okp__lens *L, uint32_t scale, uint32_t bw, uint32_t bh, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, float *scratch, int32_t win[4]);
/*
 * Stage 5 for the rectangle x, y, w, h of the base at `scale`, from a window of the camera
 * image that contains what okp__lens_window reports for it. With L->warp clear the picture is
 * not resampled: src must then be the rectangle itself (win = x, y, w, h) and only the gain
 * is applied. dst may be src in that case and only in that case.
 */
void okp__lens_rows(const okp__lens *L, uint32_t scale, uint32_t bw, uint32_t bh, const float *src,
                    size_t src_stride, const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    float *dst, size_t dst_stride, float *scratch);

/*
 * Stages 1-5 for a rectangle of the base (what okp__develop_camera_rect is for stages 1-4):
 * the camera image around the rectangle is developed block by block and warped into dst.
 * Memory: one block's window (about OKP__LENS_BLOCK^2 pixels) at a time. Errors as
 * okp__develop_camera_rect.
 */
int okp__lens_develop_rect(struct okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err);
/*
 * Stages 1-6 for a whole preview base (scale 2, 4, 8) whose picture is warped: the camera
 * image is developed whole, once, into a buffer of the base's size, then warped and converted
 * row by row on the context's threads. (Block by block, as above, a thin band of a preview
 * would develop its curved source strip many times over.) Bit-identical to
 * okp__develop_rect on any rectangle.
 */
int okp__lens_preview_build(struct okp__develop *dv, uint32_t scale, uint32_t w, uint32_t h, float *px,
                            size_t stride, const okp_cancel *cancel, okp_err *err);

#endif /* OKP_GEOMETRY_LENS_H */
