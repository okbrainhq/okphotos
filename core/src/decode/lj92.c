/*
 * lj92.c - lossless JPEG ("LJ92") and DNG Compression 7 (WP-A2b).
 *
 * Sources (no code from other raw converters or JPEG libraries is used, PLAN.md section 4):
 *   - ITU-T Recommendation T.81 (09/92) "Digital compression and coding of continuous-tone still
 *     images", the lossless process (process 14, SOF3 with Huffman coding):
 *       B.1.1.2 markers, fill bytes X'FF' before a marker; B.1.1.5 byte stuffing (X'FF00');
 *       B.2.2 frame header (P, Y, X, Nf, Ci, Hi, Vi); B.2.3 scan header (Ns, Csj, Tdj, Ss = the
 *       predictor, Se, Ah, Al = the point transform Pt); B.2.4.2 DHT; B.2.4.4 DRI;
 *       Annex C: Huffman tables from BITS and HUFFVAL; F.2.2.3 decoding a code (MAXCODE);
 *       Annex H: H.1.1 components and interleaving (an MCU is one sample of each component in
 *       scan order when all are sampled 1 x 1); H.1.2.1 prediction (Table H.1 below; the first
 *       line of the scan and of every restart interval uses Ra, the first sample of a line Rb,
 *       the very first sample 2^(P-Pt-1)); H.1.2.2 the difference categories (Table H.2: SSSS
 *       0..16, SSSS 16 is the difference 32768 with no extra bits); arithmetic modulo 2^16.
 *   - Digital Negative Specification 1.4 (Adobe, 2012), chapter 3, Compression 7: each strip
 *     or tile is one lossless JPEG stream; for CFA data the decoded samples fill the strip or
 *     tile row after row (a stream may code two or more photosites per sample as components:
 *     the components of a sample are consecutive photosites).
 *
 * The predictors of Table H.1 (Ra left, Rb above, Rc above-left, same component):
 *     1 Ra   2 Rb   3 Rc   4 Ra + Rb - Rc   5 Ra + ((Rb - Rc) >> 1)   6 Rb + ((Ra - Rc) >> 1)
 *     7 (Ra + Rb) / 2
 * ">> 1" is an arithmetic shift (rounds towards minus infinity), as T.81 H.1.2.1 asks for the
 * division in predictors 5 and 6; it is written without relying on C's implementation-defined
 * shift of negative numbers.
 *
 * Read: SOF3; 1-4 components, all in the one scan, interleaved, each sampled 1 x 1; precision
 * 2-16; predictor 1-7; Huffman tables 0-3 (DC class); restart intervals that are a whole number
 * of lines; APPn, COM and other segments are skipped.
 * Refused as OKP_E_UNSUPPORTED: every other process (DCT, arithmetic, hierarchical), subsampled
 * components (the Sony M and S sizes are coded that way, LibRaw names its reader for them
 * "sony_ycbcr"), several scans, Y = 0 (a DNL marker), a point transform other than 0, a restart
 * interval that ends inside a line.
 * Refused as OKP_E_FORMAT: a broken marker structure, a Huffman table that is not a prefix code
 * or holds a category above 16, a code no table holds, a missing or wrong restart marker, data
 * that ends before the lines asked for.
 *
 * Point transform: T.81 shifts reconstructed samples left by Pt; LibRaw instead drops Pt bits
 * from the precision and does not shift. No DNG writer is known to use Pt, so a stream with
 * Pt != 0 is refused rather than decoded one way or the other.
 *
 * Restart intervals: T.81 makes the first line after a restart a "first line" (predictor 1).
 * LibRaw 0.22 resets only the first sample's prediction and keeps the scan's predictor for the
 * other samples of that line. The two agree for predictor 1 and differ for 2-7. This file
 * follows T.81 (checked against LibRaw for predictor 1; core/tests/cfacheck/oracle_test.go).
 *
 * Category 16 in old DNG files: DNG writers before DNG 1.1 followed SSSS 16 with 16 extra bits
 * (LibRaw reads them for a DNGVersion below 1.1.0.0, and only then). okp__lj92.ssss16_bits
 * selects that; the DNG layer sets it from DNGVersion.
 */
