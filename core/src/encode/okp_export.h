/*
 * okp_export.h - internals of the exporter (WP-A8b): ICC profiles (icc.c), EXIF and TIFF IFDs
 * (exif_write.c), the TIFF writer (tiff.c), output sharpening (sharpen.c) and the streaming
 * resizer (stream.c). The driver is export.c; docs/PIPELINE.md section 19 is the contract.
 */
#ifndef OKP_EXPORT_H
#define OKP_EXPORT_H

#include "okp_internal.h"

/* ---------------------------------------------------------------------------------------- */
/* ICC profiles (icc.c)                                                                      */
/* ---------------------------------------------------------------------------------------- */

/*
 * The ICC profile embedded for an output colour space: a compact ICC v2.1 display profile
 * (matrix / TRC), generated in code from the colour space's definition, deterministic, about
 * 2.7 KB. OKP_CS_SRGB: the primaries and D65 white of IEC 61966-2-1, the sRGB transfer curve as
 * a 1024-entry table. OKP_CS_DISPLAY_P3: the DCI-P3 primaries with the D65 white and the sRGB
 * curve (Apple's Display P3); built and tested, not offered by okp_export until the contract
 * lists it. Returns NULL for any other value. Built once; the bytes stay valid for the process.
 */
const uint8_t *okp__icc_profile(uint32_t colorspace, size_t *len);

/* A tone reproduction curve of a profile: encoded value 0..1 -> linear 0..1. */
typedef struct okp__icc_curve {
    int            kind;   /* 0 identity, 1 power, 2 table, 3 parametric                      */
    int            ftype;  /* parametric function type 0..4 (ICC.1:2010 table 65)             */
    double         p[7];   /* power: p[0] = gamma; parametric: g, a, b, c, d, e, f            */
    const uint8_t *table;  /* big-endian uint16 entries, inside the profile                   */
    uint32_t       n;
} okp__icc_curve;

enum { OKP__ICC_UNKNOWN = 0, OKP__ICC_RGB = 1, OKP__ICC_GREY = 2 };

/* What a source image's embedded profile says, for the matrix / TRC kind of profile. */
typedef struct okp__icc_info {
    int            kind;          /* OKP__ICC_*: UNKNOWN for anything not matrix / TRC        */
    double         colorant[9];   /* RGB -> XYZ (PCS, D50) row-major: columns are rXYZ, gXYZ,
                                     bXYZ                                                     */
    okp__icc_curve trc[3];        /* rTRC, gTRC, bTRC (grey: kTRC in trc[0])                 */
} okp__icc_info;

/*
 * Parses the header and tag table of a profile and the tags of the matrix / TRC model.
 * Returns 0 (kind says what was found; UNKNOWN for a LUT-based or other profile) or -1 when
 * the bytes are not a well-formed profile. Never reads past p[n - 1]; the curves point into p.
 */
int    okp__icc_parse(const uint8_t *p, size_t n, okp__icc_info *out);
/* Evaluates a curve at x (clamped to 0..1); the result is clamped to 0..1. */
double okp__icc_curve_eval(const okp__icc_curve *c, double x);
/* 1 when an RGB profile is sRGB as far as 8- or 16-bit data can tell: colorants within 2e-3 of
 * sRGB's and every curve within 1/1024 of the sRGB transfer curve. */
int    okp__icc_is_srgb(const okp__icc_info *info);

/* ---------------------------------------------------------------------------------------- */
/* TIFF directories for EXIF and for the TIFF writer (exif_write.c)                          */
/* ---------------------------------------------------------------------------------------- */

#define OKP__IFDW_MAX 96

typedef struct okp__ifdw_entry {
    uint16_t tag, type;
    uint32_t count;
    uint8_t *data;      /* value bytes, little-endian, owned (malloc)                          */
    size_t   len;
    int      child;     /* >= 0: an IFD pointer (LONG) to IFD `child` of the set               */
} okp__ifdw_entry;

typedef struct okp__ifdw {
    okp__ifdw_entry e[OKP__IFDW_MAX];
    uint32_t        n;
} okp__ifdw;

/* A set of IFDs written together: [0] is IFD0, the others hang off it through pointer tags. */
typedef struct okp__ifdset {
    okp__ifdw ifd[3]; /* IFD0, Exif IFD, GPS IFD */
    uint32_t  nifd;
    int       failed; /* an allocation failed */
} okp__ifdset;

