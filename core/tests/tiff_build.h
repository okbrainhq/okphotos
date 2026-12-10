/*
 * tiff_build.h - builds tiny synthetic TIFF / DNG / ARW files in memory for the container tests
 * and the fuzz seed corpus (WP-A1). Every byte comes from this code: no real photo is involved.
 *
 *     tb_file f;  tb_init(&f, big_endian);
 *     int ifd0 = tb_ifd(&f);                       IFDs are written in creation order
 *     tb_u16(&f, ifd0, 0x0112, 1, (uint16_t[]){1});
 *     tb_ascii(&f, ifd0, 0x010F, "MAKER");
 *     int blob = tb_blob(&f, data, len);           strip data, JPEG streams
 *     tb_ref(&f, ifd0, 0x0111, TB_BLOB, blob);     a LONG holding the blob's offset
 *     tb_chain(&f, ifd0); tb_chain(&f, ifd1);      the IFD0 -> IFD1 chain
 *     size_t n; uint8_t *p = tb_layout(&f, &n);   malloc'd file; tb_free(&f) afterwards
 *
 * Header-only; include from one test program at a time.
 */
#ifndef TIFF_BUILD_H
#define TIFF_BUILD_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TB_MAX_IFD     16
#define TB_MAX_ENTRY   64
#define TB_MAX_BLOB    16
#define TB_MAX_VAL     512

enum { TB_NONE = 0, TB_IFD = 1, TB_BLOB = 2 };

typedef struct tb_entry {
    uint16_t tag, type;
    uint32_t count;
    uint8_t  val[TB_MAX_VAL]; /* already in file byte order */
    size_t   vlen;
    int      ref_kind;        /* TB_IFD / TB_BLOB: value i is the offset of target ref[i]      */
    int      ref[8];
    int      ref_extra[8];    /* added to the target offset                                    */
} tb_entry;

typedef struct tb_ifdb {
    tb_entry e[TB_MAX_ENTRY];
    int      n;
    int      next_override;   /* nonzero: write this raw value as the next-IFD pointer           */
    uint32_t next_raw;
} tb_ifdb;

typedef struct tb_file {
    int      be;
    tb_ifdb  ifd[TB_MAX_IFD];
    int      nifd;
    int      chain[TB_MAX_IFD];
    int      nchain;
    const uint8_t *blob[TB_MAX_BLOB];
    size_t   blob_len[TB_MAX_BLOB];
    int      nblob;
    /* layout results */
    uint32_t ifd_off[TB_MAX_IFD];
    uint32_t blob_off[TB_MAX_BLOB];
} tb_file;

static void tb_init(tb_file *f, int be)
{
    memset(f, 0, sizeof *f);
    f->be = be;
}

static int tb_ifd(tb_file *f) { return f->nifd++; }
static void tb_chain(tb_file *f, int ifd) { f->chain[f->nchain++] = ifd; }
static int tb_blob(tb_file *f, const void *p, size_t n)
{
    f->blob[f->nblob] = p;
    f->blob_len[f->nblob] = n;
    return f->nblob++;
}

static void tb_w16(const tb_file *f, uint8_t *q, uint32_t v)
{
    if (f->be) { q[0] = (uint8_t)(v >> 8); q[1] = (uint8_t)v; }
    else { q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); }
}

static void tb_w32(const tb_file *f, uint8_t *q, uint32_t v)
{
    if (f->be) { q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v; }
    else { q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); q[2] = (uint8_t)(v >> 16); q[3] = (uint8_t)(v >> 24); }
}

static tb_entry *tb_add(tb_file *f, int ifd, uint16_t tag, uint16_t type, uint32_t count, size_t vlen)
{
    tb_ifdb *d = &f->ifd[ifd];
    tb_entry *e = &d->e[d->n++];
    memset(e, 0, sizeof *e);
    e->tag = tag;
    e->type = type;
    e->count = count;
    e->vlen = vlen;
    return e;
}

static void tb_u16(tb_file *f, int ifd, uint16_t tag, uint32_t n, const uint16_t *v)
{
    tb_entry *e = tb_add(f, ifd, tag, 3, n, 2 * (size_t)n);
    for (uint32_t i = 0; i < n; i++) tb_w16(f, e->val + 2 * i, v[i]);
}

