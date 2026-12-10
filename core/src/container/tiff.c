/*
 * tiff.c - bounds-checked TIFF IFD walker (WP-A1).
 *
 * Written from TIFF Revision 6.0 (sections 2 "TIFF Structure" and 7-8: header "II"/"MM",
 * magic 42, 12-byte IFD entries, values of up to 4 bytes stored in the entry itself), TIFF
 * Technical Note 1 (SubIFDs, tag 0x014A) and Exif 2.32 (Exif IFD 0x8769, GPS IFD 0x8825).
 * Every read is checked against the mapped length; nothing here trusts an offset or a count.
 */
#include "container/container.h"

#include <stdlib.h>
#include <string.h>

static uint32_t rd16(const okp__tiff *t, const uint8_t *q)
{
    return t->be ? (uint32_t)q[0] << 8 | q[1] : (uint32_t)q[1] << 8 | q[0];
}

static uint32_t rd32(const okp__tiff *t, const uint8_t *q)
{
    return t->be ? (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]
                 : (uint32_t)q[3] << 24 | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0];
}

static int in_bounds(const okp__tiff *t, uint64_t off, uint64_t len)
{
    return off <= t->n && len <= t->n - off;
}

int okp__tiff_u16(const okp__tiff *t, uint64_t off, uint32_t *v)
{
    if (!in_bounds(t, off, 2)) return -1;
    *v = rd16(t, t->p + off);
    return 0;
}

int okp__tiff_u32(const okp__tiff *t, uint64_t off, uint32_t *v)
{
    if (!in_bounds(t, off, 4)) return -1;
    *v = rd32(t, t->p + off);
    return 0;
}

uint32_t okp__tiff_type_size(uint16_t type)
{
    switch (type) {
    case OKP__T_BYTE: case OKP__T_ASCII: case OKP__T_SBYTE: case OKP__T_UNDEFINED: return 1;
    case OKP__T_SHORT: case OKP__T_SSHORT: return 2;
    case OKP__T_LONG: case OKP__T_SLONG: case OKP__T_FLOAT: case OKP__T_IFD: return 4;
    case OKP__T_RATIONAL: case OKP__T_SRATIONAL: case OKP__T_DOUBLE: return 8;
    default: return 0;
    }
}

const okp__tiff_entry *okp__tiff_find(const okp__tiff *t, int ifd, uint16_t tag)
{
    if (ifd < 0 || (uint32_t)ifd >= t->nifd) return NULL;
    const okp__tiff_ifd *d = &t->ifd[ifd];
    uint32_t lo = d->first, hi = d->first + d->n; /* entries are sorted by tag: binary search */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint16_t mt = t->entries[mid].tag;
        if (mt == tag) return &t->entries[mid];
        if (mt < tag) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

/* Address of value i, or NULL when outside the entry or the file. */
static const uint8_t *value_at(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, uint32_t *sz)
{
    if (!e || i >= e->count) return NULL;
    uint32_t s = okp__tiff_type_size(e->type);
    if (!s) return NULL;
    uint64_t off = e->off + (uint64_t)i * s;
    if (!in_bounds(t, off, s)) return NULL;
    *sz = s;
    return t->p + off;
}

int okp__tiff_get_i64(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, int64_t *v)
{
    uint32_t sz;
    const uint8_t *q = value_at(t, e, i, &sz);
    if (!q) return -1;
    switch (e->type) {
    case OKP__T_BYTE: case OKP__T_UNDEFINED: *v = q[0]; return 0;
    case OKP__T_SBYTE: *v = (int8_t)q[0]; return 0;
    case OKP__T_SHORT: *v = rd16(t, q); return 0;
    case OKP__T_SSHORT: *v = (int16_t)(uint16_t)rd16(t, q); return 0;
    case OKP__T_LONG: case OKP__T_IFD: *v = rd32(t, q); return 0;
    case OKP__T_SLONG: *v = (int32_t)rd32(t, q); return 0;
    default: return -1;
    }
}

int okp__tiff_get_u32(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, uint32_t *v)
{
    int64_t x;
    if (okp__tiff_get_i64(t, e, i, &x) != 0 || x < 0 || x > UINT32_MAX) return -1;
    *v = (uint32_t)x;
    return 0;
}

int okp__tiff_get_f64(const okp__tiff *t, const okp__tiff_entry *e, uint32_t i, double *v)
{
    uint32_t sz;
    const uint8_t *q = value_at(t, e, i, &sz);
    if (!q) return -1;
    switch (e->type) {
    case OKP__T_RATIONAL: {
        uint32_t num = rd32(t, q), den = rd32(t, q + 4);
        if (den == 0) return -1;
        *v = (double)num / den;
        return 0;
    }
    case OKP__T_SRATIONAL: {
        int32_t num = (int32_t)rd32(t, q), den = (int32_t)rd32(t, q + 4);
        if (den == 0) return -1;
        *v = (double)num / den;
        return 0;
    }
    case OKP__T_FLOAT: {
        uint32_t b = rd32(t, q);
        float f;
        memcpy(&f, &b, sizeof f);
        if (f != f || f - f != 0) return -1; /* NaN or infinite */
        *v = f;
        return 0;
    }
    case OKP__T_DOUBLE: {
        uint64_t hi = rd32(t, q), lo = rd32(t, q + 4);
        uint64_t b = t->be ? (hi << 32 | lo) : (lo << 32 | hi);
        double d;
        memcpy(&d, &b, sizeof d);
        if (d != d || d - d != 0) return -1; /* NaN or infinite */
        *v = d;
        return 0;
    }
    default: {
        int64_t x;
        if (okp__tiff_get_i64(t, e, i, &x) != 0) return -1;
        *v = (double)x;
        return 0;
    }
    }
}

int okp__tiff_tag_u32(const okp__tiff *t, int ifd, uint16_t tag, uint32_t *v)
{
    return okp__tiff_get_u32(t, okp__tiff_find(t, ifd, tag), 0, v);
}

int okp__tiff_tag_f64(const okp__tiff *t, int ifd, uint16_t tag, double *v)
{
    return okp__tiff_get_f64(t, okp__tiff_find(t, ifd, tag), 0, v);
}

const uint8_t *okp__tiff_bytes(const okp__tiff *t, const okp__tiff_entry *e, size_t *len)
{
    if (!e) return NULL;
    uint32_t s = okp__tiff_type_size(e->type);
    if (!s) return NULL;
    uint64_t bytes = (uint64_t)e->count * s;
    if (!in_bounds(t, e->off, bytes)) return NULL;
    *len = (size_t)bytes;
    return t->p + e->off;
}

/* Replaces every byte that is not part of a well-formed UTF-8 sequence (RFC 3629: no overlong
   forms, no surrogates, nothing above U+10FFFF) with '?', so JSON output stays valid UTF-8. */
static void utf8_sanitize(unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        int ok = len > 0 && i + len <= n;
        for (size_t k = 1; ok && k < len; k++) ok = (s[i + k] & 0xC0) == 0x80;
        if (ok && len == 3) {
            unsigned char d = s[i + 1];
            ok = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d > 0x9F);
        }
        if (ok && len == 4) {
            unsigned char d = s[i + 1];
            ok = !(c == 0xF0 && d < 0x90) && !(c == 0xF4 && d > 0x8F);
        }
        if (!ok) {
            s[i++] = '?';
            continue;
        }
        i += len;
    }
}