enum { OKP__IFD0 = 0, OKP__IFD_EXIFW = 1, OKP__IFD_GPSW = 2 };

void okp__ifdset_init(okp__ifdset *s);
void okp__ifdset_free(okp__ifdset *s);
/* Adds or replaces a tag; `data` holds `count` values of `type` in little-endian order. */
void okp__ifd_put(okp__ifdset *s, int ifd, uint16_t tag, uint16_t type, uint32_t count, const void *data);
void okp__ifd_put_u16(okp__ifdset *s, int ifd, uint16_t tag, uint16_t v);
void okp__ifd_put_u32(okp__ifdset *s, int ifd, uint16_t tag, uint32_t v);
void okp__ifd_put_ascii(okp__ifdset *s, int ifd, uint16_t tag, const char *str);
void okp__ifd_put_rational(okp__ifdset *s, int ifd, uint16_t tag, uint32_t num, uint32_t den);
void okp__ifd_remove(okp__ifdset *s, int ifd, uint16_t tag);
const okp__ifdw_entry *okp__ifd_get(const okp__ifdset *s, int ifd, uint16_t tag);
/*
 * Serialises the set, IFD0 first, as little-endian TIFF directories and values starting at file
 * offset `base` (IFD0 at `base`; the caller writes the 8-byte header pointing at it). Pointer
 * tags to the Exif and GPS IFDs are added for the non-empty ones. `out` receives the bytes
 * (okp_buf). Returns OKP_OK, OKP_E_NOMEM or OKP_E_LIMIT (more than 4 GiB).
 */
int okp__ifdset_write(okp__ifdset *s, uint64_t base, okp_buf *out);

#define OKP__EXIF_JPEG 0x01u /* JPEG output: YCbCrPositioning, ComponentsConfiguration */
#define OKP__EXIF_NO_GPS 0x02u

/*
 * The metadata of an export, from the source image's own tags (docs/PIPELINE.md 19.4):
 * whitelisted tags of IFD0, the Exif IFD and (unless OKP__EXIF_NO_GPS) the GPS IFD, copied
 * value for value into little-endian order, then Orientation 1, Software, the output's pixel
 * dimensions and colour space. Never copied: MakerNote, UserComment, serial numbers, the
 * thumbnail IFD (IFD1), the interoperability IFD, XMP, Photoshop and IPTC blocks.
 * A synthetic image gets the generated tags only.
 */
int okp__exif_collect(const okp_image *img, uint32_t out_w, uint32_t out_h, uint32_t flags, okp__ifdset *s);
/* The EXIF payload of a JPEG APP1 segment: TIFF header + the set; at most 65527 bytes (tags
 * are dropped, largest ASCII first, until it fits: OKP_E_LIMIT only when even the generated
 * tags do not). */
int okp__exif_blob(okp__ifdset *s, okp_buf *out);

/* ---------------------------------------------------------------------------------------- */
/* TIFF writer (tiff.c)                                                                      */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__tiffw okp__tiffw;

/*
 * Baseline TIFF 6.0, little-endian, RGB, chunky, uncompressed, 8 or 16 bits per sample, in
 * strips of about 256 KiB. Header, every IFD and value (ICC profile, Exif and GPS IFDs from
 * `meta`) come first, then the pixel data, so the file is written front to back in one pass:
 * okp__tiffw_new writes everything up to the pixels, okp__tiffw_rows the rows in order (any
 * number per call), okp__tiffw_finish checks that every row arrived. `meta` (IFD0 tags of
 * okp__exif_collect, may be NULL) and `icc` are read in okp__tiffw_new only.
 * Errors: OKP_E_INVALID, OKP_E_LIMIT (the file would pass 4 GiB: no BigTIFF), OKP_E_NOMEM,
 * OKP_E_IO (the write function failed).
 */
int  okp__tiffw_new(uint32_t width, uint32_t height, uint32_t bits, okp__ifdset *meta, const uint8_t *icc,
                    size_t icc_len, okp_write_fn write, void *user, okp__tiffw **out, okp_err *err);
