/*
 * jpegdec.c - baseline / extended sequential 8-bit Huffman JPEG decoder with DCT-domain
 * scaling (okp_jpeg_read_info, okp_jpeg_decode). What it reads, refuses and guarantees is in
 * decode/okp_jpegdec.h; the IDCT and colour kernels are in simd/ (okp_simd.h).
 *
 * Layout of the work: the headers are parsed up to the scan (every length checked against the
 * input); then one row of MCUs at a time is entropy-decoded and inverse-transformed into a
 * small buffer per component, and that row is colour-converted into the caller's pixels. So
 * the memory beside the output is a few rows, whatever the picture size.
 */
#include "decode/okp_jpegdec.h"

#include "simd/okp_simd.h"

#include <stdlib.h>
#include <string.h>

#define LOOK 10 /* lookahead bits of the Huffman tables */
#define SKIP 12 /* lookahead bits of the two-symbol skip tables */

#if defined(__GNUC__) || defined(__clang__)
#define JD_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define JD_UNLIKELY(x) (x)
#endif

/* Zigzag position -> natural (row-major) index, T.81 figure A.6. */
static const uint8_t zigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/*
 * A Huffman table. fast[] is indexed by the next LOOK bits; an entry is
 *     bits 0-7    bits to consume: the code length plus the size of the value that follows
 *     bits 8-11   run of zero coefficients (the symbol's high nibble)
 *     bits 12-15  size of the value (the symbol's low nibble), or 0 when the value is in the entry
 *     bits 16-31  the value itself (int16), when code and value fit in LOOK bits (AC tables)
 * and 0 when the code is longer than LOOK bits (then maxcode / valoff decode it, T.81 F.2.2.3).
 *
 * skip[] (AC tables) is indexed by the next SKIP bits and serves the coefficients a reduced
 * IDCT does not need, which are only stepped over: an entry covers one symbol or two whose
 * codes lie inside the window (the value bits may reach beyond it):
 *     bits 0-4    bits to consume
 *     bits 5-10   zigzag positions to advance
 *     bit  11     the (last) symbol is the end of block
 * and 0 when not even one code fits (then fast[] and the long codes decode it).
 */
typedef struct jd_huff {
    uint32_t fast[1 << LOOK];
    uint16_t skip[1 << SKIP];
    int32_t  maxcode[17]; /* largest code of each length, -1 when there is none */
    int32_t  valoff[17];  /* index of a length's first value minus its first code */
    uint8_t  vals[256];
    int      set;
} jd_huff;

typedef struct jd_comp {
    uint8_t  id, h, v, tq, td, ta;
    int      nh, nv;   /* samples one block is decoded to */
    int      sx, sy;   /* log2 of the replication that brings the component to the output grid */
    int      kmax;     /* last zigzag position the IDCT needs */
    uint8_t  zzmap[64]; /* zigzag position -> coefficient index, 64 (a dump slot) when not needed */
    uint8_t *buf;      /* one row of MCUs: stride x (v * nv) samples */
    size_t   stride;
    int32_t  pred;     /* DC predictor */
} jd_comp;

typedef struct jd {
    const uint8_t *p, *end; /* after the headers: the entropy-coded data */
    uint32_t width, height;
    int      ncomp, hmax, vmax;
    uint32_t restart;
    int      have_sof, jfif, adobe, adobe_transform;
    jd_comp  comp[3];
    uint16_t qt[4][64]; /* zigzag order, as stored */
    uint8_t  qt_set[4];
    jd_huff  huff[2][4]; /* [class: 0 DC, 1 AC][id] */
} jd;

/* ---- headers ---------------------------------------------------------------------------- */

