/*
 * arw_raw.c - Sony uncompressed raw (WP-A2b).
 *
 * The raw IFD holds Compression 1 (or 32767 with SonyRawFileType 0 / 1, "Sony Uncompressed 14-bit
 * / 12-bit RAW" in the public tag documentation; container/parse.c maps both here), one sample
 * per pixel, CFA data in strips. Two layouts, told apart by the strip byte counts:
 *
 *   - one 16-bit word per photosite in the file's byte order (little-endian in every ARW), the
 *     value as stored, BitsPerSample 12 or 14 saying how many of the bits are used. This is the
 *     layout of Sony's uncompressed files (a 14-bit uncompressed ARW is 2 bytes per photosite);
 *     LibRaw reads it with "unpacked_load_raw" and the values unchanged;
 *   - 12 bits per photosite packed most significant bit first, each row starting on a byte
 *     boundary (the packing of the DNG Compression 1 reader), in a Compression 1 file with
 *     BitsPerSample 12 whose strips are that size. LibRaw reads exactly this case with
 *     "packed_load_raw" (older Sony bodies); no current body is known to write it.
 *     Other packed sizes are refused (OKP_E_UNSUPPORTED): LibRaw reads a 14-bit Compression 1
 *     file as 16-bit words whatever its strip size, and a packed 12-bit strip under
 *     Compression 32767 differently again, so there is no reference for them.
 *
 * Both layouts were checked bit for bit against LibRaw on synthetic files built to this
 * description (core/tests/cfacheck/oracle_test.go), not on a file written by a camera. No tone
 * curve is applied (SonyToneCurve belongs to ARW2's 11-bit codes), nothing is shifted or
 * masked. Each row is independent, so any rectangle decodes on its own, like packed DNG.
 */
#include "decode/decode.h"

int okp__arw_raw_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    const okp__raw *r = &ct->raw;
    d->r = r;
    d->p = ct->p;
    d->n = ct->n;
    if (r->samples_per_pixel != 1 || r->photometric != 32803)
        return okp__fail(err, OKP_E_UNSUPPORTED, "uncompressed ARW with %u samples per pixel (photometric %u)",
                         (unsigned)r->samples_per_pixel, (unsigned)r->photometric);
    if (r->tiled) return okp__fail(err, OKP_E_UNSUPPORTED, "tiled uncompressed ARW data is not supported");
    if (!r->nchunks || !r->chunk_off || !r->chunk_len || !r->rows_per_strip)
        return okp__fail(err, OKP_E_FORMAT, "the raw image has no usable strip table");
    const uint64_t rps = r->rows_per_strip;
    const uint64_t expect = (r->height + rps - 1) / rps;
    if (r->nchunks != expect)
        return okp__fail(err, OKP_E_FORMAT, "%u strips where the image needs %llu", (unsigned)r->nchunks,
                         (unsigned long long)expect);
    const uint64_t rows0 = rps < r->height ? rps : r->height;
    const uint64_t packed12 = rows0 * ((r->width * 12ull + 7) / 8);
    if (r->chunk_len[0] >= rows0 * 2 * r->width) {
        d->bps = 16;
    } else if (r->chunk_len[0] >= packed12 && r->compression == 1 && r->bits_per_sample == 12) {
        d->bps = 12;
    } else if (r->chunk_len[0] >= packed12) {
        return okp__fail(err, OKP_E_UNSUPPORTED,
                         "uncompressed ARW with %u-bit samples packed in strips of %llu bytes (compression %u) is not read",
                         (unsigned)r->bits_per_sample, (unsigned long long)r->chunk_len[0], (unsigned)r->compression);
    } else {
        return okp__fail(err, OKP_E_FORMAT, "strip 0 of %llu bytes is too short for %llu rows of %u samples",
                         (unsigned long long)r->chunk_len[0], (unsigned long long)rows0, (unsigned)r->width);
    }
    d->reverse = 0;
    d->msb16_swap = ct->tiff.be;
    d->row_bytes = (r->width * (uint64_t)d->bps + 7) / 8;
    for (uint32_t i = 0; i < r->nchunks; i++) {
        uint64_t rows = rps;
        if ((uint64_t)i * rps + rows > r->height) rows = r->height - (uint64_t)i * rps;
        const uint64_t need = rows * d->row_bytes;
        if (r->chunk_len[i] < need)
            return okp__fail(err, OKP_E_FORMAT, "strip %u holds %llu bytes, its rows need %llu", (unsigned)i,
                             (unsigned long long)r->chunk_len[i], (unsigned long long)need);
        if (r->chunk_off[i] > d->n || d->n - r->chunk_off[i] < need)
            return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    }
    return OKP_OK;
}

int okp__arw_raw_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w, uint16_t *dst,
                      size_t dst_stride)
{
    /* The same row layout as packed DNG strips: one reader for both. */
    return okp__dng_packed_rows(d, y0, y1, x, w, dst, dst_stride);
}
