/*
 * base.h - the base image of a RAW file: pipeline stages 2, 3, 4 and 6, the slots of stage 5,
 * the preview builder and the scale-1 tile cache (WP-A4). docs/PIPELINE.md sections 3 to 5.
 *
 * Internal to libokphoto. Stage 1 is decode/decode.h (WP-A2); the levels, the as-shot white
 * balance and the stage 6 matrix come from profile/profile.h (WP-A3); stages 7-13 read the
 * result through okp_base (pipeline/stages.h, WP-A5).
 *
 * WHAT RUNS, IN ORDER, FOR ANY RECTANGLE OF THE BASE (okp__develop_rect)
 *
 *   1  decode      okp__decode_region: the stored CFA of the rectangle plus a margin, uint16
 *   2  linearize   okp__k_linearize: LinearizationTable, black subtract, white normalise.
 *                  Float32 from here on; 1.0 is the white level, values below black stay
 *                  negative (clipping them would bias the mean of the shadows).
 *   3  pre-gain    (slot: DNG GainMap, WP-A7) then okp__k_pregain: as-shot white balance and
 *                  the highlight rule (below).
 *   4  demosaic    scale 1: the okp__k_rcd_* kernels (ratio-corrected directional, rcd.c;
 *                  okp__k_mhc, Malvar-He-Cutler, stays as the compare path: OKP__DEMOSAIC_MHC);
 *                  scales 2, 4, 8: okp__k_bin2 (2 x 2 binning), then okp__k_box2 once or twice
 *                  (box reduction).
 *   5  lens        (slot: distortion and CA warp, vignetting gain, WP-A7; identity today)
 *   6  colour      okp__k_cam_to_work: white-balanced camera RGB -> linear Rec.2020 (D65).
 *
 * Every kernel is a scalar reference: one row (or one row triple / quintuple) in, one row out,
 * `restrict` pointers, no allocation, no state. WP-A6 replaces them one at a time behind the
 * same signatures; the driver (develop.c), the tile cache and the tests stay.
 *
 * WHAT THE BASE COVERS
 *
 * The scale-1 base is okp__container.img_rect: the DNG default crop (DefaultCropOrigin / Size,
 * which the Sony raw IFD carries too), clipped to the active area. Nothing is hard-coded per
 * model. A camera-recorded crop inside it (Leica Q2 crop modes, the Sony in-camera crop of the
 * A7 IV) is a default CROP of the develop params (WP-A7), never a crop of the base.
 * Stages 3 and 4 look up to eleven photosites past the edge of that rectangle (three with
 * Malvar-He-Cutler, one at the preview scales). Inside the valid
 * CFA (the active area) they read the real photosites; past it the CFA is mirrored about its
 * last row or column, which keeps the Bayer phase (okp__mirror_index). The result at a pixel
 * therefore never depends on which rectangle it was computed in: tiles are bit-identical to a
 * whole-image build (core/tests/test_base.c).
 *
 * SCALES (docs/PIPELINE.md section 5)
 *
 * Scale s in {2, 4, 8}: base pixel (i, j) is the s x s block of photosites whose top-left
 * corner is (s i, s j) of the scale-1 base. Scale 2 is plain 2 x 2 binning: the red site, the
 * mean of the two green sites and the blue site of one Bayer quad. Scale 4 is the 2 x 2 box
 * reduction of that image and scale 8 the 2 x 2 box reduction of scale 4, in camera space,
 * before stage 6. The size is (W / s, H / s) rounded down, so up to s - 1 columns and rows at
 * the right and bottom edge are not shown.
 *
 * THE HIGHLIGHT RULE (stage 3, okp__k_pregain; the reasoning is in pregain.c)
 *
 * After white balance a clipped photosite is worth (clip level x multiplier of its colour), so
 * where all three colours clip the picture would turn the colour of the multipliers (magenta
 * in daylight: green has the smallest one). The rule rebuilds a clipped photosite from the
 * colours around it that are not clipped, and where nothing is left it makes the site white:
 *
 *   L       linear value of the site (1.0 = white level), V = L * wb[colour]
 *   a       how clipped the site is: 0 below knee[colour], 1 at clip[colour] (smoothstep)
 *   MA, MB  the white-balanced means of the two other colours in the 3 x 3 neighbourhood,
 *           aA, aB how clipped each of them is
 *   E       with m = (MA + MB) / 2: max(m, lerp(m, MA, aB), lerp(m, MB, aA)), then
 *           lerp(E, white_out, aA * aB): the mean of the other two, moved to what one of
 *           them says when the other is clipped, and white when both are
 *   out     min(lerp(V, max(V, E), a), white_out)
 *
 * clip[c] is the profile's linear_max (the level from which a photosite may be clipped; below
 * the nominal white level on the Sony bodies), knee[c] = 0.9 clip[c], white_out = the largest
 * clip[c] * wb[c]. A site below its knee is not touched; a neutral patch stays neutral at any
 * exposure and becomes exactly white_out where everything clips; values between 1.0 and
 * white_out are real highlight headroom for stage 9.
 */
