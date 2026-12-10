/*
 * parse.c - from TIFF IFDs to what the pipeline needs: the raw image, its CFA and levels, the
 * colour tags, Exif, previews, DNG opcode lists and Sony lens data (WP-A1).
 *
 * Tag numbers and meanings:
 *   TIFF 6.0          0x00FE NewSubfileType, 0x0100-0x0117 image structure, 0x0112 Orientation,
 *                     0x0142-0x0145 tiles, 0x0201/0x0202 JPEGInterchangeFormat(Length).
 *   TIFF/EP, Exif     0x828D CFARepeatPatternDim, 0x828E CFAPattern, 0x829A ExposureTime,
 *                     0x829D FNumber, 0x8827 PhotographicSensitivity, 0x8830 SensitivityType,
 *                     0x8832 RecommendedExposureIndex, 0x8833 ISOSpeed, 0x9003 DateTimeOriginal,
 *                     0x9011 OffsetTimeOriginal, 0x9202 ApertureValue, 0x920A FocalLength,
 *                     0xA405 FocalLengthIn35mmFilm, 0xA434 LensModel, GPS 0x0001-0x0006.
 *   DNG 1.4           0xC612 DNGVersion, 0xC616 CFAPlaneColor, 0xC617 CFALayout,
 *                     0xC618 LinearizationTable, 0xC619 BlackLevelRepeatDim, 0xC61A BlackLevel,
 *                     0xC61B/0xC61C BlackLevelDeltaH/V, 0xC61D WhiteLevel,
 *                     0xC61F/0xC620 DefaultCropOrigin/Size, 0xC621/0xC622 ColorMatrix1/2,
 *                     0xC623/0xC624 CameraCalibration1/2, 0xC627 AnalogBalance,
 *                     0xC628 AsShotNeutral, 0xC629 AsShotWhiteXY, 0xC62A BaselineExposure,
 *                     0xC65A/0xC65B CalibrationIlluminant1/2, 0xC68D ActiveArea,
 *                     0xC714/0xC715 ForwardMatrix1/2, 0xC740/0xC741/0xC74E OpcodeList1/2/3,
 *                     0xC7B5 DefaultUserCrop (DNG 1.6).
 *   Sony raw IFD      0x7000 SonyRawFileType, 0x7010 SonyToneCurve, 0x7031/0x7032 vignetting,
 *                     0x7034/0x7035 chromatic aberration, 0x7036/0x7037 distortion,
 *                     0x7310 BlackLevel, 0x7313 WB_RGGBLevels, 0x74C7 SonyCropTopLeft,
 *                     0x74C8 SonyCropSize (public tag documentation; ExifTool names).
 */
#include "container/container.h"
#include "decode/decode.h"
#include "geometry/lens.h"
#include "profile/profile.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- small helpers ---- */

static int tag_u32_or(const okp__tiff *t, int ifd, uint16_t tag, uint32_t dflt, uint32_t *v)
{
    if (okp__tiff_tag_u32(t, ifd, tag, v) != 0) *v = dflt;
    return 0;
}

/* Reads exactly `n` numeric values of a tag into out[]; 0 on success. */
static int tag_f64s(const okp__tiff *t, int ifd, uint16_t tag, double *out, uint32_t n)
{
    const okp__tiff_entry *e = okp__tiff_find(t, ifd, tag);
    if (!e || e->count < n) return -1;
    for (uint32_t i = 0; i < n; i++)
        if (okp__tiff_get_f64(t, e, i, &out[i]) != 0) return -1;
    return 0;
}

/* A tag from the raw IFD, else from IFD0 (DNG allows several raw-level tags in either). */
static int raw_or_ifd0(const okp__container *ct, uint16_t tag)
{
    if (ct->raw.present && okp__tiff_find(&ct->tiff, ct->raw.ifd, tag)) return ct->raw.ifd;
    return ct->ifd0;
}

static int ci_prefix(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++) {
        char a = *s, b = *prefix;
        if (a >= 'a' && a <= 'z') a = (char)(a - 32);
        if (a != b) return 0;
    }
    return 1;
}

/* ---- JPEG size from the SOF marker (ITU-T T.81 annex B) ---- */

int okp__jpeg_size(const uint8_t *p, size_t n, uint32_t *w, uint32_t *h)
{
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return -1;
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (p[pos] != 0xFF) return -1;
        uint8_t m = p[pos + 1];
        if (m == 0xFF) { pos++; continue; }              /* fill byte */
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) { pos += 2; continue; } /* no length */
        if (m == 0xD9 || m == 0xDA) return -1;          /* EOI or SOS before any SOF */
        size_t seg = (size_t)p[pos + 2] << 8 | p[pos + 3];
        if (seg < 2) return -1;
        int sof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if (sof) {
            if (seg < 7 || pos + 9 > n) return -1;
            *h = (uint32_t)p[pos + 5] << 8 | p[pos + 6];
            *w = (uint32_t)p[pos + 7] << 8 | p[pos + 8];
            return *w && *h ? 0 : -1;
        }
        pos += 2 + seg;
    }
    return -1;
}

/* ---- the raw IFD ---- */

/* The full-resolution CFA (or LinearRaw) image: the largest such IFD of the chain or SubIFDs. */
static int find_raw_ifd(const okp__tiff *t)
{
    int best = -1;
    uint64_t best_px = 0;
    for (uint32_t i = 0; i < t->nifd; i++) {
        if (t->ifd[i].role != OKP__IFD_CHAIN && t->ifd[i].role != OKP__IFD_SUB) continue;
        uint32_t photo, sub = 0, w, h;
        if (okp__tiff_tag_u32(t, (int)i, 0x0106, &photo) != 0) continue;
        if (photo != 32803 && photo != 34892) continue;
        okp__tiff_tag_u32(t, (int)i, 0x00FE, &sub);
        if (sub & 1) continue; /* reduced-resolution image */
        if (okp__tiff_tag_u32(t, (int)i, 0x0100, &w) != 0 || okp__tiff_tag_u32(t, (int)i, 0x0101, &h) != 0)
            continue;
        uint64_t px = (uint64_t)w * h;
        if (px > best_px) { best_px = px; best = (int)i; }
    }
    return best;
}

