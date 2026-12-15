/*
 * okphoto.h - public C API of libokphoto (OKPhotos imaging core).
 *
 * CONTRACT FILE (PLAN.md 7.5). This header is the cgo boundary between the Go daemon
 * (internal/imaging) and the C core, and the only header okphotoctl needs. Change it only in a
 * commit whose subject starts with "contract:", and bump OKP_ABI_VERSION when a struct layout,
 * enum value or function signature changes.
 *
 * Companion documents: docs/PARAMS.md (develop parameters), docs/PIPELINE.md (stages, colour
 * spaces, geometry, metadata JSON, okphotoctl).
 *
 * General rules
 * -------------
 *  - C11. The library depends on libc, libm and pthreads only.
 *  - Every fallible function returns an okp_status value as int (OKP_OK == 0) and takes a
 *    trailing `okp_err *err`. `err` may be NULL. When it is not NULL it is always written:
 *    cleared on success, filled with the status and a message on failure.
 *    (PLAN.md 7.5 sketched some functions without the err parameter; it is on all of them so that
 *    no thread-local "last error" exists. A goroutine can move between OS threads between two cgo
 *    calls, so thread-local error state would be unusable from Go.)
 *  - Out parameters are written only on success, except okp_buf (see okp_buf).
 *  - Ownership: C allocates and frees everything it returns. A caller-provided pointer is never
 *    kept after the call returns, with one documented exception: okp_open_mem.
 *  - Lifetime: free in reverse order of creation. Every okp_base must be freed before the
 *    okp_image it was built from is closed; every okp_image must be closed before its okp_ctx is
 *    freed. okp_cancel objects are independent of all of them.
 *  - Threads: okp_ctx, okp_image and okp_base may be used from several threads at once for
 *    reading (meta, preview, params, base info, base build of different scales). At most ONE
 *    okp_render / okp_histogram call may run on a given okp_base at a time; the caller serialises
 *    them (the Go bridge holds a mutex per base). Different bases render in parallel freely.
 *  - Long calls take a `const okp_cancel *` (may be NULL). When cancellation is requested they
 *    return OKP_E_CANCELLED promptly (target: within 10 ms) and leave outputs unspecified.
 *  - Strings are NUL-terminated UTF-8. JSON written to an okp_buf is NUL-terminated as well (the
 *    terminator is not counted in `len`).
 *  - No function prints, exits, installs signal handlers or touches global state.
 */
#ifndef OKPHOTO_H
#define OKPHOTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------------------------ */
/* Version and capabilities                                                                   */
/* ------------------------------------------------------------------------------------------ */

#define OKP_VERSION_STRING "0.1.0-dev"
#define OKP_ABI_VERSION    3

/* Returns OKP_VERSION_STRING of the linked library. */
const char *okp_version(void);
/* Returns OKP_ABI_VERSION of the linked library. Callers compare it with the header's value. */
int okp_abi_version(void);

/*
 * Capability bits: which parts of the core are real rather than WP-00 stubs. A work package sets
 * its bit when it replaces the stub (each stub file defines one okp__cap_* function; see
 * core/src/okp_internal.h). The daemon reports them in GET /api/status.
 */
#define OKP_CAP_SYNTHETIC 0x0001u /* okp_open_synthetic and the test chart (always set)        */
#define OKP_CAP_PARAMS    0x0002u /* okp_params_* (always set; real since WP-00)               */
#define OKP_CAP_CONTAINER 0x0004u /* okp_open_path/mem, okp_meta_json, embedded preview (A1)   */
#define OKP_CAP_DECODE    0x0008u /* RAW decoders (A2)                                         */
#define OKP_CAP_PROFILES  0x0010u /* camera profiles and white balance maths (A3)              */
#define OKP_CAP_BASE      0x0020u /* real base builder: linearize, demosaic, colour (A4)       */
#define OKP_CAP_RENDER    0x0040u /* real okp_render / okp_histogram, stages 7-13 (A5)         */
#define OKP_CAP_SIMD      0x0080u /* thread pool and SIMD kernels (A6)                         */
#define OKP_CAP_GEOMETRY  0x0100u /* lens corrections and high quality resampling (A7)         */
#define OKP_CAP_JPEG      0x0200u /* okp_jpeg_encode (A8a)                                     */
#define OKP_CAP_EXPORT    0x0400u /* okp_export, ICC, EXIF, TIFF read and write (A8b)          */
uint32_t okp_capabilities(void);
/* Lower-case name of a single capability bit ("synthetic", "params", ...), or NULL. */
const char *okp_capability_name(uint32_t bit);

/* ------------------------------------------------------------------------------------------ */
/* Status codes and errors                                                                    */
/* ------------------------------------------------------------------------------------------ */

typedef enum okp_status {
    OKP_OK                = 0,
    OKP_E_INVALID         = 1,  /* invalid argument: NULL, out of range, unknown enum value      */
    OKP_E_NOMEM           = 2,  /* allocation failed                                             */
    OKP_E_IO              = 3,  /* open/read/mmap failed, or an okp_write_fn returned nonzero    */
    OKP_E_FORMAT          = 4,  /* not a recognised file, or structurally malformed              */
    OKP_E_UNSUPPORTED     = 5,  /* recognised, but this camera/compression/variant has no decoder */
    OKP_E_TRUNCATED       = 6,  /* header parses, but data runs past the end of the file         */
    OKP_E_LIMIT           = 7,  /* exceeds a limit of the context (file size, pixels, memory)    */
    OKP_E_PARAMS          = 8,  /* develop params JSON rejected; okp_err.field names the key     */
    OKP_E_NOT_FOUND       = 9,  /* the requested item does not exist (embedded preview, profile) */
    OKP_E_CANCELLED       = 10, /* the okp_cancel flag was raised                                */
    OKP_E_NOT_IMPLEMENTED = 11, /* a WP-00 stub: the owning work package has not landed          */
    OKP_E_INTERNAL        = 12  /* a bug in the library                                          */
} okp_status;

