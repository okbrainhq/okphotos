/*
 * okp_jpeg.h - internal API of the JPEG encoder (encode/jpeg.c, WP-A8a).
 *
 * Users: okp_jpeg_encode (public), okp_export (WP-A8b: ICC and EXIF, tiled export), thumbnail and
 * preview creation (WP-B5 import, WP-C2 cache) through okp__jpeg_encode_scaled.
 *
 * Output: baseline sequential DCT JPEG (ITU-T T.81 / ISO/IEC 10918-1, process "baseline", SOF0),
 * 8-bit, three components YCbCr (JFIF 1.02 colour conversion), Huffman coded, no restart
 * markers, one interleaved scan. Markers in order:
 *     SOI, APP0 "JFIF", APP1 "Exif" (optional), APP2 "ICC_PROFILE" chunks (optional),
 *     further APPn (optional), DQT (2 tables), SOF0, DHT (4 tables), SOS, entropy data, EOI.
 * This is the subset every browser and Go's image/jpeg decode.
 *
 * Quality: the quantisation tables are the example tables of T.81 Annex K.1 (K.1 luminance,
 * K.2 chrominance) scaled by the usual quality convention (q < 50: 5000 / q percent, else
 * 200 - 2 q percent; results clamped to 1..255). Quality 100 gives all-ones tables.
 *
 * Huffman: by default the tables are optimised per image (T.81 Annex K.2: code lengths from the
 * symbol frequencies, limited to 16 bits); the coefficients are quantised once, kept as compact
 * symbols, counted, and coded in a second pass. OKP__JPEG_FAST_HUFFMAN uses the typical tables of
 * Annex K.3 instead, in a single pass with bounded memory.
 *
 * Quality budget: PSNR per quality and subsampling, checked by decoding with Go's image/jpeg;
 * the table is in core/tests/jpegcheck/jpegcheck_test.go (e.g. q90: >= 40 dB RGB on smooth
 * images in both subsamplings, >= 38 dB on the synthetic chart in 4:4:4).
 *
 * Threads and SIMD: the FDCT is bit-exact across scalar/AVX2/NEON and the symbol streams are
 * joined in order, so the bytes written depend only on the pixels and the options.
 */
#ifndef OKP_JPEG_H
#define OKP_JPEG_H

#include "okp_internal.h"

/* An extra application segment. The encoder writes marker, length and the payload as given. */
typedef struct okp__jpeg_app {
    uint8_t        marker; /* 0xE0..0xEF (APP0..APP15)                         */
    const uint8_t *data;   /* payload, including its identifier ("http://...") */
    size_t         len;    /* <= 65533                                         */
} okp__jpeg_app;

#define OKP__JPEG_FAST_HUFFMAN OKP_JPEG_FAST_HUFFMAN /* 0x0001: standard tables, one pass        */
#define OKP__JPEG_NO_JFIF      0x0100u               /* omit the APP0 JFIF segment               */

typedef struct okp__jpeg_cfg {
    int32_t        quality;     /* 1..100; 0 = 90                                              */
    uint32_t       subsampling; /* okp_subsampling                                             */
    uint32_t       flags;       /* OKP__JPEG_*                                                 */
    const uint8_t *icc;         /* ICC profile; written as APP2 "ICC_PROFILE" chunks (ICC.1
                                   Annex B.4), any length up to 255 chunks of 65519 bytes      */
    size_t         icc_len;
    const uint8_t *exif;        /* TIFF structure of the EXIF data, without "Exif\0\0";
                                   written as APP1, at most 65527 bytes                        */
    size_t         exif_len;
    const okp__jpeg_app *apps;  /* extra segments, written after the ICC profile               */
    size_t         n_apps;
    const okp_cancel *cancel;   /* may be NULL                                                 */
    uint32_t       threads;     /* worker threads for DCT and symbol coding; 0 = automatic:
                                   1 below 4 MP, else min(online CPUs, 8). The output does not
                                   depend on the thread count.                                 */
    int            isa;         /* okp__isa for the DCT, or -1 = best available                */
    uint32_t       density_x;   /* JFIF pixel density in dots per inch; 0 = aspect ratio 1:1   */
    uint32_t       density_y;
} okp__jpeg_cfg;