#include "decode/decode.h"

#include <stdlib.h>
#include <string.h>

/* ---- the header ---- */

static int build_huff(okp__lj92_huff *h, const uint8_t bits[16], const uint8_t *vals, uint32_t nvals)
{
    memset(h, 0, sizeof *h);
    memcpy(h->vals, vals, nvals);
    int32_t code = 0;
    uint32_t k = 0;
    for (int l = 1; l <= 16; l++) {
        uint32_t cnt = bits[l - 1];
        h->maxcode[l] = -1;
        if (cnt) {
            /* T.81 C.2: codes of one length are consecutive; they must fit in l bits. */
            if ((uint32_t)code + cnt > (1u << l)) return -1;
            h->valoff[l] = (int32_t)k - code;
            for (uint32_t i = 0; i < cnt; i++, k++, code++) {
                if (l <= 9) {
                    uint32_t first = (uint32_t)code << (9 - l), span = 1u << (9 - l);
                    for (uint32_t e = 0; e < span; e++) h->fast[first + e] = (uint16_t)(vals[k] << 4 | l);
                }
            }
            h->maxcode[l] = code - 1;
        }
        code <<= 1;
    }
    h->defined = 1;
    return 0;
}

int okp__lj92_header(okp__lj92 *j, const uint8_t *p, size_t n, okp_err *err)
{
    memset(j, 0, sizeof *j);
    if (n < 2 || p[0] != 0xFF || p[1] != 0xD8) return okp__fail(err, OKP_E_FORMAT, "no JPEG start-of-image marker");
    size_t pos = 2;
    int have_sof = 0;
    uint8_t ids[OKP__LJ92_MAX_COMP];
    for (;;) {
        if (pos >= n || p[pos] != 0xFF)
            return okp__fail(err, OKP_E_FORMAT, "JPEG header: no marker at byte %zu", pos);
        while (pos < n && p[pos] == 0xFF) pos++; /* fill bytes (B.1.1.2) */
        if (pos >= n) return okp__fail(err, OKP_E_FORMAT, "JPEG header ends early");
        const uint8_t m = p[pos++];
        if (m == 0x00 || m == 0x01 || m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7))
            return okp__fail(err, OKP_E_FORMAT, "JPEG header: marker %02X before the scan", m);
        if (n - pos < 2) return okp__fail(err, OKP_E_FORMAT, "JPEG header ends early");
        const size_t len = (size_t)p[pos] << 8 | p[pos + 1];
        if (len < 2 || len > n - pos) return okp__fail(err, OKP_E_FORMAT, "JPEG segment %02X runs past the end", m);
        const uint8_t *s = p + pos + 2;
        const size_t sl = len - 2;
        pos += len;
        if (m == 0xC3) { /* SOF3: B.2.2 */
            if (have_sof) return okp__fail(err, OKP_E_FORMAT, "JPEG: two frame headers");
            if (sl < 6) return okp__fail(err, OKP_E_FORMAT, "JPEG: short frame header");
            j->precision = s[0];
            j->height = (uint32_t)s[1] << 8 | s[2];
            j->width = (uint32_t)s[3] << 8 | s[4];
            j->ncomp = s[5];
            if (sl != 6 + 3 * (size_t)j->ncomp) return okp__fail(err, OKP_E_FORMAT, "JPEG: frame header length");
            if (j->precision < 2 || j->precision > 16)
                return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG with %u-bit precision", (unsigned)j->precision);
            if (j->ncomp < 1 || j->ncomp > OKP__LJ92_MAX_COMP)
                return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG with %u components", (unsigned)j->ncomp);
            if (j->height == 0)
                return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG whose height comes from a DNL marker");
            if (j->width == 0) return okp__fail(err, OKP_E_FORMAT, "JPEG: frame width 0");
            for (uint32_t c = 0; c < j->ncomp; c++) {
                ids[c] = s[6 + 3 * c];
                for (uint32_t e = 0; e < c; e++)
                    if (ids[e] == ids[c]) return okp__fail(err, OKP_E_FORMAT, "JPEG: component id used twice");
                if (s[7 + 3 * c] != 0x11)
                    return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG with subsampled components (%u x %u)",
                                     (unsigned)(s[7 + 3 * c] >> 4), (unsigned)(s[7 + 3 * c] & 15));
            }
            have_sof = 1;
        } else if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return okp__fail(err, OKP_E_UNSUPPORTED, "JPEG process SOF%u is not lossless Huffman coding (SOF3)",
                             (unsigned)(m - 0xC0));
        } else if (m == 0xC4) { /* DHT: B.2.4.2 */
            size_t i = 0;
            while (i < sl) {
                const uint32_t tc = s[i] >> 4, th = s[i] & 15;
                if (tc != 0 || th > 3) return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table class %u id %u", tc, th);
                if (sl - i < 17) return okp__fail(err, OKP_E_FORMAT, "JPEG: short Huffman table");
                uint32_t total = 0;
                for (int l = 0; l < 16; l++) total += s[i + 1 + l];
                if (total > 256 || sl - i - 17 < total) return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table length");
                const uint8_t *v = s + i + 17;
                for (uint32_t k = 0; k < total; k++)
                    if (v[k] > 16) return okp__fail(err, OKP_E_FORMAT, "JPEG: difference category %u above 16", v[k]);
                if (build_huff(&j->huff[th], s + i + 1, v, total) != 0)
                    return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table %u is not a prefix code", th);
                i += 17 + total;
            }
        } else if (m == 0xDD) { /* DRI: B.2.4.4 */
            if (sl != 2) return okp__fail(err, OKP_E_FORMAT, "JPEG: restart interval segment length");
            j->restart = (uint32_t)s[0] << 8 | s[1];
        } else if (m == 0xDA) { /* SOS: B.2.3 */
            if (!have_sof) return okp__fail(err, OKP_E_FORMAT, "JPEG: scan before the frame header");
            if (sl < 1) return okp__fail(err, OKP_E_FORMAT, "JPEG: short scan header");
            const uint32_t ns = s[0];
            if (sl != 1 + 2 * (size_t)ns + 3) return okp__fail(err, OKP_E_FORMAT, "JPEG: scan header length");
            if (ns != j->ncomp)
                return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG with %u of %u components in a scan",
                                 (unsigned)ns, (unsigned)j->ncomp);
            uint32_t seen = 0;
            for (uint32_t c = 0; c < ns; c++) {
                uint32_t f = 0;
                while (f < j->ncomp && ids[f] != s[1 + 2 * c]) f++;
                if (f == j->ncomp || (seen >> f & 1)) return okp__fail(err, OKP_E_FORMAT, "JPEG: scan component");
                seen |= 1u << f;
                const uint32_t td = s[2 + 2 * c] >> 4;
                if (td > 3 || !j->huff[td].defined)
                    return okp__fail(err, OKP_E_FORMAT, "JPEG: Huffman table %u is not defined", (unsigned)td);
                j->table[c] = (uint8_t)td;
            }
            const uint8_t *t = s + 1 + 2 * ns;
            j->predictor = t[0];
            if (j->predictor < 1 || j->predictor > 7)
                return okp__fail(err, j->predictor == 0 ? OKP_E_UNSUPPORTED : OKP_E_FORMAT,
                                 "lossless JPEG predictor %u", (unsigned)j->predictor);
            if (t[2] >> 4) return okp__fail(err, OKP_E_FORMAT, "JPEG: successive approximation in a lossless scan");
            if (t[2] & 15)
                return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG with point transform %u", (unsigned)(t[2] & 15));
            if (j->restart && j->restart % j->width)
                return okp__fail(err, OKP_E_UNSUPPORTED,
                                 "lossless JPEG restart interval of %u samples inside a %u-sample line",
                                 (unsigned)j->restart, (unsigned)j->width);
            j->data = p + pos;
            j->data_len = n - pos;
            return OKP_OK;
        } else if (m == 0xDC) {
            return okp__fail(err, OKP_E_FORMAT, "JPEG: DNL marker before the scan");
        }
        /* APPn, COM, DQT, DAC, ...: skipped. */
    }
}

