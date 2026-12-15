/*
 * okp_internal.h - shared internals of libokphoto. Not installed, not visible to Go.
 *
 * Everything here is prefixed okp__ (two underscores). The struct layouts are the hand-over
 * points between the core work packages: A1 fills okp_image, A4 builds okp_base, A5 renders from
 * okp_base, A7 owns the geometry mapping. Change a layout here only together with its users.
 */
#ifndef OKP_INTERNAL_H
#define OKP_INTERNAL_H

#include "okphoto.h"

#include <stdarg.h>

#if defined(__GNUC__) || defined(__clang__)
#define OKP__PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define OKP__PRINTF(fmt_idx, arg_idx)
#endif

/* ---- capabilities: each function lives in the file of the package that owns the feature ---- */
/* A stub file returns 0; the work package that replaces the stub returns 1.                     */
int okp__cap_container(void); /* container/open.c      A1  */
int okp__cap_decode(void);    /* decode/decode.c       A2  */
int okp__cap_profiles(void);  /* profile/profile.c     A3  */
int okp__cap_base(void);      /* pipeline/base.c       A4  */
int okp__cap_render(void);    /* pipeline/render.c     A5  */
int okp__cap_simd(void);      /* simd/dispatch.c       A6  */
int okp__cap_geometry(void);  /* geometry/lens.c       A7  */
int okp__cap_jpeg(void);      /* encode/jpeg.c         A8a */
int okp__cap_export(void);    /* encode/export.c       A8b */

/* ---- errors (util/error.c) ---- */
void okp__err_clear(okp_err *err);
/* Fills err (if not NULL) and returns `status`, so callers write `return okp__fail(...)`. */
int okp__fail(okp_err *err, int status, const char *fmt, ...) OKP__PRINTF(3, 4);
/* Same, with the offending params key. */
int okp__fail_field(okp_err *err, int status, const char *field, const char *fmt, ...)
    OKP__PRINTF(4, 5);

/* ---- byte buffers (util/buf.c): all return OKP_OK or OKP_E_NOMEM ---- */
void okp__buf_reset(okp_buf *b);
int  okp__buf_reserve(okp_buf *b, size_t extra); /* room for extra bytes plus a NUL */
int  okp__buf_append(okp_buf *b, const void *p, size_t n);
int  okp__buf_puts(okp_buf *b, const char *s);
int  okp__buf_printf(okp_buf *b, const char *fmt, ...) OKP__PRINTF(2, 3);
/* Appends a JSON string literal with quotes and escapes. */
int  okp__buf_json_str(okp_buf *b, const char *s);
/* Appends a number in the shortest form that round-trips a float32. */
int  okp__buf_json_num(okp_buf *b, double v);

/* ---- aligned memory (util/alloc.c): 64-byte aligned, size rounded up ---- */
void *okp__aligned_alloc(size_t bytes);
void *okp__aligned_calloc(size_t bytes);
void  okp__aligned_free(void *p);

/* ---- cancellation (util/cancel.c) ---- */
#define okp__cancelled(c) okp_cancel_requested(c)

/* ---- JSON reader (util/json.c): a small DOM for params and profile tables ---- */
typedef enum okp__json_type {
    OKP__JSON_NULL,
    OKP__JSON_BOOL,
    OKP__JSON_NUMBER,
    OKP__JSON_STRING,
    OKP__JSON_ARRAY,
    OKP__JSON_OBJECT
} okp__json_type;

typedef struct okp__json okp__json;
struct okp__json {
    okp__json_type type;
    int            boolean;
    double         number;
    const char    *str;   /* STRING: decoded, NUL-terminated; embedded NULs are rejected at parse */
    size_t         len;   /* STRING: byte length; ARRAY/OBJECT: number of children                */
    const char    *key;   /* member name when the parent is an object, else NULL                  */
    okp__json     *child; /* first child                                                          */
    okp__json     *next;  /* next sibling                                                         */
};

typedef struct okp__json_doc okp__json_doc; /* owns every node and string */

