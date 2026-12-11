/*
 * container.h - the parsed TIFF / EXIF / DNG / ARW container of one file (WP-A1).
 *
 * Internal to libokphoto. This is the hand-over point from the container parser to the
 * packages that come after it, so none of them has to parse the file again:
 *
 *   A2 (decoders)    okp__raw: codec, stored size, bits, strip/tile table, byte order,
 *                    Sony tone curve, linearization table, CFA layout.
 *   A3 (profiles)    okp__color: ColorMatrix1/2, ForwardMatrix1/2, CameraCalibration1/2,
 *                    illuminants, AnalogBalance, AsShotNeutral / Sony WB levels,
 *                    BaselineExposure; okp__raw black and white levels.
 *   A4 (base)        okp__container.img_rect (the scale-1 base in raw pixels), CFA colour at
 *                    any raw pixel, black level pattern and deltas.
 *   A7 (geometry)    opcode lists 1-3 (parsed into opcodes), Sony lens correction parameters,
 *                    the default crop, the user / Sony crop as a normalised rectangle.
 *
 * Get the container of an open image with okp__image_container(img); it is immutable after
 * okp_open_* returned and may be read from any thread. Every pointer in it points into the
 * mapped file (valid until okp_close) or into memory owned by the container.
 *
 * Sources (no code from other raw converters is used; see PLAN.md section 4):
 *   - TIFF Revision 6.0 (Adobe, 1992): header, IFDs, field types, strips and tiles.
 *   - TIFF/EP (ISO 12234-2) and Exif 2.32 (CIPA DC-008): CFA tags, Exif and GPS IFDs.
 *   - Digital Negative (DNG) Specification 1.4 / 1.6 (Adobe): DNG tags, ActiveArea,
 *     DefaultCrop, DefaultUserCrop, BlackLevel*, WhiteLevel, colour tags, opcode lists
 *     (chapter 7: lists are big-endian, header = count, then id / version / flags / size).
 *   - Sony ARW raw-IFD tags 0x7000-0x74C8: public tag documentation (tag names follow the
 *     ExifTool Sony tag tables); values checked against the sample set (tools/corpus/REPORT.md).
 *     The encrypted SR2 block is not needed for v1 and is not read.
 */
#ifndef OKP_CONTAINER_H
#define OKP_CONTAINER_H

#include "okp_internal.h"

/* ---------------------------------------------------------------------------------------- */
/* TIFF structure                                                                            */
/* ---------------------------------------------------------------------------------------- */

/* TIFF 6.0 field types (section 2), plus IFD (13) from TIFF Technical Note 1. */
enum {
    OKP__T_BYTE = 1, OKP__T_ASCII = 2, OKP__T_SHORT = 3, OKP__T_LONG = 4, OKP__T_RATIONAL = 5,
    OKP__T_SBYTE = 6, OKP__T_UNDEFINED = 7, OKP__T_SSHORT = 8, OKP__T_SLONG = 9,
    OKP__T_SRATIONAL = 10, OKP__T_FLOAT = 11, OKP__T_DOUBLE = 12, OKP__T_IFD = 13
};

/* Limits that keep a malformed file from costing time or memory. */
#define OKP__CT_MAX_IFDS        64    /* IFDs of all kinds                                   */
#define OKP__CT_MAX_ENTRIES     8192  /* tag entries over all IFDs                           */
#define OKP__CT_MAX_SUBIFDS     16    /* SubIFDs followed per IFD                            */
#define OKP__CT_MAX_DEPTH       4     /* SubIFD nesting                                      */
#define OKP__CT_MAX_CHAIN       16    /* IFDs in the IFD0 -> IFD1 -> ... chain               */
#define OKP__CT_MAX_CHUNKS      65536 /* strips or tiles of the raw image                    */
#define OKP__CT_MAX_PREVIEWS    16
#define OKP__CT_MAX_OPCODES     64    /* per opcode list                                     */
#define OKP__CT_MAX_CFA         8     /* CFA and black-level repeat, each dimension          */

typedef struct okp__tiff_entry {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint64_t off; /* absolute offset of the value bytes; values of <= 4 bytes sit in the entry */
} okp__tiff_entry;

typedef enum okp__ifd_role {
    OKP__IFD_CHAIN = 0, /* IFD0, IFD1, ... (index = position in the chain)     */
    OKP__IFD_SUB   = 1, /* a SubIFD (tag 0x014A) of `parent`                     */
    OKP__IFD_EXIF  = 2, /* Exif IFD (0x8769)                                    */
    OKP__IFD_GPS   = 3  /* GPS IFD (0x8825)                                     */
} okp__ifd_role;