/*
 * Stable lower-case name of a status: "ok", "invalid", "nomem", "io", "format", "unsupported",
 * "truncated", "limit", "params", "not_found", "cancelled", "not_implemented", "internal".
 * Unknown values give "unknown". okphotoctl prints these names; the daemon maps them to API
 * error codes.
 */
const char *okp_status_name(int status);

#define OKP_ERR_FIELD_MAX 64
#define OKP_ERR_MSG_MAX   256

typedef struct okp_err {
    int  status;                   /* the okp_status the function returned                      */
    char field[OKP_ERR_FIELD_MAX]; /* OKP_E_PARAMS: dotted JSON path of the offending key, e.g.
                                      "wb.temp" or "hsl.s[3]"; empty string otherwise            */
    char msg[OKP_ERR_MSG_MAX];     /* human readable, English, no trailing newline              */
} okp_err;

/* ------------------------------------------------------------------------------------------ */
/* Byte buffers returned by the library                                                       */
/* ------------------------------------------------------------------------------------------ */

/*
 * A growable byte buffer owned by the library. Initialise with OKP_BUF_INIT (or zero it), pass it
 * to a function that fills it, read data[0..len), then call okp_buf_free. A function that takes
 * an okp_buf first resets its length to 0, so one buffer can be reused across calls; on failure
 * the contents are unspecified but the buffer is still valid and must still be freed.
 */
typedef struct okp_buf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} okp_buf;

#define OKP_BUF_INIT {NULL, 0, 0}

/* Releases the storage and resets the buffer to empty. Safe on a zeroed buffer and on NULL. */
void okp_buf_free(okp_buf *buf);

/* ------------------------------------------------------------------------------------------ */
/* Cancellation                                                                               */
/* ------------------------------------------------------------------------------------------ */

/*
 * A cancel flag shared between the thread that runs a long call and the thread that wants to
 * stop it. Allocate with okp_cancel_new (C memory, so Go can share it with a running call), raise
 * with okp_cancel_request from any thread, free after every call that was given the pointer has
 * returned. The field is accessed with atomic operations by the functions below; do not read or
 * write it directly.
 */
typedef struct okp_cancel {
    int32_t flag;
} okp_cancel;

okp_cancel *okp_cancel_new(void);              /* NULL on allocation failure                    */
void        okp_cancel_free(okp_cancel *c);    /* NULL is allowed                               */
void        okp_cancel_request(okp_cancel *c); /* thread safe; idempotent                       */
void        okp_cancel_reset(okp_cancel *c);   /* lower the flag for reuse                      */
int         okp_cancel_requested(const okp_cancel *c); /* 1 if raised; NULL gives 0             */

/* ------------------------------------------------------------------------------------------ */
/* Context                                                                                    */
/* ------------------------------------------------------------------------------------------ */

typedef struct okp_ctx   okp_ctx;   /* thread pool, profile table, limits            */
typedef struct okp_image okp_image; /* one opened file: metadata, lazily decoded CFA */
typedef struct okp_base  okp_base;  /* slider-independent linear image at one scale  */

#define OKP_CTX_NO_SIMD 0x0001u /* force the scalar reference kernels (tests, A6)              */
/* The environment variable OKPHOTOS_SIMD=scalar, read once per process, does the same for every
 * context. Since WP-A6 the SIMD kernels give the same bytes as the scalar ones on x86-64
 * (docs/PIPELINE.md section 7), so either switch changes speed only there. */

/* Zero in any field selects the default. A NULL opts pointer selects all defaults. */
typedef struct okp_ctx_opts {
    uint32_t threads;          /* worker threads; 0 = online CPUs, capped at 64                 */
    uint32_t flags;            /* OKP_CTX_*                                                     */
    uint64_t max_file_bytes;   /* inputs larger than this give OKP_E_LIMIT; 0 = 1 GiB           */
    uint64_t max_pixels;       /* raw pixel count limit; 0 = 200,000,000                        */
    uint64_t tile_cache_bytes; /* full-resolution tile cache per base; 0 = 512 MiB              */
} okp_ctx_opts;

/* Returns NULL only when memory is exhausted or opts holds an invalid value. */
okp_ctx *okp_ctx_new(const okp_ctx_opts *opts);
/* Frees the context. Every image opened from it must already be closed. NULL is allowed. */
void     okp_ctx_free(okp_ctx *ctx);

/* ------------------------------------------------------------------------------------------ */
/* Opening files                                                                              */
/* ------------------------------------------------------------------------------------------ */

/*
 * Opens a file by path. The file is mapped read-only (mmap) and must not change while it is open;
 * it is always an SSD copy (inbox or cache), never a file on a storage root (PLAN.md 2.2).
 * Opening parses the container and metadata only; pixel data is decoded lazily by okp_base_build.
 *
 * A truncated file (pixel data runs past the end) still opens with OKP_OK: its metadata and
 * embedded preview are usable, OKP_IMG_TRUNCATED is set and OKP_IMG_DEVELOPABLE is clear.
 * Errors: OKP_E_IO, OKP_E_FORMAT (not a TIFF-based RAW/TIFF, or broken structure),
 * OKP_E_LIMIT, OKP_E_NOMEM. Until WP-A1 lands: OKP_E_NOT_IMPLEMENTED.
 */
int okp_open_path(okp_ctx *ctx, const char *path, okp_image **out, okp_err *err);

/*
 * Same, over caller-owned memory. This is the one call where C keeps a caller pointer: `p` must
 * stay valid and unchanged until okp_close. Go code must therefore pass C-allocated memory, never
 * a Go slice. Used by tests and fuzz targets.
 */
int okp_open_mem(okp_ctx *ctx, const uint8_t *p, size_t n, okp_image **out, okp_err *err);

