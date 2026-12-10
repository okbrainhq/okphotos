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
 * Everything else (lossless JPEG DNG, uncompressed and lossless ARW, LinearRaw DNG, more than one
 * sample per pixel, depths above 16 bits) is OKP_E_UNSUPPORTED; WP-A2b adds the first three.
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
 * Corrupt pixel data cannot be detected in either format (every bit pattern decodes to some
 * value); it never makes a decoder read outside the mapped file or write outside `dst`.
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
 * it. Every value of the rectangle is written (photosites a format leaves undefined, such as
 * ARW2 columns past the last whole block pair, are 0).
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
    /* packed DNG */
    uint32_t        bps;        /* BitsPerSample                                             */
    int             msb16_swap; /* 16-bit samples: 1 when the file is big-endian            */
    int             reverse;    /* FillOrder 2                                               */
    uint64_t        row_bytes;  /* bytes per stored row (strips) or tile row (tiles)        */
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

#endif /* OKP_DECODE_H */
