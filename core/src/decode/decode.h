/*
 * decode.h - stage 1 of the pipeline: unpack the stored CFA of a RAW file to uint16 (WP-A2).
 *
 * Internal to libokphoto. This is the hand-over point from the decoders to the base builder
 * (WP-A4): A4 asks for the whole CFA or for any rectangle of it and gets one uint16 per stored
 * photosite, in stored-raw coordinates, exactly as the file encodes it. Nothing is subtracted,
 * scaled, cropped or linearized here: black level, white level and the DNG LinearizationTable are
 * stage 2 (A4). The one exception is Sony ARW2, whose 11-bit codes only mean something after the
 * Sony tone curve (tag 0x7010), so the curve is part of unpacking and ARW2 values are on the
 * 14-bit scale of the black and white levels (and can exceed the white level).
 *
 * Formats (v1):
 *   OKP__CODEC_DNG_PACKED  DNG Compression 1, one sample per pixel (CFA), BitsPerSample 1..16,
 *                          strips or tiles. 8 and 16 bits are whole bytes (16 in the file's byte
 *                          order); other depths are packed MSB first with every row (tile row)
 *                          starting on a byte boundary (TIFF 6.0 section "BitsPerSample", DNG 1.4
 *                          chapter 3 "Compression"); FillOrder 2 reverses the bits of each byte.
 *   OKP__CODEC_ARW2        Sony lossy compressed raw (Compression 32767, SonyRawFileType 2).
 * Formats added by WP-A2b (after v1; no file of the owner's drive uses them, so they are verified
 * on synthetic files only: core/tests/test_lj92.c, and against LibRaw where it reads them,
 * core/tests/cfacheck/oracle_test.go):
 *   OKP__CODEC_DNG_LJPEG   DNG Compression 7: every strip or tile is one lossless JPEG stream
 *                          (lj92.c); CFA, one sample per pixel.
 *   OKP__CODEC_ARW_UNCOMPRESSED  Sony uncompressed raw (arw_raw.c).
 *   OKP__CODEC_ARW_LOSSLESS      Sony lossless compressed raw, full size ("L"): tiles of
 *                          lossless JPEG with four components, one per photosite of a 2 x 2
 *                          quad (arw_lossless.c).
 * Everything else (LinearRaw DNG, more than one sample per pixel, depths above 16 bits, Sony's
 * reduced-size M and S modes, lossless JPEG variants of section "Lossless JPEG" below that are
 * not read) is OKP_E_UNSUPPORTED.
 *
 * The lossless JPEG formats are coded sequentially inside each strip or tile, so a rectangle
 * cannot be decoded without decoding its chunks from their start. Their decoded chunks are kept
 * in a cache that belongs to the container (okp__chunk_cache, created by the container parser
 * and freed with it): each chunk is decoded once, by the first thread that needs it, and every
 * later region read copies from the cache. An image in such a format therefore holds up to its
 * whole CFA (2 bytes per photosite) while it is open, on top of the mapped file.
 *
 * Coordinates are stored raw pixels: (0, 0) is the first sample of the first row of the raw IFD,
 * the image is okp__raw.width x okp__raw.height (masked margins included). That is the buffer
 * LibRaw calls raw_image (raw_width x raw_height); the sample tests compare against its hash
 * (core/tests/cfacheck).
 *
 * Errors, for every function below:
 *   OKP_E_INVALID      NULL arguments, a synthetic image, a rectangle outside the raw image
 *   OKP_E_UNSUPPORTED  no raw image, or a codec / layout this package does not decode
 *   OKP_E_TRUNCATED    the file is truncated (okp__raw.truncated, A1): nothing is decoded
 *   OKP_E_FORMAT       the strip / tile table does not hold the bytes the rows need
 *   OKP_E_NOMEM, OKP_E_CANCELLED
 * Corrupt pixel data cannot be detected in the packed and ARW2 formats (every bit pattern
 * decodes to some value); it never makes a decoder read outside the mapped file or write
 * outside `dst`. In the lossless JPEG formats it can (a code no table holds, a missing restart
 * marker, data that ends early): okp__decode_check validates the headers of every chunk, not
 * their data, so a decode or region read that touches a corrupt chunk returns OKP_E_FORMAT
 * after a check that returned OKP_OK, naming the strip or tile.
 *
 * Threads: every function may be called from several threads at once (the container is
 * immutable). The output does not depend on the thread count.
 */
#ifndef OKP_DECODE_H
#define OKP_DECODE_H

#include "container/container.h"

/* A whole decoded CFA. */
typedef struct okp__cfa {
    uint32_t  width, height; /* okp__raw.width / height: the stored raw image                 */
    size_t    stride;        /* uint16 values per row; a multiple of 32, so rows are 64-byte
                                aligned                                                         */
    uint16_t *px;            /* okp__aligned_alloc; photosite (x, y) is px[y * stride + x]     */
} okp__cfa;

/*
 * Whether the raw image of `ct` can be decoded: OKP_OK, or the error a decode would return
 * (UNSUPPORTED, TRUNCATED, FORMAT) with a message. Cheap: no pixel is decoded.
 */