static int read_chunks(okp__container *ct, okp_err *err)
{
    okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    const okp__tiff_entry *offs, *lens;
    uint64_t expect;
    if (okp__tiff_find(t, r->ifd, 0x0144)) { /* TileOffsets */
        r->tiled = 1;
        if (okp__tiff_tag_u32(t, r->ifd, 0x0142, &r->tile_w) != 0 || okp__tiff_tag_u32(t, r->ifd, 0x0143, &r->tile_h) != 0
            || !r->tile_w || !r->tile_h)
            return 0; /* no usable tile table: no chunks */
        offs = okp__tiff_find(t, r->ifd, 0x0144);
        lens = okp__tiff_find(t, r->ifd, 0x0145);
        expect = (uint64_t)((r->width + r->tile_w - 1) / r->tile_w) * ((r->height + r->tile_h - 1) / r->tile_h);
    } else {
        tag_u32_or(t, r->ifd, 0x0116, r->height, &r->rows_per_strip);
        if (r->rows_per_strip == 0 || r->rows_per_strip > r->height) r->rows_per_strip = r->height;
        offs = okp__tiff_find(t, r->ifd, 0x0111);
        lens = okp__tiff_find(t, r->ifd, 0x0117);
        expect = r->rows_per_strip ? (r->height + (uint64_t)r->rows_per_strip - 1) / r->rows_per_strip : 0;
    }
    if (r->planar == 2) expect *= r->samples_per_pixel;
    if (!offs || !lens || offs->count != lens->count || offs->count == 0 || offs->count > OKP__CT_MAX_CHUNKS
        || offs->count != expect)
        return 0;
    uint32_t n = offs->count;
    r->chunk_off = malloc(sizeof *r->chunk_off * n);
    r->chunk_len = malloc(sizeof *r->chunk_len * n);
    if (!r->chunk_off || !r->chunk_len) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    for (uint32_t i = 0; i < n; i++) {
        uint32_t o, l;
        if (okp__tiff_get_u32(t, offs, i, &o) != 0 || okp__tiff_get_u32(t, lens, i, &l) != 0) {
            /* The table itself runs past the end of the file: the data cannot be located. */
            free(r->chunk_off);
            free(r->chunk_len);
            r->chunk_off = r->chunk_len = NULL;
            r->truncated = 1;
            return 0;
        }
        r->chunk_off[i] = o;
        r->chunk_len[i] = l;
        uint64_t end = (uint64_t)o + l;
        if (end > r->data_end) r->data_end = end;
        if (end > ct->n) r->truncated = 1;
    }
    r->nchunks = n;
    return 0;
}

static void read_cfa(okp__container *ct)
{
    okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    const okp__tiff_entry *dim = okp__tiff_find(t, r->ifd, 0x828D);
    const okp__tiff_entry *pat = okp__tiff_find(t, r->ifd, 0x828E);
    uint32_t cw, ch;
    if (!dim || !pat || okp__tiff_get_u32(t, dim, 0, &ch) != 0 || okp__tiff_get_u32(t, dim, 1, &cw) != 0)
        return; /* TIFF/EP: CFARepeatPatternDim is rows, columns */
    if (!cw || !ch || cw > OKP__CT_MAX_CFA || ch > OKP__CT_MAX_CFA || pat->count != cw * ch) return;
    uint8_t plane[8] = {0, 1, 2, 3, 3, 3, 3, 3}; /* CFAPlaneColor default: R, G, B */
    const okp__tiff_entry *pc = okp__tiff_find(t, r->ifd, 0xC616);
    if (pc && pc->count >= 1 && pc->count <= 8) {
        for (uint32_t i = 0; i < pc->count; i++) {
            uint32_t v;
            plane[i] = okp__tiff_get_u32(t, pc, i, &v) == 0 && v <= 2 ? (uint8_t)v : OKP__CFA_OTHER;
        }
    }
    for (uint32_t i = 0; i < cw * ch; i++) {
        uint32_t v;
        if (okp__tiff_get_u32(t, pat, i, &v) != 0) return;
        if (ct->format == OKP__FMT_DNG) r->cfa[i] = v < 8 ? plane[v] : OKP__CFA_OTHER;
        else r->cfa[i] = v <= 2 ? (uint8_t)v : OKP__CFA_OTHER; /* TIFF/EP: 0 R, 1 G, 2 B */
    }
    r->cfa_w = cw;
    r->cfa_h = ch;
    tag_u32_or(t, r->ifd, 0xC617, 1, &r->cfa_layout);
}

static void read_geometry(okp__container *ct)
{
    okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    r->active[0] = 0;
    r->active[1] = 0;
    r->active[2] = r->width;
    r->active[3] = r->height;
    double a[4];
    if (tag_f64s(t, r->ifd, 0xC68D, a, 4) == 0) { /* ActiveArea: top, left, bottom, right */
        if (a[0] >= 0 && a[1] >= 0 && a[2] > a[0] && a[3] > a[1] && a[2] <= r->height && a[3] <= r->width) {
            r->active[0] = (uint32_t)a[1];
            r->active[1] = (uint32_t)a[0];
            r->active[2] = (uint32_t)(a[3] - a[1]);
            r->active[3] = (uint32_t)(a[2] - a[0]);
        }
    }
    double ax = r->active[0], ay = r->active[1], aw = r->active[2], ah = r->active[3];
    r->crop[0] = ax;
    r->crop[1] = ay;
    r->crop[2] = aw;
    r->crop[3] = ah;
    double o[2], s[2];
    int co = raw_or_ifd0(ct, 0xC61F), cs = raw_or_ifd0(ct, 0xC620);
    if (tag_f64s(t, co, 0xC61F, o, 2) == 0 && tag_f64s(t, cs, 0xC620, s, 2) == 0) {
        /* DefaultCropOrigin / Size: horizontal then vertical, relative to the active area. */
        double x0 = fmax(0, o[0]), y0 = fmax(0, o[1]);
        double x1 = fmin(aw, o[0] + s[0]), y1 = fmin(ah, o[1] + s[1]);
        if (x1 - x0 >= 1 && y1 - y0 >= 1) {
            r->crop[0] = ax + x0;
            r->crop[1] = ay + y0;
            r->crop[2] = x1 - x0;
            r->crop[3] = y1 - y0;
            r->has_crop = 1;
        }
    }
    r->user_crop[0] = r->user_crop[1] = 0;
    r->user_crop[2] = r->user_crop[3] = 1;
    double uc[4];
    if (tag_f64s(t, raw_or_ifd0(ct, 0xC7B5), 0xC7B5, uc, 4) == 0) { /* top, left, bottom, right */
        if (uc[0] >= 0 && uc[1] >= 0 && uc[2] <= 1 && uc[3] <= 1 && uc[2] > uc[0] && uc[3] > uc[1]) {
            memcpy(r->user_crop, uc, sizeof uc);
            r->has_user_crop = !(uc[0] == 0 && uc[1] == 0 && uc[2] == 1 && uc[3] == 1);
        }
    }
    uint32_t tl[2], sz[2];
    const okp__tiff_entry *etl = okp__tiff_find(t, r->ifd, 0x74C7), *esz = okp__tiff_find(t, r->ifd, 0x74C8);
    if (okp__tiff_get_u32(t, etl, 0, &tl[0]) == 0 && okp__tiff_get_u32(t, etl, 1, &tl[1]) == 0
        && okp__tiff_get_u32(t, esz, 0, &sz[0]) == 0 && okp__tiff_get_u32(t, esz, 1, &sz[1]) == 0
        && sz[0] && sz[1] && (uint64_t)tl[0] + sz[0] <= r->width && (uint64_t)tl[1] + sz[1] <= r->height) {
        /* Values on the sample set: (404, 8) and 6224 x 4672 inside 7040 x 4688, so the first
           value is the column and the second the row. */
        r->sony_crop[0] = tl[0];
        r->sony_crop[1] = tl[1];
        r->sony_crop[2] = sz[0];
        r->sony_crop[3] = sz[1];
        r->has_sony_crop = 1;
    }
}

