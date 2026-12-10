/*
 * okp_jpegdec.h - internal API of the JPEG decoder (decode/jpegdec.c).
 *
 * Users: okp_jpeg_read_info and okp_jpeg_decode (public; the import renditions of
 * internal/ingest decode camera-embedded previews and JPEG originals with them), tests and
 * the fuzz target.
 *
 * Input: baseline and extended sequential DCT JPEG (ITU-T T.81, SOF0 and SOF1), 8 bits per
 * sample, Huffman coded, one interleaved scan: greyscale, or Y'CbCr with any sampling whose
 * factors divide the largest one (4:4:4, 4:2:2, 4:4:0, 4:2:0, 4:1:1, ...), with or without
 * restart intervals; 8- and 16-bit quantisation tables; APPn and COM segments are skipped by
 * their length. Everything else is recognised and refused with OKP_E_UNSUPPORTED:
 * progressive (SOF2), lossless and hierarchical, arithmetic coding (SOF9 and above), 12-bit
 * samples, four components (CMYK / YCCK), three components stored as RGB (Adobe transform 0,
 * or component ids "RGB"), two components, a frame split over several scans, a frame height
 * given by DNL.
 *
 * Scaling: the picture is decoded at 1/1, 1/2, 1/4 or 1/8 size in the DCT domain: each 8x8
 * block becomes N x N samples (N = 8, 4, 2, 1) through the N-point inverse DCT of its first N
 * coefficients per axis (okp__idct_*, simd/okp_simd.h), so a reduced decode never makes the
 * full-size picture and skips the coefficients it does not need without building their
 * values. A subsampled chroma component is decoded with a larger N where that removes the
 * subsampling (4:2:2 at 1/4: luma 2x2, chroma 4x2); where chroma still has fewer samples than
 * luma they are replicated (the co-sited box Go's image/jpeg and the import's area resize
 * use). The output is (width + scale - 1) / scale by (height + scale - 1) / scale pixels.
 * Colour: JFIF full-range Y'CbCr to R'G'B' in 16.16 fixed point, rounded to nearest; no colour
 * management.
 *
 * Errors: every read is checked against the input length. A stream that ends before the
 * last block gives OKP_E_TRUNCATED; a broken one (bad marker lengths, undefined tables,
 * invalid Huffman codes, a missing restart marker, entropy data that stops at a marker)
 * gives OKP_E_FORMAT; a frame above 200 megapixels gives OKP_E_LIMIT. No partial picture is
 * returned: on any error the output is unspecified.
 *
 * Speed (the point of it: PLAN 7.7, 250 ms per photo for thumbnail and preview at import):
 * a 64-bit bit buffer refilled eight bytes at a time, 10-bit lookahead tables that give run,
 * size and (for short codes) the value in one load, a skip loop for the coefficients beyond
 * the reduced IDCT, DC-only blocks filled directly, SIMD IDCT and colour rows. One thread: the
 * import renders several photos in parallel on its own workers, and camera previews carry no
 * restart markers to split the work at.
 */
#ifndef OKP_JPEGDEC_H
#define OKP_JPEGDEC_H

#include "okp_internal.h"

#define OKP__JPEG_MAX_PIXELS 200000000u /* the limit of okp_ctx_opts.max_pixels' default */

/* As okp_jpeg_decode, with the kernels of `isa` (okp__isa, or -1 = best available). */
int okp__jpeg_decode(const uint8_t *jpeg, size_t len, int scale, uint32_t fmt, uint8_t *dst, size_t stride,
                     int isa, const okp_cancel *cancel, okp_err *err);

#endif /* OKP_JPEGDEC_H */