static void tb_s16(tb_file *f, int ifd, uint16_t tag, uint32_t n, const int16_t *v)
{
    tb_entry *e = tb_add(f, ifd, tag, 8, n, 2 * (size_t)n);
    for (uint32_t i = 0; i < n; i++) tb_w16(f, e->val + 2 * i, (uint16_t)v[i]);
}

static void tb_u32(tb_file *f, int ifd, uint16_t tag, uint32_t n, const uint32_t *v)
{
    tb_entry *e = tb_add(f, ifd, tag, 4, n, 4 * (size_t)n);
    for (uint32_t i = 0; i < n; i++) tb_w32(f, e->val + 4 * i, v[i]);
}

/* RATIONAL (type 5) or SRATIONAL (type 10) from numerator / denominator pairs. */
static void tb_rat(tb_file *f, int ifd, uint16_t tag, uint16_t type, uint32_t n, const int32_t *nd)
{
    tb_entry *e = tb_add(f, ifd, tag, type, n, 8 * (size_t)n);
    for (uint32_t i = 0; i < 2 * n; i++) tb_w32(f, e->val + 4 * i, (uint32_t)nd[i]);
}

static void tb_bytes(tb_file *f, int ifd, uint16_t tag, uint16_t type, uint32_t n, const void *v)
{
    tb_entry *e = tb_add(f, ifd, tag, type, n, n);
    memcpy(e->val, v, n);
}

static void tb_ascii(tb_file *f, int ifd, uint16_t tag, const char *s)
{
    tb_bytes(f, ifd, tag, 2, (uint32_t)strlen(s) + 1, s);
}

/* LONG values (or type IFD = 13 for SubIFDs) holding offsets of IFDs or blobs. */
static void tb_refs(tb_file *f, int ifd, uint16_t tag, uint16_t type, int kind, int n, const int *targets)
{
    tb_entry *e = tb_add(f, ifd, tag, type, (uint32_t)n, 4 * (size_t)n);
    e->ref_kind = kind;
    for (int i = 0; i < n; i++) e->ref[i] = targets[i];
}

static void tb_ref(tb_file *f, int ifd, uint16_t tag, int kind, int target)
{
    tb_refs(f, ifd, tag, 4, kind, 1, &target);
}

/* Big-endian bytes (DNG opcode lists are always big-endian). */
static void tb_be32(uint8_t *q, uint32_t v)
{
    q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v;
}

static void tb_be_double(uint8_t *q, double d)
{
    uint64_t b;
    memcpy(&b, &d, sizeof b);
    for (int i = 0; i < 8; i++) q[i] = (uint8_t)(b >> (56 - 8 * i));
}

static int tb_cmp_entry(const void *a, const void *b)
{
    return (int)((const tb_entry *)a)->tag - (int)((const tb_entry *)b)->tag;
}

/* Lays the file out: header, then each IFD followed by its out-of-line values, then blobs. */
static uint8_t *tb_layout(tb_file *f, size_t *len)
{
    uint32_t pos = 8;
    for (int i = 0; i < f->nifd; i++) {
        tb_ifdb *d = &f->ifd[i];
        qsort(d->e, (size_t)d->n, sizeof d->e[0], tb_cmp_entry);
        f->ifd_off[i] = pos;
        pos += 2 + 12 * (uint32_t)d->n + 4;
        for (int j = 0; j < d->n; j++)
            if (d->e[j].vlen > 4) pos += (uint32_t)((d->e[j].vlen + 1) & ~(size_t)1);
    }
    for (int i = 0; i < f->nblob; i++) {
        f->blob_off[i] = pos;
        pos += (uint32_t)((f->blob_len[i] + 1) & ~(size_t)1);
    }
    uint8_t *p = calloc(1, pos);
    if (!p) return NULL;
    p[0] = p[1] = f->be ? 'M' : 'I';
    tb_w16(f, p + 2, 42);
    tb_w32(f, p + 4, f->nchain ? f->ifd_off[f->chain[0]] : 0);
    for (int i = 0; i < f->nifd; i++) {
        tb_ifdb *d = &f->ifd[i];
        uint8_t *q = p + f->ifd_off[i];
        uint32_t extra = f->ifd_off[i] + 2 + 12 * (uint32_t)d->n + 4;
        tb_w16(f, q, (uint32_t)d->n);
        for (int j = 0; j < d->n; j++) {
            tb_entry *e = &d->e[j];
            if (e->ref_kind) {
                for (uint32_t k = 0; k < e->count; k++) {
                    uint32_t target = e->ref_kind == TB_IFD ? f->ifd_off[e->ref[k]] : f->blob_off[e->ref[k]];
                    tb_w32(f, e->val + 4 * k, target + (uint32_t)e->ref_extra[k]);
                }
            }
            uint8_t *eq = q + 2 + 12 * j;
            tb_w16(f, eq, e->tag);
            tb_w16(f, eq + 2, e->type);
            tb_w32(f, eq + 4, e->count);
            if (e->vlen <= 4) {
                memcpy(eq + 8, e->val, e->vlen);
            } else {
                tb_w32(f, eq + 8, extra);
                memcpy(p + extra, e->val, e->vlen);
                extra += (uint32_t)((e->vlen + 1) & ~(size_t)1);
            }
        }
        uint32_t next = 0;
        for (int c = 0; c + 1 < f->nchain; c++)
            if (f->chain[c] == i) next = f->ifd_off[f->chain[c + 1]];
        if (d->next_override) next = d->next_raw;
        tb_w32(f, q + 2 + 12 * d->n, next);
    }
    for (int i = 0; i < f->nblob; i++) memcpy(p + f->blob_off[i], f->blob[i], f->blob_len[i]);
    *len = pos;
    return p;
}