/*
 * Opens the built-in synthetic test chart as if it were a decoded photo of `width` x `height`
 * pixels (16..16384 each). The chart is a pure function of normalised position, so every scale
 * and size shows the same picture (docs/PIPELINE.md, "Synthetic chart"). It has no embedded
 * preview and no lens data. This call is permanent API: tests, benches and the UI use it.
 */
int okp_open_synthetic(okp_ctx *ctx, uint32_t width, uint32_t height, okp_image **out,
                       okp_err *err);

/* Closes an image. Every base built from it must already be freed. NULL is allowed. */
void okp_close(okp_image *img);

#define OKP_IMG_DEVELOPABLE     0x0001u /* okp_base_build can produce pixels                    */
#define OKP_IMG_TRUNCATED       0x0002u /* pixel data runs past the end of the file             */
#define OKP_IMG_HAS_PREVIEW     0x0004u /* okp_embedded_preview will succeed                    */
#define OKP_IMG_SYNTHETIC       0x0008u /* opened with okp_open_synthetic                       */
#define OKP_IMG_LENS_DISTORTION 0x0010u /* the file carries distortion correction data          */
#define OKP_IMG_LENS_VIGNETTE   0x0020u /* the file carries vignetting correction data          */
#define OKP_IMG_LENS_CA         0x0040u /* the file carries chromatic aberration data           */
#define OKP_IMG_PROXY           0x0080u /* opened with okp_open_proxy: one stored base, no RAW   */

typedef struct okp_image_info {
    uint32_t width;       /* full-resolution base size (scale 1): the active area after demosaic, */
    uint32_t height;      /*   in sensor orientation, before orientation, crop and rotation       */
    uint32_t orientation; /* EXIF orientation 1..8 as recorded (1 = upright)                     */
    uint32_t flags;       /* OKP_IMG_*                                                           */
} okp_image_info;

/* Cheap numeric summary of an open image. Errors: OKP_E_INVALID. */
int okp_image_get_info(const okp_image *img, okp_image_info *out, okp_err *err);

/*
 * Writes the metadata of the image as one JSON object: EXIF summary, geometry, profile id,
 * preview description, damage and capability flags. The shape is specified in docs/PIPELINE.md
 * ("Metadata JSON").
 */
int okp_meta_json(okp_image *img, okp_buf *out, okp_err *err);

/*
 * Returns the largest camera-embedded JPEG preview, zero copy: `*jpeg` points into the mapped
 * file and stays valid until okp_close. Errors: OKP_E_NOT_FOUND when the file has none,
 * OKP_E_TRUNCATED when the preview itself is cut off.
 */
int okp_embedded_preview(okp_image *img, const uint8_t **jpeg, size_t *len, okp_err *err);

/* ------------------------------------------------------------------------------------------ */
/* Develop parameters (docs/PARAMS.md)                                                        */
/* ------------------------------------------------------------------------------------------ */

#define OKP_PARAMS_VERSION    1
#define OKP_HSL_BANDS         8    /* red, orange, yellow, green, aqua, blue, purple, magenta    */
#define OKP_CURVE_MAX_POINTS  16
#define OKP_PROFILE_ID_MAX    32   /* including the terminating NUL                              */
#define OKP_MAX_LAYERS        8    /* maximum brush adjustment layers per document               */
#define OKP_LAYER_NAME_MAX    64   /* 1..63 UTF-8 bytes plus terminating NUL                     */
#define OKP_MAX_STROKES       256  /* maximum total brush strokes across all layers              */
#define OKP_MAX_STROKE_POINTS 8192 /* maximum total stroke points across all layers              */

typedef enum okp_look {
    OKP_LOOK_STANDARD = 0, /* profile base curve                              */
    OKP_LOOK_NEUTRAL  = 1, /* flatter base curve                              */
    OKP_LOOK_LINEAR   = 2  /* no base curve: scene-linear to the output transform */
} okp_look;

typedef enum okp_wb_mode {
    OKP_WB_AS_SHOT     = 0, /* the camera's recorded white balance             */
    OKP_WB_AUTO        = 1, /* estimated from the image                        */
    OKP_WB_CUSTOM      = 2, /* wb_temp and wb_tint                             */
    OKP_WB_DAYLIGHT    = 3, /* presets: fixed temp/tint pairs, docs/PARAMS.md  */
    OKP_WB_CLOUDY      = 4,
    OKP_WB_SHADE       = 5,
    OKP_WB_TUNGSTEN    = 6,
    OKP_WB_FLUORESCENT = 7,
    OKP_WB_FLASH       = 8
} okp_wb_mode;

/* A tone curve as control points, x strictly increasing. n == 0 means identity. */
typedef struct okp_curve {
    uint32_t n;                           /* 0, or 2..OKP_CURVE_MAX_POINTS */
    float    pt[OKP_CURVE_MAX_POINTS][2]; /* [i][0] = x, [i][1] = y, both in 0..1 */
} okp_curve;

/* Local adjustments of one brush layer: sparse subset of v1 keys (docs/PARAMS.md). */
typedef struct okp_layer_adjustments {
    uint32_t  wb_mode;                    /* okp_wb_mode; OKP_WB_AS_SHOT = inherit (no-op)       */
    float     wb_temp;                    /* Kelvin; meaningful only with OKP_WB_CUSTOM          */
    float     wb_tint;                    /* -150..150; reset to 5500 / 0 outside custom         */
    float     exposure;                   /* EV, -5..5                                           */
    float     contrast, highlights, shadows, whites, blacks; /* -100..100                        */
    okp_curve curve_rgb, curve_r, curve_g, curve_b;
    float     texture, clarity, dehaze;   /* -100..100                                           */
    float     vibrance, saturation;       /* -100..100                                           */
    float     hsl_h[OKP_HSL_BANDS];       /* -100..100 per band                                  */
    float     hsl_s[OKP_HSL_BANDS];
    float     hsl_l[OKP_HSL_BANDS];
} okp_layer_adjustments;