typedef struct okp__tiff_ifd {
    uint64_t offset;
    uint32_t first, n; /* entries [first, first + n) of okp__tiff.entries, sorted by tag */
    int      parent;   /* index of the parent IFD, -1 for the chain                      */
    uint8_t  role;     /* okp__ifd_role                                                   */
    uint8_t  depth;
    uint16_t index;    /* position in the chain or among the parent's SubIFDs             */
} okp__tiff_ifd;

typedef struct okp__tiff {
    const uint8_t   *p;
    size_t           n;
    int              be; /* 1: "MM" big-endian, 0: "II" little-endian */
    okp__tiff_ifd    ifd[OKP__CT_MAX_IFDS];
    uint32_t         nifd;
    okp__tiff_entry *entries; /* malloc */
    uint32_t         nentries;
} okp__tiff;

/* Bounds-checked reads in the file's byte order. Return 0 on success, -1 past the end. */
int okp__tiff_u16(const okp__tiff *t, uint64_t off, uint32_t *v);
int okp__tiff_u32(const okp__tiff *t, uint64_t off, uint32_t *v);

/* The entry for `tag` in IFD `ifd`, or NULL (also for ifd < 0). */
const okp__tiff_entry *okp__tiff_find(const okp__tiff *t, int ifd, uint16_t tag);
/* Byte size of one value of a field type; 0 for unknown types. */
uint32_t okp__tiff_type_size(uint16_t type);
/*
 * Value i of an entry. Each returns 0 on success and -1 when the index, type or file bounds do
 * not allow the read. _u32 accepts unsigned integer types and non-negative signed ones;
 * _i64 any integer type; _f64 any numeric type (rationals divide, x/0 fails).
 */
int okp__tiff_get_u32(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, uint32_t *v);
int okp__tiff_get_i64(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, int64_t *v);
int okp__tiff_get_f64(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, double *v);
/* Shorthands on (ifd, tag): value 0, or -1 when absent or unreadable. */
int okp__tiff_tag_u32(const okp__tiff *t, int ifd, uint16_t tag, uint32_t *v);
int okp__tiff_tag_f64(const okp__tiff *t, int ifd, uint16_t tag, double *v);
/*
 * ASCII value copied into buf (always NUL-terminated), cut at the first NUL, leading and
 * trailing spaces removed, control bytes replaced by '?'. Returns the length, or -1 when the
 * tag is absent or unreadable.
 */
int okp__tiff_tag_str(const okp__tiff *t, int ifd, uint16_t tag, char *buf, size_t cap);
/* The value bytes of an entry when they lie inside the file, else NULL. */
const uint8_t *okp__tiff_bytes(const okp__tiff *t, const okp__tiff_entry *e, size_t *len);

/*
 * Walks the header, the IFD chain, SubIFDs, the Exif and GPS IFDs. Loops, overlapping or
 * out-of-range IFDs after IFD0 are dropped; a broken header or IFD0 is OKP_E_FORMAT.
 */
int  okp__tiff_parse(okp__tiff *t, const uint8_t *p, size_t n, okp_err *err);
void okp__tiff_free(okp__tiff *t);

/* ---------------------------------------------------------------------------------------- */
/* What the parser extracts                                                                  */
/* ---------------------------------------------------------------------------------------- */

typedef enum okp__format {
    OKP__FMT_TIFF = 1, /* plain TIFF (film scans); no CFA data                           */
    OKP__FMT_DNG  = 2,
    OKP__FMT_ARW  = 3
} okp__format;

typedef enum okp__codec {
    OKP__CODEC_NONE = 0,         /* no raw image                                              */
    OKP__CODEC_DNG_PACKED,       /* DNG, Compression 1: packed, MSB first (v1, A2)            */
    OKP__CODEC_ARW2,             /* Sony Compression 32767, SonyRawFileType 2 (v1, A2)        */
    OKP__CODEC_DNG_LJPEG,        /* DNG, Compression 7: lossless JPEG (A2b)                   */
    OKP__CODEC_ARW_UNCOMPRESSED, /* Sony uncompressed 12/14 bit (A2b)                         */
    OKP__CODEC_ARW_LOSSLESS,     /* Sony lossless compressed tiles (A2b)                      */
    OKP__CODEC_OTHER
} okp__codec;

/* JSON name of a codec ("dng_packed", "arw2", ...); NULL for OKP__CODEC_NONE. */
const char *okp__codec_name(okp__codec c);

/* CFA colour codes after CFAPlaneColor mapping. */
enum { OKP__CFA_R = 0, OKP__CFA_G = 1, OKP__CFA_B = 2, OKP__CFA_OTHER = 3 };

