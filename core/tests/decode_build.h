/*
 * decode_build.h - synthetic packed-DNG and ARW2 files for the decoder tests, the decoder fuzz
 * target and the decode bench (WP-A2). Every byte comes from this code; no real photo is used.
 *
 * The encoders here are written from the format descriptions (decode/dng_packed.c,
 * decode/arw2_lossy.c) independently of the decoders, so a test that encodes a known CFA and
 * decodes it again checks the decoder against the description, not against itself.
 *
 *     db_dng_opts o = DB_DNG_DEFAULTS;  o.bps = 12;  o.tile_w = 16; ...
 *     uint8_t *file = db_dng(cfa, W, H, &o, &len);      packed DNG of a uint16 CFA
 *     uint8_t *file = db_arw(strip, W, H, knots, rps, &len);  ARW around ready ARW2 bytes
 *     db_arw2_block(block, codes, imax, imin);           one 16-byte ARW2 block
 *
 * Header-only; include from one program at a time. Files are malloc'd; free them after
 * okp_close (okp_open_mem keeps the pointer).
 */
#ifndef DECODE_BUILD_H
#define DECODE_BUILD_H

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "tiff_build.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- bit writer: MSB first ---- */

static inline void db_put_bits(uint8_t *row, uint64_t *bitpos, uint32_t v, uint32_t n)
{
    for (uint32_t i = n; i-- > 0;) {
        if (v >> i & 1) row[*bitpos >> 3] |= (uint8_t)(0x80u >> (*bitpos & 7));
        (*bitpos)++;
    }
}

static inline uint8_t db_rev(uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) if (b >> i & 1) r |= (uint8_t)(0x80 >> i);
    return r;
}

/* Packs `count` samples into a zeroed buffer as the DNG spec describes one row. */
static inline void db_pack_row(uint8_t *out, const uint16_t *s, uint32_t count, uint32_t bps, int be, int fill2)
{
    uint64_t bytes = ((uint64_t)count * bps + 7) / 8;
    if (bps == 16) {
        for (uint32_t i = 0; i < count; i++) {
            out[2 * i] = (uint8_t)(be ? s[i] >> 8 : s[i]);
            out[2 * i + 1] = (uint8_t)(be ? s[i] : s[i] >> 8);
        }
    } else {
        uint64_t pos = 0;
        for (uint32_t i = 0; i < count; i++) db_put_bits(out, &pos, s[i], bps);
    }
    if (fill2)
        for (uint64_t i = 0; i < bytes; i++) out[i] = db_rev(out[i]);
}

/* ---- packed DNG ---- */

typedef struct db_dng_opts {
    uint32_t bps;            /* 1..16 (values above are written as given, for error tests)   */
    int      be;             /* file byte order                                                */
    uint32_t fill_order;     /* 1 or 2 (0: no tag)                                             */
    uint32_t rows_per_strip; /* strips: 0 = one strip                                          */
    uint32_t tile_w, tile_h; /* nonzero: tiles instead of strips                               */
    uint32_t compression;    /* 1                                                              */
    uint32_t photometric;    /* 32803                                                          */
    int64_t  len_adjust;     /* added to every StripByteCounts / TileByteCounts value         */
} db_dng_opts;

#define DB_DNG_DEFAULTS {14, 0, 0, 0, 0, 0, 1, 32803, 0}

typedef struct db_build {
    tb_file  f;
    uint8_t *chunk[TB_MAX_BLOB];
    int      nchunk;
} db_build;

static inline void db_build_free(db_build *b)
{
    for (int i = 0; i < b->nchunk; i++) free(b->chunk[i]);
    free(b);
}