/* ---- the entropy-coded data ---- */

/*
 * MSB-first bit reader. acc holds nb unread bits in its low end. At a marker (X'FF' followed by
 * anything but X'00') or at the end of the data the reader stops and feeds zero bytes, counted
 * in `virt`; virt > nb means bits that do not exist were used, which ends the decode.
 */
typedef struct lj_bits {
    const uint8_t *p;
    size_t         n, pos;
    uint64_t       acc;
    int            nb, virt, stopped;
} lj_bits;

static void fill(lj_bits *b)
{
    while (b->nb <= 56) {
        uint32_t c = 0;
        if (!b->stopped && b->pos < b->n) {
            c = b->p[b->pos];
            if (c != 0xFF) {
                b->pos++;
            } else if (b->pos + 1 < b->n && b->p[b->pos + 1] == 0x00) {
                b->pos += 2; /* stuffed X'FF' */
            } else {
                b->stopped = 1; /* a marker: pos stays on its X'FF' */
                c = 0;
            }
        } else {
            b->stopped = 1;
        }
        if (b->stopped) b->virt += 8;
        b->acc = b->acc << 8 | c;
        b->nb += 8;
    }
}

/* A category from table h, or -1 for a code the table does not hold. Needs nb >= 16. */
static inline int huff_cat(lj_bits *b, const okp__lj92_huff *h)
{
    const uint16_t e = h->fast[(b->acc >> (b->nb - 9)) & 0x1FF];
    if (e) {
        b->nb -= e & 15;
        return e >> 4;
    }
    const int32_t code16 = (int32_t)((b->acc >> (b->nb - 16)) & 0xFFFF);
    for (int l = 10; l <= 16; l++) {
        const int32_t c = code16 >> (16 - l);
        if (c <= h->maxcode[l]) {
            b->nb -= l;
            return h->vals[h->valoff[l] + c];
        }
    }
    return -1;
}