/* One paint or erase stroke in uncropped upright normalised space (0..1). */
typedef struct okp_stroke {
    uint8_t  erase;       /* 0 = paint (max), 1 = erase (multiply by 1 - alpha)                  */
    float    size;        /* diameter as fraction of shorter uncropped upright side, 0.001..1    */
    float    feather;     /* fractional soft outer band, 0..1 (smoothstep)                       */
    uint32_t point_start; /* first index in okp_params.stroke_points                             */
    uint32_t point_count; /* number of points in this stroke (>= 1)                              */
} okp_stroke;

/* One brush adjustment layer (bottom-first in okp_params.layers). */
typedef struct okp_layer {
    char                  name[OKP_LAYER_NAME_MAX]; /* 1..63 UTF-8 bytes, NUL-terminated         */
    uint8_t               visible;                  /* 0 or 1                                    */
    okp_layer_adjustments adj;                      /* local adjustments                         */
    uint32_t              stroke_start;             /* first index in okp_params.strokes         */
    uint32_t              stroke_count;             /* number of strokes in this layer           */
} okp_layer;

/*
 * Parsed develop parameters, version 1. Plain data: copy it freely, no pointers inside. Produce
 * it with okp_params_init or okp_params_parse; ranges and semantics are in docs/PARAMS.md.
 * Note: because the stroke point pool is stored inline as POD (~76 KB), allocate okp_params on
 * the heap rather than on the stack of a small thread.
 */
typedef struct okp_params {
    uint32_t version;                     /* OKP_PARAMS_VERSION                                  */
    char     profile[OKP_PROFILE_ID_MAX]; /* "auto" or a profile id                              */
    uint32_t look;                        /* okp_look                                            */
    uint32_t wb_mode;                     /* okp_wb_mode                                         */
    float    wb_temp;                     /* Kelvin; meaningful only with OKP_WB_CUSTOM, the     */
    float    wb_tint;                     /*   parser resets both to 5500 / 0 in every other mode */
    float    exposure;                    /* EV                                                  */
    float    contrast, highlights, shadows, whites, blacks; /* -100..100                         */
    okp_curve curve_rgb, curve_r, curve_g, curve_b;
    float    texture, clarity, dehaze;    /* -100..100                                           */
    float    vibrance, saturation;        /* -100..100                                           */
    float    hsl_h[OKP_HSL_BANDS];        /* -100..100 per band                                  */
    float    hsl_s[OKP_HSL_BANDS];
    float    hsl_l[OKP_HSL_BANDS];
    float    crop_x, crop_y, crop_w, crop_h; /* normalised rectangle in the upright image        */
    float    crop_angle;                  /* degrees, -45..45                                    */
    int32_t  rotate;                      /* 0, 90, 180 or 270, clockwise                        */
    uint8_t  flip_h;                      /* 0 or 1                                              */
    uint8_t  lens_distortion, lens_vignette, lens_ca; /* 0 or 1                                  */
    float    sharpen_amount;              /* 0..150                                              */
    float    sharpen_radius;              /* 0.5..3.0 pixels                                     */
    uint32_t   layer_count;               /* 0..OKP_MAX_LAYERS                                   */
    uint32_t   stroke_count;              /* 0..OKP_MAX_STROKES total across all layers          */
    uint32_t   point_count;               /* 0..OKP_MAX_STROKE_POINTS total across all strokes   */
    okp_layer  layers[OKP_MAX_LAYERS];
    okp_stroke strokes[OKP_MAX_STROKES];
    float      stroke_points[OKP_MAX_STROKE_POINTS][2]; /* [i][0] = x, [i][1] = y in 0..1        */
} okp_params;

/* Fills *p with the generic defaults of docs/PARAMS.md. */
void okp_params_init(okp_params *p);

/*
 * Writes the default parameters for an image as a full JSON object (every key present). `img`
 * may be NULL for the generic defaults. With an image the result can differ from the generic
 * defaults for a camera crop and for Leica Q2 previews (camera JPEG or monochrome RAW
 * fallback). Lens switches stay on; a switch whose data the file does not carry is
 * a no-op (see OKP_IMG_LENS_*).
 */
int okp_params_default(okp_image *img, okp_buf *json_out, okp_err *err);

/*
 * Parses and validates a params JSON document of `n` bytes (need not be NUL-terminated). Missing
 * keys take the generic defaults. Unknown keys, wrong types and out-of-range values are rejected
 * with OKP_E_PARAMS and err->field set. The result is normalised (docs/PARAMS.md section 5): an
 * identity curve becomes "no curve", wb temp/tint are dropped unless the mode is custom.
 * On failure *out is not touched. Never reads past json[n-1]; fuzzed.
 */
int okp_params_parse(const char *json, size_t n, okp_params *out, okp_err *err);

#define OKP_PARAMS_JSON_FULL 0x0001u /* write every key instead of omitting generic defaults    */

/*
 * Serialises parameters to canonical JSON: fixed key order, no whitespace, and (without
 * OKP_PARAMS_JSON_FULL) keys whose value equals the generic default are omitted; "v" is always
 * written. parse(json(p)) == p for every p that came from okp_params_init or okp_params_parse.
 * The catalog and sidecars store this form.
 */
int okp_params_json(const okp_params *p, uint32_t flags, okp_buf *out, okp_err *err);

/* ------------------------------------------------------------------------------------------ */
/* Base image                                                                                 */
/* ------------------------------------------------------------------------------------------ */

/* Lens corrections applied while building a base (pipeline stage 5). */
#define OKP_LENS_DISTORTION 0x0001u
#define OKP_LENS_VIGNETTE   0x0002u
#define OKP_LENS_CA         0x0004u
#define OKP_LENS_ALL        0x0007u
/* Alternative to RAW lens flags: a camera JPEG already has its lens corrections. */
#define OKP_BASE_CAMERA_JPEG 0x0100u

