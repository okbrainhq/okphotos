/*
 * inflate.c - a small, bounded decoder for zlib / deflate streams (WP-A8b), for Deflate-compressed
 * TIFF files (the film scans of the sample set). Written from the specifications:
 *
 *   RFC 1950  ZLIB Compressed Data Format Specification 3.3 (header, Adler-32)
 *   RFC 1951  DEFLATE Compressed Data Format Specification 1.3 (blocks, Huffman codes)
 *
 * Canonical Huffman codes are decoded through a 10-bit lookup table (the code's bits reversed,
 * since deflate packs codes most-significant bit first into an LSB-first bit stream); longer
 * codes fall back to the canonical walk over the per-length counts (RFC 1951 section 3.2.2).
 *
 * Bounds: the bit reader never reads past src[n - 1] (missing bits are an error, not zeros),
 * every back reference is checked against the bytes written so far, and output stops at `cap`:
 * a stream that would produce more is cut there, which is what makes the decoder safe against
 * decompression bombs (the caller sizes `cap` from the image dimensions).
 */
#include "decode/tiffrgb.h"

#include <string.h>

#define FAST_BITS 10
#define MAX_BITS  15

typedef struct bits_in {
    const uint8_t *p;
    size_t         n, pos;
    uint64_t       buf;
    unsigned       nb;
} bits_in;

static inline void refill(bits_in *b)
{
    while (b->nb <= 56 && b->pos < b->n) {
        b->buf |= (uint64_t)b->p[b->pos++] << b->nb;
        b->nb += 8;
    }
}

/* Takes k (<= 32) bits; -1 when the input has fewer. */
static inline int64_t take(bits_in *b, unsigned k)
{
    if (b->nb < k) {
        refill(b);
        if (b->nb < k) return -1;
    }
    uint64_t v = b->buf & ((k == 64 ? 0 : ((uint64_t)1 << k)) - 1);
    b->buf >>= k;
    b->nb -= k;
    return (int64_t)v;
}

typedef struct huff {
    uint16_t fast[1u << FAST_BITS]; /* symbol | length << 9; 0 = longer code or no code */
    uint16_t count[MAX_BITS + 1];
    uint16_t symbol[320];           /* symbols in canonical order                        */
} huff;

/* Builds the decoding tables from code lengths. Returns -1 for an over-subscribed set of
 * lengths; incomplete codes are accepted (an unused code is an error when it is met). */