typedef struct okp__raw {
    int        present;
    int        ifd;            /* index into okp__tiff.ifd                                     */
    okp__codec codec;
    uint32_t   width, height;  /* stored raw size (ImageWidth / ImageLength)                    */
    uint32_t   bits_per_sample;/* the BitsPerSample tag (12 on the RX100 VII)                   */
    uint32_t   bits;           /* bit depth of decoded samples: max(BitsPerSample, bits of the
                                  white level); 14 on all four v1 bodies (REPORT.md)            */
    uint32_t   compression;    /* TIFF Compression code                                         */
    uint32_t   photometric;    /* 32803 CFA, 34892 LinearRaw                                    */
    uint32_t   samples_per_pixel;
    uint32_t   planar;         /* PlanarConfiguration, 1 when absent                            */
    uint32_t   fill_order;     /* FillOrder, 1 when absent                                      */
    int        sony_raw_file_type; /* 0x7000, -1 when absent                                    */

    /* Pixel data: strips (tiled == 0) or tiles. Offsets and sizes are absolute file offsets;
       chunk i covers [chunk_off[i], chunk_off[i] + chunk_len[i]). */
    int        tiled;
    uint32_t   rows_per_strip;   /* strips: RowsPerStrip, clamped to height                    */
    uint32_t   tile_w, tile_h;   /* tiles                                                      */
    uint32_t   nchunks;
    uint64_t  *chunk_off;        /* malloc, nchunks entries                                    */
    uint64_t  *chunk_len;
    uint64_t   data_end;         /* largest chunk end                                          */
    int        truncated;        /* some chunk runs past the end of the file                  */

    /* CFA (TIFF/EP CFARepeatPatternDim / CFAPattern, DNG CFAPlaneColor / CFALayout).
       cfa[] holds colour codes (OKP__CFA_*) for row r, column c at cfa[r * cfa_w + c], with
       the pattern origin at the active area's top-left corner (DNG); for ARW, which has no
       ActiveArea, that is the raw origin. */
    uint32_t   cfa_w, cfa_h;     /* 0 when the file has no CFA pattern                         */
    uint8_t    cfa[OKP__CT_MAX_CFA * OKP__CT_MAX_CFA];
    uint32_t   cfa_layout;       /* DNG CFALayout, 1 (rectangular) when absent                 */

    /* Geometry in stored raw pixels: x, y, w, h. */
    uint32_t   active[4];        /* DNG ActiveArea; the whole raw image when absent             */
    double     crop[4];          /* DefaultCropOrigin/Size made absolute (active origin added),
                                    clipped to the active area; the active area when absent   */
    int        has_crop;         /* DefaultCrop tags present                                    */
    double     user_crop[4];     /* DNG DefaultUserCrop: top, left, bottom, right, fractions of
                                    the default crop; {0, 0, 1, 1} when absent                 */
    int        has_user_crop;    /* present and not the whole default crop                      */
    uint32_t   sony_crop[4];     /* SonyCropTopLeft (0x74C7, x then y) / SonyCropSize (0x74C8)  */
    int        has_sony_crop;

    /* Levels. black[] is a repeating pattern of black_h x black_w with its origin at the active
       area's top-left (DNG BlackLevelRepeatDim / BlackLevel; Sony 0x7310 is mapped onto the
       2 x 2 CFA by colour). black_delta_h has active[2] entries and black_delta_v active[3]
       (DNG BlackLevelDeltaH/V), or NULL. */
    uint32_t   black_w, black_h;
    double     black[OKP__CT_MAX_CFA * OKP__CT_MAX_CFA];
    float     *black_delta_h;    /* malloc or NULL                                              */
    float     *black_delta_v;
    double     white[4];         /* WhiteLevel per sample; white[0] for CFA data                */
    uint16_t  *linearization;    /* DNG LinearizationTable (malloc) or NULL                     */
    uint32_t   linearization_n;

    /* Sony ARW: the tone curve knots of 0x7010 (SonyToneCurve; 8000, 10400, 12900, 14100 on
       the v1 bodies) that ARW2 samples are expanded through. */
    int        has_tone_curve;
    uint32_t   tone_curve[4];
} okp__raw;

