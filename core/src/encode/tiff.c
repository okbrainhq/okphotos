/*
 * tiff.c - the TIFF writer of okp_export (WP-A8b): baseline TIFF 6.0 (Adobe, 1992), RGB, 8 or 16
 * bits per sample, chunky, uncompressed, little-endian, streamed front to back.
 *
 * Layout: the 8-byte header, IFD0 (image tags, the source's metadata tags, the ICC profile as
 * tag 34675 of the TIFF/EP and ICC specifications, pointers to the Exif and GPS IFDs), the Exif
 * and GPS IFDs, then the strips. Because nothing is compressed every strip's size is known before
 * the first pixel, so the whole directory is written first and the pixels follow as they are
 * rendered; no seek, no second pass, and memory is one write buffer.
 *
 * Size: classic TIFF offsets are 32 bits, so a file must end below 4 GiB. A 47 MP 16-bit image
 * is 8368 x 5584 x 6 = 280 MB, and the largest image okp_export can produce (16384 x 16384,
 * 16-bit) 1.6 GB, so BigTIFF is never needed; the arithmetic is still done in 64 bits and a file
 * that would not fit is OKP_E_LIMIT.
 *
 * Uncompressed only: it is what the contract's formats name (OKP_EXPORT_TIFF8 / TIFF16), every
 * reader opens it, and it streams at disk speed. Deflate would save 30-50 % on photographs but
 * needs a compressor and costs more time than the rest of the export; it can come later as a
 * format of its own.
 */
#include "encode/okp_export.h"

#include "container/container.h"

#include <stdlib.h>
#include <string.h>

#define STRIP_TARGET ((size_t)256 << 10)
#define WBUF         ((size_t)1 << 20)

struct okp__tiffw {
    uint32_t     width, height, bits;
    size_t       row_bytes;
    uint32_t     rows_done;
    okp_write_fn write;
    void        *user;
    uint8_t     *buf;
    size_t       fill;
};

static int flush(okp__tiffw *w, okp_err *err)
{
    if (w->fill && w->write(w->user, w->buf, w->fill) != 0) return okp__fail(err, OKP_E_IO, "the write function failed");
    w->fill = 0;
    return OKP_OK;
}