int okp__decode_check(const okp__container *ct, okp_err *err);

/*
 * Decodes the rectangle x, y, w, h of the stored raw image into dst, where photosite (x + i,
 * y + j) goes to dst[j * dst_stride + i] (dst_stride >= w, in uint16 values). Only the bytes of
 * the rows (packed DNG: and columns) inside the rectangle are read: ARW2 decodes the 32-column
 * block pairs that touch it, packed DNG the samples themselves, tiled DNG the tiles that touch
 * it; the lossless JPEG formats decode (once, into the chunk cache) the strips or tiles that
 * touch it. Every value of the rectangle is written (photosites a format leaves undefined, such
 * as ARW2 columns past the last whole block pair, are 0).
 *
 * `threads` is the number of threads to use, the calling thread included (0 or 1: only the
 * calling thread). Rows are split between them; the result is the same for any count.
 */
int okp__decode_region(const okp__container *ct, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       uint16_t *dst, size_t dst_stride, uint32_t threads,
                       const okp_cancel *cancel, okp_err *err);

/*
 * Decodes the whole stored raw image of a file-backed image into a new buffer, with the
 * context's thread count (okp_ctx_opts.threads). Free with okp__cfa_free. On failure *out is
 * left empty (px NULL).
 */
int  okp__decode_cfa(const okp_image *img, const okp_cancel *cancel, okp__cfa *out, okp_err *err);
void okp__cfa_free(okp__cfa *cfa);

/* The number of worker threads of an image's context (>= 1). */
uint32_t okp__decode_threads(const okp_image *img);

/* ---------------------------------------------------------------------------------------- */
/* Row splitting (decode/parallel.c)                                                         */
/* ---------------------------------------------------------------------------------------- */

/*
 * Runs fn(arg, begin, end) over [0, n) in pieces of `grain` items on up to `threads` threads,
 * the calling thread included, and returns OKP_OK, the first error a piece returned, or
 * OKP_E_CANCELLED when `cancel` was raised (checked before each piece). Pieces may run in any
 * order and concurrently, so fn must only write what its own range owns.
 *
 * Without a context to take a pool from, this runs on threads of its own per call (the WP-A2
 * behaviour). Code that has a context uses the context's worker pool instead, with the same
 * contract: okp__pool_ranges(okp__ctx_pool(ctx), ...) (util/pool.h, WP-A6), as the preview
 * builder, the tile reads and okp__decode_cfa do.
 */
typedef int (*okp__range_fn)(void *arg, uint32_t begin, uint32_t end);
int okp__parallel_ranges(uint32_t n, uint32_t grain, uint32_t threads, okp__range_fn fn, void *arg,
                         const okp_cancel *cancel);

/* ---------------------------------------------------------------------------------------- */
/* Codec internals (decode/dng_packed.c, decode/arw2_lossy.c)                                */
/* ---------------------------------------------------------------------------------------- */

/* A validated decode job: everything a row decoder needs, checked against the file once. */
typedef struct okp__dec {
    const okp__raw *r;
    const uint8_t  *p;          /* the mapped file                                           */
    size_t          n;
    /* packed DNG, uncompressed ARW */
    uint32_t        bps;        /* BitsPerSample (uncompressed ARW: bits per stored sample)  */
    int             msb16_swap; /* 16-bit samples: 1 when the file is big-endian            */
    int             reverse;    /* FillOrder 2                                               */
    uint64_t        row_bytes;  /* bytes per stored row (strips) or tile row (tiles)        */
    /* lossless JPEG formats: the chunk raster (tile, or full-width strip) */
    uint32_t        cw, ch;     /* chunk width and height before clipping to the image       */
    uint32_t        across;     /* chunks per row of chunks                                  */
    int             sony;       /* 1: Sony lossless (2 x 2 quads), 0: DNG (sample stream)   */
    int             ssss16_bits;/* 1: a difference category of 16 carries 16 extra bits      */
    /* ARW2: value of an 11-bit code after the Sony tone curve */
    uint16_t        lut[2048];
} okp__dec;

/* Validate the layout and prepare `d`. OKP_OK, OKP_E_UNSUPPORTED or OKP_E_FORMAT. */
int okp__dng_packed_init(okp__dec *d, const okp__container *ct, okp_err *err);
int okp__arw2_init(okp__dec *d, const okp__container *ct, okp_err *err);

/* Decode rows [y0, y1), columns [x, x + w) into dst (row y0 at dst). OKP_OK or OKP_E_FORMAT
   (never expected after a successful init; a defensive bound). */
int okp__dng_packed_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w,
                         uint16_t *dst, size_t dst_stride);
int okp__arw2_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w,
                   uint16_t *dst, size_t dst_stride);

/* The ARW2 tone-curve table: lut[c] is the stored value of 11-bit code c (see arw2_lossy.c). */
void okp__arw2_build_lut(const okp__raw *r, uint16_t lut[2048]);

/* Uncompressed ARW (decode/arw_raw.c): same contract as the packed DNG pair above. */
int okp__arw_raw_init(okp__dec *d, const okp__container *ct, okp_err *err);
int okp__arw_raw_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w,
                      uint16_t *dst, size_t dst_stride);

