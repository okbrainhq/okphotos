/*
 * tiffrgb_build.h - synthetic RGB / grey TIFF files for the TIFF reader and export tests and the
 * fuzz seeds (WP-A8b). Every byte comes from this code: pixels are formulas, and the three
 * codecs have small encoders here (written for the tests from the same specifications as the
 * decoders: TIFF 6.0 sections 9 and 13, RFC 1950 / 1951). Independent vectors for the decoders
 * are in test_tiffrgb.c (bytes made by zlib and libtiff).
 *
 *     rb_opts o = RB_DEFAULTS;  o.bits = 16;  o.compression = 8;  o.predictor = 2;  ...
 *     uint8_t *file = rb_tiff(pixels, &o, &len);   pixels: width * height * spp samples,
 *                                                   uint8 or native uint16, row-major
 *
 * Header-only; include from one program at a time.
 */
#ifndef TIFFRGB_BUILD_H
#define TIFFRGB_BUILD_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- a growable byte buffer ---- */

typedef struct rb_buf {
    uint8_t *p;
    size_t   n, cap;
} rb_buf;

static inline void rb_put(rb_buf *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + n) c *= 2;
        b->p = realloc(b->p, c);
        b->cap = c;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
static inline void rb_byte(rb_buf *b, uint8_t v) { rb_put(b, &v, 1); }

/* ---- MSB-first bit writer (LZW) and LSB-first bit writer (deflate) ---- */

typedef struct rb_bits {
    rb_buf  *b;
    uint64_t acc;
    unsigned n;
} rb_bits;

static inline void rb_msb(rb_bits *w, uint32_t v, unsigned k)
{
    for (unsigned i = k; i-- > 0;) {
        w->acc = (w->acc << 1) | ((v >> i) & 1u);
        if (++w->n == 8) {
            rb_byte(w->b, (uint8_t)w->acc);
            w->acc = 0;
            w->n = 0;
        }
    }
}
static inline void rb_msb_flush(rb_bits *w)
{
    if (w->n) rb_byte(w->b, (uint8_t)(w->acc << (8 - w->n)));
    w->acc = 0;
    w->n = 0;
}
static inline void rb_lsb(rb_bits *w, uint32_t v, unsigned k)
{
    w->acc |= (uint64_t)v << w->n;
    w->n += k;
    while (w->n >= 8) {
        rb_byte(w->b, (uint8_t)w->acc);
        w->acc >>= 8;
        w->n -= 8;
    }
}
static inline void rb_lsb_flush(rb_bits *w)
{
    if (w->n) rb_byte(w->b, (uint8_t)w->acc);
    w->acc = 0;
    w->n = 0;
}

/* ---- PackBits: runs of 3 or more as repeats, the rest as literals ---- */

static inline void rb_packbits(rb_buf *out, const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 128 && p[i + run] == p[i]) run++;
        if (run >= 3) {
            rb_byte(out, (uint8_t)(int8_t)(1 - (int)run));
            rb_byte(out, p[i]);
            i += run;
            continue;
        }
        size_t lit = 0;
        while (i + lit < n && lit < 128) {
            if (i + lit + 2 < n && p[i + lit] == p[i + lit + 1] && p[i + lit] == p[i + lit + 2]) break;
            lit++;
        }
        rb_byte(out, (uint8_t)(lit - 1));
        rb_put(out, p + i, lit);
        i += lit;
    }
}

/* ---- TIFF LZW (MSB first, 9-12 bits, early change) ---- */

static inline void rb_lzw(rb_buf *out, const uint8_t *p, size_t n)
{
    static uint16_t child[4096][256]; /* 0 = none */
    rb_bits w = {out, 0, 0};
    unsigned width = 9, next = 258;
    memset(child, 0, sizeof child);
    rb_msb(&w, 256, width);
    if (n == 0) {
        rb_msb(&w, 257, width);
        rb_msb_flush(&w);
        return;
    }
    unsigned cur = p[0];
    for (size_t i = 1; i < n; i++) {
        unsigned c = p[i];
        if (child[cur][c]) {
            cur = child[cur][c];
            continue;
        }
        rb_msb(&w, cur, width);
        child[cur][c] = (uint16_t)next++;
        if (next + 1 > (1u << width) && width < 12) width++;
        if (next >= 4093) {
            rb_msb(&w, 256, width);
            memset(child, 0, sizeof child);
            width = 9;
            next = 258;
        }
        cur = c;
    }
    rb_msb(&w, cur, width);
    next++;
    if (next + 1 > (1u << width) && width < 12) width++;
    rb_msb(&w, 257, width);
    rb_msb_flush(&w);
}