/* Index of a CFA colour among Sony's R, G1, G2, B level arrays for pattern position (r, c). */
static int rggb_index(const okp__raw *r, uint32_t row, uint32_t col)
{
    int colour = r->cfa[(row % r->cfa_h) * r->cfa_w + col % r->cfa_w];
    if (colour == OKP__CFA_R) return 0;
    if (colour == OKP__CFA_B) return 3;
    return row % 2 == 0 ? 1 : 2;
}

/* A black or white level: value i of e, finite and within the range of 32-bit samples. */
static int get_level(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, double *v)
{
    double x;
    if (okp__tiff_get_f64(t, e, i, &x) != 0 || !(x >= 0 && x <= 4294967295.0)) return -1;
    *v = x;
    return 0;
}

static int read_levels(okp__container *ct, okp_err *err)
{
    okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    r->black_w = r->black_h = 1;
    r->black[0] = 0;
    int ifd = raw_or_ifd0(ct, 0xC61A);
    const okp__tiff_entry *bl = okp__tiff_find(t, ifd, 0xC61A);
    if (bl) {
        uint32_t rh = 1, rw = 1;
        const okp__tiff_entry *rd = okp__tiff_find(t, raw_or_ifd0(ct, 0xC619), 0xC619);
        if (rd && (okp__tiff_get_u32(t, rd, 0, &rh) != 0 || okp__tiff_get_u32(t, rd, 1, &rw) != 0)) rh = rw = 0;
        uint32_t spp = r->samples_per_pixel ? r->samples_per_pixel : 1;
        if (rh && rw && rh <= OKP__CT_MAX_CFA && rw <= OKP__CT_MAX_CFA && spp == 1 && bl->count == rh * rw) {
            int ok = 1;
            for (uint32_t i = 0; i < rh * rw; i++) ok &= get_level(t, bl, i, &r->black[i]) == 0;
            if (ok) { r->black_w = rw; r->black_h = rh; }
            else memset(r->black, 0, sizeof r->black);
        } else if (bl->count >= 1) {
            if (get_level(t, bl, 0, &r->black[0]) != 0) r->black[0] = 0;
        }
        /* BlackLevelDeltaH (one per active column) and DeltaV (one per active row). */
        const okp__tiff_entry *dh = okp__tiff_find(t, raw_or_ifd0(ct, 0xC61B), 0xC61B);
        const okp__tiff_entry *dv = okp__tiff_find(t, raw_or_ifd0(ct, 0xC61C), 0xC61C);
        if (dh && dh->count == r->active[2]) {
            r->black_delta_h = malloc(sizeof(float) * dh->count);
            if (!r->black_delta_h) return okp__fail(err, OKP_E_NOMEM, "out of memory");
            for (uint32_t i = 0; i < dh->count; i++) {
                double v = 0;
                if (okp__tiff_get_f64(t, dh, i, &v) != 0 || !(fabs(v) <= 65535)) v = 0;
                r->black_delta_h[i] = (float)v;
            }
        }
        if (dv && dv->count == r->active[3]) {
            r->black_delta_v = malloc(sizeof(float) * dv->count);
            if (!r->black_delta_v) return okp__fail(err, OKP_E_NOMEM, "out of memory");
            for (uint32_t i = 0; i < dv->count; i++) {
                double v = 0;
                if (okp__tiff_get_f64(t, dv, i, &v) != 0 || !(fabs(v) <= 65535)) v = 0;
                r->black_delta_v[i] = (float)v;
            }
        }
    } else {
        /* Sony BlackLevel 0x7310: four values in R, G1, G2, B order. */
        const okp__tiff_entry *sb = okp__tiff_find(t, r->ifd, 0x7310);
        double v[4];
        int ok = sb && sb->count >= 4;
        for (int i = 0; ok && i < 4; i++) ok = get_level(t, sb, (uint32_t)i, &v[i]) == 0;
        if (ok && r->cfa_w == 2 && r->cfa_h == 2) {
            r->black_w = r->black_h = 2;
            for (uint32_t i = 0; i < 4; i++) r->black[i] = v[rggb_index(r, i / 2, i % 2)];
        } else if (ok) {
            r->black[0] = v[0];
        }
    }

    /* WhiteLevel (0xC61D), one per sample; the ARW raw IFD carries the DNG tag too. */
    double maxv = r->bits_per_sample >= 1 && r->bits_per_sample <= 32 ? ldexp(1, (int)r->bits_per_sample) - 1 : 65535;
    for (int i = 0; i < 4; i++) r->white[i] = maxv;
    const okp__tiff_entry *wl = okp__tiff_find(t, raw_or_ifd0(ct, 0xC61D), 0xC61D);
    for (uint32_t i = 0; wl && i < 4 && i < wl->count; i++) {
        double v;
        if (get_level(t, wl, i, &v) == 0 && v > 0) r->white[i] = v;
    }
    for (uint32_t i = wl && wl->count ? wl->count : 1; i < 4; i++) r->white[i] = r->white[0];

    /* LinearizationTable (0xC618). */
    const okp__tiff_entry *lt = okp__tiff_find(t, raw_or_ifd0(ct, 0xC618), 0xC618);
    if (lt && lt->count >= 1 && lt->count <= 65536) {
        r->linearization = malloc(sizeof(uint16_t) * lt->count);
        if (!r->linearization) return okp__fail(err, OKP_E_NOMEM, "out of memory");
        for (uint32_t i = 0; i < lt->count; i++) {
            uint32_t v;
            if (okp__tiff_get_u32(t, lt, i, &v) != 0 || v > 65535) {
                free(r->linearization);
                r->linearization = NULL;
                break;
            }
            r->linearization[i] = (uint16_t)v;
        }
        if (r->linearization) r->linearization_n = lt->count;
    }

    /* SonyToneCurve (0x7010): four knots. */
    const okp__tiff_entry *tc = okp__tiff_find(t, r->ifd, 0x7010);
    if (tc && tc->count == 4) {
        int ok = 1;
        for (uint32_t i = 0; i < 4; i++) ok &= okp__tiff_get_u32(t, tc, i, &r->tone_curve[i]) == 0;
        r->has_tone_curve = ok;
    }

    /* Bit depth of the decoded samples: the white level can need more bits than BitsPerSample
       (the RX100 VII says 12 but its ARW2 data expands through the tone curve to 14 bits). */
    uint32_t b = r->bits_per_sample;
    double wmax = r->white[0];
    if (r->linearization_n) wmax = 0; /* white then refers to the linearized range */
    while (b < 16 && wmax > ldexp(1, (int)b) - 1) b++;
    r->bits = b;
    return 0;
}