typedef struct okp__color {
    uint32_t colors;               /* ColorPlanes; 3 for the v1 bodies                          */
    int      has_cm[2];            /* ColorMatrix1 / ColorMatrix2: XYZ -> camera, row-major     */
    double   cm[2][9];
    uint32_t illuminant[2];        /* CalibrationIlluminant1/2 (EXIF LightSource codes), 0 = none */
    int      has_fm[2];            /* ForwardMatrix1/2: white-balanced camera -> XYZ D50        */
    double   fm[2][9];
    int      has_cc[2];            /* CameraCalibration1/2                                      */
    double   cc[2][9];
    int      has_analog_balance;
    double   analog_balance[3];
    int      has_neutral;          /* AsShotNeutral                                             */
    double   as_shot_neutral[3];
    int      has_white_xy;         /* AsShotWhiteXY                                             */
    double   as_shot_white_xy[2];
    int      has_baseline_exposure;
    double   baseline_exposure;    /* EV                                                        */
    int      has_sony_wb;          /* Sony WB_RGGBLevels (0x7313)                               */
    int32_t  sony_wb_rggb[4];
    /* As-shot white balance as camera multipliers R, G, B, normalised to G = 1:
       1 / AsShotNeutral (DNG) or the Sony RGGB levels. */
    int      has_wb;
    double   wb_mul[3];
} okp__color;

/* One opcode of a DNG opcode list (DNG 1.4 chapter 7). Parameters are big-endian. */
typedef struct okp__opcode {
    uint32_t       id;      /* 1 WarpRectilinear, 2 WarpFisheye, 3 FixVignetteRadial,
                               4 FixBadPixelsConstant, 5 FixBadPixelsList, 6 TrimBounds,
                               7 MapTable, 8 MapPolynomial, 9 GainMap, 10-13 Delta/ScalePer...,
                               14 WarpRectilinear2 (DNG 1.6)                                    */
    uint32_t       version; /* DNG version the opcode was introduced in                          */
    uint32_t       flags;   /* bit 0: optional; bit 1: may be skipped for preview               */
    uint32_t       len;     /* parameter bytes                                                  */
    const uint8_t *params;  /* into the mapped file                                             */
} okp__opcode;

enum { OKP__OP_WARP_RECTILINEAR = 1, OKP__OP_WARP_FISHEYE = 2, OKP__OP_FIX_VIGNETTE_RADIAL = 3,
       OKP__OP_FIX_BAD_PIXELS_CONSTANT = 4, OKP__OP_GAIN_MAP = 9, OKP__OP_WARP_RECTILINEAR2 = 14 };

typedef struct okp__opcode_list {
    int            present;   /* the tag exists                                              */
    int            valid;     /* the list parsed completely                                  */
    const uint8_t *data;      /* the whole tag value, into the mapped file                   */
    uint32_t       len;
    uint32_t       n;         /* opcodes in op[] (at most OKP__CT_MAX_OPCODES)               */
    okp__opcode    op[OKP__CT_MAX_OPCODES];
} okp__opcode_list;

/*
 * Sony lens correction parameters from the raw IFD: VignettingCorrParams (0x7032),
 * ChromaticAberrationCorrParams (0x7035), DistortionCorrParams (0x7037) and their status tags
 * 0x7031 / 0x7034 / 0x7036. The first value of each params tag is the number of values that
 * follow; v[] holds those values (n of them). Status -1 means the tag is absent; 511 / 255 mean
 * "no parameters available" in the files of the sample set.
 */
typedef struct okp__sony_lens {
    int      status_vignette, status_ca, status_distortion;
    uint32_t n_vignette, n_ca, n_distortion;
    int16_t  vignette[32];
    int16_t  ca[64];
    int16_t  distortion[32];
} okp__sony_lens;

typedef struct okp__exif {
    char     make[64], model[64], lens[128];
    char     captured_at[20]; /* "YYYY-MM-DDTHH:MM:SS" or "" */
    char     utc_offset[7];   /* "+09:00" or ""              */
    double   iso, shutter, aperture, focal, focal35; /* 0 = unknown                      */
    uint32_t orientation;     /* 1..8                        */
    int      has_gps, has_alt;
    double   lat, lon, alt;
} okp__exif;

typedef struct okp__preview {
    uint64_t off, len;       /* the JPEG stream, absolute                         */
    uint32_t width, height;  /* from the JPEG SOF marker, else from the IFD       */
    int      ifd;
    int      complete;       /* the whole stream lies inside the file             */
} okp__preview;