/* ---- the fixtures ---- */

/* A minimal JPEG stream: SOI, SOF0 with the given size, EOI. Enough for the SOF parser. */
static size_t tb_jpeg(uint8_t *q, uint32_t w, uint32_t h)
{
    static const uint8_t head[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 'O', 'K', 0xFF, 0xC0, 0x00, 0x0B, 0x08};
    size_t n = 0;
    memcpy(q, head, sizeof head);
    n = sizeof head;
    q[n++] = (uint8_t)(h >> 8); q[n++] = (uint8_t)h;
    q[n++] = (uint8_t)(w >> 8); q[n++] = (uint8_t)w;
    q[n++] = 1; q[n++] = 1; q[n++] = 0x11; q[n++] = 0;
    q[n++] = 0xFF; q[n++] = 0xD9;
    return n;
}

typedef struct tb_fixture {
    tb_file  f;
    uint8_t  raw[64 * 32 * 2];
    uint8_t  jpeg_small[32], jpeg_big[32];
    uint8_t  ops1[64], ops3[256];
} tb_fixture;

/*
 * A DNG in the shape of the Leica Q2 files (DNG 1.4, packed 14-bit CFA in a SubIFD, a JPEG
 * thumbnail in IFD0 and a full-size JPEG preview in a second SubIFD), scaled down to 24 x 16.
 * Values are made up; only the structure follows the files.
 */
