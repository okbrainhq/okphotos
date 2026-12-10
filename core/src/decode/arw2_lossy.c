/*
 * arw2_lossy.c - Sony lossy compressed raw ("ARW2"; Compression 32767, SonyRawFileType 2)
 * (WP-A2).
 *
 * Format (from the public descriptions of Sony's "cRAW" and checked bit for bit against the
 * LibRaw oracle output of the sample set, tools/corpus/README.md; no code from another raw
 * converter is used, PLAN.md section 4):
 *
 *  - The strip holds one byte per photosite, row after row; a row of W photosites is W bytes.
 *  - A row is a sequence of 16-byte blocks. Each block codes 16 photosites of one colour: every
 *    second column. Blocks come in pairs covering 32 columns: the first block of pair k holds
 *    columns 32k, 32k+2, ..., 32k+30, the second 32k+1, ..., 32k+31. A block exists only when
 *    its last column lies inside the row, so a row whose width is not a multiple of 32 leaves
 *    its last columns undefined (they decode as 0; the v1 bodies have widths 7040 and 5504).
 *  - A block is a 128-bit little-endian number. Bits 0-10: the largest code `max`; 11-21: the
 *    smallest code `min`; 22-25: the index (0-15) of the photosite holding `max`; 26-29: the
 *    index holding `min`. Bits 30-127: fourteen 7-bit deltas, in order, for the other fourteen
 *    photosites. The shift `sh` is the smallest of 0..4 with (0x80 << sh) > max - min (4 when
 *    none is); a delta d gives the code min + (d << sh), limited to 0x7FF.
 *  - An 11-bit code c becomes the stored value through the Sony tone curve (raw IFD tag 0x7010,
 *    SonyToneCurve; four knots, 8000 10400 12900 14100 on the v1 bodies). The curve is built on
 *    a 12-bit index: knot k_i = (tag value >> 2) & 0xFFF, with k_0 = 0 and k_5 = 4095; between
 *    k_i and k_(i+1) each index step adds 2^i to the value, which starts at curve[0] = 0, and
 *    any index no segment covers keeps curve[j] = j. Code c reads curve[2c]. Values are on
 *    the 14-bit scale of the black and white levels on every body (the RX100 VII included,
 *    although its BitsPerSample tag says 12) and reach about 17,200 at code 0x7FF.
 *
 * Damaged blocks: when the two indexes are equal the max wins and fifteen deltas are read, the
 * fifteenth from the first bits after the block (0 past the end of the row). That keeps the
 * output identical to the oracle for anything inside a row and never reads outside it.
 */
#include "decode/decode.h"

#include <string.h>

void okp__arw2_build_lut(const okp__raw *r, uint16_t lut[2048])
{
    uint32_t curve[4096];
    for (uint32_t j = 0; j < 4096; j++) curve[j] = j;
    if (r->has_tone_curve) {
        uint32_t knot[6] = {0, 0, 0, 0, 0, 4095};
        for (int i = 0; i < 4; i++) knot[i + 1] = (r->tone_curve[i] >> 2) & 0xFFF;
        /* Each step adds at most 16, so curve[j] <= 16 j <= 65520 for any knots. */
        for (int i = 0; i < 5; i++)
            for (uint32_t j = knot[i] + 1; j <= knot[i + 1]; j++) curve[j] = curve[j - 1] + (1u << i);
    }
    for (uint32_t c = 0; c < 2048; c++) lut[c] = (uint16_t)curve[2 * c];
}

int okp__arw2_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    const okp__raw *r = &ct->raw;
    d->r = r;
    d->p = ct->p;
    d->n = ct->n;
    if (r->tiled) return okp__fail(err, OKP_E_UNSUPPORTED, "tiled ARW2 data is not supported");
    if (!r->nchunks || !r->chunk_off || !r->chunk_len || !r->rows_per_strip)
        return okp__fail(err, OKP_E_FORMAT, "the raw image has no usable strip table");
    uint64_t rps = r->rows_per_strip;
    uint64_t expect = (r->height + rps - 1) / rps;
    if (r->nchunks != expect)
        return okp__fail(err, OKP_E_FORMAT, "%u strips where the image needs %llu", (unsigned)r->nchunks,
                         (unsigned long long)expect);
    d->row_bytes = r->width;
    for (uint32_t i = 0; i < r->nchunks; i++) {
        uint64_t rows = rps;
        if ((uint64_t)i * rps + rows > r->height) rows = r->height - (uint64_t)i * rps;
        uint64_t need = rows * d->row_bytes;
        if (r->chunk_len[i] < need)
            return okp__fail(err, OKP_E_FORMAT, "strip %u holds %llu bytes, its rows need %llu", (unsigned)i,
                             (unsigned long long)r->chunk_len[i], (unsigned long long)need);
        if (r->chunk_off[i] > d->n || d->n - r->chunk_off[i] < need)
            return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    }
    okp__arw2_build_lut(r, d->lut);
    return OKP_OK;
}