int okp__tiff_tag_str(const okp__tiff *t, int ifd, uint16_t tag, char *buf, size_t cap)
{
    if (!cap) return -1;
    buf[0] = '\0';
    const okp__tiff_entry *e = okp__tiff_find(t, ifd, tag);
    if (!e || (e->type != OKP__T_ASCII && e->type != OKP__T_UNDEFINED && e->type != OKP__T_BYTE))
        return -1;
    size_t len;
    const uint8_t *q = okp__tiff_bytes(t, e, &len);
    if (!q) return -1;
    size_t start = 0, end = 0;
    while (end < len && q[end]) end++;
    while (start < end && q[start] == ' ') start++;
    while (end > start && q[end - 1] == ' ') end--;
    size_t n = end - start;
    if (n > cap - 1) n = cap - 1;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = q[start + i];
        buf[i] = (char)(c < 0x20 || c == 0x7f ? '?' : c);
    }
    buf[n] = '\0';
    utf8_sanitize((unsigned char *)buf, n);
    return (int)n;
}

/* ---- walking ---- */

static int seen(const okp__tiff *t, uint64_t off)
{
    for (uint32_t i = 0; i < t->nifd; i++)
        if (t->ifd[i].offset == off) return 1;
    return 0;
}

static int cmp_entry(const void *a, const void *b)
{
    const okp__tiff_entry *x = a, *y = b;
    return (int)x->tag - (int)y->tag;
}

/*
 * Reads the IFD at `off`. Returns its index, or -1 when it is unusable: out of range, empty,
 * already read (a loop), or past the IFD / entry limits.
 */
