/*
 * dng_packed.c - uncompressed ("packed") DNG CFA data, Compression 1 (WP-A2).
 *
 * Sources: TIFF Revision 6.0 (Adobe, 1992), sections 3 and 8 (BitsPerSample, FillOrder, strips)
 * and section 15 (tiles); Digital Negative Specification 1.4 (Adobe, 2012), chapter 3
 * (Compression 1 for any BitsPerSample from 1 to 32; samples that are not whole bytes are packed
 * without gaps, most significant bit first, and each row starts on a byte boundary).
 *
 * The Leica Q2 writes 14-bit samples, 8424 per row (14742 bytes), in one strip of 5632 rows.
 * Nothing here depends on that: depth, byte order, fill order, strips and tiles come from the
 * tags. Each row is independent, so any row range and any column range can be decoded alone:
 * sample x of a row starts at bit x * BitsPerSample of the row.
 */
#include "decode/decode.h"

#include <string.h>

/* Bit-reversed bytes for FillOrder 2 (TIFF 6.0: "pixels are arranged within a byte such that
   pixels with lower column values are stored in the lower-order bits of the byte"). */
static uint8_t rev_byte(uint8_t b)
{
    b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

int okp__dng_packed_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    const okp__raw *r = &ct->raw;
    d->r = r;
    d->p = ct->p;
    d->n = ct->n;
    if (r->samples_per_pixel != 1 || r->photometric != 32803)
        return okp__fail(err, OKP_E_UNSUPPORTED, "packed DNG with %u samples per pixel (photometric %u) is not supported",
                         (unsigned)r->samples_per_pixel, (unsigned)r->photometric);
    if (r->bits_per_sample < 1 || r->bits_per_sample > 16)
        return okp__fail(err, OKP_E_UNSUPPORTED, "packed DNG with %u bits per sample is not supported",
                         (unsigned)r->bits_per_sample);
    if (r->fill_order != 1 && r->fill_order != 2)
        return okp__fail(err, OKP_E_FORMAT, "invalid FillOrder %u", (unsigned)r->fill_order);
    if (!r->nchunks || !r->chunk_off || !r->chunk_len)
        return okp__fail(err, OKP_E_FORMAT, "the raw image has no usable strip or tile table");
    d->bps = r->bits_per_sample;
    d->reverse = r->fill_order == 2;
    d->msb16_swap = ct->tiff.be;

    uint64_t expect, rows_per_chunk, cols_per_chunk;
    if (!r->tiled) {
        if (!r->rows_per_strip) return okp__fail(err, OKP_E_FORMAT, "RowsPerStrip is 0");
        rows_per_chunk = r->rows_per_strip;
        cols_per_chunk = r->width;
        expect = (r->height + rows_per_chunk - 1) / rows_per_chunk;
    } else {
        if (!r->tile_w || !r->tile_h) return okp__fail(err, OKP_E_FORMAT, "tile size is 0");
        rows_per_chunk = r->tile_h;
        cols_per_chunk = r->tile_w;
        expect = (uint64_t)((r->width + (uint64_t)r->tile_w - 1) / r->tile_w)
                 * ((r->height + (uint64_t)r->tile_h - 1) / r->tile_h);
    }
    if (r->nchunks != expect)
        return okp__fail(err, OKP_E_FORMAT, "%u strips or tiles where the image needs %llu", (unsigned)r->nchunks,
                         (unsigned long long)expect);
    d->row_bytes = (cols_per_chunk * d->bps + 7) / 8;
    for (uint32_t i = 0; i < r->nchunks; i++) {
        /* A strip holds rows_per_strip rows except the last; a tile is always whole (TIFF 6.0
           section 15: tiles at the edges are padded). */
        uint64_t rows = rows_per_chunk;
        if (!r->tiled && (uint64_t)i * rows_per_chunk + rows > r->height) rows = r->height - (uint64_t)i * rows_per_chunk;
        uint64_t need = rows * d->row_bytes;
        if (r->chunk_len[i] < need)
            return okp__fail(err, OKP_E_FORMAT, "%s %u holds %llu bytes, its rows need %llu", r->tiled ? "tile" : "strip",
                             (unsigned)i, (unsigned long long)r->chunk_len[i], (unsigned long long)need);
        if (r->chunk_off[i] > d->n || d->n - r->chunk_off[i] < need)
            return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    }
    return OKP_OK;
}