static okp__codec pick_codec(const okp__container *ct)
{
    const okp__raw *r = &ct->raw;
    if (ct->format == OKP__FMT_DNG) {
        if (r->compression == 1) return OKP__CODEC_DNG_PACKED;
        if (r->compression == 7) return OKP__CODEC_DNG_LJPEG;
        return OKP__CODEC_OTHER;
    }
    if (ct->format == OKP__FMT_ARW) {
        if (r->compression == 7) return OKP__CODEC_ARW_LOSSLESS;
        if (r->compression == 1) return OKP__CODEC_ARW_UNCOMPRESSED;
        if (r->compression == 32767) {
            /* SonyRawFileType: 0 uncompressed 14 bit, 1 uncompressed 12 bit, 2 compressed (ARW2),
               3 / 4 lossless compressed. Older files without the tag: one byte per pixel is ARW2. */
            switch (r->sony_raw_file_type) {
            case 0: case 1: return OKP__CODEC_ARW_UNCOMPRESSED;
            case 2: return OKP__CODEC_ARW2;
            case 3: case 4: return OKP__CODEC_ARW_LOSSLESS;
            default: break;
            }
            if (r->nchunks == 1 && r->chunk_len[0] == (uint64_t)r->width * r->height) return OKP__CODEC_ARW2;
            if (r->nchunks == 1 && r->chunk_len[0] >= (uint64_t)r->width * r->height * 2)
                return OKP__CODEC_ARW_UNCOMPRESSED;
        }
    }
    return OKP__CODEC_OTHER;
}

static int read_raw(okp__container *ct, const okp_ctx_opts *limits, okp_err *err)
{
    okp__raw *r = &ct->raw;
    const okp__tiff *t = &ct->tiff;
    r->sony_raw_file_type = -1;
    r->ifd = find_raw_ifd(t);
    if (r->ifd < 0) return 0;
    if (okp__tiff_tag_u32(t, r->ifd, 0x0100, &r->width) != 0 || okp__tiff_tag_u32(t, r->ifd, 0x0101, &r->height) != 0
        || !r->width || !r->height || r->width > 65535 || r->height > 65535)
        return 0;
    if ((uint64_t)r->width * r->height > limits->max_pixels)
        return okp__fail(err, OKP_E_LIMIT, "raw image of %ux%u exceeds the pixel limit",
                         (unsigned)r->width, (unsigned)r->height);
    r->present = 1;
    tag_u32_or(t, r->ifd, 0x0102, 0, &r->bits_per_sample);
    if (r->bits_per_sample > 32) r->bits_per_sample = 0;
    tag_u32_or(t, r->ifd, 0x0103, 1, &r->compression);
    tag_u32_or(t, r->ifd, 0x0106, 0, &r->photometric);
    tag_u32_or(t, r->ifd, 0x0115, 1, &r->samples_per_pixel);
    if (r->samples_per_pixel == 0 || r->samples_per_pixel > 8) r->samples_per_pixel = 1;
    tag_u32_or(t, r->ifd, 0x011C, 1, &r->planar);
    tag_u32_or(t, r->ifd, 0x010A, 1, &r->fill_order);
    uint32_t ft;
    if (okp__tiff_tag_u32(t, r->ifd, 0x7000, &ft) == 0 && ft < 256) r->sony_raw_file_type = (int)ft;
    int rc = read_chunks(ct, err);
    if (rc) return rc;
    read_cfa(ct);
    read_geometry(ct);
    if ((rc = read_levels(ct, err)) != 0) return rc;
    r->codec = pick_codec(ct);
    return 0;
}

/* ---- colour ---- */

/* A 3 x 3 colour matrix. Four-colour cameras (3 x 4, 12 values) are not supported in v1. */
static void read_matrix(const okp__container *ct, uint16_t tag, int *has, double m[9])
{
    int ifd = raw_or_ifd0(ct, tag);
    const okp__tiff_entry *e = okp__tiff_find(&ct->tiff, ifd, tag);
    *has = e && e->count == 9 && tag_f64s(&ct->tiff, ifd, tag, m, 9) == 0;
}