static int huff_build(jd_huff *h, const uint8_t *counts /* [0..15] = lengths 1..16 */, const uint8_t *vals,
                      int n, int is_dc)
{
    memset(h, 0, sizeof *h);
    memcpy(h->vals, vals, (size_t)n);
    uint32_t code = 0;
    int      k = 0;
    for (int l = 1; l <= 16; l++) {
        h->valoff[l] = k - (int32_t)code;
        const int cnt = counts[l - 1];
        if (code + (uint32_t)cnt > (1u << l)) return -1; /* more codes than the length has */
        for (int i = 0; i < cnt; i++, k++, code++) {
            const uint32_t sym = vals[k], run = sym >> 4, size = sym & 15;
            if (is_dc && sym > 15) return -1;
            if (l > LOOK) continue;
            const uint32_t plain = ((uint32_t)l + size) | (run << 8) | (size << 12);
            const uint32_t first = code << (LOOK - l), span = 1u << (LOOK - l);
            for (uint32_t j = 0; j < span; j++) {
                uint32_t e = plain;
                if (!is_dc && size > 0 && (uint32_t)l + size <= LOOK) {
                    const uint32_t m = (j >> (LOOK - l - size)) & ((1u << size) - 1);
                    const int32_t  val = m < (1u << (size - 1)) ? (int32_t)m - (1 << size) + 1 : (int32_t)m;
                    e = ((uint32_t)l + size) | (run << 8) | ((uint32_t)(uint16_t)(int16_t)val << 16);
                }
                h->fast[first + j] = e;
            }
        }
        h->maxcode[l] = cnt ? (int32_t)code - 1 : -1;
        code <<= 1;
    }
    for (uint32_t idx = 0; !is_dc && idx < (1u << SKIP); idx++) {
        uint32_t tot = 0, adv = 0, eob = 0;
        for (int sym = 0; sym < 2 && !eob && tot < SKIP; sym++) {
            /* The window after `tot` consumed bits, zero padded. A symbol counts when its code
             * lies inside the window: its value bits are only stepped over, so they need not. */
            const uint32_t e = h->fast[((idx << tot) & ((1u << SKIP) - 1)) >> (SKIP - LOOK)];
            if (!e) break;
            const uint32_t all = e & 0xFF, codelen = all - ((e >> 12) & 15);
            if (tot + codelen > SKIP || tot + all > 28) break;
            tot += all;
            if (e >> 12)
                adv += ((e >> 8) & 15) + 1;
            else if (((e >> 8) & 15) == 15)
                adv += 16;
            else
                eob = 1;
        }
        h->skip[idx] = (uint16_t)(tot | (adv << 5) | (eob << 11));
    }
    h->set = 1;
    return 0;
}

static uint32_t be16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static int parse_dqt(jd *d, const uint8_t *p, size_t n, okp_err *err)
{
    while (n > 0) {
        const int pq = p[0] >> 4, tq = p[0] & 15;
        if (pq > 1 || tq > 3) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad quantisation table header");
        const size_t need = 1 + (pq ? 128u : 64u);
        if (n < need) return okp__fail(err, OKP_E_FORMAT, "JPEG: quantisation table is cut off");
        for (int i = 0; i < 64; i++) d->qt[tq][i] = (uint16_t)(pq ? be16(p + 1 + 2 * i) : p[1 + i]);
        d->qt_set[tq] = 1;
        p += need;
        n -= need;
    }
    return OKP_OK;
}

static int parse_dht(jd *d, const uint8_t *p, size_t n, okp_err *err)
{
    while (n > 0) {
        if (n < 17) return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table is cut off");
        const int tc = p[0] >> 4, th = p[0] & 15;
        if (tc > 1 || th > 3) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad Huffman table header");
        int total = 0;
        for (int i = 0; i < 16; i++) total += p[1 + i];
        if (total > 256 || n < 17u + (size_t)total) return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table is cut off");
        if (huff_build(&d->huff[tc][th], p + 1, p + 17, total, tc == 0) != 0)
            return okp__fail(err, OKP_E_FORMAT, "JPEG: invalid Huffman table");
        p += 17 + total;
        n -= 17u + (size_t)total;
    }
    return OKP_OK;
}