/* The samples of the CFA cut into strips or tiles. Tile padding gets the value 0x2AAA & mask. */
static inline uint8_t *db_dng(const uint16_t *cfa, uint32_t W, uint32_t H, const db_dng_opts *o, size_t *len)
{
    db_build *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    tb_file *f = &b->f;
    tb_init(f, o->be);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    uint32_t bps = o->bps, mask = bps >= 16 ? 0xFFFFu : (1u << bps) - 1;
    uint32_t sbps = bps > 16 ? 16 : bps;
    int tiled = o->tile_w && o->tile_h;
    uint32_t cw = tiled ? o->tile_w : W, chh = tiled ? o->tile_h : (o->rows_per_strip ? o->rows_per_strip : H);
    uint32_t across = tiled ? (W + cw - 1) / cw : 1, down = (H + chh - 1) / chh;
    uint32_t n = across * down;
    if (n > 8) { free(b); return NULL; } /* tiff_build.h: at most 8 offsets per tag */
    uint64_t row_bytes = ((uint64_t)cw * sbps + 7) / 8;
    uint32_t lens[8];
    int blobs[8];
    uint16_t *tmp = malloc(sizeof *tmp * cw);
    for (uint32_t ty = 0; ty < down; ty++)
        for (uint32_t tx = 0; tx < across; tx++) {
            uint32_t rows = tiled ? chh : (ty * chh + chh > H ? H - ty * chh : chh);
            size_t sz = (size_t)(rows * row_bytes);
            uint8_t *c = calloc(1, sz ? sz : 1);
            for (uint32_t r = 0; r < rows; r++) {
                for (uint32_t i = 0; i < cw; i++) {
                    uint32_t x = tx * cw + i, y = ty * chh + r;
                    tmp[i] = (uint16_t)((x < W && y < H ? cfa[(size_t)y * W + x] : 0x2AAA) & mask);
                }
                db_pack_row(c + r * row_bytes, tmp, cw, sbps, o->be, o->fill_order == 2);
            }
            uint32_t k = ty * across + tx;
            b->chunk[b->nchunk++] = c;
            blobs[k] = tb_blob(f, c, sz);
            lens[k] = (uint32_t)((int64_t)sz + o->len_adjust);
        }
    free(tmp);
    tb_bytes(f, ifd0, 0xC612, 1, 4, (uint8_t[]){1, 4, 0, 0});
    tb_ascii(f, ifd0, 0x010F, "OKTEST");
    tb_ascii(f, ifd0, 0x0110, "OKTEST DNG");
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){(uint16_t)bps});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){(uint16_t)o->compression});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){(uint16_t)o->photometric});
    if (o->fill_order) tb_u16(f, ifd0, 0x010A, 1, (uint16_t[]){(uint16_t)o->fill_order});
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    if (tiled) {
        tb_u32(f, ifd0, 0x0142, 1, &cw);
        tb_u32(f, ifd0, 0x0143, 1, &chh);
        tb_refs(f, ifd0, 0x0144, 4, TB_BLOB, (int)n, blobs);
        tb_u32(f, ifd0, 0x0145, n, lens);
    } else {
        tb_refs(f, ifd0, 0x0111, 4, TB_BLOB, (int)n, blobs);
        tb_u32(f, ifd0, 0x0116, 1, &chh);
        tb_u32(f, ifd0, 0x0117, n, lens);
    }
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, (uint8_t[]){1, 2, 0, 1}); /* GBRG, as the Q2 */
    tb_u16(f, ifd0, 0xC61D, 1, (uint16_t[]){(uint16_t)mask});
    uint8_t *p = tb_layout(f, len);
    db_build_free(b);
    return p;
}

/* ---- ARW2 ---- */

/*
 * One block from 16 codes. codes[imax] is written as the max and codes[imin] as the min; every
 * other code c is written as the delta (c - min) >> sh, sh derived from max - min, so the caller
 * chooses codes the format can hold (or checks the clamp). Deltas are 7 bits, LSB first, from
 * bit 30 of the little-endian 128-bit block.
 */
