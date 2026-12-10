/*
 * exif_write.c - TIFF directories for exported files (WP-A8b): the EXIF block of a JPEG (APP1)
 * and the IFDs of a TIFF. Sources: TIFF Revision 6.0 (IFD layout, field types), Exif 2.32
 * (CIPA DC-008-2019: the Exif and GPS IFDs, which tags exist and their types), and
 * docs/PIPELINE.md 18.4 for what an export keeps.
 *
 * WHAT IS WRITTEN. The source's own tags, copied value for value (the bytes are read in the
 * source's byte order and written little-endian; strings, rationals and arrays alike), from a
 * whitelist: what was shot (make, model, lens, exposure, ISO, focal length, flash, metering,
 * dates with sub-seconds and UTC offsets, artist and copyright) and, unless the caller drops it,
 * the GPS IFD. Then the tags an export must state itself: Orientation 1 (the pixels are already
 * upright), Software, PixelXDimension / PixelYDimension of the output, ColorSpace 1 (sRGB), the
 * Exif version. Nothing else: no MakerNote (it describes the camera's own processing and its
 * offsets break when moved), no thumbnail (IFD1 would show the unedited picture), no serial
 * numbers, no UserComment, no interoperability IFD, no XMP or IPTC (they can hold the source's
 * develop settings and a stale orientation).
 */
#include "encode/okp_export.h"

#include "container/container.h"

#include <stdlib.h>
#include <string.h>

void okp__ifdset_init(okp__ifdset *s)
{
    memset(s, 0, sizeof *s);
    s->nifd = 3;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < OKP__IFDW_MAX; j++) s->ifd[i].e[j].child = -1;
}

void okp__ifdset_free(okp__ifdset *s)
{
    for (uint32_t i = 0; i < 3; i++)
        for (uint32_t j = 0; j < s->ifd[i].n; j++) free(s->ifd[i].e[j].data);
    memset(s, 0, sizeof *s);
}

static okp__ifdw_entry *find(okp__ifdset *s, int ifd, uint16_t tag)
{
    okp__ifdw *d = &s->ifd[ifd];
    for (uint32_t i = 0; i < d->n; i++)
        if (d->e[i].tag == tag) return &d->e[i];
    return NULL;
}

const okp__ifdw_entry *okp__ifd_get(const okp__ifdset *s, int ifd, uint16_t tag)
{
    return find((okp__ifdset *)s, ifd, tag);
}

void okp__ifd_remove(okp__ifdset *s, int ifd, uint16_t tag)
{
    okp__ifdw *d = &s->ifd[ifd];
    for (uint32_t i = 0; i < d->n; i++)
        if (d->e[i].tag == tag) {
            free(d->e[i].data);
            d->e[i] = d->e[--d->n];
            d->e[d->n].data = NULL;
            d->e[d->n].child = -1;
            return;
        }
}

void okp__ifd_put(okp__ifdset *s, int ifd, uint16_t tag, uint16_t type, uint32_t count, const void *data)
{
    size_t len = (size_t)okp__tiff_type_size(type) * count;
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) {
        s->failed = 1;
        return;
    }
    if (len) memcpy(copy, data, len);
    okp__ifdw_entry *e = find(s, ifd, tag);
    if (!e) {
        okp__ifdw *d = &s->ifd[ifd];
        if (d->n >= OKP__IFDW_MAX) {
            free(copy);
            return; /* a whitelist bigger than the table: cannot happen, dropped */
        }
        e = &d->e[d->n++];
    } else {
        free(e->data);
    }
    e->tag = tag;
    e->type = type;
    e->count = count;
    e->data = copy;
    e->len = len;
    e->child = -1;
}

void okp__ifd_put_u16(okp__ifdset *s, int ifd, uint16_t tag, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    okp__ifd_put(s, ifd, tag, OKP__T_SHORT, 1, b);
}

void okp__ifd_put_u32(okp__ifdset *s, int ifd, uint16_t tag, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    okp__ifd_put(s, ifd, tag, OKP__T_LONG, 1, b);
}

void okp__ifd_put_ascii(okp__ifdset *s, int ifd, uint16_t tag, const char *str)
{
    okp__ifd_put(s, ifd, tag, OKP__T_ASCII, (uint32_t)strlen(str) + 1, str);
}

void okp__ifd_put_rational(okp__ifdset *s, int ifd, uint16_t tag, uint32_t num, uint32_t den)
{
    uint8_t b[8];
    for (int i = 0; i < 4; i++) {
        b[i] = (uint8_t)(num >> (8 * i));
        b[4 + i] = (uint8_t)(den >> (8 * i));
    }
    okp__ifd_put(s, ifd, tag, OKP__T_RATIONAL, 1, b);
}