static int read_ifd(okp__tiff *t, uint64_t off, int parent, int role, int depth, int index)
{
    uint32_t count;
    if (off < 8 || off >= t->n) return -1; /* (word alignment is not required: some writers ignore it) */
    if (t->nifd >= OKP__CT_MAX_IFDS || seen(t, off)) return -1;
    if (okp__tiff_u16(t, off, &count) != 0 || count == 0) return -1;
    if (!in_bounds(t, off + 2, (uint64_t)count * 12)) return -1;
    if (t->nentries + count > OKP__CT_MAX_ENTRIES) return -1;

    okp__tiff_ifd *d = &t->ifd[t->nifd];
    d->offset = off;
    d->first = t->nentries;
    d->n = 0;
    d->parent = parent;
    d->role = (uint8_t)role;
    d->depth = (uint8_t)depth;
    d->index = (uint16_t)index;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *q = t->p + off + 2 + (uint64_t)i * 12;
        okp__tiff_entry e;
        e.tag = (uint16_t)rd16(t, q);
        e.type = (uint16_t)rd16(t, q + 2);
        e.count = rd32(t, q + 4);
        uint32_t s = okp__tiff_type_size(e.type);
        if (!s) continue; /* TIFF 6.0: readers skip fields of unknown type */
        uint64_t bytes = (uint64_t)e.count * s;
        e.off = bytes <= 4 ? off + 2 + (uint64_t)i * 12 + 8 : rd32(t, q + 8);
        t->entries[t->nentries++] = e;
        d->n++;
    }
    /* TIFF requires unique tags in ascending order; sort anyway and drop duplicates. */
    okp__tiff_entry *es = t->entries + d->first;
    qsort(es, d->n, sizeof *es, cmp_entry);
    uint32_t w = 0;
    for (uint32_t i = 0; i < d->n; i++)
        if (w == 0 || es[w - 1].tag != es[i].tag) es[w++] = es[i];
    t->nentries = d->first + w;
    d->n = w;
    if (w == 0) return -1;
    return (int)t->nifd++;
}

/* Follows the SubIFDs, Exif and GPS pointers of IFD `idx` (depth-first, bounded). */
static void follow(okp__tiff *t, int idx)
{
    int depth = t->ifd[idx].depth;
    const okp__tiff_entry *e = okp__tiff_find(t, idx, 0x014A); /* SubIFDs */
    if (e && depth < OKP__CT_MAX_DEPTH) {
        uint32_t n = e->count < OKP__CT_MAX_SUBIFDS ? e->count : OKP__CT_MAX_SUBIFDS;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t off;
            if (okp__tiff_get_u32(t, e, i, &off) != 0) break;
            int sub = read_ifd(t, off, idx, OKP__IFD_SUB, depth + 1, (int)i);
            if (sub >= 0) follow(t, sub);
        }
    }
    uint32_t off;
    if (t->ifd[idx].role != OKP__IFD_EXIF && t->ifd[idx].role != OKP__IFD_GPS) {
        if (okp__tiff_tag_u32(t, idx, 0x8769, &off) == 0) read_ifd(t, off, idx, OKP__IFD_EXIF, depth + 1, 0);
        if (okp__tiff_tag_u32(t, idx, 0x8825, &off) == 0) read_ifd(t, off, idx, OKP__IFD_GPS, depth + 1, 0);
    }
}

int okp__tiff_parse(okp__tiff *t, const uint8_t *p, size_t n, okp_err *err)
{
    memset(t, 0, sizeof *t);
    t->p = p;
    t->n = n;
    if (n < 8) return okp__fail(err, OKP_E_FORMAT, "file too small for a TIFF header (%zu bytes)", n);
    if (p[0] == 'I' && p[1] == 'I') t->be = 0;
    else if (p[0] == 'M' && p[1] == 'M') t->be = 1;
    else if (p[0] == 0xFF && p[1] == 0xD8)
        return okp__fail(err, OKP_E_FORMAT, "a JPEG file, not a TIFF-based RAW or TIFF");
    else return okp__fail(err, OKP_E_FORMAT, "not a TIFF-based file (no II/MM byte order mark)");
    uint32_t magic, ifd0;
    okp__tiff_u16(t, 2, &magic);
    okp__tiff_u32(t, 4, &ifd0);
    if (magic != 42) return okp__fail(err, OKP_E_FORMAT, "not a TIFF-based file (magic %u)", (unsigned)magic);

    t->entries = malloc(sizeof *t->entries * OKP__CT_MAX_ENTRIES);
    if (!t->entries) return okp__fail(err, OKP_E_NOMEM, "out of memory");

    uint64_t off = ifd0;
    for (int i = 0; i < OKP__CT_MAX_CHAIN && off; i++) {
        int idx = read_ifd(t, off, -1, OKP__IFD_CHAIN, 0, i);
        if (idx < 0) {
            if (i == 0) {
                okp__tiff_free(t);
                return okp__fail(err, OKP_E_FORMAT, "IFD0 at offset %llu is unreadable",
                                 (unsigned long long)ifd0);
            }
            break;
        }
        follow(t, idx);
        uint32_t cnt = 0, next;
        okp__tiff_u16(t, t->ifd[idx].offset, &cnt);
        if (okp__tiff_u32(t, t->ifd[idx].offset + 2 + (uint64_t)cnt * 12, &next) != 0) break;
        off = next;
    }
    return OKP_OK;
}

void okp__tiff_free(okp__tiff *t)
{
    free(t->entries);
    t->entries = NULL;
    t->nentries = 0;
    t->nifd = 0;
}