/* `rows`: n rows of width * 3 samples (uint8, or native-endian uint16), `stride` bytes apart. */
int  okp__tiffw_rows(okp__tiffw *w, const uint8_t *rows, size_t stride, uint32_t n, okp_err *err);
int  okp__tiffw_finish(okp__tiffw *w, okp_err *err);
void okp__tiffw_free(okp__tiffw *w);

/* ---------------------------------------------------------------------------------------- */
/* Output sharpening, stage 14 (sharpen.c)                                                   */
/* ---------------------------------------------------------------------------------------- */

/*
 * Unsharp mask on the luma of sRGB-encoded values (docs/PIPELINE.md 19.3):
 *   Y' = 0.2126 R' + 0.7152 G' + 0.0722 B'      (encoded values, 0..1)
 *   D  = G_sigma * Y' - Y'                       Gaussian, sigma = radius output pixels,
 *                                                taps to ceil(3 sigma), edges repeated
 *   out_c = clamp01(c - k D),   k = amount / 100,  for c in R', G', B'
 * D is evaluated as weighted differences, so a flat field gives D = 0 exactly; amount 0 is not
 * run at all.
 */
typedef struct okp__sharpen {
    float    k;                 /* amount / 100                                       */
    uint32_t taps;              /* weights on each side of the centre                 */
    float    w[32];             /* w[0] centre .. w[taps]; sum over -taps..taps is 1  */
} okp__sharpen;

/* Returns 0 when amount is 0 (no sharpening), else 1 with s filled. amount 0..150, radius
 * 0.5..3. */
int okp__sharpen_init(okp__sharpen *s, double amount, double radius);
/* Luma of n interleaved encoded pixels. */
void okp__sharpen_luma(const float *rgb, float *y, size_t n);
/* Horizontal difference pass of one luma row: h[x] = sum_i w_i (y[x+i] - y[x]), edges repeated. */
void okp__sharpen_hdiff(const okp__sharpen *s, const float *y, float *h, size_t n);
/*
 * One output row: rows[j], j = 0..2 taps, are the luma rows y-taps .. y+taps (edges repeated
 * by the caller), hrows the same rows' horizontal differences. Writes the sharpened pixels of
 * `rgb` (the centre row, n interleaved encoded pixels) to out (may equal rgb).
 */
void okp__sharpen_row(const okp__sharpen *s, const float *const *rows, const float *const *hrows, const float *rgb,
                      float *out, size_t n);

/* ---------------------------------------------------------------------------------------- */
/* Streaming resize (stream.c)                                                               */
/* ---------------------------------------------------------------------------------------- */

/* Lanczos-3 weights of one axis, widened by the reduction factor (the filter of okp_resize.h,
 * on float rows): output i reads source [start[i], start[i] + count[i]). */
typedef struct okp__axis {
    uint32_t  in, out;
    uint32_t  span;     /* the largest count                                           */
    uint32_t *start, *count;
    float    *w;        /* [out * span]                                                */
} okp__axis;

int  okp__axis_init(okp__axis *a, uint32_t in, uint32_t out);
void okp__axis_free(okp__axis *a);
/* Horizontal pass of one interleaved RGB row: src (a->in pixels) -> dst (a->out pixels). */
void okp__axis_row(const okp__axis *a, const float *src, float *dst);

/* ---------------------------------------------------------------------------------------- */
/* The driver (export.c)                                                                     */
/* ---------------------------------------------------------------------------------------- */

/* Wall-clock seconds spent in each part of one export (benches; core/tests/bench_export.c). */
typedef struct okp__export_times {
    double   setup;    /* base or TIFF reader, buffers, sink header                     */
    double   render;   /* okp_render strips (stages 7-13, tiles of stages 1-6 included) or
                          TIFF band decoding                                            */
    double   convert;  /* source rows to float                                          */
    double   resize;   /* both passes                                                    */
    double   sharpen;  /* luma and horizontal differences of stage 14                   */
    double   output;   /* the sharpened rows, quantised                                 */
    double   encode;   /* the sink: JPEG encoder or TIFF writer, the final flush         */
    double   total;
    uint32_t width, height, threads, gpu_tiles;
} okp__export_times;

/* okp_export with a breakdown of its time (`times` may be NULL). */
int okp__export_ex(okp_image *img, const okp_params *params, const okp_export_opts *opts, okp_write_fn write,
                   void *user, okp__export_times *times, okp_err *err);

#endif /* OKP_EXPORT_H */
