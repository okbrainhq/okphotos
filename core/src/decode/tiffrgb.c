/*
 * tiffrgb.c - pixels of a plain RGB or grey TIFF (WP-A8b); see tiffrgb.h for what is read.
 *
 * The container parser (WP-A1) has already walked the file's IFDs; this reads the image tags of
 * IFD0 from it, checks every strip or tile against the mapped length, and decodes one band (a
 * strip, or one row of tiles) at a time, so a caller can stream the image with a band of memory
 * and decode several bands on several threads.
 */
#include "decode/tiffrgb.h"

#include "container/container.h"

#include <stdlib.h>
#include <string.h>

enum {
    TAG_WIDTH = 0x0100, TAG_HEIGHT = 0x0101, TAG_BPS = 0x0102, TAG_COMPRESSION = 0x0103,
    TAG_PHOTOMETRIC = 0x0106, TAG_FILL_ORDER = 0x010A, TAG_STRIP_OFFSETS = 0x0111, TAG_SPP = 0x0115,
    TAG_RPS = 0x0116, TAG_STRIP_BYTES = 0x0117, TAG_PLANAR = 0x011C, TAG_PREDICTOR = 0x013D,
    TAG_TILE_W = 0x0142, TAG_TILE_H = 0x0143, TAG_TILE_OFFSETS = 0x0144, TAG_TILE_BYTES = 0x0145,
    TAG_SAMPLE_FORMAT = 0x0153, TAG_ICC = 0x8773
};

static int tag_or(const okp__tiff *t, uint16_t tag, uint32_t def, uint32_t *v)
{
    const okp__tiff_entry *e = okp__tiff_find(t, 0, tag);
    if (!e) {
        *v = def;
        return 0;
    }
    return okp__tiff_get_u32(t, e, 0, v);
}

/* Every value of a numeric tag must be the same (BitsPerSample, SampleFormat). */
static int tag_uniform(const okp__tiff *t, uint16_t tag, uint32_t def, uint32_t *v)
{
    const okp__tiff_entry *e = okp__tiff_find(t, 0, tag);
    if (!e) {
        *v = def;
        return 0;
    }
    if (e->count == 0 || okp__tiff_get_u32(t, e, 0, v)) return -1;
    for (uint32_t i = 1; i < e->count && i < 16; i++) {
        uint32_t w;
        if (okp__tiff_get_u32(t, e, i, &w) || w != *v) return -1;
    }
    return 0;
}

void okp__tiffrgb_free(okp__tiffrgb *t)
{
    free(t->off);
    free(t->len);
    t->off = t->len = NULL;
}