static int parse_sof(jd *d, const uint8_t *p, size_t n, okp_err *err)
{
    if (d->have_sof) return okp__fail(err, OKP_E_FORMAT, "JPEG: two frame headers");
    if (n < 6) return okp__fail(err, OKP_E_FORMAT, "JPEG: frame header is cut off");
    if (p[0] != 8) return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: %d-bit samples are not decoded", p[0]);
    d->height = be16(p + 1);
    d->width = be16(p + 3);
    d->ncomp = p[5];
    if (d->ncomp == 4) return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: four components (CMYK) are not decoded");
    if (d->ncomp != 1 && d->ncomp != 3)
        return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: %d components are not decoded", d->ncomp);
    if (n != 6u + 3u * (size_t)d->ncomp) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad frame header length");
    if (d->width == 0) return okp__fail(err, OKP_E_FORMAT, "JPEG: zero width");
    if (d->height == 0) return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: frame height given by DNL is not decoded");
    if ((uint64_t)d->width * d->height > OKP__JPEG_MAX_PIXELS)
        return okp__fail(err, OKP_E_LIMIT, "JPEG: %u x %u is above the pixel limit", d->width, d->height);
    d->hmax = d->vmax = 1;
    for (int c = 0; c < d->ncomp; c++) {
        jd_comp *k = &d->comp[c];
        k->id = p[6 + 3 * c];
        k->h = p[7 + 3 * c] >> 4;
        k->v = p[7 + 3 * c] & 15;
        k->tq = p[8 + 3 * c];
        if (k->h < 1 || k->h > 4 || k->v < 1 || k->v > 4 || k->tq > 3)
            return okp__fail(err, OKP_E_FORMAT, "JPEG: bad component in the frame header");
        if (d->ncomp == 1) k->h = k->v = 1; /* a single component is never interleaved (T.81 A.2.2) */
        if (k->h > d->hmax) d->hmax = k->h;
        if (k->v > d->vmax) d->vmax = k->v;
    }
    for (int c = 0; c < d->ncomp; c++) {
        const int rh = d->hmax / d->comp[c].h, rv = d->vmax / d->comp[c].v;
        if (d->hmax % d->comp[c].h || d->vmax % d->comp[c].v || rh == 3 || rv == 3)
            return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: sampling factors %dx%d of %dx%d are not decoded",
                             d->comp[c].h, d->comp[c].v, d->hmax, d->vmax);
    }
    d->have_sof = 1;
    return OKP_OK;
}

static int parse_sos(jd *d, const uint8_t *p, size_t n, okp_err *err)
{
    if (!d->have_sof) return okp__fail(err, OKP_E_FORMAT, "JPEG: scan before the frame header");
    if (n < 1) return okp__fail(err, OKP_E_FORMAT, "JPEG: scan header is cut off");
    const int ns = p[0];
    if (ns < 1 || ns > 4 || n != 4u + 2u * (size_t)ns) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad scan header");
    if (ns != d->ncomp)
        return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: a frame in several scans is not decoded");
    for (int c = 0; c < ns; c++) {
        jd_comp *k = &d->comp[c];
        if (p[1 + 2 * c] != k->id)
            return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: scan components out of frame order are not decoded");
        k->td = p[2 + 2 * c] >> 4;
        k->ta = p[2 + 2 * c] & 15;
        if (k->td > 3 || k->ta > 3) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad table selector in the scan header");
        if (!d->huff[0][k->td].set || !d->huff[1][k->ta].set)
            return okp__fail(err, OKP_E_FORMAT, "JPEG: the scan uses a Huffman table that is not defined");
        if (!d->qt_set[k->tq])
            return okp__fail(err, OKP_E_FORMAT, "JPEG: the frame uses a quantisation table that is not defined");
    }
    if (d->ncomp == 3) {
        /* Three components that are not Y'CbCr (Go's image/jpeg applies the same two tests). */
        if (d->adobe && d->adobe_transform == 0)
            return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: RGB components (Adobe transform 0) are not decoded");
        if (!d->jfif && !d->adobe && d->comp[0].id == 'R' && d->comp[1].id == 'G' && d->comp[2].id == 'B')
            return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: RGB components are not decoded");
    }
    return OKP_OK;
}