/* ---- zlib with fixed-Huffman deflate and greedy LZ77 (RFC 1950 / 1951) ---- */

static inline void rb_fixed_sym(rb_bits *w, unsigned sym)
{
    unsigned code, len;
    if (sym < 144) { code = 0x30 + sym; len = 8; }
    else if (sym < 256) { code = 0x190 + sym - 144; len = 9; }
    else if (sym < 280) { code = sym - 256; len = 7; }
    else { code = 0xC0 + sym - 280; len = 8; }
    unsigned rev = 0;
    for (unsigned i = 0; i < len; i++) rev |= ((code >> i) & 1u) << (len - 1 - i);
    rb_lsb(w, rev, len);
}

static inline void rb_zlib(rb_buf *out, const uint8_t *p, size_t n, int stored)
{
    static const uint16_t LB[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t LE[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t DB[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t DE[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    rb_byte(out, 0x78);
    rb_byte(out, 0x01);
    rb_bits w = {out, 0, 0};
    if (stored) {
        size_t i = 0;
        do {
            size_t k = n - i > 65535 ? 65535 : n - i;
            rb_lsb(&w, i + k == n ? 1 : 0, 1);
            rb_lsb(&w, 0, 2);
            rb_lsb_flush(&w);
            uint8_t h[4] = {(uint8_t)k, (uint8_t)(k >> 8), (uint8_t)~k, (uint8_t)(~k >> 8)};
            rb_put(out, h, 4);
            rb_put(out, p + i, k);
            i += k;
        } while (i < n);
    } else {
        static int32_t head[1 << 15];
        for (size_t i = 0; i < (1u << 15); i++) head[i] = -1;
        rb_lsb(&w, 1, 1);
        rb_lsb(&w, 1, 2);
        size_t i = 0;
        while (i < n) {
            size_t best = 0, dist = 0;
            if (i + 3 <= n) {
                uint32_t h = ((uint32_t)p[i] * 2654435761u ^ (uint32_t)p[i + 1] * 40503u ^ p[i + 2]) & 0x7fff;
                int32_t c = head[h];
                if (c >= 0 && i - (size_t)c <= 32768) {
                    size_t l = 0;
                    while (l < 258 && i + l < n && p[c + l] == p[i + l]) l++;
                    if (l >= 3) {
                        best = l;
                        dist = i - (size_t)c;
                    }
                }
                head[h] = (int32_t)i;
            }
            if (best) {
                unsigned li = 0;
                while (li < 28 && LB[li + 1] <= best) li++;
                rb_fixed_sym(&w, 257 + li);
                rb_lsb(&w, (uint32_t)(best - LB[li]), LE[li]);
                unsigned di = 0;
                while (di < 29 && DB[di + 1] <= dist) di++;
                unsigned rev = 0;
                for (unsigned b = 0; b < 5; b++) rev |= ((di >> b) & 1u) << (4 - b);
                rb_lsb(&w, rev, 5);
                rb_lsb(&w, (uint32_t)(dist - DB[di]), DE[di]);
                i += best;
            } else {
                rb_fixed_sym(&w, p[i++]);
            }
        }
        rb_fixed_sym(&w, 256);
        rb_lsb_flush(&w);
    }
    uint32_t a = 1, s = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        s = (s + a) % 65521u;
    }
    uint32_t ad = (s << 16) | a;
    uint8_t t[4] = {(uint8_t)(ad >> 24), (uint8_t)(ad >> 16), (uint8_t)(ad >> 8), (uint8_t)ad};
    rb_put(out, t, 4);
}

/* ---- the TIFF file ---- */

typedef struct rb_opts {
    uint32_t width, height;
    uint32_t bits;        /* 8 or 16                                          */
    uint32_t spp;         /* samples per pixel                                */
    uint32_t photometric; /* 2 RGB, 1 grey, 0 grey inverted                   */
    uint32_t compression; /* 1, 5, 8, 32773                                   */
    uint32_t predictor;   /* 1 or 2                                           */
    int      be;          /* big-endian file                                  */
    uint32_t rps;         /* rows per strip (0 = all); ignored when tiled     */
    uint32_t tile_w, tile_h; /* tiles when both are nonzero                    */
    uint32_t orientation; /* 0 = no tag                                       */
    const uint8_t *icc;
    size_t   icc_len;
    int      stored;      /* deflate as stored blocks                         */
    uint32_t extra_tag, extra_value; /* one more SHORT tag (0 = none)         */
} rb_opts;

#define RB_DEFAULTS {16, 8, 8, 3, 2, 1, 1, 0, 0, 0, 0, 0, NULL, 0, 0, 0, 0}

typedef struct rb_ent {
    uint16_t tag, type;
    uint32_t count;
    rb_buf   v; /* values in file byte order */
} rb_ent;

static inline void rb_w16(uint8_t *q, uint32_t v, int be)
{
    if (be) { q[0] = (uint8_t)(v >> 8); q[1] = (uint8_t)v; }
    else { q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); }
}
static inline void rb_w32(uint8_t *q, uint32_t v, int be)
{
    if (be) { q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v; }
    else { q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); q[2] = (uint8_t)(v >> 16); q[3] = (uint8_t)(v >> 24); }
}

/* Chunk (strip or tile) bytes: samples of `w` x `h` pixels from `px` at (x0, y0), padded with
 * zeros past the image (tiles), predictor applied, file byte order, compressed. */
static inline void rb_chunk(rb_buf *out, const void *px, const rb_opts *o, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
    const uint32_t spp = o->spp, bps = o->bits / 8;
    size_t rowb = (size_t)w * spp * bps;
    uint8_t *raw = calloc(rowb * h + 1, 1);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            for (uint32_t s = 0; s < spp; s++) {
                uint32_t v = 0;
                if (x0 + x < o->width && y0 + y < o->height) {
                    size_t i = ((size_t)(y0 + y) * o->width + x0 + x) * spp + s;
                    v = o->bits == 8 ? ((const uint8_t *)px)[i] : ((const uint16_t *)px)[i];
                }
                if (o->predictor == 2 && x > 0) {
                    size_t ip = ((size_t)(y0 + y) * o->width + x0 + x - 1) * spp + s;
                    uint32_t pv = 0;
                    if (x0 + x - 1 < o->width && y0 + y < o->height)
                        pv = o->bits == 8 ? ((const uint8_t *)px)[ip] : ((const uint16_t *)px)[ip];
                    if (!(x0 + x < o->width && y0 + y < o->height)) v = 0, pv = 0;
                    v = (v - pv) & (o->bits == 8 ? 0xffu : 0xffffu);
                }
                uint8_t *q = raw + y * rowb + ((size_t)x * spp + s) * bps;
                if (bps == 1) q[0] = (uint8_t)v;
                else rb_w16(q, v, o->be);
            }
    switch (o->compression) {
    case 5: rb_lzw(out, raw, rowb * h); break;
    case 8: rb_zlib(out, raw, rowb * h, o->stored); break;
    case 32773: rb_packbits(out, raw, rowb * h); break;
    default: rb_put(out, raw, rowb * h); break;
    }
    free(raw);
}

static inline uint8_t *rb_tiff(const void *px, const rb_opts *o, size_t *len)
{
    const int be = o->be, tiled = o->tile_w && o->tile_h;
    const uint32_t rps = o->rps && o->rps < o->height ? o->rps : o->height;
    const uint32_t cw = tiled ? o->tile_w : o->width, ch = tiled ? o->tile_h : rps;
    const uint32_t across = (o->width + cw - 1) / cw, down = (o->height + ch - 1) / ch, nchunks = across * down;
    rb_buf data = {0}, *chunks = calloc(nchunks, sizeof *chunks);
    for (uint32_t cy = 0; cy < down; cy++)
        for (uint32_t cx = 0; cx < across; cx++) {
            uint32_t h = tiled ? ch : (o->height - cy * ch < ch ? o->height - cy * ch : ch);
            rb_chunk(&chunks[cy * across + cx], px, o, cx * cw, cy * ch, cw, h);
        }
    rb_ent e[24];
    int ne = 0;
#define RB_ADD(tag_, type_, count_) (e[ne].tag = (tag_), e[ne].type = (type_), e[ne].count = (count_), e[ne].v = (rb_buf){0}, &e[ne++])
#define RB_SHORT(tag_, val_) do { uint8_t q_[2]; rb_w16(q_, (val_), be); rb_put(&RB_ADD(tag_, 3, 1)->v, q_, 2); } while (0)
#define RB_LONG(tag_, val_) do { uint8_t q_[4]; rb_w32(q_, (val_), be); rb_put(&RB_ADD(tag_, 4, 1)->v, q_, 4); } while (0)
    RB_LONG(0x0100, o->width);
    RB_LONG(0x0101, o->height);
    {
        rb_ent *b = RB_ADD(0x0102, 3, o->spp);
        for (uint32_t i = 0; i < o->spp; i++) {
            uint8_t q[2];
            rb_w16(q, o->bits, be);
            rb_put(&b->v, q, 2);
        }
    }
    RB_SHORT(0x0103, o->compression);
    RB_SHORT(0x0106, o->photometric);
    rb_ent *offs = RB_ADD(tiled ? 0x0144 : 0x0111, 4, nchunks);
    if (o->orientation) RB_SHORT(0x0112, o->orientation);
    RB_SHORT(0x0115, o->spp);
    if (!tiled) RB_LONG(0x0116, rps);
    rb_ent *lens = RB_ADD(tiled ? 0x0145 : 0x0117, 4, nchunks);
    if (o->predictor != 1) RB_SHORT(0x013D, o->predictor);
    if (tiled) {
        RB_LONG(0x0142, o->tile_w);
        RB_LONG(0x0143, o->tile_h);
    }
    if (o->extra_tag) RB_SHORT(o->extra_tag, o->extra_value);
    if (o->icc) rb_put(&RB_ADD(0x8773, 7, (uint32_t)o->icc_len)->v, o->icc, o->icc_len);
#undef RB_ADD
#undef RB_SHORT
#undef RB_LONG
    /* Sort by tag (the entries move; offs and lens are looked up again below). */
    for (int i = 1; i < ne; i++)
        for (int j = i; j > 0 && e[j - 1].tag > e[j].tag; j--) {
            rb_ent t = e[j];
            e[j] = e[j - 1];
            e[j - 1] = t;
        }
    /* The sort moved the entries: find the offset and count arrays again. */
    const uint16_t offs_tag = tiled ? 0x0144 : 0x0111, lens_tag = tiled ? 0x0145 : 0x0117;
    for (int i = 0; i < ne; i++) {
        if (e[i].tag == offs_tag) offs = &e[i];
        if (e[i].tag == lens_tag) lens = &e[i];
    }
    /* Layout: header, IFD, out-of-line values, chunks. */
    size_t ifd_len = 2 + 12 * (size_t)ne + 4, pos = 8 + ifd_len;
    size_t val_off[24];
    for (int i = 0; i < ne; i++) {
        size_t vl = (e[i].tag == offs->tag || e[i].tag == lens->tag) ? 4 * (size_t)nchunks : e[i].v.n;
        val_off[i] = pos;
        if (vl > 4) pos += (vl + 1) & ~(size_t)1;
    }
    size_t chunk_pos = pos;
    uint32_t *co = malloc(nchunks * sizeof *co);
    for (uint32_t i = 0; i < nchunks; i++) {
        co[i] = (uint32_t)chunk_pos;
        chunk_pos += chunks[i].n;
    }
    for (uint32_t i = 0; i < nchunks; i++) {
        uint8_t q[4];
        rb_w32(q, co[i], be);
        rb_put(&offs->v, q, 4);
        rb_w32(q, (uint32_t)chunks[i].n, be);
        rb_put(&lens->v, q, 4);
    }
    uint8_t *f = calloc(chunk_pos + 1, 1);
    f[0] = f[1] = be ? 'M' : 'I';
    rb_w16(f + 2, 42, be);
    rb_w32(f + 4, 8, be);
    rb_w16(f + 8, (uint32_t)ne, be);
    for (int i = 0; i < ne; i++) {
        uint8_t *q = f + 10 + 12 * i;
        rb_w16(q, e[i].tag, be);
        rb_w16(q + 2, e[i].type, be);
        rb_w32(q + 4, e[i].count, be);
        if (e[i].v.n <= 4) memcpy(q + 8, e[i].v.p, e[i].v.n);
        else {
            rb_w32(q + 8, (uint32_t)val_off[i], be);
            memcpy(f + val_off[i], e[i].v.p, e[i].v.n);
        }
        free(e[i].v.p);
    }
    for (uint32_t i = 0; i < nchunks; i++) {
        memcpy(f + co[i], chunks[i].p, chunks[i].n);
        free(chunks[i].p);
    }
    free(chunks);
    free(co);
    free(data.p);
    *len = chunk_pos;
    return f;
}

#endif /* TIFFRGB_BUILD_H */