static void read_color(okp__container *ct)
{
    okp__color *c = &ct->color;
    const okp__tiff *t = &ct->tiff;
    c->colors = 3;
    read_matrix(ct, 0xC621, &c->has_cm[0], c->cm[0]);
    read_matrix(ct, 0xC622, &c->has_cm[1], c->cm[1]);
    read_matrix(ct, 0xC714, &c->has_fm[0], c->fm[0]);
    read_matrix(ct, 0xC715, &c->has_fm[1], c->fm[1]);
    read_matrix(ct, 0xC623, &c->has_cc[0], c->cc[0]);
    read_matrix(ct, 0xC624, &c->has_cc[1], c->cc[1]);
    okp__tiff_tag_u32(t, raw_or_ifd0(ct, 0xC65A), 0xC65A, &c->illuminant[0]);
    okp__tiff_tag_u32(t, raw_or_ifd0(ct, 0xC65B), 0xC65B, &c->illuminant[1]);
    if (!c->has_cm[0]) c->illuminant[0] = 0;
    if (!c->has_cm[1]) c->illuminant[1] = 0;
    c->has_analog_balance = tag_f64s(t, raw_or_ifd0(ct, 0xC627), 0xC627, c->analog_balance, 3) == 0;
    c->has_neutral = tag_f64s(t, raw_or_ifd0(ct, 0xC628), 0xC628, c->as_shot_neutral, 3) == 0;
    c->has_white_xy = tag_f64s(t, raw_or_ifd0(ct, 0xC629), 0xC629, c->as_shot_white_xy, 2) == 0;
    c->has_baseline_exposure = okp__tiff_tag_f64(t, raw_or_ifd0(ct, 0xC62A), 0xC62A, &c->baseline_exposure) == 0;

    if (c->has_neutral && c->as_shot_neutral[0] > 0 && c->as_shot_neutral[1] > 0 && c->as_shot_neutral[2] > 0) {
        for (int i = 0; i < 3; i++) c->wb_mul[i] = c->as_shot_neutral[1] / c->as_shot_neutral[i];
        c->has_wb = 1;
    }
    if (ct->raw.present) {
        const okp__tiff_entry *wb = okp__tiff_find(t, ct->raw.ifd, 0x7313);
        int64_t v[4];
        int ok = wb && wb->count >= 4;
        for (uint32_t i = 0; ok && i < 4; i++) ok = okp__tiff_get_i64(t, wb, i, &v[i]) == 0 && v[i] > 0 && v[i] < 65536;
        if (ok) {
            c->has_sony_wb = 1;
            for (int i = 0; i < 4; i++) c->sony_wb_rggb[i] = (int32_t)v[i];
            if (!c->has_wb) {
                double g = (v[1] + v[2]) / 2.0;
                c->wb_mul[0] = v[0] / g;
                c->wb_mul[1] = 1;
                c->wb_mul[2] = v[3] / g;
                c->has_wb = 1;
            }
        }
    }
}

/* ---- DNG opcode lists (DNG 1.4 chapter 7; always big-endian) ---- */

static uint32_t be32(const uint8_t *q)
{
    return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
}

static void read_opcodes(okp__container *ct)
{
    static const uint16_t tags[3] = {0xC740, 0xC741, 0xC74E};
    for (int l = 0; l < 3; l++) {
        okp__opcode_list *ol = &ct->opcodes[l];
        const okp__tiff_entry *e = okp__tiff_find(&ct->tiff, raw_or_ifd0(ct, tags[l]), tags[l]);
        if (!e) continue;
        ol->present = 1;
        size_t len;
        const uint8_t *q = okp__tiff_bytes(&ct->tiff, e, &len);
        if (!q || len < 4 || len > UINT32_MAX) continue;
        ol->data = q;
        ol->len = (uint32_t)len;
        uint32_t count = be32(q);
        size_t pos = 4;
        int ok = 1;
        for (uint32_t i = 0; i < count; i++) {
            if (len - pos < 16) { ok = 0; break; }
            uint32_t plen = be32(q + pos + 12);
            if (len - pos - 16 < plen) { ok = 0; break; }
            if (ol->n < OKP__CT_MAX_OPCODES) {
                okp__opcode *op = &ol->op[ol->n++];
                op->id = be32(q + pos);
                op->version = be32(q + pos + 4);
                op->flags = be32(q + pos + 8);
                op->len = plen;
                op->params = q + pos + 16;
            }
            pos += 16 + (size_t)plen;
        }
        ol->valid = ok && count <= OKP__CT_MAX_OPCODES;
    }
}

/* ---- Sony lens parameters ---- */

static void read_sony_param(const okp__container *ct, uint16_t tag, int16_t *v, uint32_t cap, uint32_t *n)
{
    const okp__tiff_entry *e = okp__tiff_find(&ct->tiff, ct->raw.ifd, tag);
    int64_t cnt;
    *n = 0;
    if (!e || e->count < 1 || okp__tiff_get_i64(&ct->tiff, e, 0, &cnt) != 0 || cnt <= 0) return;
    uint32_t m = (uint32_t)(cnt < (int64_t)cap ? cnt : cap);
    if (m > e->count - 1) m = e->count - 1;
    for (uint32_t i = 0; i < m; i++) {
        int64_t x;
        if (okp__tiff_get_i64(&ct->tiff, e, i + 1, &x) != 0 || x < INT16_MIN || x > INT16_MAX) return;
        v[i] = (int16_t)x;
    }
    *n = m;
}

static void read_sony_lens(okp__container *ct)
{
    okp__sony_lens *s = &ct->sony_lens;
    s->status_vignette = s->status_ca = s->status_distortion = -1;
    if (!ct->raw.present) return;
    uint32_t v;
    if (okp__tiff_tag_u32(&ct->tiff, ct->raw.ifd, 0x7031, &v) == 0 && v < 65536) s->status_vignette = (int)v;
    if (okp__tiff_tag_u32(&ct->tiff, ct->raw.ifd, 0x7034, &v) == 0 && v < 65536) s->status_ca = (int)v;
    if (okp__tiff_tag_u32(&ct->tiff, ct->raw.ifd, 0x7036, &v) == 0 && v < 65536) s->status_distortion = (int)v;
    read_sony_param(ct, 0x7032, s->vignette, 32, &s->n_vignette);
    read_sony_param(ct, 0x7035, s->ca, 64, &s->n_ca);
    read_sony_param(ct, 0x7037, s->distortion, 32, &s->n_distortion);
}

/* ---- Exif ---- */

static int digits(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

static int num(const char *s, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) v = v * 10 + (s[i] - '0');
    return v;
}