#ifndef OKP_BASE_H
#define OKP_BASE_H

#include "container/container.h"

#include <pthread.h>

struct okp__lens;

/*
 * The revision of what stages 1-6 compute. A proxy (container/proxy.c, docs/PIPELINE.md 20)
 * stores this number and is refused by a core with another one, so bump it in every change
 * that alters the bits of a base: a kernel, the highlight rule, a scale, the lens warp, the
 * colour resolution of stage 6. Changing the golden bases (testdata/golden/base) is the sign.
 *
 * "A base" here is one a proxy can hold: a PREVIEW base (scale 2, 4 or 8; okp_proxy_write
 * refuses scale 1 and the reader refuses any other scale in a header). Wave 5 replaced the
 * scale-1 demosaic (Malvar-He-Cutler -> RCD) and left this number alone on purpose: the
 * preview scales bin and never run the demosaic, their bases are the same bits as before
 * (the golden bases did not change; core/tests/test_base.c test_pipeline_reference compares
 * them under both demosaics), so every existing proxy is still exactly what a new build
 * gives, and 1:1 tiles are never read from a proxy. Bumping would only have made every
 * library rebuild its proxies for nothing.
 */
#define OKP__BASE_REVISION 1u

/* ---------------------------------------------------------------------------------------- */
/* Stage kernels (scalar reference)                                                          */
/* ---------------------------------------------------------------------------------------- */

/* Stage 2, one row. out[i] = ((table ? table[min(raw[i], table_n - 1)] : raw[i])
 *                             - (black[(x0 + i) & 1] + delta_v) - (delta_h ? delta_h[i] : 0))
 *                            * scale[(x0 + i) & 1]
 * black and scale are indexed by the parity of the stored raw column; `x0` is the stored raw
 * column of raw[0]. delta_h points at the entry of column x0 (or is NULL). */
typedef struct okp__lin_row {
    float           black[2];
    float           scale[2];
    float           delta_v;
    const float    *delta_h;
    const uint16_t *table;
    uint32_t        table_n;
    uint32_t        x0;
} okp__lin_row;
void okp__k_linearize(const uint16_t *restrict raw, float *restrict out, size_t n, const okp__lin_row *row);

/* Stage 3 constants, per colour (OKP__CFA_R / G / B). */
typedef struct okp__pregain {
    float wb[3];        /* as-shot multipliers                                               */
    float clip[3];      /* linear level from which a photosite counts as clipped             */
    float knee[3];      /* below it a photosite is left alone: OKP__HL_KNEE * clip           */
    float knee_inv[3];  /* 1 / (clip - knee)                                                 */
    float white_out;    /* max over colours of clip * wb: what a blown area becomes          */
} okp__pregain;

#define OKP__HL_KNEE 0.9f

/*
 * Stage 3, one row: white balance and the highlight rule. up / mid / down are three
 * consecutive rows of linear CFA values; all three must be readable at indices -1 .. n.
 * `first_is_g`: the site at index 0 is green. `row_colour`: the colour of the non-green sites
 * of this row (OKP__CFA_R or OKP__CFA_B). out must not alias the inputs.
 */
void okp__k_pregain(const float *restrict up, const float *restrict mid, const float *restrict down,
                    float *restrict out, size_t n, int first_is_g, int row_colour, const okp__pregain *pg);