static uint8_t *tb_make_dng(tb_fixture *x, int be, size_t *len)
{
    tb_file *f = &x->f;
    tb_init(f, be);
    int ifd0 = tb_ifd(f), raw = tb_ifd(f), prev = tb_ifd(f), exif = tb_ifd(f);
    tb_chain(f, ifd0);
    for (size_t i = 0; i < sizeof x->raw; i++) x->raw[i] = (uint8_t)(i * 7);
    size_t js = tb_jpeg(x->jpeg_small, 12, 8), jb = tb_jpeg(x->jpeg_big, 20, 12);
    int b_raw = tb_blob(f, x->raw, 24 * 16 * 14 / 8), b_js = tb_blob(f, x->jpeg_small, js), b_jb = tb_blob(f, x->jpeg_big, jb);

    /* IFD0: thumbnail + camera-level DNG tags */
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){1});
    tb_u32(f, ifd0, 0x0100, 1, (uint32_t[]){12});
    tb_u32(f, ifd0, 0x0101, 1, (uint32_t[]){8});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){7});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){6});
    tb_ascii(f, ifd0, 0x010F, "OKTEST CAMERA AG");
    tb_ascii(f, ifd0, 0x0110, "LEICA Q2"); /* a model with a camera profile (WP-A3) */
    tb_ref(f, ifd0, 0x0111, TB_BLOB, b_js);
    tb_u16(f, ifd0, 0x0112, 1, (uint16_t[]){6});
    tb_u32(f, ifd0, 0x0117, 1, (uint32_t[]){(uint32_t)js});
    tb_refs(f, ifd0, 0x014A, 4, TB_IFD, 2, (int[]){raw, prev});
    tb_ref(f, ifd0, 0x8769, TB_IFD, exif);
    tb_bytes(f, ifd0, 0xC612, 1, 4, (uint8_t[]){1, 4, 0, 0});
    tb_rat(f, ifd0, 0xC621, 10, 9, (int32_t[]){12000, 10000, -5000, 10000, -1500, 10000, -3600, 10000, 10800, 10000,
                                                 300, 10000, -900, 10000, 1700, 10000, 2100, 10000});
    tb_rat(f, ifd0, 0xC622, 10, 9, (int32_t[]){8400, 10000, -3200, 10000, -1000, 10000, -3800, 10000, 10200, 10000,
                                                 700, 10000, -1100, 10000, 1900, 10000, 3400, 10000});
    tb_rat(f, ifd0, 0xC628, 5, 3, (int32_t[]){5, 8, 1, 1, 1, 2});
    tb_rat(f, ifd0, 0xC62A, 10, 1, (int32_t[]){-1, 2});
    tb_u16(f, ifd0, 0xC65A, 1, (uint16_t[]){17});
    tb_u16(f, ifd0, 0xC65B, 1, (uint16_t[]){21});

    /* raw SubIFD */
    tb_u32(f, raw, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, raw, 0x0100, 1, (uint32_t[]){24});
    tb_u32(f, raw, 0x0101, 1, (uint32_t[]){16});
    tb_u16(f, raw, 0x0102, 1, (uint16_t[]){14});
    tb_u16(f, raw, 0x0103, 1, (uint16_t[]){1});
    tb_u16(f, raw, 0x0106, 1, (uint16_t[]){32803});
    tb_ref(f, raw, 0x0111, TB_BLOB, b_raw);
    tb_u16(f, raw, 0x0115, 1, (uint16_t[]){1});
    tb_u32(f, raw, 0x0116, 1, (uint32_t[]){16});
    tb_u32(f, raw, 0x0117, 1, (uint32_t[]){24 * 16 * 14 / 8});
    tb_u16(f, raw, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, raw, 0x828E, 1, 4, (uint8_t[]){1, 2, 0, 1}); /* GBRG */
    tb_u16(f, raw, 0xC619, 2, (uint16_t[]){2, 2});
    tb_u16(f, raw, 0xC61A, 4, (uint16_t[]){512, 513, 514, 515});
    tb_u16(f, raw, 0xC61D, 1, (uint16_t[]){16383});
    tb_rat(f, raw, 0xC61F, 5, 2, (int32_t[]){2, 1, 4, 1});
    tb_rat(f, raw, 0xC620, 5, 2, (int32_t[]){18, 1, 10, 1});
    tb_u32(f, raw, 0xC68D, 4, (uint32_t[]){0, 0, 16, 22}); /* top, left, bottom, right */
    tb_rat(f, raw, 0xC7B5, 5, 4, (int32_t[]){1, 10, 1, 9, 9, 10, 8, 9}); /* top, left, bottom, right */
    /* OpcodeList1: FixBadPixelsConstant(constant 0, phase 2) */
    memset(x->ops1, 0, sizeof x->ops1);
    tb_be32(x->ops1, 1);
    tb_be32(x->ops1 + 4, 4);
    tb_be32(x->ops1 + 8, 0x01030000);
    tb_be32(x->ops1 + 12, 0);
    tb_be32(x->ops1 + 16, 8);
    tb_be32(x->ops1 + 24, 2);
    tb_bytes(f, raw, 0xC740, 7, 28, x->ops1);
    /* OpcodeList3: WarpRectilinear with 3 planes */
    memset(x->ops3, 0, sizeof x->ops3);
    tb_be32(x->ops3, 1);
    tb_be32(x->ops3 + 4, 1);
    tb_be32(x->ops3 + 8, 0x01030000);
    tb_be32(x->ops3 + 12, 0);
    tb_be32(x->ops3 + 16, 4 + 3 * 48 + 16);
    tb_be32(x->ops3 + 20, 3);
    for (int p = 0; p < 3; p++) tb_be_double(x->ops3 + 24 + 48 * p, 1.0 + 0.001 * p);
    tb_be_double(x->ops3 + 24 + 144, 0.5);
    tb_be_double(x->ops3 + 24 + 152, 0.5);
    tb_bytes(f, raw, 0xC74E, 7, 20 + 4 + 3 * 48 + 16, x->ops3);

    /* preview SubIFD: JPEG in one strip */
    tb_u32(f, prev, 0x00FE, 1, (uint32_t[]){1});
    tb_u32(f, prev, 0x0100, 1, (uint32_t[]){20});
    tb_u32(f, prev, 0x0101, 1, (uint32_t[]){12});
    tb_u16(f, prev, 0x0103, 1, (uint16_t[]){7});
    tb_ref(f, prev, 0x0111, TB_BLOB, b_jb);
    tb_u32(f, prev, 0x0117, 1, (uint32_t[]){(uint32_t)jb});

    /* Exif */
    tb_rat(f, exif, 0x829A, 5, 1, (int32_t[]){1, 250});
    tb_rat(f, exif, 0x829D, 5, 1, (int32_t[]){17, 10});
    tb_u16(f, exif, 0x8827, 1, (uint16_t[]){400});
    tb_ascii(f, exif, 0x9003, "2026:01:02 03:04:05");
    tb_ascii(f, exif, 0x9011, "+09:00");
    tb_rat(f, exif, 0x920A, 5, 1, (int32_t[]){28, 1});
    tb_u16(f, exif, 0xA405, 1, (uint16_t[]){28});
    tb_ascii(f, exif, 0xA434, "OKTEST 1:1.7/28");
    return tb_layout(f, len);
}