/* The difference of category s (Table H.2). Needs nb >= 16 + s. */
static inline int32_t huff_diff(lj_bits *b, int s, int ssss16_bits)
{
    if (s == 0) return 0;
    if (s == 16) {
        if (!ssss16_bits) return 32768;
        /* Old DNG writers: 16 extra bits, read like the other categories. */
    }
    const uint32_t v = (uint32_t)(b->acc >> (b->nb - s)) & (uint32_t)((1ull << s) - 1);
    b->nb -= s;
    if (v < (1u << (s - 1))) return (int32_t)v - (int32_t)((1u << s) - 1);
    return (int32_t)v;
}

/* x >> 1 rounding towards minus infinity, for any int32_t. */
static inline int32_t asr1(int32_t x)
{
    return x >= 0 ? x >> 1 : ~(~x >> 1);
}

/*
 * One line. `first` is 1 for the first line of the scan or of a restart interval. Returns 0 or
 * -1 for a code that no table holds. `pv` is the predictor; the switch on it is outside every
 * loop that matters once the compiler inlines this into the per-predictor callers below.
 */
static inline int line(lj_bits *restrict b, const okp__lj92 *restrict j, const okp__lj92_huff *const *ht,
                       const uint16_t *restrict prev, uint16_t *restrict out, int first, const uint32_t pv)
{
    const uint32_t nc = j->ncomp, X = j->width;
    const size_t n = (size_t)X * nc;
    const int s16 = j->ssss16_bits;
    /* The first sample of each component. */
    for (uint32_t c = 0; c < nc; c++) {
        if (b->nb < 32) fill(b);
        const int s = huff_cat(b, ht[c]);
        if (s < 0) return -1;
        const int32_t d = huff_diff(b, s, s16);
        const int32_t pr = first ? (int32_t)1 << (j->precision - 1) : prev[c];
        out[c] = (uint16_t)(pr + d);
    }
    size_t i = nc;
    uint32_t c = 0;
    for (; i < n; i++) {
        if (b->nb < 32) fill(b);
        const int s = huff_cat(b, ht[c]);
        if (s < 0) return -1;
        const int32_t d = huff_diff(b, s, s16);
        const int32_t ra = out[i - nc];
        int32_t pr;
        if (first) {
            pr = ra;
        } else {
            const int32_t rb = prev[i], rc = prev[i - nc];
            switch (pv) {
            case 1: pr = ra; break;
            case 2: pr = rb; break;
            case 3: pr = rc; break;
            case 4: pr = ra + rb - rc; break;
            case 5: pr = ra + asr1(rb - rc); break;
            case 6: pr = rb + asr1(ra - rc); break;
            default: pr = (ra + rb) >> 1; break;
            }
        }
        out[i] = (uint16_t)(pr + d); /* modulo 2^16 (H.1.2.1) */
        if (++c == nc) c = 0;
    }
    return 0;
}

