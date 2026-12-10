/*
 * okp_resize.h - high-quality resampling of 8-bit RGB(A) images (encode/resize.c, WP-A8a).
 *
 * Users: thumbnails (384 px) and previews (2048 px) at import (WP-B5) and in the cache (WP-C2),
 * through okp__jpeg_encode_scaled or directly; export fitting (WP-A8b).
 *
 * Method: separable Lanczos-3 (a windowed sinc, Duchon, "Lanczos Filtering in One and Two
 * Dimensions", J. Appl. Meteorology 18, 1979), widened by the reduction factor when reducing so it
 * also acts as the anti-aliasing filter. For large reductions an exact box (area) average by an
 * integer factor runs first, leaving a factor of at least 2 for the Lanczos stage; this keeps the
 * cost near two operations per source sample whatever the ratio, with results visually equal to
 * the full-width filter. Pixel centres follow docs/PIPELINE.md section 4: output pixel i samples
 * the source at (i + 0.5) * src / dst. Edges: taps outside the image are dropped and the remaining
 * weights renormalised.
 *
 * Filtering happens in linear light by default (sRGB transfer curve of IEC 61966-2-1 decoded
 * through a table, encoded back through a 16384-entry table), so fine bright-dark detail keeps its
 * brightness; OKP__RESIZE_GAMMA filters the encoded values instead. Alpha (RGBA8) is filtered with
 * premultiplied colour. Memory: a few rows, never a full-size float copy.
 */
#ifndef OKP_RESIZE_H
#define OKP_RESIZE_H

#include "okp_internal.h"

#define OKP__RESIZE_GAMMA 0x0001u /* filter sRGB-encoded values instead of linear light */

/*
 * Resamples src (OKP_PIX_RGB8 or OKP_PIX_RGBA8) to dst_w x dst_h pixels of the same format,
 * rows dst_stride bytes apart. Same size copies. Sizes 1..65535 each way (both directions; an
 * enlargement uses plain Lanczos-3).
 * Errors: OKP_E_INVALID, OKP_E_NOMEM, OKP_E_CANCELLED.
 */
int okp__resize8(const okp_pixels *src, uint8_t *dst, size_t dst_stride, uint32_t dst_w,
                 uint32_t dst_h, uint32_t flags, const okp_cancel *cancel, okp_err *err);

/*
 * The largest size with w:h's aspect ratio that fits inside max_w x max_h (0 = no limit on that
 * axis), never larger than w x h, each side at least 1 (rounded to nearest).
 */
void okp__fit_size(uint32_t w, uint32_t h, uint32_t max_w, uint32_t max_h, uint32_t *out_w,
                   uint32_t *out_h);

#endif /* OKP_RESIZE_H */