int okp__tiffrgb_open(okp__tiffrgb *t, const okp_image *img, okp_err *err)
{
    memset(t, 0, sizeof *t);
    const okp__container *ct = okp__image_container(img);
    if (!ct || ct->format != OKP__FMT_TIFF || ct->raw.present)
        return okp__fail(err, OKP_E_INVALID, "not a plain TIFF image");
    const okp__tiff *tf = &ct->tiff;
    t->map = ct->p;
    t->map_len = ct->n;
    t->be = tf->be;
    t->orientation = img->orientation >= 1 && img->orientation <= 8 ? img->orientation : 1;

    uint32_t photometric, planar, fill, sample_format, rps;
    if (okp__tiff_tag_u32(tf, 0, TAG_WIDTH, &t->width) || okp__tiff_tag_u32(tf, 0, TAG_HEIGHT, &t->height) ||
        t->width == 0 || t->height == 0)
        return okp__fail(err, OKP_E_FORMAT, "TIFF: no image size");
    if ((uint64_t)t->width * t->height > img->ctx->opts.max_pixels)
        return okp__fail(err, OKP_E_LIMIT, "TIFF: %ux%u exceeds the pixel limit", (unsigned)t->width, (unsigned)t->height);
    if (okp__tiff_tag_u32(tf, 0, TAG_PHOTOMETRIC, &photometric))
        return okp__fail(err, OKP_E_FORMAT, "TIFF: no PhotometricInterpretation");
    if (tag_or(tf, TAG_SPP, 1, &t->spp) || tag_uniform(tf, TAG_BPS, 1, &t->bits) ||
        tag_or(tf, TAG_COMPRESSION, 1, &t->compression) || tag_or(tf, TAG_PLANAR, 1, &planar) ||
        tag_or(tf, TAG_PREDICTOR, 1, &t->predictor) || tag_or(tf, TAG_FILL_ORDER, 1, &fill) ||
        tag_uniform(tf, TAG_SAMPLE_FORMAT, 1, &sample_format))
        return okp__fail(err, OKP_E_FORMAT, "TIFF: unreadable image tags");
    if (photometric == 2) {
        if (t->spp < 3) return okp__fail(err, OKP_E_FORMAT, "TIFF: RGB with %u samples per pixel", (unsigned)t->spp);
    } else if (photometric == 0 || photometric == 1) {
        t->grey = 1;
        t->invert = photometric == 0;
        if (t->spp < 1) return okp__fail(err, OKP_E_FORMAT, "TIFF: no samples per pixel");
    } else {
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: photometric interpretation %u is not read", (unsigned)photometric);
    }
    if (t->spp > 16) return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: %u samples per pixel", (unsigned)t->spp);
    if (t->bits != 8 && t->bits != 16)
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: %u bits per sample is not read", (unsigned)t->bits);
    if (sample_format != 1)
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: sample format %u is not read", (unsigned)sample_format);
    if (planar != 1 && !(planar == 2 && t->spp == 1))
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: planar configuration %u is not read", (unsigned)planar);
    if (fill != 1) return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: fill order %u is not read", (unsigned)fill);
    if (t->compression != 1 && t->compression != 5 && t->compression != 8 && t->compression != 32946 &&
        t->compression != 32773)
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: compression %u is not read", (unsigned)t->compression);
    if (t->predictor != 1 && t->predictor != 2)
        return okp__fail(err, OKP_E_UNSUPPORTED, "TIFF: predictor %u is not read", (unsigned)t->predictor);
    const size_t bps = t->bits / 8;
    t->row_bytes = (size_t)t->width * t->spp * bps;

    const okp__tiff_entry *offs, *lens;
    uint32_t across = 1, down;
    t->tiled = okp__tiff_find(tf, 0, TAG_TILE_OFFSETS) != NULL;
    if (t->tiled) {
        uint32_t th;
        if (okp__tiff_tag_u32(tf, 0, TAG_TILE_W, &t->tile_w) || okp__tiff_tag_u32(tf, 0, TAG_TILE_H, &th) ||
            t->tile_w == 0 || th == 0 || t->tile_w > 65536 || th > 65536)
            return okp__fail(err, OKP_E_FORMAT, "TIFF: bad tile size");
        t->band_h = th;
        across = (uint32_t)(((uint64_t)t->width + t->tile_w - 1) / t->tile_w);
        offs = okp__tiff_find(tf, 0, TAG_TILE_OFFSETS);
        lens = okp__tiff_find(tf, 0, TAG_TILE_BYTES);
    } else {
        if (tag_or(tf, TAG_RPS, 0xffffffffu, &rps)) return okp__fail(err, OKP_E_FORMAT, "TIFF: unreadable RowsPerStrip");
        t->band_h = rps == 0 || rps > t->height ? t->height : rps;
        t->tile_w = t->width;
        offs = okp__tiff_find(tf, 0, TAG_STRIP_OFFSETS);
        lens = okp__tiff_find(tf, 0, TAG_STRIP_BYTES);
    }
    t->tiles_across = across;
    down = (uint32_t)(((uint64_t)t->height + t->band_h - 1) / t->band_h);
    t->nbands = down;
    uint64_t want = (uint64_t)across * down;
    if (!offs || !lens) return okp__fail(err, OKP_E_FORMAT, "TIFF: no strip or tile offsets");
    if (want > OKP__TIFF_MAX_CHUNKS) return okp__fail(err, OKP_E_LIMIT, "TIFF: %llu strips or tiles", (unsigned long long)want);
    if (offs->count < want || lens->count < want)
        return okp__fail(err, OKP_E_FORMAT, "TIFF: %u offsets for %llu strips or tiles", (unsigned)offs->count,
                         (unsigned long long)want);
    /* A band in memory, and a decoded tile. */
    size_t tile_bytes = (size_t)t->tile_w * t->spp * bps;
    if ((uint64_t)t->row_bytes * t->band_h > OKP__TIFF_MAX_BAND ||
        (t->tiled && (uint64_t)tile_bytes * t->band_h > OKP__TIFF_MAX_BAND))
        return okp__fail(err, OKP_E_LIMIT, "TIFF: a strip or row of tiles is larger than %zu bytes", OKP__TIFF_MAX_BAND);

    t->nchunks = (uint32_t)want;
    t->off = malloc((size_t)want * sizeof *t->off);
    t->len = malloc((size_t)want * sizeof *t->len);
    if (!t->off || !t->len) {
        okp__tiffrgb_free(t);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    for (uint32_t i = 0; i < t->nchunks; i++) {
        uint32_t o, l;
        if (okp__tiff_get_u32(tf, offs, i, &o) || okp__tiff_get_u32(tf, lens, i, &l)) {
            okp__tiffrgb_free(t);
            return okp__fail(err, OKP_E_FORMAT, "TIFF: unreadable strip or tile table");
        }
        if ((uint64_t)o + l > t->map_len) {
            okp__tiffrgb_free(t);
            return okp__fail(err, OKP_E_TRUNCATED, "TIFF: strip or tile %u runs past the end of the file", (unsigned)i);
        }
        t->off[i] = o;
        t->len[i] = l;
    }
    const okp__tiff_entry *icc = okp__tiff_find(tf, 0, TAG_ICC);
    if (icc) t->icc = okp__tiff_bytes(tf, icc, &t->icc_len);
    if (!t->icc) t->icc_len = 0;
    return OKP_OK;
}

uint32_t okp__tiffrgb_band_rows(const okp__tiffrgb *t, uint32_t b)
{
    uint64_t y0 = (uint64_t)b * t->band_h;
    if (y0 >= t->height) return 0;
    return t->height - y0 < t->band_h ? (uint32_t)(t->height - y0) : t->band_h;
}

size_t okp__tiffrgb_scratch_bytes(const okp__tiffrgb *t)
{
    return t->tiled ? (size_t)t->tile_w * t->spp * (t->bits / 8) * t->band_h : 0;
}

/* Decompresses chunk i into dst[0..cap): the rest is zero when the stream is short. */
static int chunk(const okp__tiffrgb *t, uint32_t i, uint8_t *dst, size_t cap, okp_err *err)
{
    const uint8_t *src = t->map + t->off[i];
    size_t n = (size_t)t->len[i], got = 0;
    int rc = 0;
    switch (t->compression) {
    case 1:
        got = n < cap ? n : cap;
        memcpy(dst, src, got);
        break;
    case 5: rc = okp__lzw_decode(src, n, dst, cap, &got); break;
    case 8:
    case 32946: rc = okp__inflate(src, n, dst, cap, &got, 1); break;
    case 32773: rc = okp__packbits_decode(src, n, dst, cap, &got); break;
    default: rc = -1; break;
    }
    if (rc) return okp__fail(err, OKP_E_FORMAT, "TIFF: strip or tile %u is not a valid compressed stream", (unsigned)i);
    if (got < cap) memset(dst + got, 0, cap - got);
    return OKP_OK;
}

/* Byte order and predictor of rows of `w` pixels. */
static void fix_rows(const okp__tiffrgb *t, uint8_t *p, size_t stride, uint32_t rows, uint32_t w)
{
    const uint32_t spp = t->spp;
    const size_t n = (size_t)w * spp;
    for (uint32_t y = 0; y < rows; y++, p += stride) {
        if (t->bits == 8) {
            if (t->predictor == 2)
                for (size_t i = spp; i < n; i++) p[i] = (uint8_t)(p[i] + p[i - spp]);
        } else {
            uint16_t *q = (uint16_t *)(void *)p;
            for (size_t i = 0; i < n; i++) {
                const uint8_t *b = p + 2 * i;
                q[i] = t->be ? (uint16_t)(b[0] << 8 | b[1]) : (uint16_t)(b[1] << 8 | b[0]);
            }
            if (t->predictor == 2)
                for (size_t i = spp; i < n; i++) q[i] = (uint16_t)(q[i] + q[i - spp]);
        }
    }
}

int okp__tiffrgb_band(const okp__tiffrgb *t, uint32_t b, uint8_t *dst, uint8_t *scratch, okp_err *err)
{
    const uint32_t rows = okp__tiffrgb_band_rows(t, b);
    if (rows == 0) return okp__fail(err, OKP_E_INVALID, "TIFF: band %u is outside the image", (unsigned)b);
    if (!t->tiled) {
        int rc = chunk(t, b, dst, t->row_bytes * rows, err);
        if (rc == OKP_OK) fix_rows(t, dst, t->row_bytes, rows, t->width);
        return rc;
    }
    /* Tiles are stored whole (padded past the image edge); copy their valid part. */
    const size_t px = (size_t)t->spp * (t->bits / 8), tile_row = (size_t)t->tile_w * px;
    for (uint32_t tx = 0; tx < t->tiles_across; tx++) {
        int rc = chunk(t, b * t->tiles_across + tx, scratch, tile_row * t->band_h, err);
        if (rc != OKP_OK) return rc;
        fix_rows(t, scratch, tile_row, rows, t->tile_w);
        uint32_t x0 = tx * t->tile_w, w = t->width - x0 < t->tile_w ? t->width - x0 : t->tile_w;
        for (uint32_t y = 0; y < rows; y++) memcpy(dst + y * t->row_bytes + x0 * px, scratch + y * tile_row, w * px);
    }
    return OKP_OK;
}