static void le16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void le32(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static int cmp_entry(const void *a, const void *b)
{
    const okp__ifdw_entry *x = a, *y = b;
    return (int)x->tag - (int)y->tag;
}

static size_t ifd_size(const okp__ifdw *d)
{
    size_t sz = 2 + 12 * (size_t)d->n + 4;
    for (uint32_t i = 0; i < d->n; i++)
        if (d->e[i].len > 4) sz += (d->e[i].len + 1) & ~(size_t)1;
    return sz;
}

int okp__ifdset_write(okp__ifdset *s, uint64_t base, okp_buf *out)
{
    if (s->failed) return OKP_E_NOMEM;
    /* Pointer tags for the sub-IFDs that have entries; none for empty ones. */
    static const uint16_t PTR[3] = {0, 0x8769, 0x8825};
    for (int k = 1; k < 3; k++) {
        if (s->ifd[k].n) {
            okp__ifd_put_u32(s, OKP__IFD0, PTR[k], 0);
            find(s, OKP__IFD0, PTR[k])->child = k;
        } else {
            okp__ifd_remove(s, OKP__IFD0, PTR[k]);
        }
    }
    if (s->failed) return OKP_E_NOMEM;
    uint64_t start[3], pos = base;
    for (int k = 0; k < 3; k++) {
        qsort(s->ifd[k].e, s->ifd[k].n, sizeof s->ifd[k].e[0], cmp_entry);
        start[k] = pos;
        if (k == 0 || s->ifd[k].n) pos += ifd_size(&s->ifd[k]);
    }
    if (pos > 0xffffffffu) return OKP_E_LIMIT;
    size_t total = (size_t)(pos - base);
    okp__buf_reset(out);
    if (okp__buf_reserve(out, total) != OKP_OK) return OKP_E_NOMEM;
    uint8_t *p = (uint8_t *)out->data;
    memset(p, 0, total);
    for (int k = 0; k < 3; k++) {
        const okp__ifdw *d = &s->ifd[k];
        if (k && !d->n) continue;
        uint8_t *q = p + (start[k] - base);
        uint64_t val = start[k] + 2 + 12 * (uint64_t)d->n + 4;
        le16(q, d->n);
        for (uint32_t i = 0; i < d->n; i++) {
            const okp__ifdw_entry *e = &d->e[i];
            uint8_t *en = q + 2 + 12 * i;
            le16(en, e->tag);
            le16(en + 2, e->type);
            le32(en + 4, e->count);
            if (e->child >= 0) {
                le32(en + 8, start[e->child]);
            } else if (e->len <= 4) {
                memcpy(en + 8, e->data, e->len);
            } else {
                le32(en + 8, val);
                memcpy(p + (val - base), e->data, e->len);
                val += (e->len + 1) & ~(size_t)1;
            }
        }
        /* next-IFD offset 0: the chain ends at IFD0 (no thumbnail IFD) */
    }
    out->len = total;
    return OKP_OK;
}

/* ---- collecting the metadata of a source ---- */

/* Whitelists: tag and the largest count copied (longer values are dropped). */
typedef struct keep {
    uint16_t tag;
    uint16_t max;
} keep;

static const keep KEEP_IFD0[] = {
    {0x010E, 1024}, /* ImageDescription */
    {0x010F, 256},  /* Make */
    {0x0110, 256},  /* Model */
    {0x011A, 1},    /* XResolution */
    {0x011B, 1},    /* YResolution */
    {0x0128, 1},    /* ResolutionUnit */
    {0x0132, 20},   /* DateTime */
    {0x013B, 256},  /* Artist */
    {0x8298, 1024}, /* Copyright */
};

static const keep KEEP_EXIF[] = {
    {0x829A, 1}, {0x829D, 1},          /* ExposureTime, FNumber */
    {0x8822, 1},                       /* ExposureProgram */
    {0x8827, 4},                       /* PhotographicSensitivity (ISO) */
    {0x8830, 1}, {0x8831, 1}, {0x8832, 1}, {0x8833, 1}, /* SensitivityType, SOS, REI, ISOSpeed */
    {0x9003, 20}, {0x9004, 20},        /* DateTimeOriginal, DateTimeDigitized */
    {0x9010, 7}, {0x9011, 7}, {0x9012, 7}, /* OffsetTime, OffsetTimeOriginal, OffsetTimeDigitized */
    {0x9201, 1}, {0x9202, 1}, {0x9203, 1}, {0x9204, 1}, {0x9205, 1}, {0x9206, 1}, /* APEX values, distance */
    {0x9207, 1}, {0x9208, 1}, {0x9209, 1}, /* MeteringMode, LightSource, Flash */
    {0x920A, 1},                       /* FocalLength */
    {0x9290, 16}, {0x9291, 16}, {0x9292, 16}, /* SubSecTime, ...Original, ...Digitized */
    {0xA217, 1},                       /* SensingMethod */
    {0xA401, 1}, {0xA402, 1}, {0xA403, 1}, {0xA404, 1}, {0xA405, 1}, {0xA406, 1}, {0xA407, 1}, /* rendering */
    {0xA408, 1}, {0xA409, 1}, {0xA40A, 1}, {0xA40C, 1}, /* Contrast, Saturation, Sharpness, SubjectDistanceRange */
    {0xA432, 4},                       /* LensSpecification */
    {0xA433, 256}, {0xA434, 256},      /* LensMake, LensModel */
};

/* Copies tag `tag` of source IFD `src_ifd` when its type is a plain one and count <= max. */
static void copy_tag(okp__ifdset *s, int ifd, const okp__tiff *t, int src_ifd, uint16_t tag, uint32_t max)
{
    const okp__tiff_entry *e = okp__tiff_find(t, src_ifd, tag);
    if (!e || e->count == 0 || e->count > max) return;
    uint32_t sz = okp__tiff_type_size(e->type);
    if (!sz || e->type == OKP__T_IFD || e->type == OKP__T_FLOAT || e->type == OKP__T_DOUBLE) return;
    size_t len;
    const uint8_t *v = okp__tiff_bytes(t, e, &len);
    if (!v || len < (size_t)sz * e->count) return;
    len = (size_t)sz * e->count;
    uint8_t buf[2048];
    if (len > sizeof buf) return;
    /* Element size of the byte swap: rationals are two 32-bit words. */
    uint32_t el = e->type == OKP__T_RATIONAL || e->type == OKP__T_SRATIONAL ? 4 : sz;
    for (size_t i = 0; i < len; i += el)
        for (uint32_t k = 0; k < el; k++) buf[i + k] = t->be ? v[i + el - 1 - k] : v[i + k];
    if (e->type == OKP__T_ASCII) {
        /* Keep it a C string: cut at the first NUL, drop empty and blank values. */
        size_t n = strnlen((const char *)buf, len);
        while (n && buf[n - 1] == ' ') n--;
        if (n == 0) return;
        buf[n] = 0;
        okp__ifd_put(s, ifd, tag, OKP__T_ASCII, (uint32_t)n + 1, buf);
        return;
    }
    okp__ifd_put(s, ifd, tag, e->type, e->count, buf);
}

int okp__exif_collect(const okp_image *img, uint32_t out_w, uint32_t out_h, uint32_t flags, okp__ifdset *s)
{
    okp__ifdset_init(s);
    const okp__container *ct = okp__image_container(img);
    if (ct) {
        const okp__tiff *t = &ct->tiff;
        for (size_t i = 0; i < sizeof KEEP_IFD0 / sizeof KEEP_IFD0[0]; i++)
            copy_tag(s, OKP__IFD0, t, 0, KEEP_IFD0[i].tag, KEEP_IFD0[i].max);
        if (ct->exif_ifd >= 0)
            for (size_t i = 0; i < sizeof KEEP_EXIF / sizeof KEEP_EXIF[0]; i++)
                copy_tag(s, OKP__IFD_EXIFW, t, ct->exif_ifd, KEEP_EXIF[i].tag, KEEP_EXIF[i].max);
        /* GPS: every tag of the GPS IFD (0x00 .. 0x1F are all defined by Exif 2.32). */
        if (!(flags & OKP__EXIF_NO_GPS) && ct->gps_ifd >= 0)
            for (uint16_t tag = 0; tag <= 0x1F; tag++) copy_tag(s, OKP__IFD_GPSW, t, ct->gps_ifd, tag, 256);
        /* A lens name the container found elsewhere (DNG keeps it in IFD0 on some cameras). */
        if (!okp__ifd_get(s, OKP__IFD_EXIFW, 0xA434) && ct->exif.lens[0])
            okp__ifd_put_ascii(s, OKP__IFD_EXIFW, 0xA434, ct->exif.lens);
        if (!okp__ifd_get(s, OKP__IFD0, 0x010F) && ct->exif.make[0]) okp__ifd_put_ascii(s, OKP__IFD0, 0x010F, ct->exif.make);
        if (!okp__ifd_get(s, OKP__IFD0, 0x0110) && ct->exif.model[0]) okp__ifd_put_ascii(s, OKP__IFD0, 0x0110, ct->exif.model);
        /* A GPS IFD with nothing but a version is no position. */
        if (s->ifd[OKP__IFD_GPSW].n == 1 && okp__ifd_get(s, OKP__IFD_GPSW, 0x0000)) okp__ifd_remove(s, OKP__IFD_GPSW, 0x0000);
    }
    okp__ifd_put_u16(s, OKP__IFD0, 0x0112, 1); /* Orientation: the pixels are upright */
    okp__ifd_put_ascii(s, OKP__IFD0, 0x0131, "OKPhotos " OKP_VERSION_STRING);
    /* X/YResolution and ResolutionUnit are required by Exif: the source's (a scan's dpi), or
     * 72 dpi. */
    if (!okp__ifd_get(s, OKP__IFD0, 0x011A) || !okp__ifd_get(s, OKP__IFD0, 0x011B) ||
        okp__ifd_get(s, OKP__IFD0, 0x011A)->type != OKP__T_RATIONAL || okp__ifd_get(s, OKP__IFD0, 0x011B)->type != OKP__T_RATIONAL) {
        okp__ifd_put_rational(s, OKP__IFD0, 0x011A, 72, 1);
        okp__ifd_put_rational(s, OKP__IFD0, 0x011B, 72, 1);
        okp__ifd_put_u16(s, OKP__IFD0, 0x0128, 2);
    }
    if (!okp__ifd_get(s, OKP__IFD0, 0x0128)) okp__ifd_put_u16(s, OKP__IFD0, 0x0128, 2);
    if (flags & OKP__EXIF_JPEG) {
        okp__ifd_put_u16(s, OKP__IFD0, 0x0213, 1); /* YCbCrPositioning: centred */
        static const uint8_t CC[4] = {1, 2, 3, 0};
        okp__ifd_put(s, OKP__IFD_EXIFW, 0x9101, OKP__T_UNDEFINED, 4, CC); /* ComponentsConfiguration */
    }
    okp__ifd_put(s, OKP__IFD_EXIFW, 0x9000, OKP__T_UNDEFINED, 4, "0232"); /* ExifVersion */
    okp__ifd_put(s, OKP__IFD_EXIFW, 0xA000, OKP__T_UNDEFINED, 4, "0100"); /* FlashpixVersion */
    okp__ifd_put_u16(s, OKP__IFD_EXIFW, 0xA001, 1);                       /* ColorSpace: sRGB */
    okp__ifd_put_u32(s, OKP__IFD_EXIFW, 0xA002, out_w);                   /* PixelXDimension */
    okp__ifd_put_u32(s, OKP__IFD_EXIFW, 0xA003, out_h);                   /* PixelYDimension */
    return s->failed ? OKP_E_NOMEM : OKP_OK;
}

#define APP1_MAX 65527 /* 65535 minus the length field and "Exif\0\0" */

int okp__exif_blob(okp__ifdset *s, okp_buf *out)
{
    okp_buf ifds = OKP_BUF_INIT;
    int rc;
    for (;;) {
        rc = okp__ifdset_write(s, 8, &ifds);
        if (rc != OKP_OK) break;
        if (ifds.len + 8 <= APP1_MAX) {
            static const uint8_t HDR[8] = {'I', 'I', 42, 0, 8, 0, 0, 0};
            okp__buf_reset(out);
            rc = okp__buf_append(out, HDR, 8);
            if (rc == OKP_OK) rc = okp__buf_append(out, ifds.data, ifds.len);
            break;
        }
        /* Too big for one APP1 segment: drop the longest copied string and try again. */
        int bi = -1, bj = -1;
        size_t best = 0;
        for (int i = 0; i < 3; i++)
            for (uint32_t j = 0; j < s->ifd[i].n; j++)
                if (s->ifd[i].e[j].type == OKP__T_ASCII && s->ifd[i].e[j].tag != 0x0131 && s->ifd[i].e[j].len > best) {
                    best = s->ifd[i].e[j].len;
                    bi = i;
                    bj = (int)j;
                }
        if (bi < 0) {
            rc = OKP_E_LIMIT;
            break;
        }
        okp__ifd_remove(s, bi, s->ifd[bi].e[bj].tag);
    }
    okp_buf_free(&ifds);
    return rc;
}