static void parse_datetime(const char *s, char out[20])
{
    /* Exif: "YYYY:MM:DD HH:MM:SS" */
    out[0] = '\0';
    if (strlen(s) < 19 || !digits(s, 4) || s[4] != ':' || !digits(s + 5, 2) || s[7] != ':' || !digits(s + 8, 2)
        || s[10] != ' ' || !digits(s + 11, 2) || s[13] != ':' || !digits(s + 14, 2) || s[16] != ':'
        || !digits(s + 17, 2))
        return;
    int y = num(s, 4), mo = num(s + 5, 2), d = num(s + 8, 2), h = num(s + 11, 2), mi = num(s + 14, 2),
        se = num(s + 17, 2);
    if (y < 1 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return;
    memcpy(out, s, 19);
    out[4] = out[7] = '-';
    out[10] = 'T';
    out[19] = '\0';
}

static void parse_offset(const char *s, char out[7])
{
    /* Exif 2.31 OffsetTimeOriginal: "+HH:MM" */
    out[0] = '\0';
    if (strlen(s) != 6 || (s[0] != '+' && s[0] != '-') || !digits(s + 1, 2) || s[3] != ':' || !digits(s + 4, 2))
        return;
    if (num(s + 1, 2) > 14 || num(s + 4, 2) > 59) return;
    memcpy(out, s, 7);
}

static double positive(double v)
{
    return v > 0 && v < 1e9 ? v : 0;
}

static void read_gps(okp__container *ct)
{
    const okp__tiff *t = &ct->tiff;
    int g = ct->gps_ifd;
    if (g < 0) return;
    char lat_ref[4], lon_ref[4];
    double lat[3], lon[3];
    if (okp__tiff_tag_str(t, g, 0x0001, lat_ref, sizeof lat_ref) < 1 || okp__tiff_tag_str(t, g, 0x0003, lon_ref, sizeof lon_ref) < 1
        || tag_f64s(t, g, 0x0002, lat, 3) != 0 || tag_f64s(t, g, 0x0004, lon, 3) != 0)
        return;
    double la = lat[0] + lat[1] / 60 + lat[2] / 3600, lo = lon[0] + lon[1] / 60 + lon[2] / 3600;
    if (lat_ref[0] == 'S') la = -la;
    else if (lat_ref[0] != 'N') return;
    if (lon_ref[0] == 'W') lo = -lo;
    else if (lon_ref[0] != 'E') return;
    if (!(la >= -90 && la <= 90 && lo >= -180 && lo <= 180)) return;
    ct->exif.has_gps = 1;
    ct->exif.lat = la;
    ct->exif.lon = lo;
    double alt;
    uint32_t ref = 0;
    if (okp__tiff_tag_f64(t, g, 0x0006, &alt) == 0 && alt < 1e6) {
        okp__tiff_tag_u32(t, g, 0x0005, &ref);
        ct->exif.has_alt = 1;
        ct->exif.alt = ref == 1 ? -alt : alt;
    }
}

static void read_exif(okp__container *ct)
{
    okp__exif *x = &ct->exif;
    const okp__tiff *t = &ct->tiff;
    int e = ct->exif_ifd;
    okp__tiff_tag_str(t, ct->ifd0, 0x010F, x->make, sizeof x->make);
    okp__tiff_tag_str(t, ct->ifd0, 0x0110, x->model, sizeof x->model);
    okp__tiff_tag_str(t, e, 0xA434, x->lens, sizeof x->lens);
    /* Sony writes "----" when no lens reports itself (adapted manual lenses). */
    if (strspn(x->lens, "-") == strlen(x->lens)) x->lens[0] = '\0';
    char buf[64];
    if (okp__tiff_tag_str(t, e, 0x9003, buf, sizeof buf) >= 19) parse_datetime(buf, x->captured_at);
    if (okp__tiff_tag_str(t, e, 0x9011, buf, sizeof buf) > 0) parse_offset(buf, x->utc_offset);

    uint32_t v;
    double d;
    /* ISO: PhotographicSensitivity, unless it saturates at 65535 (Exif 2.3): then ISOSpeed or
       RecommendedExposureIndex. */
    if (okp__tiff_tag_u32(t, e, 0x8827, &v) == 0 && v > 0 && v < 65535) x->iso = v;
    else if (okp__tiff_tag_u32(t, e, 0x8833, &v) == 0 && v > 0) x->iso = v;
    else if (okp__tiff_tag_u32(t, e, 0x8832, &v) == 0 && v > 0) x->iso = v;
    else if (okp__tiff_tag_u32(t, e, 0x8827, &v) == 0 && v > 0) x->iso = v;
    if (okp__tiff_tag_f64(t, e, 0x829A, &d) == 0) x->shutter = positive(d);
    if (okp__tiff_tag_f64(t, e, 0x829D, &d) == 0) x->aperture = positive(d);
    if (x->aperture == 0 && okp__tiff_tag_f64(t, e, 0x9202, &d) == 0 && d > 0 && d < 64)
        x->aperture = pow(2, d / 2); /* APEX ApertureValue: Av = 2 log2(N) */
    if (okp__tiff_tag_f64(t, e, 0x920A, &d) == 0) x->focal = positive(d);
    if (okp__tiff_tag_f64(t, e, 0xA405, &d) == 0) x->focal35 = positive(d);
    x->orientation = 1;
    if (okp__tiff_tag_u32(t, ct->ifd0, 0x0112, &v) == 0 && v >= 1 && v <= 8) x->orientation = v;
    read_gps(ct);
}

/* ---- previews ---- */

static void add_preview(okp__container *ct, int ifd, uint64_t off, uint64_t len)
{
    if (!len || ct->npreview >= OKP__CT_MAX_PREVIEWS) return;
    for (uint32_t i = 0; i < ct->npreview; i++)
        if (ct->preview[i].off == off) return;
    okp__preview pv = {0};
    pv.off = off;
    pv.len = len;
    pv.ifd = ifd;
    if (off >= ct->n) {
        pv.complete = 0;
    } else {
        size_t avail = ct->n - (size_t)off;
        pv.complete = len <= avail;
        const uint8_t *q = ct->p + off;
        size_t have = len < avail ? (size_t)len : avail;
        if (have < 2 || q[0] != 0xFF || q[1] != 0xD8) return; /* not a JPEG stream */
        if (okp__jpeg_size(q, have, &pv.width, &pv.height) != 0) {
            uint32_t w = 0, h = 0;
            okp__tiff_tag_u32(&ct->tiff, ifd, 0x0100, &w);
            okp__tiff_tag_u32(&ct->tiff, ifd, 0x0101, &h);
            if (!w || !h) return;
            pv.width = w;
            pv.height = h;
        }
    }
    if (!pv.complete && (!pv.width || !pv.height)) {
        okp__tiff_tag_u32(&ct->tiff, ifd, 0x0100, &pv.width);
        okp__tiff_tag_u32(&ct->tiff, ifd, 0x0101, &pv.height);
    }
    ct->preview[ct->npreview++] = pv;
}

static void read_previews(okp__container *ct)
{
    const okp__tiff *t = &ct->tiff;
    for (uint32_t i = 0; i < t->nifd; i++) {
        int ifd = (int)i;
        if (t->ifd[i].role != OKP__IFD_CHAIN && t->ifd[i].role != OKP__IFD_SUB) continue;
        if (ct->raw.present && ifd == ct->raw.ifd) continue;
        uint32_t off, len, comp = 1;
        /* Old-style JPEG pointer (TIFF 6.0 section 22), used by ARW IFD0 / IFD1 / IFD2. */
        if (okp__tiff_tag_u32(t, ifd, 0x0201, &off) == 0 && okp__tiff_tag_u32(t, ifd, 0x0202, &len) == 0)
            add_preview(ct, ifd, off, len);
        /* A JPEG-compressed image in one strip (DNG preview IFDs, Compression 7). */
        okp__tiff_tag_u32(t, ifd, 0x0103, &comp);
        const okp__tiff_entry *so = okp__tiff_find(t, ifd, 0x0111), *sb = okp__tiff_find(t, ifd, 0x0117);
        if ((comp == 6 || comp == 7) && so && sb && so->count == 1 && sb->count == 1
            && okp__tiff_get_u32(t, so, 0, &off) == 0 && okp__tiff_get_u32(t, sb, 0, &len) == 0)
            add_preview(ct, ifd, off, len);
    }
    ct->best_preview = -1;
    uint64_t best_px = 0, best_cut_px = 0;
    for (uint32_t i = 0; i < ct->npreview; i++) {
        uint64_t px = (uint64_t)ct->preview[i].width * ct->preview[i].height;
        if (ct->preview[i].complete) {
            if (ct->best_preview < 0 || px > best_px) { best_px = px; ct->best_preview = (int)i; }
        } else if (px >= best_cut_px) {
            best_cut_px = px;
            ct->preview_cut = 1;
        }
    }
    if (ct->best_preview >= 0 && best_cut_px <= best_px) ct->preview_cut = 0;
}

/* ---- derived values ---- */

/*
 * Whether a decoder reads the raw data. The two v1 codecs are accepted on the codec alone, as
 * before WP-A2b. For the codecs of WP-A2b the decoder's own check decides (cheap: the lossless
 * JPEG ones were validated once when their chunk cache was made), so a variant they do not read
 * (Sony M / S sizes, a lossless JPEG process or layout lj92.c refuses, a corrupt stream header)
 * is reported as unsupported_compression at open instead of failing in Develop.
 */
static int codec_readable(const okp__container *ct)
{
    switch (ct->raw.codec) {
    case OKP__CODEC_DNG_PACKED:
    case OKP__CODEC_ARW2: return 1;
    case OKP__CODEC_DNG_LJPEG:
    case OKP__CODEC_ARW_UNCOMPRESSED:
    case OKP__CODEC_ARW_LOSSLESS: return okp__decode_check(ct, NULL) == OKP_OK;
    default: return 0;
    }
}

static void derive(okp__container *ct)
{
    okp__raw *r = &ct->raw;
    if (r->present) {
        /* Whole pixels inside the (possibly fractional) default crop. */
        double x0 = ceil(r->crop[0] - 1e-9), y0 = ceil(r->crop[1] - 1e-9);
        double x1 = floor(r->crop[0] + r->crop[2] + 1e-9), y1 = floor(r->crop[1] + r->crop[3] + 1e-9);
        if (x1 - x0 >= 1 && y1 - y0 >= 1) {
            ct->img_rect[0] = (uint32_t)x0;
            ct->img_rect[1] = (uint32_t)y0;
            ct->img_rect[2] = (uint32_t)(x1 - x0);
            ct->img_rect[3] = (uint32_t)(y1 - y0);
        } else {
            memcpy(ct->img_rect, r->active, sizeof ct->img_rect);
        }
    } else {
        ct->img_rect[0] = ct->img_rect[1] = 0;
        ct->img_rect[2] = ct->tiff_width;
        ct->img_rect[3] = ct->tiff_height;
    }

    ct->user_crop[0] = ct->user_crop[1] = 0;
    ct->user_crop[2] = ct->user_crop[3] = 1;
    if (r->present && r->has_user_crop) {
        ct->user_crop[0] = r->user_crop[1];
        ct->user_crop[1] = r->user_crop[0];
        ct->user_crop[2] = r->user_crop[3] - r->user_crop[1];
        ct->user_crop[3] = r->user_crop[2] - r->user_crop[0];
        ct->has_user_crop = 1;
    } else if (r->present && r->has_sony_crop && ct->img_rect[2] && ct->img_rect[3]) {
        const uint32_t *sc = r->sony_crop, *ir = ct->img_rect;
        /* The Sony crop counts when it differs from the base and lies inside it. */
        if ((sc[0] != ir[0] || sc[1] != ir[1] || sc[2] != ir[2] || sc[3] != ir[3]) && sc[0] >= ir[0] && sc[1] >= ir[1]
            && (uint64_t)sc[0] + sc[2] <= (uint64_t)ir[0] + ir[2] && (uint64_t)sc[1] + sc[3] <= (uint64_t)ir[1] + ir[3]) {
            ct->user_crop[0] = (double)(sc[0] - ir[0]) / ir[2];
            ct->user_crop[1] = (double)(sc[1] - ir[1]) / ir[3];
            ct->user_crop[2] = (double)sc[2] / ir[2];
            ct->user_crop[3] = (double)sc[3] / ir[3];
            ct->has_user_crop = 1;
        }
    }

    /* What the opcode lists and Sony's lens tables amount to (WP-A7, geometry/lens.h): the
       corrections the file carries usable data for, and whether it needs an opcode the core
       cannot apply. */
    okp__lens_plan *plan = malloc(sizeof *plan);
    int opcode_missing = 1; /* without a plan nothing is known about the lists */
    if (plan) {
        okp__lens_plan_build(ct, plan);
        ct->lens_flags = plan->data;
        opcode_missing = plan->unsupported[0] != '\0';
        free(plan);
    }
    ct->flags = ct->lens_flags;
    if (ct->best_preview >= 0) ct->flags |= OKP_IMG_HAS_PREVIEW;
    if (r->present && r->truncated) ct->flags |= OKP_IMG_TRUNCATED;

    int rgb_bayer = r->cfa_w == 2 && r->cfa_h == 2 && r->cfa_layout == 1;
    for (int i = 0; rgb_bayer && i < 4; i++) rgb_bayer = r->cfa[i] <= OKP__CFA_B;
    if (!r->present) ct->reason = "not_raw";
    else if (r->truncated) ct->reason = "truncated";
    else if (!codec_readable(ct) || !rgb_bayer || !r->nchunks || r->samples_per_pixel != 1 || r->photometric != 32803)
        ct->reason = "unsupported_compression";
    else if (!okp__profile_for_container(ct)) ct->reason = "unsupported_camera"; /* no profile (WP-A3) */
    else if (opcode_missing) ct->reason = "unsupported_opcode"; /* a mandatory DNG opcode (WP-A7) */
    else ct->reason = NULL;
    if (!ct->reason) ct->flags |= OKP_IMG_DEVELOPABLE;
}

/* ---- entry point ---- */

int okp__container_parse(okp__container *ct, const uint8_t *p, size_t n, const okp_ctx_opts *limits, okp_err *err)
{
    memset(ct, 0, sizeof *ct);
    ct->p = p;
    ct->n = n;
    ct->exif_ifd = ct->gps_ifd = -1;
    ct->best_preview = -1;
    ct->raw.ifd = -1;
    ct->raw.sony_raw_file_type = -1;
    if (n == 0) return okp__fail(err, OKP_E_FORMAT, "empty file (0 bytes)");
    int rc = okp__tiff_parse(&ct->tiff, p, n, err);
    if (rc) return rc;
    const okp__tiff *t = &ct->tiff;
    ct->ifd0 = 0;
    for (uint32_t i = 0; i < t->nifd; i++) {
        /* The Exif and GPS IFDs of IFD0 (DNG and ARW keep them there). */
        if (t->ifd[i].parent == 0 && t->ifd[i].role == OKP__IFD_EXIF && ct->exif_ifd < 0) ct->exif_ifd = (int)i;
        if (t->ifd[i].parent == 0 && t->ifd[i].role == OKP__IFD_GPS && ct->gps_ifd < 0) ct->gps_ifd = (int)i;
    }

    const okp__tiff_entry *dv = okp__tiff_find(t, 0, 0xC612);
    char make[64] = "";
    okp__tiff_tag_str(t, 0, 0x010F, make, sizeof make);
    if (dv && dv->count == 4) {
        ct->format = OKP__FMT_DNG;
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t v = 0;
            okp__tiff_get_u32(t, dv, i, &v);
            ct->dng_version[i] = (uint8_t)v;
        }
    } else if ((ci_prefix(make, "SONY") || okp__tiff_find(t, 0, 0xC634) /* SR2Private */) && find_raw_ifd(t) >= 0) {
        /* A Sony file with a CFA image. Sony-made TIFFs without one (film scans) stay TIFF. */
        ct->format = OKP__FMT_ARW;
    } else {
        ct->format = OKP__FMT_TIFF;
    }

    if ((rc = read_raw(ct, limits, err)) != 0) goto fail;
    if (!ct->raw.present) {
        okp__tiff_tag_u32(t, 0, 0x0100, &ct->tiff_width);
        okp__tiff_tag_u32(t, 0, 0x0101, &ct->tiff_height);
        if ((uint64_t)ct->tiff_width * ct->tiff_height > limits->max_pixels) {
            rc = okp__fail(err, OKP_E_LIMIT, "image of %ux%u exceeds the pixel limit", (unsigned)ct->tiff_width,
                           (unsigned)ct->tiff_height);
            goto fail;
        }
    }
    read_color(ct);
    read_opcodes(ct);
    read_sony_lens(ct);
    read_exif(ct);
    read_previews(ct);
    /* Lossless JPEG raw data: validate it once and make the decoders' chunk cache (WP-A2b). */
    if ((rc = okp__chunk_cache_new(ct, &ct->chunk_cache, err)) != OKP_OK) goto fail;
    derive(ct);
    return OKP_OK;
fail:
    okp__container_free(ct);
    return rc;
}