/*
 * OKP_BASE_CAMERA_JPEG for leica-original, otherwise the OKP_LENS_* flags. Lens corrections
 * are the one part of the params that belongs to the base, not to the render: build the base
 * with okp_params_lens_flags(params), and rebuild it when the value changes.
 */
uint32_t okp_params_lens_flags(const okp_params *params);

/*
 * Builds the slider-independent base image (pipeline stages 1-6) at `scale` 1, 2, 4 or 8: the
 * linear, scene-referred image in the working space, in sensor orientation, with the lens
 * corrections named by `lens` (OKP_LENS_* flags) applied, or with OKP_BASE_CAMERA_JPEG
 * the full-frame Leica Q2 JPEG instead. A flag for a correction the file has
 * no data for is a no-op (see OKP_IMG_LENS_*). The size is (info.width / scale,
 * info.height / scale), rounded down, at least 1 x 1.
 * Scale 1 is tile based and decoded on demand; the other scales are held whole.
 * Errors: OKP_E_INVALID (bad scale or unknown lens flag), OKP_E_UNSUPPORTED or OKP_E_TRUNCATED
 * (image is not developable), OKP_E_FORMAT (black, white or white-balance levels or an image
 * area that make no picture; raw data that does not match its strip table), OKP_E_CANCELLED,
 * OKP_E_NOMEM, OKP_E_LIMIT.
 * Real since WP-A4 for RAW files (docs/PIPELINE.md section 17): scales 2, 4 and 8 decode and
 * develop the whole picture in this call, on the context's threads. Scale 1 of a file returns
 * at once: tiles are developed when okp_render first needs them and kept in a cache bounded by
 * okp_ctx_opts.tile_cache_bytes, so a decoder error of a scale-1 base surfaces from okp_render.
 * The lens flags are recorded in the base and applied by it (docs/PIPELINE.md section 18):
 * distortion and lateral chromatic aberration as one resampling in stage 5, vignetting gains
 * in stages 3 and 5. A flag for a correction the file carries no data for changes nothing.
 */
int okp_base_build(okp_image *img, int scale /* 1,2,4,8 */, uint32_t lens,
                   const okp_cancel *cancel, okp_base **out, okp_err *err);

/* Frees a base. No render may be running on it. NULL is allowed. */
void okp_base_free(okp_base *base);

typedef struct okp_base_info {
    uint32_t width, height;           /* pixels of this base, sensor orientation                 */
    uint32_t full_width, full_height; /* the image's scale-1 size (okp_image_info)                */
    uint32_t scale;                   /* 1, 2, 4 or 8                                            */
    uint32_t orientation;             /* EXIF orientation 1..8                                   */
    uint32_t lens;                    /* OKP_LENS_* flags the base was built with                */
} okp_base_info;

int okp_base_get_info(const okp_base *base, okp_base_info *out, okp_err *err);

/* ------------------------------------------------------------------------------------------ */
/* Rendering                                                                                  */
/* ------------------------------------------------------------------------------------------ */

typedef enum okp_pixfmt {
    OKP_PIX_RGBA8  = 1, /* 4 bytes per pixel, R G B A, A = 255                                   */
    OKP_PIX_RGB8   = 2, /* 3 bytes per pixel                                                     */
    OKP_PIX_RGBA16 = 3, /* 8 bytes per pixel, native-endian uint16 samples, A = 65535            */
    OKP_PIX_RGB16  = 4  /* 6 bytes per pixel, native-endian uint16 samples                       */
} okp_pixfmt;

/* Bytes per pixel of a format, or 0 for an unknown value. */
size_t okp_pixfmt_bytes(okp_pixfmt fmt);

typedef enum okp_colorspace {
    OKP_CS_SRGB       = 0, /* sRGB primaries, D65, sRGB transfer curve (v1)                      */
    OKP_CS_DISPLAY_P3 = 1  /* reserved; gives OKP_E_UNSUPPORTED until it is implemented          */
} okp_colorspace;

#define OKP_VIEW_NO_CROP 0x0001u /* ignore params crop rectangle and crop angle (crop tool)      */
#define OKP_MAX_OUT_DIM  16384u

/*
 * What to render: a rectangle of the DEVELOPED image and the pixel size to resample it to.
 *
 * The developed image is what the user sees: the base with EXIF orientation applied, then the
 * params crop (rectangle and angle), then params rotate, then params flip_h (docs/PIPELINE.md,
 * "Geometry"). x, y, w, h are in normalised coordinates of that image: origin top-left, the
 * whole image is {0, 0, 1, 1}. Requirements: w > 0, h > 0, 0 <= x, 0 <= y, x + w <= 1,
 * y + h <= 1 (a tolerance of 1e-6 is clamped), 1 <= out_w, out_h <= OKP_MAX_OUT_DIM.
 * The rectangle is resampled to exactly out_w x out_h; keeping the aspect ratio is the caller's
 * job (use okp_render_size).
 */
typedef struct okp_view {
    double   x, y, w, h;
    uint32_t out_w, out_h;
    uint32_t flags;      /* OKP_VIEW_*      */
    uint32_t colorspace; /* okp_colorspace */
} okp_view;

/*
 * Size in pixels of the developed image at this base's scale for the given params: the crop
 * rectangle applied to the upright base, rounded to nearest, at least 1 x 1, with width and
 * height swapped when rotate is 90 or 270. `view_flags` takes OKP_VIEW_NO_CROP. The full view
 * at 1:1 for this base is {0,0,1,1} with out_w = *w, out_h = *h.
 */
int okp_render_size(const okp_base *base, const okp_params *params, uint32_t view_flags,
                    uint32_t *w, uint32_t *h, okp_err *err);