static inline uint64_t le64(const uint8_t *q)
{
    return (uint64_t)q[0] | (uint64_t)q[1] << 8 | (uint64_t)q[2] << 16 | (uint64_t)q[3] << 24
           | (uint64_t)q[4] << 32 | (uint64_t)q[5] << 40 | (uint64_t)q[6] << 48 | (uint64_t)q[7] << 56;
}

/* The 7 bits at bit position `pos` (30 <= pos <= 128) of lo | hi << 64 | ext << 128. */
static inline uint32_t bits7(uint64_t lo, uint64_t hi, uint32_t ext, uint32_t pos)
{
    if (pos >= 128) return ext & 0x7F;
    if (pos >= 64) return (uint32_t)(hi >> (pos - 64)) & 0x7F;
    if (pos > 57) return (uint32_t)((lo >> pos) | (hi << (64 - pos))) & 0x7F;
    return (uint32_t)(lo >> pos) & 0x7F;
}

/* Decodes one block to out[0], out[2], ..., out[30]. `ext` is the byte after the block. */
static inline void block(const uint8_t *restrict b, uint32_t ext, const uint16_t *restrict lut,
                         uint16_t *restrict out)
{
    const uint64_t lo = le64(b), hi = le64(b + 8);
    const int max = (int)(lo & 0x7FF), min = (int)(lo >> 11 & 0x7FF);
    const unsigned imax = (unsigned)(lo >> 22 & 0xF), imin = (unsigned)(lo >> 26 & 0xF);
    int sh = 0;
    while (sh < 4 && (0x80 << sh) <= max - min) sh++;
    uint32_t pos = 30;
    for (unsigned i = 0; i < 16; i++) {
        int v;
        if (i == imax) {
            v = max;
        } else if (i == imin) {
            v = min;
        } else {
            v = ((int)bits7(lo, hi, ext, pos) << sh) + min;
            if (v > 0x7FF) v = 0x7FF;
            pos += 7;
        }
        out[2 * i] = lut[v];
    }
}

int okp__arw2_rows(const okp__dec *d, uint32_t y0, uint32_t y1, uint32_t x, uint32_t w,
                   uint16_t *dst, size_t dst_stride)
{
    const okp__raw *r = d->r;
    const uint64_t W = r->width;
    const uint32_t x1 = x + w;
    for (uint32_t y = y0; y < y1; y++) {
        uint16_t *out = dst + (size_t)(y - y0) * dst_stride;
        uint32_t s = y / r->rows_per_strip;
        uint64_t off = r->chunk_off[s] + (uint64_t)(y % r->rows_per_strip) * W;
        if (s >= r->nchunks || off > d->n || d->n - off < W) return OKP_E_FORMAT;
        const uint8_t *row = d->p + off;
        for (uint64_t k = x / 32; 32 * k < x1; k++) {
            const uint64_t c0 = 32 * k;
            uint16_t tmp[32];
            int whole = c0 >= x && c0 + 32 <= x1;
            uint16_t *o = whole ? out + (c0 - x) : tmp;
            if (c0 + 30 < W) {
                block(row + c0, row[c0 + 16], d->lut, o);
                if (c0 + 31 < W) block(row + c0 + 16, c0 + 32 < W ? row[c0 + 32] : 0, d->lut, o + 1);
                else
                    for (int i = 1; i < 32; i += 2) o[i] = 0;
            } else {
                memset(o, 0, sizeof tmp);
            }
            if (!whole) {
                uint64_t a = c0 > x ? c0 : x, e = c0 + 32 < x1 ? c0 + 32 : x1;
                memcpy(out + (a - x), tmp + (a - c0), (size_t)(e - a) * sizeof *tmp);
            }
        }
    }
    return OKP_OK;
}