static int huff_build(huff *h, const uint8_t *len, unsigned n)
{
    uint16_t offs[MAX_BITS + 2];
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (unsigned i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (unsigned l = 1; l <= MAX_BITS; l++) {
        left <<= 1;
        left -= h->count[l];
        if (left < 0) return -1;
    }
    offs[1] = 0;
    for (unsigned l = 1; l <= MAX_BITS; l++) offs[l + 1] = (uint16_t)(offs[l] + h->count[l]);
    for (unsigned i = 0; i < n; i++)
        if (len[i]) h->symbol[offs[len[i]]++] = (uint16_t)i;
    /* Canonical codes, in order of (length, symbol): fill the fast table. */
    unsigned code = 0, k = 0;
    for (unsigned l = 1; l <= MAX_BITS; l++) {
        for (unsigned c = 0; c < h->count[l]; c++, k++, code++) {
            if (l > FAST_BITS) continue;
            unsigned rev = 0;
            for (unsigned j = 0; j < l; j++) rev |= ((code >> j) & 1u) << (l - 1 - j);
            uint16_t e = (uint16_t)(h->symbol[k] | (l << 9));
            for (unsigned f = rev; f < (1u << FAST_BITS); f += 1u << l) h->fast[f] = e;
        }
        code <<= 1;
    }
    return 0;
}

/* Next symbol; -1 on an unused code or missing input. */
static inline int decode_sym(bits_in *b, const huff *h)
{
    if (b->nb < MAX_BITS) refill(b);
    uint16_t e = h->fast[b->buf & ((1u << FAST_BITS) - 1)];
    if (e) {
        unsigned l = e >> 9;
        if (l > b->nb) return -1;
        b->buf >>= l;
        b->nb -= l;
        return e & 0x1ff;
    }
    /* The canonical walk: the code read so far, the first code and first index of each length. */
    int code = 0, first = 0, index = 0;
    for (unsigned l = 1; l <= MAX_BITS; l++) {
        if (b->nb < 1) return -1;
        code |= (int)(b->buf & 1u);
        b->buf >>= 1;
        b->nb--;
        int count = h->count[l];
        if (code - first < count) return h->symbol[index + code - first];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static const uint16_t LEN_BASE[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t LEN_EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t DIST_BASE[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t DIST_EXTRA[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

typedef struct out_buf {
    uint8_t *p;
    size_t   cap, pos;
    int      full; /* output reached cap: the rest of the stream is ignored */
} out_buf;

/* Huffman-coded block. 0 at the end of the block, 1 when the output is full, -1 on error. */
static int codes(bits_in *b, out_buf *o, const huff *lit, const huff *dist)
{
    for (;;) {
        int sym = decode_sym(b, lit);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (o->pos >= o->cap) return 1;
            o->p[o->pos++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return 0;
        sym -= 257;
        if (sym >= 29) return -1;
        int64_t e = take(b, LEN_EXTRA[sym]);
        if (e < 0) return -1;
        size_t len = LEN_BASE[sym] + (size_t)e;
        int ds = decode_sym(b, dist);
        if (ds < 0 || ds >= 30) return -1;
        e = take(b, DIST_EXTRA[ds]);
        if (e < 0) return -1;
        size_t d = DIST_BASE[ds] + (size_t)e;
        if (d > o->pos) return -1; /* reference before the start of the output */
        int stop = 0;
        if (len > o->cap - o->pos) {
            len = o->cap - o->pos;
            stop = 1;
        }
        uint8_t *q = o->p + o->pos;
        const uint8_t *s = q - d;
        if (d >= len) {
            memcpy(q, s, len);
        } else {
            for (size_t i = 0; i < len; i++) q[i] = s[i]; /* overlapping: a run */
        }
        o->pos += len;
        if (stop) return 1;
    }
}

static int fixed_tables(huff *lit, huff *dist)
{
    uint8_t l[288];
    unsigned i = 0;
    for (; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;
    if (huff_build(lit, l, 288)) return -1;
    for (i = 0; i < 30; i++) l[i] = 5;
    return huff_build(dist, l, 30);
}

static int dynamic_tables(bits_in *b, huff *lit, huff *dist)
{
    static const uint8_t ORDER[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int64_t hlit = take(b, 5), hdist = take(b, 5), hclen = take(b, 4);
    if (hlit < 0 || hdist < 0 || hclen < 0) return -1;
    unsigned nlen = (unsigned)hlit + 257, ndist = (unsigned)hdist + 1, ncode = (unsigned)hclen + 4;
    if (nlen > 286 || ndist > 30) return -1;
    uint8_t lengths[320];
    memset(lengths, 0, sizeof lengths);
    for (unsigned i = 0; i < ncode; i++) {
        int64_t v = take(b, 3);
        if (v < 0) return -1;
        lengths[ORDER[i]] = (uint8_t)v;
    }
    huff *cl = lit; /* the code-length code is built in the literal table, which is rebuilt below */
    if (huff_build(cl, lengths, 19)) return -1;
    unsigned i = 0;
    while (i < nlen + ndist) {
        int sym = decode_sym(b, cl);
        if (sym < 0) return -1;
        if (sym < 16) {
            lengths[i++] = (uint8_t)sym;
            continue;
        }
        unsigned rep;
        uint8_t val = 0;
        int64_t e;
        if (sym == 16) {
            if (i == 0) return -1;
            val = lengths[i - 1];
            if ((e = take(b, 2)) < 0) return -1;
            rep = 3 + (unsigned)e;
        } else if (sym == 17) {
            if ((e = take(b, 3)) < 0) return -1;
            rep = 3 + (unsigned)e;
        } else {
            if ((e = take(b, 7)) < 0) return -1;
            rep = 11 + (unsigned)e;
        }
        if (i + rep > nlen + ndist) return -1;
        while (rep--) lengths[i++] = val;
    }
    if (lengths[256] == 0) return -1; /* no end-of-block code */
    if (huff_build(lit, lengths, nlen)) return -1;
    return huff_build(dist, lengths + nlen, ndist);
}

static uint32_t adler32(const uint8_t *p, size_t n)
{
    uint32_t a = 1, s = 0;
    while (n) {
        size_t k = n < 5552 ? n : 5552; /* the largest run before the sums can overflow */
        n -= k;
        while (k--) {
            a += *p++;
            s += a;
        }
        a %= 65521u;
        s %= 65521u;
    }
    return (s << 16) | a;
}

int okp__inflate(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len, int zlib)
{
    bits_in b = {src, n, 0, 0, 0};
    out_buf o = {dst, cap, 0, 0};
    huff tables[2];
    int rc = -1;
    *out_len = 0;
    if (zlib) {
        if (n < 2) return -1;
        unsigned cmf = src[0], flg = src[1];
        /* Method 8 (deflate), window <= 32 KiB, header check, no preset dictionary. */
        if ((cmf & 0x0f) != 8 || (cmf >> 4) > 7 || ((cmf << 8) | flg) % 31 != 0 || (flg & 0x20)) return -1;
        b.pos = 2;
    }
    for (;;) {
        int64_t last = take(&b, 1), type = take(&b, 2);
        if (last < 0 || type < 0) goto done;
        int r;
        if (type == 0) {
            /* Stored: skip to a byte boundary, LEN, NLEN, bytes. */
            b.buf >>= b.nb & 7u;
            b.nb -= b.nb & 7u;
            int64_t len = take(&b, 16), nlen = take(&b, 16);
            if (len < 0 || nlen < 0 || (uint16_t)len != (uint16_t)~(uint16_t)nlen) goto done;
            /* Whole bytes still in the bit buffer come first. */
            size_t want = (size_t)len;
            while (want && b.nb >= 8) {
                if (o.pos < o.cap) o.p[o.pos++] = (uint8_t)b.buf;
                else o.full = 1;
                b.buf >>= 8;
                b.nb -= 8;
                want--;
            }
            if (want > b.n - b.pos) goto done;
            size_t room = o.cap - o.pos, k = want < room ? want : room;
            memcpy(o.p + o.pos, b.p + b.pos, k);
            o.pos += k;
            if (k < want) o.full = 1;
            b.pos += want;
            r = o.full ? 1 : 0;
        } else if (type == 1) {
            if (fixed_tables(&tables[0], &tables[1])) goto done;
            r = codes(&b, &o, &tables[0], &tables[1]);
        } else if (type == 2) {
            if (dynamic_tables(&b, &tables[0], &tables[1])) goto done;
            r = codes(&b, &o, &tables[0], &tables[1]);
        } else {
            goto done;
        }
        if (r < 0) goto done;
        if (r == 1) { /* output full: the rest is ignored */
            rc = 0;
            goto done;
        }
        if (last) break;
    }
    rc = 0;
    if (zlib) {
        /* Adler-32 of the uncompressed data, big-endian, after the byte boundary. */
        b.buf >>= b.nb & 7u;
        b.nb -= b.nb & 7u;
        int64_t hi = take(&b, 16), lo = take(&b, 16);
        if (hi >= 0 && lo >= 0) {
            uint32_t want = (uint32_t)(((hi & 0xff) << 24) | ((hi >> 8) << 16) | ((lo & 0xff) << 8) | (lo >> 8));
            if (adler32(dst, o.pos) != want) rc = -1;
        }
        /* A missing checksum is tolerated: the data itself decoded completely. */
    }
done:
    *out_len = o.pos;
    return rc;
}