#define LINE_FN(K)                                                                                       \
    static int line_p##K(lj_bits *b, const okp__lj92 *j, const okp__lj92_huff *const *ht, const uint16_t *prev, \
                         uint16_t *out, int first)                                                       \
    {                                                                                                    \
        return line(b, j, ht, prev, out, first, K);                                                      \
    }
LINE_FN(1)
LINE_FN(2)
LINE_FN(3)
LINE_FN(4)
LINE_FN(5)
LINE_FN(6)
LINE_FN(7)

/* At a restart boundary: the rest of the current byte is padding (F.1.2.3); then optional fill
   bytes and RSTm, m = the interval number modulo 8 (B.1.1.2, B.2.1). */
static int restart(lj_bits *b, uint32_t m)
{
    b->nb -= b->nb & 7;
    if (b->virt > b->nb) return -1;    /* the interval used bits past the data   */
    if (b->nb - b->virt > 0) return -1; /* data left over before the marker      */
    size_t pos = b->pos;
    if (pos >= b->n || b->p[pos] != 0xFF) return -1;
    while (pos < b->n && b->p[pos] == 0xFF) pos++;
    if (pos >= b->n || b->p[pos] != 0xD0 + (m & 7)) return -1;
    b->pos = pos + 1;
    b->acc = 0;
    b->nb = b->virt = b->stopped = 0;
    return 0;
}

int okp__lj92_decode(const okp__lj92 *j, uint32_t lines, okp__lj92_row_fn fn, void *arg,
                     const okp_cancel *cancel, okp_err *err)
{
    if (lines > j->height) lines = j->height;
    const size_t n = (size_t)j->width * j->ncomp;
    uint16_t *buf = malloc(2 * n * sizeof *buf);
    if (!buf) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int (*fnl)(lj_bits *, const okp__lj92 *, const okp__lj92_huff *const *, const uint16_t *, uint16_t *, int);
    switch (j->predictor) {
    case 1: fnl = line_p1; break;
    case 2: fnl = line_p2; break;
    case 3: fnl = line_p3; break;
    case 4: fnl = line_p4; break;
    case 5: fnl = line_p5; break;
    case 6: fnl = line_p6; break;
    default: fnl = line_p7; break;
    }
    const okp__lj92_huff *ht[OKP__LJ92_MAX_COMP];
    for (uint32_t c = 0; c < j->ncomp; c++) ht[c] = &j->huff[j->table[c]];
    lj_bits b = {j->data, j->data_len, 0, 0, 0, 0, 0};
    const uint32_t lines_per_interval = j->restart ? j->restart / j->width : 0;
    uint16_t *prev = buf, *cur = buf + n;
    int rc = OKP_OK;
    uint32_t interval = 0;
    for (uint32_t y = 0; y < lines; y++) {
        int first = y == 0;
        if (lines_per_interval && y && y % lines_per_interval == 0) {
            if (restart(&b, interval++) != 0) {
                rc = okp__fail(err, OKP_E_FORMAT, "lossless JPEG: no restart marker %u before line %u",
                               (unsigned)(interval - 1) & 7, (unsigned)y);
                break;
            }
            first = 1;
        }
        if ((y & 63) == 0 && okp__cancelled(cancel)) {
            rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
            break;
        }
        if (fnl(&b, j, ht, prev, cur, first) != 0) {
            rc = okp__fail(err, OKP_E_FORMAT, "lossless JPEG: invalid Huffman code in line %u", (unsigned)y);
            break;
        }
        if (b.virt > b.nb) {
            rc = okp__fail(err, OKP_E_FORMAT, "lossless JPEG: the data ends in line %u of %u", (unsigned)y,
                           (unsigned)j->height);
            break;
        }
        if ((rc = fn(arg, y, cur)) != OKP_OK) {
            if (err && err->status == OKP_OK) okp__fail(err, rc, "lossless JPEG: line %u rejected", (unsigned)y);
            break;
        }
        uint16_t *t = prev;
        prev = cur;
        cur = t;
    }
    free(buf);
    if (rc == OKP_OK) okp__err_clear(err);
    return rc;
}