/*
 * Renders pipeline stages 7-13 for one view into `dst`, which the caller provides:
 * The lens switches of `params` are not consulted here; they were fixed when the base was built.
 * at least stride * view->out_h bytes, stride >= out_w * okp_pixfmt_bytes(fmt). Rows are written
 * top-down; bytes of a row beyond out_w pixels are not touched. Any alignment is accepted; a
 * 64-byte aligned buffer from okp_pixels_alloc is fastest. `dst` is not kept.
 * Errors: OKP_E_INVALID, OKP_E_UNSUPPORTED (colour space), OKP_E_CANCELLED, OKP_E_NOMEM, and
 * for a scale-1 base of a file OKP_E_FORMAT (the tiles under the view are decoded by this
 * call, see okp_base_build).
 * Real since WP-A5: every develop parameter except the lens switches and `sharpen`
 * (docs/PIPELINE.md section 16; `profile` and the camera-based white balance since WP-A3);
 * on every base, tile based ones included, since WP-A4. `sharpen` is stage 14, which only
 * okp_export applies: no view shows it (docs/PIPELINE.md decision 29).
 * 8-bit formats are dithered; 16-bit formats are not.
 */
int okp_render(okp_base *base, const okp_params *params, const okp_view *view, okp_pixfmt fmt,
               uint8_t *dst, size_t stride, const okp_cancel *cancel, okp_err *err);

/*
 * Histogram of the developed image (whole image, crop applied) after the output transform, as
 * 8-bit sRGB values: hist[0] = R, hist[1] = G, hist[2] = B, hist[3] = luma
 * (round(0.2126 R + 0.7152 G + 0.0722 B) of the encoded values). It is computed on a reduced
 * copy (long edge at most 1024 pixels), so the four rows each sum to the number of sampled
 * pixels, not to the image's pixel count. Bins 0 and 255 show clipping.
 */
int okp_histogram(okp_base *base, const okp_params *params, uint32_t hist[4][256], okp_err *err);

/* Outcome of the white-balance picker (okp_wb_pick.status). */
typedef enum okp_wb_pick_status {
    OKP_WB_PICK_OK       = 0, /* temp and tint are valid                                       */
    OKP_WB_PICK_CLIPPED  = 1, /* a channel of a sampled pixel is at or near the clip level     */
    OKP_WB_PICK_TOO_DARK = 2  /* too little light in some channel to measure (or outside the
                                 base: a point the crop angle shows as black)                  */
} okp_wb_pick_status;

#define OKP_WB_PICK_SIZE 5 /* the sample is OKP_WB_PICK_SIZE x OKP_WB_PICK_SIZE base pixels    */

typedef struct okp_wb_pick {
    uint32_t status; /* okp_wb_pick_status                                                     */
    float    temp;   /* OKP_WB_PICK_OK: the light, Kelvin, clamped to 2000..50000; 0 otherwise */
    float    tint;   /* OKP_WB_PICK_OK: clamped to -150..150; 0 otherwise                       */
} okp_wb_pick;

/*
 * The white-balance picker: the light (temp, tint) that makes the picture neutral at the point
 * (x, y) of the developed image, i.e. the values that, sent back as wb mode "custom", render
 * the sampled patch with R = G = B (docs/PIPELINE.md section 16.10).
 *
 * (x, y) are normalised coordinates of the developed image, as okp_view: 0..1 each (a tolerance
 * of 1e-6 is clamped), mapped to the base with the geometry of `params` (orientation, crop,
 * rotate, flip_h) and `view_flags` (OKP_VIEW_NO_CROP), exactly as okp_render maps them. The
 * sample is the mean of the OKP_WB_PICK_SIZE x OKP_WB_PICK_SIZE base pixels centred on the base
 * pixel under the point, clipped to the base at its edges; it is read before stage 7, so the
 * params' own white balance, exposure and every later stage play no part. Of the params only
 * the geometry and `profile` are used: the light is expressed with the profile maths that
 * stage 7 would apply for that `profile` (an id that names no profile counts as "auto").
 *
 * Status: OKP_OK with out->status OKP_WB_PICK_OK, _CLIPPED or _TOO_DARK. The returned temp and
 * tint are float32 values within the docs/PARAMS.md ranges (a sample whose light lies outside
 * them comes back clamped, and is then only as neutral as the clamped light makes it).
 * Errors: OKP_E_INVALID (NULL, x or y not finite or outside 0..1, unknown view flag, geometry
 * out of range), and for a scale-1 base of a file OKP_E_FORMAT (the tiles under the sample
 * are decoded by this call when they are not resident, see okp_base_build).
 * Counts as a render for the one-render-per-base rule.
 */
int okp_base_wb_pick(okp_base *base, const okp_params *params, double x, double y,
                     uint32_t view_flags, okp_wb_pick *out, okp_err *err);

/* 64-byte aligned pixel storage for render targets. NULL on failure. Free with okp_pixels_free. */
uint8_t *okp_pixels_alloc(size_t bytes);
void     okp_pixels_free(uint8_t *p); /* NULL is allowed */

/* ------------------------------------------------------------------------------------------ */
/* Proxies (WP-E3; the .okpx format is docs/PIPELINE.md section 20)                           */
/* ------------------------------------------------------------------------------------------ */

/*
 * A proxy is one preview base (scale 2, 4 or 8) of a RAW file, saved with everything a render
 * needs except the RAW: the camera profile identity and colour data, the as-shot white
 * balance, orientation, camera defaults, the lens data flags, the full-resolution size and the
 * metadata JSON. An image opened from a proxy renders, makes histograms and picks white
 * balance exactly as the file it came from at that scale and with those lens corrections:
 * the bytes are the same (tested).
 *
 * The key of a proxy (docs/PIPELINE.md 18.5) is the original's content hash, the scale and the
 * lens flags masked with the file's lens data; the core's version is checked on open.
 */
typedef struct okp_proxy_key {
    uint8_t  sha256[32]; /* SHA-256 of the original file, as the caller computed it           */
    uint32_t scale;      /* 2, 4 or 8                                                         */
    uint32_t lens;       /* OKP_LENS_* the base was built with, masked with the file's data    */
} okp_proxy_key;