/*
 * An ARW in the shape of the Sony files: IFD0 with an old-style JPEG pointer, a SubIFD with the
 * one-byte-per-pixel ARW2 data and the plain Sony tags, IFD1 (thumbnail) and IFD2 (large
 * preview) in the chain. 32 x 16 raw pixels.
 */
static uint8_t *tb_make_arw(tb_fixture *x, int with_lens, size_t *len)
{
    tb_file *f = &x->f;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f), raw = tb_ifd(f), ifd1 = tb_ifd(f), ifd2 = tb_ifd(f), exif = tb_ifd(f);
    tb_chain(f, ifd0);
    tb_chain(f, ifd1);
    tb_chain(f, ifd2);
    for (size_t i = 0; i < sizeof x->raw; i++) x->raw[i] = (uint8_t)(i * 13);
    size_t js = tb_jpeg(x->jpeg_small, 16, 8), jb = tb_jpeg(x->jpeg_big, 28, 12);
    int b_raw = tb_blob(f, x->raw, 32 * 16), b_js = tb_blob(f, x->jpeg_small, js), b_jb = tb_blob(f, x->jpeg_big, jb);

    tb_ascii(f, ifd0, 0x010F, "SONY");
    tb_ascii(f, ifd0, 0x0110, "DSC-RX100M7"); /* a model with a camera profile (WP-A3) */
    tb_u16(f, ifd0, 0x0112, 1, (uint16_t[]){1});
    tb_refs(f, ifd0, 0x014A, 4, TB_IFD, 1, (int[]){raw});
    tb_ref(f, ifd0, 0x0201, TB_BLOB, b_js);
    tb_u32(f, ifd0, 0x0202, 1, (uint32_t[]){(uint32_t)js});
    tb_ref(f, ifd0, 0x8769, TB_IFD, exif);

    tb_u32(f, raw, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, raw, 0x0100, 1, (uint32_t[]){32});
    tb_u32(f, raw, 0x0101, 1, (uint32_t[]){16});
    tb_u16(f, raw, 0x0102, 1, (uint16_t[]){12});
    tb_u16(f, raw, 0x0103, 1, (uint16_t[]){32767});
    tb_u16(f, raw, 0x0106, 1, (uint16_t[]){32803});
    tb_ref(f, raw, 0x0111, TB_BLOB, b_raw);
    tb_u16(f, raw, 0x0115, 1, (uint16_t[]){1});
    tb_u32(f, raw, 0x0116, 1, (uint32_t[]){16});
    tb_u32(f, raw, 0x0117, 1, (uint32_t[]){32 * 16});
    tb_u16(f, raw, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, raw, 0x828E, 1, 4, (uint8_t[]){0, 1, 1, 2}); /* RGGB */
    tb_u16(f, raw, 0x7000, 1, (uint16_t[]){2});
    tb_u16(f, raw, 0x7010, 4, (uint16_t[]){8000, 10400, 12900, 14100});
    tb_u16(f, raw, 0x7310, 4, (uint16_t[]){800, 801, 802, 803});
    tb_s16(f, raw, 0x7313, 4, (int16_t[]){2028, 1024, 1024, 1904});
    tb_u16(f, raw, 0xC61D, 1, (uint16_t[]){16380});
    tb_u32(f, raw, 0xC61F, 2, (uint32_t[]){2, 2});
    tb_u32(f, raw, 0xC620, 2, (uint32_t[]){28, 12});
    tb_u32(f, raw, 0x74C7, 2, (uint32_t[]){6, 2});
    tb_u32(f, raw, 0x74C8, 2, (uint32_t[]){20, 12});
    if (with_lens) {
        tb_u16(f, raw, 0x7031, 1, (uint16_t[]){257});
        tb_s16(f, raw, 0x7032, 17, (int16_t[]){16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 43, 103, 209, 552});
        tb_u16(f, raw, 0x7034, 1, (uint16_t[]){1});
        tb_s16(f, raw, 0x7035, 5, (int16_t[]){4, 768, 640, -512, 0});
        tb_u16(f, raw, 0x7036, 1, (uint16_t[]){17});
        tb_s16(f, raw, 0x7037, 6, (int16_t[]){5, -33, -39, -49, -63, -79});
    } else {
        tb_u16(f, raw, 0x7031, 1, (uint16_t[]){511});
        tb_s16(f, raw, 0x7032, 5, (int16_t[]){4, 0, 0, 0, 0});
        tb_u16(f, raw, 0x7034, 1, (uint16_t[]){255});
        tb_u16(f, raw, 0x7036, 1, (uint16_t[]){255});
    }

    tb_u16(f, ifd1, 0x0103, 1, (uint16_t[]){6});
    tb_ref(f, ifd1, 0x0201, TB_BLOB, b_js); /* the same thumbnail again: listed once */
    tb_u32(f, ifd1, 0x0202, 1, (uint32_t[]){(uint32_t)js});
    tb_u16(f, ifd2, 0x0103, 1, (uint16_t[]){7});
    tb_u32(f, ifd2, 0x0100, 1, (uint32_t[]){28});
    tb_u32(f, ifd2, 0x0101, 1, (uint32_t[]){12});
    tb_ref(f, ifd2, 0x0201, TB_BLOB, b_jb);
    tb_u32(f, ifd2, 0x0202, 1, (uint32_t[]){(uint32_t)jb});

    tb_rat(f, exif, 0x829A, 5, 1, (int32_t[]){1, 80});
    tb_rat(f, exif, 0x829D, 5, 1, (int32_t[]){0, 10}); /* adapted lens: 0 */
    tb_u16(f, exif, 0x8827, 1, (uint16_t[]){65535});
    tb_u32(f, exif, 0x8832, 1, (uint32_t[]){102400});
    tb_rat(f, exif, 0x920A, 5, 1, (int32_t[]){0, 10});
    tb_ascii(f, exif, 0xA434, "----");
    return tb_layout(f, len);
}

/* A plain 4 x 2 RGB TIFF (the film-scan case: not raw). */
static uint8_t *tb_make_tiff(tb_fixture *x, size_t *len)
{
    tb_file *f = &x->f;
    tb_init(f, 1);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    memset(x->raw, 0x80, 24);
    int b = tb_blob(f, x->raw, 24);
    tb_u32(f, ifd0, 0x0100, 1, (uint32_t[]){4});
    tb_u32(f, ifd0, 0x0101, 1, (uint32_t[]){2});
    tb_u16(f, ifd0, 0x0102, 3, (uint16_t[]){8, 8, 8});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){1});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){2});
    tb_ascii(f, ifd0, 0x010F, "SONY");
    tb_ref(f, ifd0, 0x0111, TB_BLOB, b);
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){3});
    tb_u32(f, ifd0, 0x0117, 1, (uint32_t[]){24});
    return tb_layout(f, len);
}

#endif /* TIFF_BUILD_H */