/* Parses from SOI to the end of the first scan header; leaves d->p at the entropy-coded data. */
static int parse_headers(jd *d, okp_err *err)
{
    const uint8_t *p = d->p, *const end = d->end;
    if (end - p < 2 || p[0] != 0xFF || p[1] != 0xD8) return okp__fail(err, OKP_E_FORMAT, "not a JPEG stream");
    p += 2;
    for (;;) {
        /* The next marker: bytes that are not 0xFF are skipped, as libjpeg and Go do. */
        while (p < end && *p != 0xFF) p++;
        while (p < end && *p == 0xFF) p++;
        if (p >= end) return okp__fail(err, OKP_E_TRUNCATED, "JPEG: the stream ends before the image data");
        const int m = *p++;
        if (m == 0 || m == 0x01 || (m >= 0xD0 && m <= 0xD8)) continue; /* stuffing, TEM, RSTn, SOI: no length */
        if (m == 0xD9) return okp__fail(err, OKP_E_FORMAT, "JPEG: no image before the end marker");
        if (end - p < 2) return okp__fail(err, OKP_E_TRUNCATED, "JPEG: the stream ends inside a marker segment");
        const size_t len = be16(p);
        if (len < 2) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad marker segment length");
        if ((size_t)(end - p) < len) return okp__fail(err, OKP_E_TRUNCATED, "JPEG: the stream ends inside a marker segment");
        const uint8_t *seg = p + 2;
        const size_t   n = len - 2;
        p += len;
        int rc = OKP_OK;
        switch (m) {
        case 0xC0:
        case 0xC1: rc = parse_sof(d, seg, n, err); break;
        case 0xC2: return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: progressive JPEG is not decoded");
        case 0xC3:
        case 0xC5:
        case 0xC6:
        case 0xC7:
        case 0xC8: return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: lossless or hierarchical JPEG is not decoded");
        case 0xC9:
        case 0xCA:
        case 0xCB:
        case 0xCC:
        case 0xCD:
        case 0xCE:
        case 0xCF: return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG: arithmetic coding is not decoded");
        case 0xC4: rc = parse_dht(d, seg, n, err); break;
        case 0xDB: rc = parse_dqt(d, seg, n, err); break;
        case 0xDD:
            if (n != 2) return okp__fail(err, OKP_E_FORMAT, "JPEG: bad restart interval segment");
            d->restart = be16(seg);
            break;
        case 0xE0:
            if (n >= 5 && memcmp(seg, "JFIF", 5) == 0) d->jfif = 1;
            break;
        case 0xEE:
            if (n >= 12 && memcmp(seg, "Adobe", 5) == 0) {
                d->adobe = 1;
                d->adobe_transform = seg[11];
            }
            break;
        case 0xDA:
            rc = parse_sos(d, seg, n, err);
            if (rc != OKP_OK) return rc;
            d->p = p;
            return OKP_OK;
        default: break; /* APPn, COM and anything else with a length: skipped */
        }
        if (rc != OKP_OK) return rc;
    }
}

/* ---- entropy decoding ------------------------------------------------------------------- */

/*
 * The bit reader. `buf` holds `nbits` valid bits at its top. At the end of the input or at a
 * marker the reader feeds zero bits and counts them in `fake`; they sit below the real ones,
 * so "nbits < fake" says that bits which do not exist were consumed.
 */
typedef struct jd_bits {
    uint64_t       buf;
    int            nbits, fake;
    const uint8_t *p, *end;
} jd_bits;

static void refill_slow(jd_bits *b)
{
    while (b->nbits <= 55) {
        uint32_t byte = 0;
        if (b->p >= b->end) {
            b->fake += 8;
        } else if (*b->p != 0xFF) {
            byte = *b->p++;
        } else if (b->end - b->p >= 2 && b->p[1] == 0) {
            byte = 0xFF; /* a stuffed 0xFF */
            b->p += 2;
        } else {
            if (b->end - b->p < 2) b->p = b->end; /* a lone 0xFF ends the input */
            b->fake += 8;                         /* else a marker: the reader stays in front of it */
        }
        b->buf |= (uint64_t)byte << (56 - b->nbits);
        b->nbits += 8;
    }
}