/* ---------------------------------------------------------------------------------------- */
/* Lossless JPEG (decode/lj92.c)                                                             */
/* ---------------------------------------------------------------------------------------- */

/*
 * ITU-T T.81 (09/92) lossless process with Huffman coding (SOF3): what is read and what is
 * refused, with the clause each rule comes from, is in lj92.c. In short: 1-4 components, all in
 * one interleaved scan, sampling factors 1 x 1; precision 2-16; predictors 1-7; point transform
 * 0; restart intervals that are whole lines. Anything else is OKP_E_UNSUPPORTED; a stream that
 * breaks the syntax is OKP_E_FORMAT.
 */
#define OKP__LJ92_MAX_COMP 4

typedef struct okp__lj92_huff {
    uint16_t fast[512];   /* by the next 9 bits: category << 4 | code length; 0: longer code */
    int32_t  maxcode[17]; /* largest code of each length (T.81 F.2.2.3), -1 when none       */
    int32_t  valoff[17];  /* vals[] index of a code of length l: valoff[l] + code            */
    uint8_t  vals[256];
    int      defined;
} okp__lj92_huff;

typedef struct okp__lj92 {
    uint32_t       precision;        /* P                                                    */
    uint32_t       width, height;    /* X (samples per line and component), Y (lines)        */
    uint32_t       ncomp;            /* components in the frame and the scan                 */
    uint32_t       predictor;        /* Ss, 1..7                                             */
    uint32_t       restart;          /* restart interval in MCUs (one MCU = one sample of
                                        every component), 0 = none                            */
    uint8_t        table[OKP__LJ92_MAX_COMP]; /* Huffman table of each component, scan order */
    int            ssss16_bits;      /* category 16 is followed by 16 bits (see lj92.c)     */
    okp__lj92_huff huff[4];
    const uint8_t *data;             /* the entropy-coded data, to the end of the chunk      */
    size_t         data_len;
} okp__lj92;

/* Parses the markers of one stream up to and including SOS. OKP_OK, OKP_E_FORMAT or
   OKP_E_UNSUPPORTED (with a message naming the reason). */
int okp__lj92_header(okp__lj92 *j, const uint8_t *p, size_t n, okp_err *err);

/* Called with each decoded line: `width * ncomp` samples, the components of a sample
   interleaved in scan order. A nonzero return stops the decode and is returned. */
typedef int (*okp__lj92_row_fn)(void *arg, uint32_t line, const uint16_t *samples);

/* Decodes the first `lines` lines (<= height) of a parsed stream. OKP_OK, OKP_E_FORMAT (the
   data is corrupt or ends early), OKP_E_NOMEM, OKP_E_CANCELLED or what `fn` returned. */
int okp__lj92_decode(const okp__lj92 *j, uint32_t lines, okp__lj92_row_fn fn, void *arg,
                     const okp_cancel *cancel, okp_err *err);

/* ---------------------------------------------------------------------------------------- */
/* Chunk-coded formats: DNG Compression 7 (lj92.c), Sony lossless (arw_lossless.c)           */
/* ---------------------------------------------------------------------------------------- */

/* Validate every strip or tile header and prepare `d`. OKP_OK, OKP_E_UNSUPPORTED, OKP_E_FORMAT,
   OKP_E_TRUNCATED, OKP_E_NOMEM. */
int okp__dng_ljpeg_init(okp__dec *d, const okp__container *ct, okp_err *err);
int okp__arw_lossless_init(okp__dec *d, const okp__container *ct, okp_err *err);
/* The part both share: one sample per pixel, CFA, the strip or tile table against the image and
   the file; sets r, p, n, cw, ch, across. */
int okp__chunk_layout(okp__dec *d, const okp__container *ct, okp_err *err);

/* The part of chunk i inside the raw image: origin and size in stored raw pixels. */
void okp__chunk_rect(const okp__dec *d, uint32_t i, uint32_t *x0, uint32_t *y0, uint32_t *w, uint32_t *h);

/* Decodes chunk i into out (its okp__chunk_rect, rows `w` values apart). OKP_OK, OKP_E_FORMAT,
   OKP_E_NOMEM, OKP_E_CANCELLED; err says what is wrong with the stream. */
int okp__dng_ljpeg_chunk(const okp__dec *d, uint32_t i, uint16_t *out, const okp_cancel *cancel, okp_err *err);
int okp__arw_lossless_chunk(const okp__dec *d, uint32_t i, uint16_t *out, const okp_cancel *cancel, okp_err *err);

/* The cache of decoded chunks of a container (decode.c). okp__chunk_cache_new validates the raw
   image once (the result is what okp__decode_check returns from then on) and fails only for
   OKP_E_NOMEM; it creates nothing (*out = NULL) for a codec that needs no cache. */
typedef struct okp__chunk_cache okp__chunk_cache;
int  okp__chunk_cache_new(const okp__container *ct, okp__chunk_cache **out, okp_err *err);
void okp__chunk_cache_free(okp__chunk_cache *c);

#endif /* OKP_DECODE_H */