/* Defaults: quality 90, OKP_SS_AUTO, optimised Huffman, no metadata, automatic threads, best ISA. */
void okp__jpeg_cfg_init(okp__jpeg_cfg *cfg);
/* The public options mapped onto a configuration (NULL opts = defaults). */
void okp__jpeg_cfg_from_opts(okp__jpeg_cfg *cfg, const okp_jpeg_opts *opts);

/* Whole-image encode of OKP_PIX_RGB8 or OKP_PIX_RGBA8 pixels (alpha ignored). */
int okp__jpeg_encode(const okp_pixels *px, const okp__jpeg_cfg *cfg, okp_write_fn write,
                     void *user, okp_err *err);

/*
 * Streaming encode, for callers that produce the image in strips (tiled export):
 *
 *     okp__jpeg_enc *e;
 *     okp__jpeg_enc_new(&cfg, width, height, write, user, &e, err);
 *     for each strip: okp__jpeg_enc_rows(e, rows, stride, fmt, nrows, err);   (any nrows >= 1)
 *     okp__jpeg_enc_finish(e, err);       (after exactly `height` rows)
 *     okp__jpeg_enc_free(e);              (always; also after an error)
 *
 * The configuration and its ICC / EXIF / APPn buffers are read by okp__jpeg_enc_new only (the
 * header up to SOF0 is written there). The rows are read during the call only. With OKP__JPEG_FAST_HUFFMAN, output is written as the
 * rows arrive and memory stays bounded; with optimised tables the symbols of the whole image are
 * kept, 4 bytes per Huffman symbol (measured on 47 MP: about 1.2 bytes per pixel for a smooth
 * photo-like image at quality 90, 3.7 at quality 100, 10 for pure noise), and everything after
 * the header is written by okp__jpeg_enc_finish.
 * Errors: OKP_E_INVALID, OKP_E_LIMIT (dimension above 65535), OKP_E_NOMEM, OKP_E_IO (the write
 * function returned nonzero), OKP_E_CANCELLED.
 */
typedef struct okp__jpeg_enc okp__jpeg_enc;

int  okp__jpeg_enc_new(const okp__jpeg_cfg *cfg, uint32_t width, uint32_t height,
                       okp_write_fn write, void *user, okp__jpeg_enc **out, okp_err *err);
int  okp__jpeg_enc_rows(okp__jpeg_enc *e, const uint8_t *rows, size_t stride, uint32_t fmt,
                        uint32_t nrows, okp_err *err);
int  okp__jpeg_enc_finish(okp__jpeg_enc *e, okp_err *err);
void okp__jpeg_enc_free(okp__jpeg_enc *e);

/*
 * Thumbnails and previews: resizes `src` (RGB8 or RGBA8) to fit inside max_w x max_h, keeping
 * the aspect ratio and never enlarging (0 = no limit on that axis), with okp__resize8 in linear
 * light, then encodes it. Typical use: max 384 x 384 for a grid thumbnail, 2048 x 2048 for a
 * preview. `out_w`/`out_h` (may be NULL) receive the encoded size.
 */
int okp__jpeg_encode_scaled(const okp_pixels *src, uint32_t max_w, uint32_t max_h,
                            const okp__jpeg_cfg *cfg, okp_write_fn write, void *user,
                            uint32_t *out_w, uint32_t *out_h, okp_err *err);

/* ---- pieces exposed for tests (core/tests/test_jpeg.c) ---- */

/* Quantisation table for `quality` (1..100), natural order: tbl 0 luminance, 1 chrominance. */
void okp__jpeg_quant_table(int quality, int tbl, uint16_t out[64]);

/* Huffman table in the DHT form of T.81 B.2.4.2: bits[1..16] counts per length, vals. */
typedef struct okp__jpeg_huff {
    uint8_t bits[17]; /* bits[0] unused */
    uint8_t vals[256];
    int     nvals;
} okp__jpeg_huff;

/* The typical tables of T.81 Annex K.3: 0 DC luminance, 1 AC luminance, 2 DC chroma, 3 AC chroma. */
const okp__jpeg_huff *okp__jpeg_std_huff(int which);
/* Optimal table for freq[0..255] (T.81 Annex K.2), code lengths <= 16, no all-ones code.
 * Symbols with zero frequency get no code. At least one frequency must be nonzero. */
void okp__jpeg_huff_optimal(const uint32_t freq[256], okp__jpeg_huff *out);

#endif /* OKP_JPEG_H */