/*
 * Stage 4, scale 1: Malvar-He-Cutler, one row. m2 .. p2 are five consecutive rows of white
 * balanced CFA values (c0 is the row being interpolated), readable at indices -2 .. n + 1.
 * rgb receives n interleaved camera RGB pixels. Written as "bilinear estimate plus gradient
 * correction" with every correction a sum of differences, so a field that is constant per
 * colour comes out exactly (not approximately) constant.
 */
void okp__k_mhc(const float *restrict m2, const float *restrict m1, const float *restrict c0,
                const float *restrict p1, const float *restrict p2, float *restrict rgb, size_t n,
                int first_is_g, int row_colour);

/*
 * Stage 4, scale 1, the default since wave 5: a ratio-corrected directional demosaic of the
 * RCD class. rcd.c describes the method, its provenance and what each kernel computes; the
 * driver is okp__rcd_rows in develop.c. All planes share one geometry: `s` is the distance in
 * floats between two rows, c0 / g / x / lpf / dir point at index 0 of the row being computed
 * and the kernels read the rows and columns around it:
 *
 *   kernel   reads                                                  writes (n values)
 *   hpf      c0: rows -3..3, columns -3..n+2                        v, h, p, q: squared high-pass
 *   dir      three rows of one hpf plane and three of another       a / (a + b) of their sums
 *   lpf      c0: rows -1..1, columns -1..n                          the 3 x 3 low-pass
 *   green    c0: rows -4..4, columns -4..n+3; lpf: +-2; dir: +-1    green at every site
 *   cross    c0: +-3 diagonally; g: +-2; dir (the P/Q map): +-1     blue at red sites, red at
 *                                                                   blue sites, 0 at green ones
 *   rgb      c0, x: +-3; g: +-2; dir (the V/H map): +-1             n interleaved RGB pixels
 *
 * An output pixel depends on the CFA up to OKP__RCD_MARGIN sites away.
 */
#define OKP__RCD_MARGIN 10
#define OKP__RCD_EPS    1.0e-5f  /* added to gradients and ratio denominators (1.0 = white level) */
#define OKP__RCD_EPSSQ  1.0e-10f /* the floor of a direction statistic                            */
void okp__k_rcd_hpf(const float *restrict c0, ptrdiff_t s, float *restrict v, float *restrict h, float *restrict p,
                    float *restrict q, size_t n);
void okp__k_rcd_dir(const float *restrict a0, const float *restrict a1, const float *restrict a2,
                    const float *restrict b0, const float *restrict b1, const float *restrict b2, float *restrict out,
                    size_t n);
void okp__k_rcd_lpf(const float *restrict c0, ptrdiff_t s, float *restrict out, size_t n);
void okp__k_rcd_green(const float *restrict c0, const float *restrict lpf, const float *restrict dir, ptrdiff_t s,
                      float *restrict out, size_t n, int first_is_g);
void okp__k_rcd_cross(const float *restrict c0, const float *restrict g, const float *restrict dir, ptrdiff_t s,
                      float *restrict out, size_t n, int first_is_g);
void okp__k_rcd_rgb(const float *restrict c0, const float *restrict g, const float *restrict x,
                    const float *restrict dir, ptrdiff_t s, float *restrict rgb, size_t n, int first_is_g,
                    int row_colour);

/*
 * The driver of those kernels (develop.c): RCD for a rectangle of rw x rh photosites whose
 * white-balanced CFA `wbd` has OKP__RCD_MARGIN more photosites on every side (rows `vs` floats
 * apart, vh = rh + 2 OKP__RCD_MARGIN rows; index 0 is raw photosite (vx, vy), whose parity
 * picks the colour from cfa[4] as in okp__develop.cfa). dst receives rh rows of rw interleaved
 * RGB pixels. `planes`: OKP__RCD_SCRATCH(vs, vh) floats of scratch. `k` is a struct
 * okp__base_kernels (base_simd.h). Errors: OKP_E_CANCELLED.
 */
#define OKP__RCD_SCRATCH(vs, vh) ((4 * (size_t)(vh) + 12) * (size_t)(vs))
struct okp__base_kernels;
int okp__rcd_rows(const uint8_t cfa[4], const struct okp__base_kernels *k, const float *wbd, size_t vs, size_t vh,
                  int64_t vx, int64_t vy, size_t rw, size_t rh, float *planes, float *dst, size_t dst_stride,
                  const okp_cancel *cancel, okp_err *err);