#define OKP__JSON_MAX_DEPTH 32
#define OKP__JSON_MAX_BYTES (1u << 20)

/*
 * Parses exactly one JSON value (RFC 8259) from text[0..n). Trailing non-whitespace, duplicate
 * object keys, invalid UTF-8 escapes, nesting deeper than OKP__JSON_MAX_DEPTH and inputs larger
 * than OKP__JSON_MAX_BYTES are errors (OKP_E_FORMAT with the byte offset in the message).
 */
int okp__json_parse(const char *text, size_t n, okp__json_doc **doc, okp__json **root,
                    okp_err *err);
void okp__json_free(okp__json_doc *doc);
/* Member lookup in an object; NULL when absent or when obj is not an object. */
const okp__json *okp__json_get(const okp__json *obj, const char *key);

/* ---- object layouts ---- */

struct okp__pool;
struct okp_ctx {
    okp_ctx_opts      opts; /* defaults already applied */
    struct okp__pool *pool; /* the worker pool (util/pool.h, WP-A6); workers start on first use */
};

typedef enum okp__image_kind {
    OKP__IMAGE_SYNTHETIC = 1,
    OKP__IMAGE_FILE      = 2,
    OKP__IMAGE_PROXY     = 3  /* opened from a .okpx file (container/proxy.c, WP-E3) */
} okp__image_kind;

struct okp_image {
    okp_ctx        *ctx;
    okp__image_kind kind;
    uint32_t        width, height; /* scale-1 base size, sensor orientation */
    uint32_t        orientation;   /* EXIF 1..8 */
    uint32_t        flags;         /* OKP_IMG_* */
    /* File-backed images (A1 extends from here): */
    const uint8_t  *map;
    size_t          map_len;
    int             owns_map;      /* 1: munmap on close; 0: caller memory (okp_open_mem) */
};

/*
 * The base image: the result of stages 1-6 and the input of stages 7-13.
 *
 * Preview scales (2, 4, 8) and the WP-00 synthetic chart hold the whole image in `px`:
 * interleaved RGB float32, 3 floats per pixel, linear Rec.2020 primaries, D65 white,
 * scene-referred with 1.0 = sensor white level after white balance (values above 1.0 are valid
 * highlight headroom, values below 0 may occur after colour conversion and must be tolerated).
 * Rows are `stride` floats apart (stride >= 3 * width, a multiple of 16 floats so every row
 * starts 64-byte aligned). Sensor orientation: EXIF orientation is NOT applied here.
 *
 * Scale 1 of a file-backed image is tile based: `px` is NULL and `tiles` is the tile cache
 * (base/base.h, WP-A4). Read such a base with okp__base_read_rect, which works for both kinds.
 */
struct okp__tiles;
struct okp_base {
    okp_image *img;
    uint32_t   scale;
    uint32_t   lens;   /* OKP_LENS_* flags applied at stage 5 */
    uint32_t   width, height;
    size_t     stride; /* floats per row */
    float     *px;     /* okp__aligned_alloc; NULL for tile-based bases */
    uint8_t   *camera_rgb; /* scale 1: compact sRGB; convert only requested windows */
    okp_base  *camera_overview; /* for local tone and automatic WB at scale 1 */
    struct okp__tiles *tiles; /* the scale-1 tile cache of a file-backed image, else NULL */
    struct okp__tone_grid *tone_grid; /* stage 9's luminance grid of a base held whole, built by the
                                         first render that needs it (pipeline/tone_local.c) */
    struct okp__presence_cache *presence_cache; /* uncropped coarse/fine presence grids and cached
                                                   Dehaze/Clarity/Texture fields (pipeline/presence.c) */
};
struct okp__tone_grid;
struct okp__presence_cache;
int okp__camera_rect(const okp_base *base, uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst,
                     size_t stride, const okp_cancel *cancel, okp_err *err);
void okp__tone_grid_free(struct okp__tone_grid *g); /* pipeline/tone_local.c; NULL is fine */
void okp__presence_cache_free(struct okp__presence_cache *c); /* pipeline/presence.c; NULL is fine */

