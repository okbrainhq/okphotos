/*
 * base_build.h - synthetic RAW files for the base-image tests, the base bench and the base
 * fuzz target (WP-A4). Every byte comes from this code; no real photo is used.
 *
 * Unlike decode_build.h, these files name a camera that has a profile, so they are developable,
 * and they carry the tags stages 2, 3 and 6 read: black and white levels, the active area, the
 * default crop, the as-shot white balance, an optional LinearizationTable.
 *
 *     bb_opts o = BB_DEFAULTS;  o.model = "ILCE-7CM2";  o.cfa = BB_RGGB;  ...
 *     uint8_t *file = bb_dng(cfa, W, H, &o, &len);   uncompressed DNG of a uint16 CFA
 *     uint8_t *file = bb_arw(strip, W, H, model, wb_rggb, &len);   ARW around ARW2 bytes
 *
 * Header-only; include from one program at a time. Files are malloc'd; free them after
 * okp_close (okp_open_mem keeps the pointer).
 */
#ifndef BASE_BUILD_H
#define BASE_BUILD_H

#include "decode_build.h"

/* CFAPattern bytes (0 red, 1 green, 2 blue), row-major, at the active area's origin. */
#define BB_RGGB {0, 1, 1, 2}
#define BB_GRBG {1, 0, 2, 1}
#define BB_GBRG {1, 2, 0, 1}
#define BB_BGGR {2, 1, 1, 0}

typedef struct bb_opts {
    const char *model;         /* EXIF Model: selects the camera profile                         */
    uint8_t     cfa[4];
    uint32_t    bps;           /* 8, 14 or 16 are the useful ones                                */
    uint16_t    black[4];      /* BlackLevel, 2 x 2 at the active area's origin                  */
    uint32_t    white;         /* WhiteLevel                                                     */
    int         has_active;
    uint32_t    active[4];     /* ActiveArea in DNG order: top, left, bottom, right              */
    int         has_crop;
    uint32_t    crop[4];       /* DefaultCropOrigin x, y and DefaultCropSize w, h (relative to
                                  the active area, as DNG defines them)                          */
    int         has_neutral;
    uint32_t    neutral[3];    /* AsShotNeutral numerators over 10000                            */
    const uint16_t *lin;       /* LinearizationTable, at most 256 entries                        */
    uint32_t    lin_n;
    int64_t     len_adjust;    /* added to StripByteCounts (a negative value is harmless, a
                                  positive one makes the strip run past the end: truncated)      */
    uint32_t    photometric;   /* 32803 (CFA)                                                    */
    /* Called with the file under construction and its only IFD just before layout, to add
     * tags of the caller's own (opcode lists, an orientation: core/tests/lens_build.h). */
    void      (*extra)(tb_file *f, int ifd0, void *arg);
    void       *extra_arg;
} bb_opts;

#define BB_DEFAULTS {"LEICA Q2", BB_RGGB, 16, {512, 512, 512, 512}, 16383, 0, {0, 0, 0, 0}, 0, {0, 0, 0, 0}, \
                     1, {5000, 10000, 6250}, NULL, 0, 0, 32803, NULL, NULL}

/* One strip, samples of `bps` bits (16: whole little-endian words, which keeps big files quick
 * to build; other depths packed MSB first as the DNG specification says). */
static inline uint8_t *bb_dng(const uint16_t *cfa, uint32_t W, uint32_t H, const bb_opts *o, size_t *len)
{
    tb_file *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    const uint32_t bps = o->bps;
    const uint64_t row_bytes = ((uint64_t)W * bps + 7) / 8;
    const size_t sz = (size_t)(row_bytes * H);
    uint8_t *strip = calloc(1, sz ? sz : 1);
    if (!strip) {
        free(f);
        return NULL;
    }
    if (bps == 16) {
        for (size_t i = 0; i < (size_t)W * H; i++) {
            strip[2 * i] = (uint8_t)cfa[i];
            strip[2 * i + 1] = (uint8_t)(cfa[i] >> 8);
        }
    } else {
        for (uint32_t y = 0; y < H; y++) db_pack_row(strip + y * row_bytes, cfa + (size_t)y * W, W, bps, 0, 0);
    }
    int blob = tb_blob(f, strip, sz);
    uint32_t count = (uint32_t)((int64_t)sz + o->len_adjust);

    tb_bytes(f, ifd0, 0xC612, 1, 4, (uint8_t[]){1, 4, 0, 0});
    tb_ascii(f, ifd0, 0x010F, "OKTEST");
    tb_ascii(f, ifd0, 0x0110, o->model);
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){(uint16_t)bps});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){1});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){(uint16_t)o->photometric});
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    tb_ref(f, ifd0, 0x0111, TB_BLOB, blob);
    tb_u32(f, ifd0, 0x0116, 1, &H);
    tb_u32(f, ifd0, 0x0117, 1, &count);
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, o->cfa);
    tb_u16(f, ifd0, 0xC619, 2, (uint16_t[]){2, 2});
    tb_u16(f, ifd0, 0xC61A, 4, o->black);
    tb_u32(f, ifd0, 0xC61D, 1, &o->white);
    if (o->lin && o->lin_n) tb_u16(f, ifd0, 0xC618, o->lin_n, o->lin);
    if (o->has_active) tb_u32(f, ifd0, 0xC68D, 4, o->active);
    if (o->has_crop) {
        tb_u32(f, ifd0, 0xC61F, 2, o->crop);
        tb_u32(f, ifd0, 0xC620, 2, o->crop + 2);
    }
    if (o->has_neutral) {
        int32_t nd[6];
        for (int i = 0; i < 3; i++) {
            nd[2 * i] = (int32_t)o->neutral[i];
            nd[2 * i + 1] = 10000;
        }
        tb_rat(f, ifd0, 0xC628, 5, 3, nd);
    }
    if (o->extra) o->extra(f, ifd0, o->extra_arg);
    uint8_t *p = tb_layout(f, len);
    free(strip);
    free(f);
    return p;
}

/* An ARW (Make SONY, raw data in IFD0, RGGB, black 512, white 16383) around ready ARW2 strip
 * bytes of W x H, for a Sony model that has a profile. wb: WB_RGGBLevels (0x7313). */
static inline uint8_t *bb_arw(const uint8_t *strip, uint32_t W, uint32_t H, const char *model, const int16_t wb[4],
                              size_t *len)
{
    tb_file *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    int blob = tb_blob(f, strip, (size_t)W * H);
    uint32_t count = W * H;
    tb_ascii(f, ifd0, 0x010F, "SONY");
    tb_ascii(f, ifd0, 0x0110, model);
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){12});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){32767});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){32803});
    tb_ref(f, ifd0, 0x0111, TB_BLOB, blob);
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    tb_u32(f, ifd0, 0x0116, 1, &H);
    tb_u32(f, ifd0, 0x0117, 1, &count);
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, (uint8_t[]){0, 1, 1, 2});
    tb_u16(f, ifd0, 0x7000, 1, (uint16_t[]){2});
    tb_u16(f, ifd0, 0x7010, 4, db_sony_knots);
    tb_u16(f, ifd0, 0x7310, 4, (uint16_t[]){512, 512, 512, 512});
    tb_s16(f, ifd0, 0x7313, 4, wb);
    tb_u16(f, ifd0, 0xC61D, 1, (uint16_t[]){16383});
    uint8_t *p = tb_layout(f, len);
    free(f);
    return p;
}

#endif /* BASE_BUILD_H */