static inline void db_arw2_block(uint8_t out[16], const uint16_t codes[16], unsigned imax, unsigned imin)
{
    int max = codes[imax] & 0x7FF, min = codes[imin] & 0x7FF;
    int sh = 0;
    while (sh < 4 && (0x80 << sh) <= max - min) sh++;
    uint64_t w[2] = {0, 0};
    uint64_t head = (uint64_t)max | (uint64_t)min << 11 | (uint64_t)(imax & 15) << 22 | (uint64_t)(imin & 15) << 26;
    w[0] = head;
    unsigned pos = 30;
    for (unsigned i = 0; i < 16; i++) {
        if (i == imax || i == imin) continue;
        uint32_t d = (uint32_t)(((int)codes[i] - min) >> sh) & 0x7F;
        for (unsigned b = 0; b < 7 && pos + b < 128; b++)
            if (d >> b & 1) w[(pos + b) >> 6] |= (uint64_t)1 << ((pos + b) & 63);
        pos += 7;
    }
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)(w[0] >> (8 * i));
        out[8 + i] = (uint8_t)(w[1] >> (8 * i));
    }
}

/*
 * An ARW (Make SONY, raw data in IFD0) around ready ARW2 strip bytes of W x H (W bytes per row).
 * knots: SonyToneCurve, or NULL for none. rows_per_strip 0: one strip. len_adjust is added to
 * StripByteCounts. raw_type is SonyRawFileType (2 for ARW2).
 */
static inline uint8_t *db_arw_ex(const uint8_t *strip, uint32_t W, uint32_t H, const uint16_t *knots,
                          uint32_t rows_per_strip, int64_t len_adjust, uint32_t raw_type, size_t *len)
{
    db_build *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    tb_file *f = &b->f;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    uint32_t rps = rows_per_strip ? rows_per_strip : H;
    uint32_t n = (H + rps - 1) / rps;
    if (n > 8) { free(b); return NULL; }
    int blobs[8];
    uint32_t lens[8];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t rows = i * rps + rps > H ? H - i * rps : rps;
        blobs[i] = tb_blob(f, strip + (size_t)i * rps * W, (size_t)rows * W);
        lens[i] = (uint32_t)((int64_t)rows * W + len_adjust);
    }
    tb_ascii(f, ifd0, 0x010F, "SONY");
    tb_ascii(f, ifd0, 0x0110, "OKTEST-ARW");
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){12});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){32767});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){32803});
    tb_refs(f, ifd0, 0x0111, 4, TB_BLOB, (int)n, blobs);
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    tb_u32(f, ifd0, 0x0116, 1, &rps);
    tb_u32(f, ifd0, 0x0117, n, lens);
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, (uint8_t[]){0, 1, 1, 2}); /* RGGB */
    tb_u16(f, ifd0, 0x7000, 1, (uint16_t[]){(uint16_t)raw_type});
    if (knots) tb_u16(f, ifd0, 0x7010, 4, knots);
    tb_u16(f, ifd0, 0x7310, 4, (uint16_t[]){512, 512, 512, 512});
    tb_u16(f, ifd0, 0xC61D, 1, (uint16_t[]){16383});
    uint8_t *p = tb_layout(f, len);
    db_build_free(b);
    return p;
}

static inline uint8_t *db_arw(const uint8_t *strip, uint32_t W, uint32_t H, const uint16_t *knots,
                       uint32_t rows_per_strip, size_t *len)
{
    return db_arw_ex(strip, W, H, knots, rows_per_strip, 0, 2, len);
}

/* The Sony tone-curve knots of the v1 bodies (tools/corpus/REPORT.md). */
static const uint16_t db_sony_knots[4] = {8000, 10400, 12900, 14100};

/*
 * The stored value of 11-bit code c for monotone knots, from the segment description (slope 2^i
 * on segment i of the 12-bit index, value read at index 2c). Written as a sum over segments, not
 * as the decoder's table walk.
 */
static inline uint32_t db_curve_value(const uint16_t knots[4], uint32_t c)
{
    uint32_t k[6] = {0, 0, 0, 0, 0, 4095};
    for (int i = 0; i < 4; i++) k[i + 1] = (knots[i] >> 2) & 0xFFF;
    uint32_t j = 2 * c, v = 0;
    for (int i = 0; i < 5; i++) {
        if (j <= k[i]) break;
        uint32_t top = j < k[i + 1] ? j : k[i + 1];
        v += (top - k[i]) << i;
    }
    return v;
}

#endif /* DECODE_BUILD_H */