/*
 * Afterwards 56 <= nbits <= 63. When the next eight bytes hold no 0xFF they are all laid
 * under the valid bits and the whole bytes among them are counted; the bits of the part
 * byte below are the stream's own next bits, so loading them again later changes nothing.
 */
static inline void refill(jd_bits *b)
{
    if (b->end - b->p >= 8) {
        const uint8_t *p = b->p;
        const uint64_t w = ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) |
                           ((uint64_t)p[3] << 32) | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
                           ((uint64_t)p[6] << 8) | p[7];
        const uint64_t x = ~w;
        if (!((x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull)) { /* no byte of w is 0xFF */
            b->buf |= w >> b->nbits;
            b->p += (63 - b->nbits) >> 3;
            b->nbits |= 56;
            return;
        }
    }
    refill_slow(b);
}

/* The entry of a code longer than LOOK bits, or 0 when the bits are no code of the table. */
static uint32_t huff_long(const jd_huff *h, uint64_t buf)
{
    for (int l = LOOK + 1; l <= 16; l++) {
        const int32_t c = (int32_t)(buf >> (64 - l));
        if (c <= h->maxcode[l]) {
            const uint32_t sym = h->vals[(h->valoff[l] + c) & 255];
            return ((uint32_t)l + (sym & 15)) | ((sym >> 4) << 8) | ((sym & 15) << 12);
        }
    }
    return 0;
}

static inline int32_t extend(uint32_t m, int s)
{
    return m < (1u << (s - 1)) ? (int32_t)m - (1 << s) + 1 : (int32_t)m;
}