/* ---- DNG Compression 7 ---- */

/*
 * A strip or tile of cw x ch photosites (a strip: the image width x RowsPerStrip; the last strip
 * has only the rows left) is the sample stream of its JPEG: line after line, the components of
 * each sample in scan order. Sample k is photosite (k mod cw, k / cw) of the chunk (DNG 1.4
 * chapter 3; LibRaw's reader does the same). Photosites past the image (padding of edge tiles)
 * are decoded and dropped; the stream must reach the last photosite inside the image.
 */

void okp__chunk_rect(const okp__dec *d, uint32_t i, uint32_t *x0, uint32_t *y0, uint32_t *w, uint32_t *h)
{
    const okp__raw *r = d->r;
    const uint64_t tx = i % d->across, ty = i / d->across;
    const uint64_t x = tx * d->cw, y = ty * d->ch;
    *x0 = (uint32_t)x;
    *y0 = (uint32_t)y;
    *w = (uint32_t)(x + d->cw <= r->width ? d->cw : r->width - x);
    *h = (uint32_t)(y + d->ch <= r->height ? d->ch : r->height - y);
}

/* The photosites of a chunk the stream has to reach: up to the last one inside the image. */
static uint64_t dng_need(const okp__dec *d, uint32_t w, uint32_t h)
{
    return (uint64_t)(h - 1) * d->cw + w;
}

/* Shared by both chunk formats: the strip or tile table against the image. */
int okp__chunk_layout(okp__dec *d, const okp__container *ct, okp_err *err)
{
    const okp__raw *r = &ct->raw;
    d->r = r;
    d->p = ct->p;
    d->n = ct->n;
    if (r->samples_per_pixel != 1 || r->photometric != 32803)
        return okp__fail(err, OKP_E_UNSUPPORTED, "lossless JPEG raw data with %u samples per pixel (photometric %u)",
                         (unsigned)r->samples_per_pixel, (unsigned)r->photometric);
    if (!r->nchunks || !r->chunk_off || !r->chunk_len)
        return okp__fail(err, OKP_E_FORMAT, "the raw image has no usable strip or tile table");
    uint64_t expect;
    if (r->tiled) {
        if (!r->tile_w || !r->tile_h) return okp__fail(err, OKP_E_FORMAT, "tile size is 0");
        d->cw = r->tile_w;
        d->ch = r->tile_h;
        d->across = (uint32_t)((r->width + (uint64_t)r->tile_w - 1) / r->tile_w);
        expect = (uint64_t)d->across * ((r->height + (uint64_t)r->tile_h - 1) / r->tile_h);
    } else {
        if (!r->rows_per_strip) return okp__fail(err, OKP_E_FORMAT, "RowsPerStrip is 0");
        d->cw = r->width;
        d->ch = r->rows_per_strip;
        d->across = 1;
        expect = (r->height + (uint64_t)r->rows_per_strip - 1) / r->rows_per_strip;
    }
    if (r->nchunks != expect)
        return okp__fail(err, OKP_E_FORMAT, "%u strips or tiles where the image needs %llu", (unsigned)r->nchunks,
                         (unsigned long long)expect);
    for (uint32_t i = 0; i < r->nchunks; i++)
        if (r->chunk_off[i] > d->n || d->n - r->chunk_off[i] < r->chunk_len[i])
            return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    return OKP_OK;
}