/*
 * Which demosaic scale 1 uses. Not a develop parameter (docs/PARAMS.md is frozen: the better
 * demosaic sits "behind the same parameters", PLAN 7.3): RCD is what every image gets, and
 * Malvar-He-Cutler stays in the library as the path to compare it with, for tests and benches
 * only. An okp__develop takes the process default when it is initialised
 * (okp__develop.demosaic; a test may set the field before the first rectangle is developed).
 * The default is RCD unless the environment variable OKPHOTOS_DEMOSAIC is "mhc" when it is
 * first asked, or okp__demosaic_set_default was called (benches that time both in one process).
 * Preview scales (binning) are not affected by any of this.
 */
enum { OKP__DEMOSAIC_RCD = 0, OKP__DEMOSAIC_MHC = 1 };
int  okp__demosaic_default(void);
void okp__demosaic_set_default(int kind);

/*
 * Stage 4, scale 2: one row of Bayer quads. r0 and r1 are two consecutive rows of white
 * balanced CFA values, 2 n sites each; rgb receives n interleaved camera RGB pixels: the red
 * site, 0.5 * (the two green sites), the blue site of each quad. first_is_g and row_colour
 * describe r0 as for the kernels above (r1 then has the other phase and colour).
 */
void okp__k_bin2(const float *restrict r0, const float *restrict r1, float *restrict rgb, size_t n,
                 int first_is_g, int row_colour);
/*
 * Stage 4, scales 4 and 8: halves an interleaved RGB image. a and b are two consecutive rows
 * of 2 n pixels; out receives n pixels, each 0.25 * ((a[2j] + a[2j+1]) + (b[2j] + b[2j+1])).
 * The pairwise order matters: sums of equal values are exact, so a flat field stays flat (and
 * a blown area exactly white) at every scale.
 */
void okp__k_box2(const float *restrict a, const float *restrict b, float *restrict out, size_t n);

/*
 * Stage 6, in place on n interleaved pixels: out_i = g + m[i][0] * (r - g) + m[i][1] * (b - g).
 * The matrix of profile.h has rows that sum to 1, so this is the same matrix with the green
 * coefficient implied, and a neutral pixel (r == g == b) is returned bit for bit.
 */
void okp__k_cam_to_work(float *restrict rgb, size_t n, const float m[3][2]);

/* Index mirrored into [lo, hi) about the first / last element (period 2 (hi - lo - 1)), which
 * keeps the parity of the distance to the edge and so the Bayer phase. hi - lo == 1 gives lo. */
int64_t okp__mirror_index(int64_t i, int64_t lo, int64_t hi);

/* ---------------------------------------------------------------------------------------- */
/* Developing rectangles (develop.c)                                                         */
/* ---------------------------------------------------------------------------------------- */

#define OKP__DEV_SCRATCH 64 /* scratch blocks kept for reuse: one per thread at most */

/* Everything stages 1-6 need to know about one image, resolved once. Immutable after
 * okp__develop_init except for the scratch pool, which has its own lock. */
typedef struct okp__develop {
    const okp_image      *img;
    const okp__container *ct;
    uint32_t  rect[4];       /* the scale-1 base in stored raw pixels: x, y, w, h (img_rect)   */
    int64_t   area[4];       /* the valid CFA in stored raw pixels: x0, y0, x1, y1             */
    uint8_t   cfa[4];        /* colour of the stored raw site with parity (x & 1) + 2 (y & 1)   */
    float     black[4];      /* same index: black level                                         */
    float     scale[4];      /* same index: 1 / (white - black)                                 */
    okp__pregain pregain;    /* stage 3                                                         */
    float     cam[3][2];     /* stage 6, the form okp__k_cam_to_work takes                      */
    uint32_t  lens;          /* OKP_LENS_* asked for                                            */
    uint8_t   demosaic;      /* OKP__DEMOSAIC_*: what scale 1 uses (the process default)        */
    struct okp__lens *lc;    /* what they amount to for this file: bad pixels, gain maps,
                                stage 5 (geometry/lens.h, WP-A7)                                */
    uint32_t  threads;       /* the context's thread count                                      */
    pthread_mutex_t scratch_mu;
    void     *scratch[OKP__DEV_SCRATCH];
    size_t    scratch_bytes[OKP__DEV_SCRATCH];
    int       scratch_ready;
} okp__develop;