/*
 * Writes the .okpx file of a preview base of a file-backed image to `write` (in order, in
 * chunks of up to 1 MiB). `sha256` is the original's content hash, stored as the key. The
 * base is only read: unlike a render this may run while another thread renders from the same
 * base (preview bases do not change after okp_base_build).
 * Errors: OKP_E_INVALID (NULL, a scale-1 or synthetic base, an image opened from a proxy),
 * OKP_E_IO (write returned nonzero), OKP_E_CANCELLED, OKP_E_NOMEM.
 */
typedef int (*okp_write_fn)(void *user, const uint8_t *data, size_t len); /* as below (C11 allows
                                                                            the repetition) */
int okp_proxy_write(okp_base *base, const uint8_t sha256[32], okp_write_fn write, void *user,
                    const okp_cancel *cancel, okp_err *err);

/*
 * Opens a .okpx file as an image (mapped read-only, as okp_open_path; okp_open_proxy_mem is
 * the same over caller memory, which must stay valid until okp_close). The whole file is
 * checked before this returns: a file that is cut off, altered (checksum) or malformed is
 * rejected, so an image that opens always renders what was saved. When `want` is not NULL the
 * key must equal it. The image has OKP_IMG_PROXY and OKP_IMG_DEVELOPABLE set, the original's
 * size, orientation and OKP_IMG_LENS_* flags, no embedded preview; okp_meta_json and
 * okp_params_default answer as for the original. okp_base_build on it succeeds only for the
 * stored scale with lens flags that mask to the stored ones (OKP_E_NOT_FOUND otherwise), and
 * copies the stored pixels.
 * Errors: OKP_E_IO, OKP_E_FORMAT (not a proxy, damaged, checksum mismatch), OKP_E_TRUNCATED,
 * OKP_E_UNSUPPORTED (another format version, or written by another core version or base
 * revision: the pixels may differ), OKP_E_NOT_FOUND (the key differs from `want`),
 * OKP_E_LIMIT, OKP_E_NOMEM.
 */
int okp_open_proxy(okp_ctx *ctx, const char *path, const okp_proxy_key *want, okp_image **out,
                   okp_err *err);
int okp_open_proxy_mem(okp_ctx *ctx, const uint8_t *p, size_t n, const okp_proxy_key *want,
                       okp_image **out, okp_err *err);

/* The key of an image opened from a proxy. Errors: OKP_E_INVALID (NULL, not a proxy). */
int okp_proxy_get_key(const okp_image *img, okp_proxy_key *out, okp_err *err);

/* ------------------------------------------------------------------------------------------ */
/* JPEG decoding (import renditions)                                                          */
/* ------------------------------------------------------------------------------------------ */

typedef struct okp_jpeg_info {
    uint32_t width, height; /* the frame, in pixels, as stored (no EXIF orientation applied)   */
    uint32_t components;    /* 1 = greyscale, 3 = Y'CbCr                                       */
    uint32_t h_samp;        /* luma sampling factors relative to chroma: 1 x 1 is 4:4:4,       */
    uint32_t v_samp;        /*   2 x 1 is 4:2:2, 2 x 2 is 4:2:0 (1 x 1 for greyscale)          */
    uint32_t restart;       /* restart interval in MCUs, 0 = none                              */
} okp_jpeg_info;

/*
 * Reads the headers of a JPEG stream (a camera-embedded preview or a JPEG file) up to its
 * first scan and says whether okp_jpeg_decode can decode it. Nothing is kept.
 * Decodable: baseline and extended sequential DCT (SOF0, SOF1), 8 bits per sample, Huffman
 * coded, greyscale or Y'CbCr in one interleaved scan, any restart interval.
 * Errors: OKP_E_INVALID (NULL), OKP_E_FORMAT (not a JPEG, or malformed headers),
 * OKP_E_TRUNCATED (the input ends inside the headers), OKP_E_UNSUPPORTED (a JPEG this decoder
 * does not decode: progressive, lossless, arithmetic coded, 12-bit, CMYK or RGB components,
 * several scans; the message names the reason), OKP_E_LIMIT (more than 200,000,000 pixels).
 */
int okp_jpeg_read_info(const uint8_t *jpeg, size_t len, okp_jpeg_info *out, okp_err *err);

/*
 * Decodes a JPEG stream at 1/scale of its size (scale 1, 2, 4 or 8), scaling in the DCT
 * domain: a reduced decode never builds the full-size picture and costs little more than
 * reading the entropy-coded data. The picture is
 *     (info.width + scale - 1) / scale  by  (info.height + scale - 1) / scale
 * pixels, written to `dst` as OKP_PIX_RGBA8 (alpha 255) or OKP_PIX_RGB8, sRGB-encoded values
 * as stored (JFIF Y'CbCr to R'G'B'; no colour management, no EXIF orientation). The caller
 * provides `dst`: at least stride * (rows - 1) + pixels-per-row * okp_pixfmt_bytes(fmt)
 * bytes, stride >= that row size; bytes of a row beyond the picture are not touched; `dst` is
 * not kept. Runs on the calling thread; several calls may run at the same time. `cancel` may
 * be NULL (checked between rows of blocks).
 * Errors: those of okp_jpeg_read_info, and OKP_E_INVALID (scale, format, stride),
 * OKP_E_TRUNCATED (the entropy-coded data ends before the last block), OKP_E_FORMAT (damaged
 * data), OKP_E_NOMEM, OKP_E_CANCELLED. On an error the contents of `dst` are unspecified: no
 * partial picture is returned.
 */
int okp_jpeg_decode(const uint8_t *jpeg, size_t len, int scale /* 1,2,4,8 */, okp_pixfmt fmt,
                    uint8_t *dst, size_t stride, const okp_cancel *cancel, okp_err *err);

/* ------------------------------------------------------------------------------------------ */
/* Encoding and export                                                                        */
/* ------------------------------------------------------------------------------------------ */