int okp__tiffw_new(uint32_t width, uint32_t height, uint32_t bits, okp__ifdset *meta, const uint8_t *icc,
                   size_t icc_len, okp_write_fn write, void *user, okp__tiffw **out, okp_err *err)
{
    *out = NULL;
    if (!width || !height || (bits != 8 && bits != 16) || !write)
        return okp__fail(err, OKP_E_INVALID, "TIFF writer: bad arguments");
    const size_t row_bytes = (size_t)width * 3 * (bits / 8);
    const uint32_t rps = row_bytes >= STRIP_TARGET ? 1u : (uint32_t)(STRIP_TARGET / row_bytes);
    const uint32_t rows_per_strip = rps > height ? height : rps;
    const uint32_t nstrips = (height + rows_per_strip - 1) / rows_per_strip;

    okp__ifdset local;
    okp__ifdset *s = meta;
    if (!s) {
        okp__ifdset_init(&local);
        s = &local;
    }
    okp__ifd_put_u32(s, OKP__IFD0, 0x00FE, 0);      /* NewSubfileType: the full image */
    okp__ifd_put_u32(s, OKP__IFD0, 0x0100, width);  /* ImageWidth */
    okp__ifd_put_u32(s, OKP__IFD0, 0x0101, height); /* ImageLength */
    uint8_t bps[6] = {(uint8_t)bits, 0, (uint8_t)bits, 0, (uint8_t)bits, 0};
    okp__ifd_put(s, OKP__IFD0, 0x0102, OKP__T_SHORT, 3, bps); /* BitsPerSample */
    okp__ifd_put_u16(s, OKP__IFD0, 0x0103, 1);                 /* Compression: none */
    okp__ifd_put_u16(s, OKP__IFD0, 0x0106, 2);                 /* Photometric: RGB */
    okp__ifd_put_u16(s, OKP__IFD0, 0x0115, 3);                 /* SamplesPerPixel */
    okp__ifd_put_u32(s, OKP__IFD0, 0x0116, rows_per_strip);    /* RowsPerStrip */
    okp__ifd_put_u16(s, OKP__IFD0, 0x011C, 1);                 /* PlanarConfiguration: chunky */
    if (!okp__ifd_get(s, OKP__IFD0, 0x0112)) okp__ifd_put_u16(s, OKP__IFD0, 0x0112, 1);
    if (icc && icc_len) okp__ifd_put(s, OKP__IFD0, 0x8773, OKP__T_UNDEFINED, (uint32_t)icc_len, icc);
    uint8_t *offs = calloc(nstrips, 8);
    int rc = offs ? OKP_OK : okp__fail(err, OKP_E_NOMEM, "out of memory");
    okp_buf dir = OKP_BUF_INIT;
    okp__tiffw *w = NULL;
    uint8_t *counts = offs ? offs + 4 * (size_t)nstrips : NULL;
    if (rc == OKP_OK) {
        for (uint32_t i = 0; i < nstrips; i++) {
            uint32_t rows = height - i * rows_per_strip < rows_per_strip ? height - i * rows_per_strip : rows_per_strip;
            uint64_t c = (uint64_t)rows * row_bytes;
            for (int k = 0; k < 4; k++) counts[4 * (size_t)i + k] = (uint8_t)(c >> (8 * k));
        }
        okp__ifd_put(s, OKP__IFD0, 0x0117, OKP__T_LONG, nstrips, counts); /* StripByteCounts */
        okp__ifd_put(s, OKP__IFD0, 0x0111, OKP__T_LONG, nstrips, offs);   /* StripOffsets, placeholder */
        rc = okp__ifdset_write(s, 8, &dir);
        if (rc != OKP_OK) okp__fail(err, rc, rc == OKP_E_NOMEM ? "out of memory" : "the TIFF directory is too large");
    }
    uint64_t data = 0;
    if (rc == OKP_OK) {
        data = (8 + dir.len + 15) & ~(uint64_t)15;
        if (data + (uint64_t)row_bytes * height > 0xffffffffull)
            rc = okp__fail(err, OKP_E_LIMIT, "a %ux%u %u-bit TIFF would pass 4 GiB", (unsigned)width, (unsigned)height,
                           (unsigned)bits);
    }
    if (rc == OKP_OK) {
        for (uint32_t i = 0; i < nstrips; i++) {
            uint64_t o = data + (uint64_t)i * rows_per_strip * row_bytes;
            for (int k = 0; k < 4; k++) offs[4 * (size_t)i + k] = (uint8_t)(o >> (8 * k));
        }
        okp__ifd_put(s, OKP__IFD0, 0x0111, OKP__T_LONG, nstrips, offs);
        size_t before = dir.len;
        rc = okp__ifdset_write(s, 8, &dir);
        if (rc == OKP_OK && dir.len != before) rc = okp__fail(err, OKP_E_INTERNAL, "TIFF directory changed size");
        else if (rc != OKP_OK) okp__fail(err, rc, "out of memory");
    }
    if (rc == OKP_OK) {
        w = calloc(1, sizeof *w);
        uint8_t *buf = malloc(WBUF);
        if (!w || !buf) {
            free(w);
            free(buf);
            w = NULL;
            rc = okp__fail(err, OKP_E_NOMEM, "out of memory");
        } else {
            w->buf = buf;
        }
    }
    if (rc == OKP_OK) {
        w->width = width;
        w->height = height;
        w->bits = bits;
        w->row_bytes = row_bytes;
        w->write = write;
        w->user = user;
        static const uint8_t HDR[8] = {'I', 'I', 42, 0, 8, 0, 0, 0};
        uint8_t pad[16] = {0};
        if (write(user, HDR, 8) != 0 || write(user, dir.data, dir.len) != 0 ||
            (data - 8 - dir.len && write(user, pad, (size_t)(data - 8 - dir.len)) != 0))
            rc = okp__fail(err, OKP_E_IO, "the write function failed");
    }
    okp_buf_free(&dir);
    free(offs);
    if (s == &local) okp__ifdset_free(&local);
    if (rc != OKP_OK) {
        okp__tiffw_free(w);
        return rc;
    }
    *out = w;
    return OKP_OK;
}

int okp__tiffw_rows(okp__tiffw *w, const uint8_t *rows, size_t stride, uint32_t n, okp_err *err)
{
    if (n > w->height - w->rows_done) return okp__fail(err, OKP_E_INVALID, "TIFF writer: more rows than the image has");
    const uint16_t one = 1;
    const int le_host = *(const uint8_t *)&one == 1;
    for (uint32_t y = 0; y < n; y++, rows += stride) {
        size_t done = 0;
        while (done < w->row_bytes) {
            if (w->fill == WBUF) {
                int rc = flush(w, err);
                if (rc != OKP_OK) return rc;
            }
            size_t k = w->row_bytes - done < WBUF - w->fill ? w->row_bytes - done : WBUF - w->fill;
            if (w->bits == 8 || le_host) {
                memcpy(w->buf + w->fill, rows + done, k);
            } else {
                for (size_t i = 0; i < k; i++) w->buf[w->fill + i] = rows[(done + i) ^ 1u]; /* to little-endian */
            }
            w->fill += k;
            done += k;
        }
    }
    w->rows_done += n;
    return OKP_OK;
}

int okp__tiffw_finish(okp__tiffw *w, okp_err *err)
{
    if (w->rows_done != w->height) return okp__fail(err, OKP_E_INVALID, "TIFF writer: %u of %u rows", (unsigned)w->rows_done, (unsigned)w->height);
    return flush(w, err);
}

void okp__tiffw_free(okp__tiffw *w)
{
    if (!w) return;
    free(w->buf);
    free(w);
}