/* Header of chunk i, checked against the chunk's place in the image. */
static int dng_chunk_header(const okp__dec *d, uint32_t i, okp__lj92 *j, okp_err *err)
{
    int rc = okp__lj92_header(j, d->p + d->r->chunk_off[i], (size_t)d->r->chunk_len[i], err);
    if (rc != OKP_OK) return rc;
    j->ssss16_bits = d->ssss16_bits;
    uint32_t x0, y0, w, h;
    okp__chunk_rect(d, i, &x0, &y0, &w, &h);
    const uint64_t line = (uint64_t)j->width * j->ncomp, need = dng_need(d, w, h);
    /* A line longer than the whole chunk would make a tiny tile decode up to 4 x 65535
       samples; no writer does that. */
    if (line > (uint64_t)d->cw * d->ch)
        return okp__fail(err, OKP_E_FORMAT, "lossless JPEG lines of %llu samples in a %ux%u %s",
                         (unsigned long long)line, (unsigned)d->cw, (unsigned)d->ch, d->r->tiled ? "tile" : "strip");
    if (line * j->height < need)
        return okp__fail(err, OKP_E_FORMAT, "the lossless JPEG of %s %u holds %llu samples, the image needs %llu",
                         d->r->tiled ? "tile" : "strip", (unsigned)i, (unsigned long long)(line * j->height),
                         (unsigned long long)need);
    return OKP_OK;
}

int okp__dng_ljpeg_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    int rc = okp__chunk_layout(d, ct, err);
    if (rc != OKP_OK) return rc;
    d->sony = 0;
    /* DNGVersion below 1.1.0.0: category 16 carries 16 bits (see the top of this file). */
    const uint8_t *v = ct->dng_version;
    d->ssss16_bits = v[0] < 1 || (v[0] == 1 && v[1] < 1);
    okp__lj92 *j = malloc(sizeof *j);
    if (!j) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    for (uint32_t i = 0; i < ct->raw.nchunks && rc == OKP_OK; i++) rc = dng_chunk_header(d, i, j, err);
    free(j);
    return rc;
}

typedef struct dng_sink {
    uint16_t *out;
    uint64_t  k, need, line; /* next sample index, samples wanted, samples per line */
    uint32_t  cw, w;         /* chunk raster width, columns kept (inside the image)  */
} dng_sink;

static int dng_line(void *arg, uint32_t y, const uint16_t *s)
{
    (void)y;
    dng_sink *z = arg;
    const uint64_t base = z->k, stop = base + z->line < z->need ? base + z->line : z->need;
    for (uint64_t k = base; k < stop;) {
        const uint64_t row = k / z->cw, col = k % z->cw;
        uint64_t run = z->cw - col;
        if (run > stop - k) run = stop - k;
        if (col < z->w) {
            const uint64_t cp = col + run <= z->w ? run : z->w - col;
            memcpy(z->out + row * z->w + col, s + (k - base), (size_t)cp * sizeof *s);
        }
        k += run;
    }
    z->k = base + z->line;
    return OKP_OK;
}

int okp__dng_ljpeg_chunk(const okp__dec *d, uint32_t i, uint16_t *out, const okp_cancel *cancel, okp_err *err)
{
    okp__lj92 *j = malloc(sizeof *j);
    if (!j) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = dng_chunk_header(d, i, j, err);
    if (rc == OKP_OK) {
        uint32_t x0, y0, w, h;
        okp__chunk_rect(d, i, &x0, &y0, &w, &h);
        dng_sink z = {out, 0, dng_need(d, w, h), (uint64_t)j->width * j->ncomp, d->cw, w};
        rc = okp__lj92_decode(j, (uint32_t)((z.need + z.line - 1) / z.line), dng_line, &z, cancel, err);
    }
    free(j);
    return rc;
}