/* Samples [first, first + count) of the row (tile row) starting at `row`. */
static void unpack(const okp__dec *d, const uint8_t *restrict row, uint64_t first, uint32_t count,
                   uint16_t *restrict out)
{
    const uint32_t bps = d->bps;
    const int rev = d->reverse;
    if (bps == 16) {
        const uint8_t *q = row + 2 * first;
        for (uint32_t i = 0; i < count; i++, q += 2) {
            uint32_t a = q[0], b = q[1];
            if (rev) { a = rev_byte((uint8_t)a); b = rev_byte((uint8_t)b); }
            out[i] = (uint16_t)(d->msb16_swap ? a << 8 | b : b << 8 | a);
        }
        return;
    }
    if (bps == 8) {
        const uint8_t *q = row + first;
        for (uint32_t i = 0; i < count; i++) out[i] = rev ? rev_byte(q[i]) : q[i];
        return;
    }
    /* MSB-first bit stream. `acc` holds the next `nb` unread bits in its low end; bytes are read
       one at a time, so nothing past the last sample's byte is touched. */
    const uint64_t bit0 = first * bps;
    const uint8_t *q = row + (bit0 >> 3);
    const uint32_t mask = (1u << bps) - 1;
    uint64_t acc = 0;
    uint32_t nb = 0;
    uint32_t skip = (uint32_t)(bit0 & 7);
    if (count) {
        uint32_t b = rev ? rev_byte(*q) : *q;
        q++;
        acc = b & (0xFFu >> skip);
        nb = 8 - skip;
    }
    if (!rev && bps == 14) {
        /* The Q2 case, unrolled by the refill: at most two bytes per sample. */
        for (uint32_t i = 0; i < count; i++) {
            if (nb < 14) {
                acc = acc << 8 | *q++;
                nb += 8;
                if (nb < 14) { acc = acc << 8 | *q++; nb += 8; }
            }
            nb -= 14;
            out[i] = (uint16_t)((acc >> nb) & 0x3FFF);
        }
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        while (nb < bps) {
            acc = acc << 8 | (rev ? rev_byte(*q) : *q);
            q++;
            nb += 8;
        }
        nb -= bps;
        out[i] = (uint16_t)((acc >> nb) & mask);
    }
}

int okp__dng_packed_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w,
                         uint16_t *dst, size_t dst_stride)
{
    const okp__raw *r = d->r;
    for (uint32_t y = y0; y < y1; y++) {
        uint16_t *out = dst + (size_t)(y - y0) * dst_stride;
        if (!r->tiled) {
            uint32_t s = y / r->rows_per_strip;
            uint64_t off = r->chunk_off[s] + (uint64_t)(y % r->rows_per_strip) * d->row_bytes;
            if (s >= r->nchunks || off > d->n || d->n - off < d->row_bytes) return OKP_E_FORMAT;
            unpack(d, d->p + off, x, w, out);
            continue;
        }
        uint32_t ty = y / r->tile_h, across = (uint32_t)((r->width + (uint64_t)r->tile_w - 1) / r->tile_w);
        uint64_t rin = y % r->tile_h;
        for (uint32_t tx = x / r->tile_w; (uint64_t)tx * r->tile_w < (uint64_t)x + w; tx++) {
            uint64_t t0 = (uint64_t)tx * r->tile_w, t1 = t0 + r->tile_w;
            uint64_t c0 = x > t0 ? x : t0, c1 = (uint64_t)x + w < t1 ? (uint64_t)x + w : t1;
            uint64_t ci = (uint64_t)ty * across + tx;
            if (ci >= r->nchunks) return OKP_E_FORMAT;
            uint64_t off = r->chunk_off[ci] + rin * d->row_bytes;
            if (off > d->n || d->n - off < d->row_bytes) return OKP_E_FORMAT;
            unpack(d, d->p + off, c0 - t0, (uint32_t)(c1 - c0), out + (c0 - x));
        }
    }
    return OKP_OK;
}