/*
 * Resolves an image for developing. Errors: OKP_E_INVALID (not a file), OKP_E_TRUNCATED,
 * OKP_E_UNSUPPORTED (no decoder, no profile, not an RGB Bayer CFA), OKP_E_FORMAT (levels or
 * geometry that make no picture), OKP_E_NOMEM. Free with okp__develop_free (also after a
 * failed init).
 */
int  okp__develop_init(okp__develop *dv, const okp_image *img, uint32_t lens, okp_err *err);
void okp__develop_free(okp__develop *dv);

/*
 * Stages 1-6 for the rectangle x, y, w, h of the base at `scale` (1, 2, 4 or 8), in pixels of
 * that base, into dst: interleaved RGB float32, rows dst_stride floats apart. The rectangle may
 * be any non-empty one inside the base (for a base smaller than one pixel in a direction, the
 * single pixel 0). The caller's thread does the work; nothing is cached; several threads may
 * call it at once. Scratch comes from the pool of `dv` (about 10 bytes per photosite read, 26
 * at scale 1: the four planes of the RCD demosaic).
 * This is the primitive under the preview builder and the tile cache; an export that does not
 * want to disturb the interactive tile cache (WP-A8b, WP-E3) calls it strip by strip.
 * Errors: OKP_E_INVALID, OKP_E_NOMEM, OKP_E_FORMAT (the decoder's), OKP_E_CANCELLED.
 */
int okp__develop_rect(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err);

/* The same up to stage 4: white-balanced camera RGB, before the lens slot and the matrix.
 * What WP-A7's warp reads its source pixels from. */
int okp__develop_camera_rect(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err);

/* Size of the base of an image at a scale: (W / scale, H / scale), at least 1 x 1. */
void okp__base_size(uint32_t full_w, uint32_t full_h, uint32_t scale, uint32_t *w, uint32_t *h);

/* ---------------------------------------------------------------------------------------- */
/* The tile cache of a scale-1 base (tiles.c)                                                */
/* ---------------------------------------------------------------------------------------- */

#define OKP__TILE 256u /* tile edge in base pixels; the last column and row of tiles are smaller */

typedef struct okp__tile {
    float   *px;      /* okp__aligned_alloc while state == READY, else NULL                    */
    uint32_t refs;    /* pins: a pinned tile is never evicted                                    */
    uint8_t  state;   /* OKP__TILE_ABSENT / BUILDING / READY                                     */
    int32_t  prev, next; /* LRU list of READY tiles (indices, -1 = none)                         */
} okp__tile;

enum { OKP__TILE_ABSENT = 0, OKP__TILE_BUILDING = 1, OKP__TILE_READY = 2 };

/* Counters of a tile cache, for tests and benches. */
typedef struct okp__tile_stats {
    uint64_t limit;      /* the bound (okp_ctx_opts.tile_cache_bytes)                          */
    uint64_t bytes;      /* pixel bytes resident or being built now: tiles and the overview     */
    uint64_t peak;       /* the largest value `bytes` ever had                                  */
    uint64_t tile_bytes; /* bytes of the first tile (a full-size one unless the image is small) */
    uint64_t builds;     /* tiles developed                                                     */
    uint64_t hits;       /* acquisitions served from the cache                                  */
    uint64_t evictions;  /* tiles dropped to stay inside the bound                              */
    uint32_t tiles_x, tiles_y;
} okp__tile_stats;

/*
 * The cache: a grid of tiles over the base, an LRU list of the resident ones and a byte
 * budget. THE BOUND: `bytes` never exceeds max(limit, tile_bytes * (tiles pinned or being
 * built at that moment)). A reader pins one tile at a time (okp__base_read_rect copies out of
 * it and lets go), so with T reading threads the cache holds at most max(limit, T tiles), and
 * the whole float image is never resident unless the limit allows it. Room for a new tile is
 * made BEFORE it is allocated, by dropping the least recently used unpinned tiles. The
 * scale-8 overview (below) is charged to the same budget once a render asks for it.
 *
 * Thread-safe: any number of threads may acquire, read and release at once. A tile that is
 * being built by one thread is waited for by the others, not built twice.
 */