typedef struct okp__container {
    const uint8_t   *p;
    size_t           n;
    okp__tiff        tiff;
    okp__format      format;
    uint8_t          dng_version[4];   /* DNGVersion, zero when not a DNG               */
    int              ifd0;             /* 0                                             */
    int              exif_ifd, gps_ifd;/* -1 when absent                                */

    okp__raw         raw;
    okp__color       color;
    okp__exif        exif;
    okp__opcode_list opcodes[3];       /* OpcodeList1, 2, 3                              */
    okp__sony_lens   sony_lens;

    okp__preview     preview[OKP__CT_MAX_PREVIEWS];
    uint32_t         npreview;
    int              best_preview;     /* largest complete preview, -1 when none         */
    int              proxy_original;   /* Q2 has a full-size camera JPEG */
    int              proxy_mono;       /* proxy only: Q2 preview was monochrome          */
    int              preview_cut;      /* a larger preview exists but is cut off         */

    /*
     * The scale-1 base image as a rectangle of stored raw pixels: x, y, w, h. For a raw file it
     * is the DNG default crop (DefaultCropOrigin/Size, which the ARW raw IFD carries too)
     * clipped to the active area: the margins outside it only support demosaicing. Its size is
     * okp_image_info.width / height and the "width" / "height" of the metadata JSON. For a plain
     * TIFF it is the whole image.
     */
    uint32_t         img_rect[4];
    /* Camera-recorded crop inside img_rect, normalised, in SENSOR orientation (x, y, w, h):
       DNG DefaultUserCrop (Leica Q2 crop modes) or the Sony crop (A7 IV in-camera crop).
       {0, 0, 1, 1} when none. */
    double           user_crop[4];
    int              has_user_crop;
    uint32_t         lens_flags;       /* OKP_IMG_LENS_*                                 */
    uint32_t         flags;            /* OKP_IMG_* (developable, truncated, preview, lens) */
    const char      *reason;           /* NULL when developable; else "truncated",
                                          "unsupported_compression", "unsupported_camera",
                                          "unsupported_opcode", "not_raw"                */
    uint32_t         tiff_width, tiff_height; /* plain TIFF: IFD0 image size             */
    /* Lossless JPEG raw data (DNG Compression 7, Sony lossless; WP-A2b): the validated decode
       job and the decoded strips or tiles, filled on demand by the decoders (decode/decode.h,
       internally locked: the one part of a container that changes after the parse). NULL for
       every other codec. */
    struct okp__chunk_cache *chunk_cache;
} okp__container;

/*
 * Parses the whole container. `limits` gives max_pixels (OKP_E_LIMIT for a larger raw image).
 * Returns OKP_OK, OKP_E_FORMAT (empty, not TIFF-based, broken IFD0), OKP_E_LIMIT or
 * OKP_E_NOMEM. A truncated file parses with OKP_OK and raw.truncated set. On failure the
 * container holds no allocations.
 */
int  okp__container_parse(okp__container *ct, const uint8_t *p, size_t n,
                          const okp_ctx_opts *limits, okp_err *err);
void okp__container_free(okp__container *ct);

/* The container of a file-backed image; NULL for synthetic images and NULL. For an image
 * opened from a proxy (proxy.c) a container that holds only what the colour of stage 7, the
 * white-balance picker and okp_params_default read: model, colour tags, orientation, camera
 * crop, size and flags (no TIFF structure, raw.ifd = -1). */
const okp__container *okp__image_container(const okp_image *img);
const okp__container *okp__proxy_container(const okp_image *img);

/* Query only for image defaults and proxy write, not on the metadata/import path. */
int okp__is_q2(const okp__container *ct);
int okp__q2_original(const okp__container *ct);
int okp__q2_monochrome(const okp__container *ct);

/* CFA colour (OKP__CFA_*) of stored raw pixel (x, y); OKP__CFA_OTHER without a pattern. */
int    okp__raw_cfa_color(const okp__raw *r, uint32_t x, uint32_t y);
/* The pattern black level at stored raw pixel (x, y), without the DNG deltas. */
double okp__raw_black_at(const okp__raw *r, uint32_t x, uint32_t y);
/* The 2 x 2 CFA at raw pixel (x, y) as a string such as "RGGB"; "" when not an RGB Bayer CFA. */
void   okp__raw_cfa_string(const okp__raw *r, uint32_t x, uint32_t y, char out[5]);

/* The camera-recorded crop as x, y, w, h fractions of the UPRIGHT image ({0, 0, 1, 1} when
 * none): "default_crop" of the metadata JSON and the image-default crop of the params. */
void okp__container_default_crop(const okp__container *ct, double out[4]);
/* The public metadata JSON (docs/PIPELINE.md section 8). */
int okp__container_meta_json(const okp__container *ct, okp_buf *out);
/* Everything the container holds, as JSON, for tests and debugging (not a contract). */
int okp__container_dump_json(const okp__container *ct, okp_buf *out);

/* Pixel size of a JPEG stream from its SOF marker. 0 on success. */
int okp__jpeg_size(const uint8_t *p, size_t n, uint32_t *w, uint32_t *h);

#endif /* OKP_CONTAINER_H */