static inline int16_t sat16(int32_t v)
{
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

/*
 * One block: the dequantised coefficients the component's IDCT needs go to coef[] (natural
 * order; coef[64] is a dump slot for the others while the value loop runs), the rest of the
 * block is skipped without building values. Returns -1 for an invalid code, else 1 when an AC
 * coefficient was stored and 0 when the block is DC only. coef[0..63] must be zero on entry.
 */
static inline int decode_block(jd_bits *b, const jd_huff *dc, const jd_huff *ac, const uint16_t *q, jd_comp *k,
                               int16_t *coef)
{
    if (b->nbits < 32) refill(b);
    uint32_t e = dc->fast[b->buf >> (64 - LOOK)];
    if (JD_UNLIKELY(!e) && !(e = huff_long(dc, b->buf))) return -1;
    int tot = (int)(e & 0xFF), s = (int)((e >> 12) & 15);
    if (s) k->pred += extend((uint32_t)(b->buf >> (64 - tot)) & ((1u << s) - 1), s);
    b->buf <<= tot;
    b->nbits -= tot;
    k->pred = sat16(k->pred); /* a valid stream stays far inside; a damaged one cannot overflow */
    coef[0] = sat16(k->pred * (int32_t)q[0]);

    int       any = 0, i = 1;
    const int kmax = k->kmax;
    while (i <= kmax) {
        if (b->nbits < 32) refill(b);
        e = ac->fast[b->buf >> (64 - LOOK)];
        if (JD_UNLIKELY(!e) && !(e = huff_long(ac, b->buf))) return -1;
        tot = (int)(e & 0xFF);
        const int r = (int)((e >> 8) & 15);
        int32_t   v = (int32_t)e >> 16;
        if (!v) {
            s = (int)((e >> 12) & 15);
            if (!s) {
                b->buf <<= tot;
                b->nbits -= tot;
                if (r != 15) return any; /* end of block */
                i += 16;
                continue;
            }
            v = extend((uint32_t)(b->buf >> (64 - tot)) & ((1u << s) - 1), s);
        }
        b->buf <<= tot;
        b->nbits -= tot;
        i += r;
        if (JD_UNLIKELY(i > 63)) return any; /* a run past the block: the block ends (as Go does) */
        const int at = k->zzmap[i];
        coef[at] = sat16(v * (int32_t)q[i]);
        any |= at ^ 64;
        i++;
    }
    /* The coefficients the reduced IDCT does not use: codes and value bits are only consumed,
     * two table entries (up to four symbols, at most 28 bits each) per refill. */
    while (i < 64) {
        refill(b);
        uint32_t two = ac->skip[b->buf >> (64 - SKIP)];
        int      adv = (int)((two >> 5) & 63);
        /* An entry is used only while it stays inside the block: a symbol that completes the
         * block (no end of block follows position 63) must not take the next block's first
         * code with it. */
        if (JD_UNLIKELY(!two || i + adv >= 64)) {
            e = ac->fast[b->buf >> (64 - LOOK)];
            if (JD_UNLIKELY(!e) && !(e = huff_long(ac, b->buf))) return -1;
            tot = (int)(e & 0xFF);
            b->buf <<= tot;
            b->nbits -= tot;
            if (e >> 12) {
                i += (int)((e >> 8) & 15) + 1;
            } else {
                if (((e >> 8) & 15) != 15) break;
                i += 16;
            }
            continue;
        }
        b->buf <<= two & 31;
        b->nbits -= (int)(two & 31);
        i += adv;
        if (two & 0x800) break;
        two = ac->skip[b->buf >> (64 - SKIP)];
        adv = (int)((two >> 5) & 63);
        if (JD_UNLIKELY(!two || i + adv >= 64)) continue;
        b->buf <<= two & 31;
        b->nbits -= (int)(two & 31);
        i += adv;
        if (two & 0x800) break;
    }
    return any;
}

static int data_error(const jd_bits *b, okp_err *err)
{
    if (b->p >= b->end) return okp__fail(err, OKP_E_TRUNCATED, "JPEG: the entropy-coded data ends before the last block");
    return okp__fail(err, OKP_E_FORMAT, "JPEG: damaged entropy-coded data");
}

/* Between two restart intervals: the marker RSTn must come next (bytes before it are skipped). */
static int next_restart(jd *d, jd_bits *b, int expect, okp_err *err)
{
    const uint8_t *p = b->p;
    for (;;) {
        if (b->end - p < 2) return okp__fail(err, OKP_E_TRUNCATED, "JPEG: the stream ends before a restart marker");
        if (p[0] == 0xFF && p[1] != 0 && p[1] != 0xFF) break;
        p++;
    }
    if (p[1] != 0xD0 + expect) return okp__fail(err, OKP_E_FORMAT, "JPEG: restart marker %d expected", expect);
    b->p = p + 2;
    b->buf = 0;
    b->nbits = b->fake = 0;
    for (int c = 0; c < d->ncomp; c++) d->comp[c].pred = 0;
    return OKP_OK;
}

/* ---- output ----------------------------------------------------------------------------- */

static inline int lg2i(int n)
{
    return n >= 8 ? 3 : n >= 4 ? 2 : n >= 2 ? 1 : 0;
}

/* n samples of a component row brought to the output grid by replication (shift 1 or 2). */
static void replicate(const uint8_t *src, uint8_t *dst, size_t n, int shift)
{
    if (shift == 1) {
        size_t i = 0;
        for (; i + 2 <= n; i += 2) dst[i] = dst[i + 1] = src[i >> 1];
        if (i < n) dst[i] = src[i >> 1];
        return;
    }
    for (size_t i = 0; i < n; i++) dst[i] = src[i >> shift];
}

static void grey_row(const uint8_t *y, uint8_t *dst, size_t n, int bpp)
{
    for (size_t i = 0; i < n; i++, dst += bpp) {
        dst[0] = dst[1] = dst[2] = y[i];
        if (bpp == 4) dst[3] = 255;
    }
}

static void free_bufs(jd *d, uint8_t *lines)
{
    for (int c = 0; c < 3; c++) okp__aligned_free(d->comp[c].buf);
    okp__aligned_free(lines);
    free(d);
}

int okp__jpeg_decode(const uint8_t *jpeg, size_t len, int scale, uint32_t fmt, uint8_t *dst, size_t stride, int isa,
                     const okp_cancel *cancel, okp_err *err)
{
    if (!jpeg || !dst) return okp__fail(err, OKP_E_INVALID, "okp_jpeg_decode: NULL argument");
    if (scale != 1 && scale != 2 && scale != 4 && scale != 8)
        return okp__fail(err, OKP_E_INVALID, "okp_jpeg_decode: scale must be 1, 2, 4 or 8");
    if (fmt != OKP_PIX_RGBA8 && fmt != OKP_PIX_RGB8)
        return okp__fail(err, OKP_E_INVALID, "okp_jpeg_decode: the format must be RGBA8 or RGB8");
    const int bpp = fmt == OKP_PIX_RGBA8 ? 4 : 3;

    jd *d = calloc(1, sizeof *d);
    if (!d) return okp__fail(err, OKP_E_NOMEM, "okp_jpeg_decode: out of memory");
    d->p = jpeg;
    d->end = jpeg + len;
    int rc = parse_headers(d, err);
    if (rc != OKP_OK) {
        free(d);
        return rc;
    }
    const int      n = 8 / scale; /* samples per block and axis on the output grid */
    const uint32_t out_w = (d->width + (uint32_t)scale - 1) / (uint32_t)scale;
    const uint32_t out_h = (d->height + (uint32_t)scale - 1) / (uint32_t)scale;
    if (stride < (size_t)out_w * (size_t)bpp) {
        free(d);
        return okp__fail(err, OKP_E_INVALID, "okp_jpeg_decode: stride is smaller than a row");
    }
    const uint32_t mcux = (d->width + 8u * (uint32_t)d->hmax - 1) / (8u * (uint32_t)d->hmax);
    const uint32_t mcuy = (d->height + 8u * (uint32_t)d->vmax - 1) / (8u * (uint32_t)d->vmax);

    uint8_t *lines = NULL; /* three rows for replicated components */
    int      need_lines = 0;
    for (int c = 0; c < d->ncomp; c++) {
        jd_comp  *k = &d->comp[c];
        const int fh = n * d->hmax / k->h, fv = n * d->vmax / k->v; /* output samples per block */
        k->nh = fh > 8 ? 8 : fh;
        k->nv = fv > 8 ? 8 : fv;
        k->sx = lg2i(fh / k->nh);
        k->sy = lg2i(fv / k->nv);
        if (k->sx) need_lines = 1;
        k->kmax = 0;
        for (int i = 0; i < 64; i++) {
            const int row = zigzag[i] >> 3, col = zigzag[i] & 7;
            k->zzmap[i] = (uint8_t)(row < k->nv && col < k->nh ? zigzag[i] : 64);
            if (k->zzmap[i] != 64) k->kmax = i;
        }
        k->stride = (size_t)mcux * (size_t)k->h * (size_t)k->nh;
        k->buf = okp__aligned_alloc(k->stride * (size_t)(k->v * k->nv));
        if (!k->buf) {
            free_bufs(d, lines);
            return okp__fail(err, OKP_E_NOMEM, "okp_jpeg_decode: out of memory");
        }
    }
    if (need_lines) {
        lines = okp__aligned_alloc(3 * (size_t)out_w + 64);
        if (!lines) {
            free_bufs(d, lines);
            return okp__fail(err, OKP_E_NOMEM, "okp_jpeg_decode: out of memory");
        }
    }

    const okp__isa        use = isa < 0 ? okp__simd_isa() : (okp__isa)isa;
    const okp__idct_fn    idct = okp__idct_get(use);
    const okp__ycc_rgb_fn ycc = okp__ycc_rgb_get(use);
    const int             rows_per_mcu = d->vmax * n;

    jd_bits b = {0, 0, 0, d->p, d->end};
    int16_t coef[65] __attribute__((aligned(32)));
    memset(coef, 0, sizeof coef);
    int      dirty = 0; /* coef[1..63] hold values of the block before */
    uint32_t until_restart = d->restart;
    int      next_rst = 0;

    for (uint32_t my = 0; my < mcuy; my++) {
        if (okp__cancelled(cancel)) {
            free_bufs(d, lines);
            return okp__fail(err, OKP_E_CANCELLED, "cancelled");
        }
        for (uint32_t mx = 0; mx < mcux; mx++) {
            if (d->restart) {
                if (until_restart == 0) {
                    rc = next_restart(d, &b, next_rst, err);
                    if (rc != OKP_OK) {
                        free_bufs(d, lines);
                        return rc;
                    }
                    next_rst = (next_rst + 1) & 7;
                    until_restart = d->restart;
                }
                until_restart--;
            }
            for (int c = 0; c < d->ncomp; c++) {
                jd_comp        *k = &d->comp[c];
                const jd_huff  *hdc = &d->huff[0][k->td], *hac = &d->huff[1][k->ta];
                const uint16_t *q = d->qt[k->tq];
                for (int by = 0; by < k->v; by++) {
                    for (int bx = 0; bx < k->h; bx++) {
                        if (dirty) memset(coef, 0, 64 * sizeof coef[0]);
                        dirty = decode_block(&b, hdc, hac, q, k, coef);
                        if (JD_UNLIKELY(dirty < 0)) {
                            rc = data_error(&b, err);
                            free_bufs(d, lines);
                            return rc;
                        }
                        uint8_t *o = k->buf + (size_t)(by * k->nv) * k->stride +
                                     ((size_t)mx * (size_t)k->h + (size_t)bx) * (size_t)k->nh;
                        if (!dirty) {
                            const uint8_t dcv = okp__idct_dc(coef[0]);
                            for (int y = 0; y < k->nv; y++) memset(o + (size_t)y * k->stride, dcv, (size_t)k->nh);
                        } else {
                            idct(coef, o, k->stride, k->nh, k->nv);
                        }
                    }
                }
            }
            if (JD_UNLIKELY(b.nbits < b.fake)) {
                rc = data_error(&b, err);
                free_bufs(d, lines);
                return rc;
            }
        }
        /* This row of MCUs to pixels. */
        for (int r = 0; r < rows_per_mcu; r++) {
            const uint64_t y = (uint64_t)my * (uint64_t)rows_per_mcu + (uint64_t)r;
            if (y >= out_h) break;
            uint8_t       *o = dst + (size_t)y * stride;
            const uint8_t *row[3] = {NULL, NULL, NULL};
            for (int c = 0; c < d->ncomp; c++) {
                const jd_comp *k = &d->comp[c];
                row[c] = k->buf + (size_t)(r >> k->sy) * k->stride;
                if (k->sx) {
                    uint8_t *line = lines + (size_t)c * out_w;
                    replicate(row[c], line, out_w, k->sx);
                    row[c] = line;
                }
            }
            if (d->ncomp == 1)
                grey_row(row[0], o, out_w, bpp);
            else
                ycc(row[0], row[1], row[2], o, out_w, bpp);
        }
    }
    free_bufs(d, lines);
    okp__err_clear(err);
    return OKP_OK;
}

int okp_jpeg_decode(const uint8_t *jpeg, size_t len, int scale, okp_pixfmt fmt, uint8_t *dst, size_t stride,
                    const okp_cancel *cancel, okp_err *err)
{
    return okp__jpeg_decode(jpeg, len, scale, (uint32_t)fmt, dst, stride, -1, cancel, err);
}

int okp_jpeg_read_info(const uint8_t *jpeg, size_t len, okp_jpeg_info *out, okp_err *err)
{
    if (!jpeg || !out) return okp__fail(err, OKP_E_INVALID, "okp_jpeg_read_info: NULL argument");
    jd *d = calloc(1, sizeof *d);
    if (!d) return okp__fail(err, OKP_E_NOMEM, "okp_jpeg_read_info: out of memory");
    d->p = jpeg;
    d->end = jpeg + len;
    const int rc = parse_headers(d, err);
    if (rc == OKP_OK) {
        memset(out, 0, sizeof *out);
        out->width = d->width;
        out->height = d->height;
        out->components = (uint32_t)d->ncomp;
        out->h_samp = out->v_samp = 1;
        if (d->ncomp == 3) {
            out->h_samp = (uint32_t)(d->comp[0].h / d->comp[1].h);
            out->v_samp = (uint32_t)(d->comp[0].v / d->comp[1].v);
            if (out->h_samp < 1) out->h_samp = 1;
            if (out->v_samp < 1) out->v_samp = 1;
        }
        out->restart = d->restart;
        okp__err_clear(err);
    }
    free(d);
    return rc;
}