void okp__container_free(okp__container *ct)
{
    free(ct->raw.chunk_off);
    free(ct->raw.chunk_len);
    free(ct->raw.black_delta_h);
    free(ct->raw.black_delta_v);
    free(ct->raw.linearization);
    ct->raw.chunk_off = ct->raw.chunk_len = NULL;
    ct->raw.black_delta_h = ct->raw.black_delta_v = NULL;
    ct->raw.linearization = NULL;
    okp__chunk_cache_free(ct->chunk_cache);
    ct->chunk_cache = NULL;
    okp__tiff_free(&ct->tiff);
}

/* ---- accessors ---- */

const char *okp__codec_name(okp__codec c)
{
    switch (c) {
    case OKP__CODEC_DNG_PACKED: return "dng_packed";
    case OKP__CODEC_ARW2: return "arw2";
    case OKP__CODEC_DNG_LJPEG: return "dng_ljpeg";
    case OKP__CODEC_ARW_UNCOMPRESSED: return "arw_uncompressed";
    case OKP__CODEC_ARW_LOSSLESS: return "arw_lossless";
    case OKP__CODEC_OTHER: return "other";
    default: return NULL;
    }
}

int okp__raw_cfa_color(const okp__raw *r, uint32_t x, uint32_t y)
{
    if (!r->cfa_w || !r->cfa_h) return OKP__CFA_OTHER;
    /* The pattern origin is the active area's top-left corner; work modulo the repeat. */
    uint32_t dx = (x + r->cfa_w * (r->active[0] / r->cfa_w + 1) - r->active[0]) % r->cfa_w;
    uint32_t dy = (y + r->cfa_h * (r->active[1] / r->cfa_h + 1) - r->active[1]) % r->cfa_h;
    return r->cfa[dy * r->cfa_w + dx];
}

double okp__raw_black_at(const okp__raw *r, uint32_t x, uint32_t y)
{
    if (!r->black_w || !r->black_h) return 0;
    uint32_t dx = (x + r->black_w * (r->active[0] / r->black_w + 1) - r->active[0]) % r->black_w;
    uint32_t dy = (y + r->black_h * (r->active[1] / r->black_h + 1) - r->active[1]) % r->black_h;
    return r->black[dy * r->black_w + dx];
}

void okp__raw_cfa_string(const okp__raw *r, uint32_t x, uint32_t y, char out[5])
{
    static const char names[] = "RGB";
    out[0] = '\0';
    if (r->cfa_w != 2 || r->cfa_h != 2) return;
    for (uint32_t i = 0; i < 4; i++) {
        int c = okp__raw_cfa_color(r, x + i % 2, y + i / 2);
        if (c > OKP__CFA_B) { out[0] = '\0'; return; }
        out[i] = names[c];
    }
    out[4] = '\0';
}
