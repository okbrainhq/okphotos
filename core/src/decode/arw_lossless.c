/*
 * arw_lossless.c - Sony lossless compressed raw, full size ("L") (WP-A2b).
 *
 * What a file of this kind looks like (the A7 IV and A7C II write it when "Lossless Compressed"
 * is selected; no such file was on the owner's drive, PLAN.md 7.1):
 *   - the raw IFD has Compression 7, PhotometricInterpretation 32803 (CFA), one sample per
 *     pixel and a tile table (TileWidth, TileLength, TileOffsets, TileByteCounts);
 *     SonyRawFileType (0x7000) is 3 or 4 where present (public tag documentation, ExifTool
 *     names: "Sony Lossless Compressed RAW" and "... RAW 2");
 *   - every tile is one lossless JPEG stream (decode/lj92.c) of TileWidth / 2 x TileLength / 2
 *     samples with four components; sample (jx, jy) is the 2 x 2 quad whose top-left photosite
 *     is (2 jx, 2 jy) of the tile, its components in scan order being the photosites
 *     (0, 0), (1, 0), (0, 1), (1, 1) of the quad.
 * Provenance: this layout is the one LibRaw 0.22 reads for such files (its reader is
 * "sony_ljpeg_load_raw"; checked on synthetic files built to this description, which LibRaw
 * decodes to the same CFA: core/tests/cfacheck/oracle_test.go). It has not been checked on a
 * file written by a camera.
 *
 * Not read (OKP_E_UNSUPPORTED, so the file stays undevelopable with a clear reason): the
 * reduced-size M and S modes, which are not CFA data (subsampled colour components; LibRaw reads
 * them with a separate "sony_ycbcr" reader); any other tile shape, component count or
 * Compression; data in strips.
 *
 * Values are stored as decoded: no tone curve (that belongs to ARW2's 11-bit codes) and no
 * shift.
 */
#include "decode/decode.h"

#include <stdlib.h>

static int sony_chunk_header(const okp__dec *d, uint32_t i, okp__lj92 *j, okp_err *err)
{
    int rc = okp__lj92_header(j, d->p + d->r->chunk_off[i], (size_t)d->r->chunk_len[i], err);
    if (rc != OKP_OK) return rc;
    if (j->ncomp != 4 || 2 * (uint64_t)j->width != d->cw || 2 * (uint64_t)j->height != d->ch)
        return okp__fail(err, OKP_E_UNSUPPORTED,
                         "Sony lossless tile %u: a %ux%u lossless JPEG with %u components in a %ux%u tile is not the "
                         "full-size layout",
                         (unsigned)i, (unsigned)j->width, (unsigned)j->height, (unsigned)j->ncomp, (unsigned)d->cw,
                         (unsigned)d->ch);
    return OKP_OK;
}

int okp__arw_lossless_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    const okp__raw *r = &ct->raw;
    if (r->compression != 7)
        return okp__fail(err, OKP_E_UNSUPPORTED, "Sony lossless raw data with compression %u is not supported",
                         (unsigned)r->compression);
    if (!r->tiled)
        return okp__fail(err, OKP_E_UNSUPPORTED, "Sony lossless raw data in strips is not supported");
    int rc = okp__chunk_layout(d, ct, err);
    if (rc != OKP_OK) return rc;
    if ((d->cw & 1) || (d->ch & 1))
        return okp__fail(err, OKP_E_UNSUPPORTED, "Sony lossless tiles of %ux%u (odd size)", (unsigned)d->cw,
                         (unsigned)d->ch);
    d->sony = 1;
    d->ssss16_bits = 0;
    okp__lj92 *j = malloc(sizeof *j);
    if (!j) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    for (uint32_t i = 0; i < r->nchunks && rc == OKP_OK; i++) rc = sony_chunk_header(d, i, j, err);
    free(j);
    return rc;
}

typedef struct sony_sink {
    uint16_t *out;
    uint32_t  w, h; /* the tile's part inside the image */
} sony_sink;

static int sony_line(void *arg, uint32_t jy, const uint16_t *s)
{
    const sony_sink *z = arg;
    const uint32_t y = 2 * jy;
    uint16_t *r0 = z->out + (size_t)y * z->w;
    uint16_t *r1 = y + 1 < z->h ? r0 + z->w : NULL;
    const uint32_t pairs = z->w / 2;
    for (uint32_t jx = 0; jx < pairs; jx++) {
        const uint16_t *q = s + 4 * (size_t)jx;
        r0[2 * jx] = q[0];
        r0[2 * jx + 1] = q[1];
        if (r1) {
            r1[2 * jx] = q[2];
            r1[2 * jx + 1] = q[3];
        }
    }
    if (z->w & 1) { /* an edge tile cut through a quad */
        const uint16_t *q = s + 4 * (size_t)pairs;
        r0[z->w - 1] = q[0];
        if (r1) r1[z->w - 1] = q[2];
    }
    return OKP_OK;
}

int okp__arw_lossless_chunk(const okp__dec *d, uint32_t i, uint16_t *out, const okp_cancel *cancel, okp_err *err)
{
    okp__lj92 *j = malloc(sizeof *j);
    if (!j) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = sony_chunk_header(d, i, j, err);
    if (rc == OKP_OK) {
        uint32_t x0, y0, w, h;
        okp__chunk_rect(d, i, &x0, &y0, &w, &h);
        sony_sink z = {out, w, h};
        rc = okp__lj92_decode(j, (h + 1) / 2, sony_line, &z, cancel, err);
    }
    free(j);
    return rc;
}
