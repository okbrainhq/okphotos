/*
 * tiffrgb.h - the baseline TIFF reader for film scans and other RGB TIFF files (WP-A8b), and the
 * three codecs it needs: Deflate (zlib), LZW and PackBits.
 *
 * Internal to libokphoto. A plain TIFF opens through the container parser (WP-A1: format
 * "tiff", developable false, reason "not_raw"); its pixels are read here, for okp_export, which
 * is how thumbnails and previews of scans are made (docs/PIPELINE.md section 19). Develop is
 * not available for TIFF files in v1: they have no base image.
 *
 * WHAT IS READ (TIFF 6.0, Adobe 1992; Deflate: TIFF Technical Note 2 / Adobe Photoshop TIFF
 * Technical Notes 2002, the zlib format of RFC 1950 around the deflate stream of RFC 1951)
 *
 *   IFD0 only (the full-resolution image of a scan); either byte order
 *   Photometric        2 RGB, 1 BlackIsZero (grey), 0 WhiteIsZero (grey, inverted)
 *   BitsPerSample      8 or 16, the same for every sample; SampleFormat 1 (unsigned) or absent
 *   SamplesPerPixel    3 or more for RGB, 1 or more for grey; extra samples (alpha) are ignored
 *   PlanarConfiguration 1 (chunky); 2 only with one sample per pixel (where it means the same)
 *   Strips or tiles    StripOffsets / StripByteCounts / RowsPerStrip, or TileWidth / TileLength
 *                      / TileOffsets / TileByteCounts
 *   Compression        1 none, 5 LZW (TIFF 6.0 section 13, MSB-first codes with the early
 *                      change), 8 and 32946 Deflate, 32773 PackBits
 *   Predictor          1 none, 2 horizontal differencing (per sample, 8 and 16 bit)
 *   ICCProfile (34675) passed on to the colour conversion (encode/icc.c)
 *
 *   Not read: JPEG-in-TIFF (7), old-style LZW, CCITT, floating point samples and predictor 3,
 *   1/2/4-bit, palette, CMYK, YCbCr, CIELab, FillOrder 2, planar RGB. These give
 *   OKP_E_UNSUPPORTED; the file still opens, it just has no preview.
 *
 * SAFETY. Every offset is checked against the mapped length when the reader is opened (a chunk
 * that runs past the end of the file is OKP_E_TRUNCATED). Decoders write into a buffer of the
 * exact decoded size of a chunk and stop there: no input can make them produce more (the
 * decompression-bomb limit is the image size itself, which okp_ctx_opts.max_pixels bounds),
 * and a band (one strip, or one row of tiles) larger than OKP__TIFF_MAX_BAND is OKP_E_LIMIT.
 * A stream that ends early leaves the rest of its chunk black. Fuzzed (core/tests/fuzz_tiffrgb.c).
 */
#ifndef OKP_TIFFRGB_H
#define OKP_TIFFRGB_H

#include "okp_internal.h"

/* ---- codecs (inflate.c, lzw.c). All return 0 on success and -1 on a malformed stream; they
 * never write past dst[cap - 1] and never read past src[n - 1]. *out_len receives the bytes
 * written (also after an error). Output beyond `cap` is dropped, not an error. ---- */

/* zlib stream (RFC 1950: 2-byte header, deflate data, Adler-32) when `zlib` is 1, raw deflate
 * (RFC 1951) when 0. The Adler-32 is checked when the stream is complete. */
int okp__inflate(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len, int zlib);
/* TIFF LZW (TIFF 6.0 section 13): 9-12 bit codes, MSB first, ClearCode 256, EndOfInformation 257,
 * code width growing one code early. The old pre-6.0 LSB-first variant is rejected (-1). */
int okp__lzw_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len);
/* PackBits (TIFF 6.0 section 9). */
int okp__packbits_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len);

/* ---- the reader (tiffrgb.c) ---- */

#define OKP__TIFF_MAX_BAND   ((size_t)256 << 20) /* decoded bytes of one strip or tile row    */
#define OKP__TIFF_MAX_CHUNKS (1u << 20)          /* strips or tiles                           */

typedef struct okp__tiffrgb {
    const uint8_t *map;
    size_t         map_len;
    uint32_t       width, height;
    uint32_t       spp;          /* samples per pixel in the file                           */
    uint32_t       bits;         /* 8 or 16                                                 */
    uint32_t       grey;         /* 1: one colour sample (photometric 0 or 1)               */
    uint32_t       invert;       /* photometric 0: 0 is white                               */
    uint32_t       compression;  /* 1, 5, 8, 32946, 32773                                   */
    uint32_t       predictor;    /* 1 or 2                                                  */
    int            be;           /* file byte order                                         */
    int            tiled;
    uint32_t       band_h;       /* rows of a band: RowsPerStrip, or TileLength             */
    uint32_t       nbands;
    uint32_t       tile_w, tiles_across; /* tiles only                                      */
    uint32_t       nchunks;
    uint64_t      *off, *len;    /* malloc, nchunks entries                                 */
    size_t         row_bytes;    /* width * spp * bits / 8                                  */
    const uint8_t *icc;          /* ICCProfile tag value inside the map, or NULL            */
    size_t         icc_len;
    uint32_t       orientation;  /* EXIF orientation 1..8 of the image                      */
} okp__tiffrgb;

/*
 * Opens the pixels of a plain TIFF image (okp_image of format "tiff"). Errors: OKP_E_INVALID
 * (not a plain TIFF), OKP_E_UNSUPPORTED (a layout listed above as not read), OKP_E_FORMAT
 * (inconsistent tags), OKP_E_TRUNCATED (a strip or tile past the end of the file),
 * OKP_E_LIMIT, OKP_E_NOMEM. Free with okp__tiffrgb_free (also after a failed open).
 */
int  okp__tiffrgb_open(okp__tiffrgb *t, const okp_image *img, okp_err *err);
void okp__tiffrgb_free(okp__tiffrgb *t);

/* Rows of band b (the last band can be shorter). */
uint32_t okp__tiffrgb_band_rows(const okp__tiffrgb *t, uint32_t b);
/* Bytes okp__tiffrgb_band needs as scratch (a decoded tile), 0 for strips. */
size_t okp__tiffrgb_scratch_bytes(const okp__tiffrgb *t);
/*
 * Decodes band b into dst: okp__tiffrgb_band_rows rows of row_bytes each, samples in native
 * byte order (uint8 or uint16), the predictor undone. `scratch` has okp__tiffrgb_scratch_bytes
 * bytes (may be NULL for strips). Thread-safe: different bands may be decoded at once.
 * Errors: OKP_E_FORMAT (a malformed compressed stream).
 */
int okp__tiffrgb_band(const okp__tiffrgb *t, uint32_t b, uint8_t *dst, uint8_t *scratch, okp_err *err);

#endif /* OKP_TIFFRGB_H */