/*
 * Output sink. Called from the calling thread, in order, with consecutive chunks of the output
 * file. Return 0 to continue; any other value stops the encoder, which then returns OKP_E_IO.
 * `data` is valid only during the call.
 */
typedef int (*okp_write_fn)(void *user, const uint8_t *data, size_t len);

/* A read-only view of pixels owned by the caller. */
typedef struct okp_pixels {
    const uint8_t *data;
    uint32_t       width, height;
    size_t         stride;     /* bytes per row, >= width * okp_pixfmt_bytes(fmt) */
    uint32_t       fmt;        /* okp_pixfmt                                      */
    uint32_t       colorspace; /* okp_colorspace of the samples                   */
} okp_pixels;

typedef enum okp_subsampling {
    OKP_SS_AUTO = 0, /* 4:4:4 at quality >= 90, else 4:2:0 */
    OKP_SS_444  = 1,
    OKP_SS_420  = 2
} okp_subsampling;

#define OKP_JPEG_FAST_HUFFMAN 0x0001u /* standard tables instead of optimised ones (faster)    */

/* NULL selects all defaults. */
typedef struct okp_jpeg_opts {
    int32_t        quality;     /* 1..100; 0 = 90                                              */
    uint32_t       subsampling; /* okp_subsampling                                             */
    uint32_t       flags;       /* OKP_JPEG_*                                                  */
    const uint8_t *icc;         /* optional ICC profile, written as APP2; NULL = none          */
    size_t         icc_len;
    const uint8_t *exif;        /* optional EXIF payload: the TIFF structure without the
                                   "Exif\0\0" prefix, written as APP1; NULL = none             */
    size_t         exif_len;
    const okp_cancel *cancel;   /* may be NULL                                                 */
} okp_jpeg_opts;

/*
 * Encodes baseline JPEG from OKP_PIX_RGB8 or OKP_PIX_RGBA8 pixels (alpha ignored). Other formats
 * give OKP_E_INVALID. The output decodes in Go image/jpeg and in browsers.
 * WP-00 stub: OKP_E_NOT_IMPLEMENTED (WP-A8a).
 */
int okp_jpeg_encode(const okp_pixels *px, const okp_jpeg_opts *opts, okp_write_fn write,
                    void *user, okp_err *err);

typedef enum okp_export_format {
    OKP_EXPORT_JPEG   = 1,
    OKP_EXPORT_TIFF8  = 2, /* 8-bit RGB, uncompressed  */
    OKP_EXPORT_TIFF16 = 3  /* 16-bit RGB, uncompressed */
} okp_export_format;

#define OKP_EXPORT_NO_EXIF    0x0001u /* write no EXIF block                                   */
#define OKP_EXPORT_NO_GPS     0x0002u /* keep EXIF but drop the GPS IFD                        */
#define OKP_EXPORT_NO_ICC     0x0004u /* do not embed the ICC profile                          */
#define OKP_EXPORT_NO_SHARPEN 0x0008u /* skip output sharpening (params sharpen)               */

#define OKP_EXPORT_NO_GPU     0x0010u /* force CPU processing for this export only              */

typedef struct okp_export_opts {
    uint32_t format;           /* okp_export_format (required)                                */
    uint32_t max_width;        /* fit inside max_width x max_height, never upscaling;         */
    uint32_t max_height;       /*   0 = no limit on that axis                                 */
    int32_t  jpeg_quality;     /* 1..100; 0 = 90                                              */
    uint32_t jpeg_subsampling; /* okp_subsampling                                             */
    uint32_t colorspace;       /* okp_colorspace                                              */
    uint32_t flags;            /* OKP_EXPORT_*                                                */
    const okp_cancel *cancel;  /* may be NULL                                                 */
} okp_export_opts;

/*
 * Full-resolution develop and encode (stages 1-14) of an image with the given params, streamed
 * to `write` in order (docs/PIPELINE.md section 19). Uses tiles internally; never holds the
 * whole float image. The pixels are those okp_render gives for the whole developed image at
 * 1:1 from the scale-1 base (16-bit: exactly; 8-bit: to the dither), reduced with Lanczos-3 in
 * linear light when max_width / max_height ask for a smaller size (never enlarged), then output
 * sharpened with params `sharpen` unless OKP_EXPORT_NO_SHARPEN. JPEG and TIFF carry an sRGB ICC
 * profile (unless OKP_EXPORT_NO_ICC) and the source's EXIF with orientation 1 (unless
 * OKP_EXPORT_NO_EXIF; GPS unless OKP_EXPORT_NO_GPS). A plain TIFF image (format "tiff") is
 * written as stored: orientation applied, colour converted from its ICC profile, only `sharpen`
 * of the params used; this is how scans get previews. Runs on the context's threads; checks
 * opts->cancel between batches of rows.
 * Errors: OKP_E_INVALID (NULL, unknown format, flag, subsampling or colour space value, quality
 * outside 0..100, geometry out of range), OKP_E_PARAMS (sharpen out of range), OKP_E_UNSUPPORTED
 * (Display P3; an image that cannot be developed; a TIFF variant the reader does not read),
 * OKP_E_TRUNCATED, OKP_E_FORMAT, OKP_E_LIMIT, OKP_E_NOMEM, OKP_E_IO (`write` returned nonzero),
 * OKP_E_CANCELLED. On error the bytes written so far are not a valid file.
 */
int okp_export(okp_image *img, const okp_params *params, const okp_export_opts *opts,
               okp_write_fn write, void *user, okp_err *err);

/* Probe the optional backend on demand. Availability does not imply that a given
 * photo is eligible. The reporting variant returns the number of tiles actually
 * accelerated on success (zero for CPU-only), without changing okp_export_opts. */
int okp_export_gpu_available(void);
int okp_export_report(okp_image *img, const okp_params *params, const okp_export_opts *opts,
                      okp_write_fn write, void *user, uint32_t *gpu_tiles, okp_err *err);

#ifdef __cplusplus
}
#endif

#endif /* OKPHOTO_H */