typedef struct okp__tiles {
    okp__develop    dv;
    uint32_t        width, height;   /* the base */
    uint32_t        nx, ny;
    okp__tile      *grid;            /* nx * ny                                                */
    pthread_mutex_t mu;
    pthread_cond_t  cv;              /* a build finished (or failed)                           */
    int32_t         lru_head, lru_tail; /* most / least recently used READY tile               */
    okp__tile_stats st;
    /* wb.mode "auto" needs a look at the whole picture: a scale-8 base, built on first use and
       charged to the same budget as the tiles (st.bytes), so that the base as a whole stays
       inside the bound. A bound smaller than the overview plus the pinned tiles cannot be
       kept: the cache then holds the overview and the tiles in use, nothing more. */
    okp_base       *proxy;
    int             proxy_failed;
} okp__tiles;

/* Creates the (empty) cache of a scale-1 base of a file. No pixel is decoded here. */
int  okp__tiles_new(okp__tiles **out, const okp_image *img, uint32_t lens, okp_err *err);
void okp__tiles_free(okp__tiles *t);

/*
 * Pins tile (tx, ty), developing it first when it is not resident, and returns its pixels:
 * interleaved RGB, *stride floats per row, *w x *h pixels (OKP__TILE except at the right and
 * bottom edge). The pixels stay valid until okp__tiles_release. Errors: OKP_E_INVALID,
 * OKP_E_NOMEM, OKP_E_CANCELLED, the decoder's OKP_E_FORMAT.
 */
int  okp__tiles_acquire(okp__tiles *t, uint32_t tx, uint32_t ty, const okp_cancel *cancel, const float **px,
                        size_t *stride, uint32_t *w, uint32_t *h, okp_err *err);
void okp__tiles_release(okp__tiles *t, uint32_t tx, uint32_t ty);
void okp__tiles_stats(okp__tiles *t, okp__tile_stats *out);

/* ---------------------------------------------------------------------------------------- */
/* Reading any base (tiles.c): what stages 7-13, export and proxies use                      */
/* ---------------------------------------------------------------------------------------- */

/*
 * Copies the rectangle x, y, w, h of a base (held whole or tile based) into dst: interleaved
 * RGB, rows dst_stride floats apart (dst_stride >= 3 w). For a tile-based base the tiles under
 * the rectangle are developed as needed, on up to `threads` threads (0 or 1: the caller's
 * only), and stay in the cache for the next call. Errors as okp__tiles_acquire.
 *
 * FULL-RESOLUTION ITERATION (WP-A8b export, WP-E3 proxies): walk the scale-1 base in strips,
 * okp__base_read_rect(base, 0, y, width, rows, ...) for y = 0, rows, 2 rows ... ; memory is the
 * strip plus the cache bound. Or skip the cache: okp__develop_rect on okp__base_develop(base).
 */
int okp__base_read_rect(const okp_base *base, uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst,
                        size_t dst_stride, uint32_t threads, const okp_cancel *cancel, okp_err *err);

/*
 * Develops, on up to `threads` threads, the tiles under `n` rectangles (x, y, w, h each) that
 * are not resident yet, so that the reads that follow are copies. A no-op for a base held
 * whole. Tiles are not pinned by this: with a cache smaller than the rectangles the reads
 * simply develop again.
 */
int okp__base_prefetch(const okp_base *base, const uint32_t (*rects)[4], size_t n, uint32_t threads,
                       const okp_cancel *cancel, okp_err *err);

/* The develop state of a tile-based base (NULL for a base held whole). */
okp__develop *okp__base_develop(const okp_base *base);

/* The picture wb.mode "auto" estimates from: the base itself when it is held whole, else a
 * scale-8 base of the same image that the tile-based base builds once and keeps. NULL when
 * that build fails (the estimate then falls back to "as shot"). */
const okp_base *okp__base_overview(const okp_base *base);

/* okp_render on a tile-based base (render_tiled.c): materialises, strip by strip, the window
 * of the base the resampler reads, and runs the stage 7-13 kernels on it. Declared in
 * pipeline/stages.h, where the render job lives. */

#endif /* OKP_BASE_H */