/* ---- file-backed images (container/open.c, WP-A1) ---- */
void okp__file_close(okp_image *img);
int  okp__file_meta_json(okp_image *img, okp_buf *out, okp_err *err);
int  okp__file_embedded_preview(okp_image *img, const uint8_t **jpeg, size_t *len, okp_err *err);
/* Stages 1-6 for a file-backed image (pipeline/base.c, WP-A4): fills base->px for the preview
 * scales, creates base->tiles for scale 1. */
int  okp__file_base_build(okp_image *img, int scale, uint32_t lens, const okp_cancel *cancel,
                          okp_base *base, okp_err *err);

/* ---- proxies (container/proxy.c, WP-E3) ---- */
void okp__proxy_close(okp_image *img);
int  okp__proxy_meta_json(okp_image *img, okp_buf *out, okp_err *err);
/* The stored base: scale and masked lens flags must match the proxy's key (OKP_E_NOT_FOUND). */
int  okp__proxy_base_build(okp_image *img, int scale, uint32_t lens, okp_base *base, okp_err *err);
/* XXH64 with seed 0 (the proxy checksum). */
uint64_t okp__xxh64(const void *data, size_t n);

/* ---- synthetic chart (container/synthetic.c, pipeline/chart.c) ---- */
int  okp__synthetic_meta_json(okp_image *img, okp_buf *out, okp_err *err);
/* Linear Rec.2020 colour of the chart at normalised position (u, v), each in 0..1. */
void okp__chart_rgb(double u, double v, float rgb[3]);
/* Fills base->px (already allocated) with the chart sampled at pixel centres. */
int  okp__chart_fill(okp_base *base, const okp_cancel *cancel, okp_err *err);

/* ---- colour constants shared by the chart and the output transform (pipeline/chart.c) ---- */
extern const float okp__srgb_to_rec2020[3][3]; /* linear, both D65 (ITU-R BT.2087) */
extern const float okp__rec2020_to_srgb[3][3];

/* ---- geometry mapping (geometry/developed.c): pure maths, shared by render and export ---- */

/*
 * The mapping between the developed image and the base (docs/PIPELINE.md, "Geometry"):
 * base -> EXIF orientation -> crop rectangle and angle -> rotate -> flip_h -> developed.
 */
typedef struct okp__geom {
    uint32_t base_w, base_h; /* base pixels, sensor orientation                    */
    uint32_t up_w, up_h;     /* upright image (orientation applied)                */
    uint32_t dev_w, dev_h;   /* developed image                                    */
    uint32_t orientation;    /* EXIF 1..8                                          */
    int32_t  rotate;         /* 0, 90, 180, 270                                    */
    int      flip_h;
    double   cx, cy;         /* crop centre in upright pixels                      */
    double   cw, ch;         /* crop size in upright pixels                        */
    double   cos_a, sin_a;   /* crop angle                                         */
} okp__geom;

/* Builds the mapping. view_flags: OKP_VIEW_NO_CROP. Errors: OKP_E_INVALID. */
int okp__geom_init(okp__geom *g, uint32_t base_w, uint32_t base_h, uint32_t orientation,
                   const okp_params *params, uint32_t view_flags, okp_err *err);
/*
 * Maps a point of the developed image, in normalised coordinates (0..1 on each axis), to
 * continuous upright pixel coordinates [0, g->up_w] x [0, g->up_h] (after EXIF orientation,
 * before crop/rotate/flip).
 */
void okp__geom_dev_to_upright(const okp__geom *g, double u, double v, double *ux, double *uy);
/*
 * Maps a point of the developed image, in normalised coordinates (0..1 on each axis), to
 * continuous base pixel coordinates, where pixel (i, j) covers [i, i+1) x [j, j+1) and its
 * centre is (i + 0.5, j + 0.5). The result can lie outside the base when the crop angle pushes
 * a corner out; callers treat such samples as black.
 */
void okp__geom_dev_to_base(const okp__geom *g, double u, double v, double *bx, double *by);

#endif /* OKP_INTERNAL_H */
