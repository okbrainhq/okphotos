/*
 * lj92_build.h - a lossless JPEG encoder and DNG / ARW builders for the WP-A2b tests, the fuzz
 * target and the bench. Test code only: nothing in the library uses it. Every byte comes from
 * this code; no real photo is involved.
 *
 * The encoder is written from ITU-T T.81 (Annex H for prediction and the difference
 * categories, Annex K.2 for the Huffman code lengths, B for the marker syntax) and not from the
 * decoder in core/src/decode/lj92.c: the predictor is computed with floating-point floor
 * division, the bit writer is separate, so a round trip checks the decoder against the
 * standard, not against itself.
 *
 *     lj_enc e = LJ_ENC_DEFAULTS;  e.precision = 14;  e.predictor = 6;  e.ncomp = 2;
 *     uint8_t *s = lj_encode(samples, X, Y, &e, &len);   one stream: Y lines of X samples of
 *                                                        ncomp components, interleaved
 *     lb_opts o = LB_DNG_DEFAULTS;  o.tile_w = 64; ...
 *     uint8_t *f = lb_dng(cfa, W, H, &o, &len);          DNG, Compression 7, of a uint16 CFA
 *     uint8_t *f = lb_arw(cfa, W, H, &o, &len);          ARW: Sony lossless tiles (o.sony_lossless)
 *                                                        or uncompressed (o.sony_uncompressed)
 *
 * Header-only; include from one program at a time. Results are malloc'd.
 */
#ifndef LJ92_BUILD_H
#define LJ92_BUILD_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- a growing byte buffer ---- */

typedef struct lj_out {
    uint8_t *p;
    size_t   n, cap;
    uint64_t acc;  /* bit writer: pending bits */
    int      nacc;
} lj_out;

static inline void lj_byte(lj_out *o, uint8_t b)
{
    if (o->n == o->cap) {
        o->cap = o->cap ? 2 * o->cap : 4096;
        o->p = realloc(o->p, o->cap);
        if (!o->p) abort();
    }
    o->p[o->n++] = b;
}

static inline void lj_u16(lj_out *o, uint32_t v)
{
    lj_byte(o, (uint8_t)(v >> 8));
    lj_byte(o, (uint8_t)v);
}

/* Entropy-coded bits, MSB first, with X'FF' stuffed by X'00' (B.1.1.5). */
static inline void lj_bits(lj_out *o, uint32_t v, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        o->acc = o->acc << 1 | (v >> i & 1);
        if (++o->nacc == 8) {
            uint8_t b = (uint8_t)o->acc;
            lj_byte(o, b);
            if (b == 0xFF) lj_byte(o, 0x00);
            o->acc = 0;
            o->nacc = 0;
        }
    }
}

/* Pads the last byte with 1-bits (F.1.2.3). */
static inline void lj_pad(lj_out *o)
{
    while (o->nacc) lj_bits(o, 1, 1);
}

/* ---- encoder options ---- */

typedef struct lj_enc {
    uint32_t precision;   /* 2..16 (others are written as given, for error tests)         */
    uint32_t predictor;   /* 1..7 (0, 8.. written as given)                               */
    uint32_t ncomp;       /* 1..4                                                         */
    uint32_t restart;     /* restart interval in MCUs, 0 = none                           */
    int      tables;      /* 0: an optimal table per component (K.2); 1: one optimal table
                             for all; 2: a fixed table with codes up to 16 bits long       */
    int      ssss16_bits; /* write 16 extra bits after category 16 (pre-1.1 DNG writers)  */
    uint32_t pt;          /* point transform written into the scan header (not applied)   */
    int      extras;      /* APP / COM segments, fill bytes before markers, DQT           */
    uint8_t  sof;         /* frame marker, 0xC3                                           */
    uint8_t  hv;          /* sampling factors of component 0, 0x11                        */
    int      frame_perm;  /* frame lists the components in reverse scan order            */
    uint32_t height_field;/* nonzero: written as Y instead of the real line count          */
    int      scan_ncomp;  /* nonzero: number of components in the scan header             */
    int      bad_table;   /* 1: a Huffman table that is not a prefix code; 2: category 17  */
    int      no_rst;      /* 1: leave out the restart markers; 2: wrong numbers            */
    int      no_eoi;
    int      libraw_restart; /* code the line after a restart as LibRaw 0.22 reads it: the
                                first sample from 2^(P-1), the others with the scan's
                                predictor (T.81 makes it a first line); for the oracle test  */
} lj_enc;

#define LJ_ENC_DEFAULTS {14, 1, 1, 0, 0, 0, 0, 0, 0xC3, 0x11, 0, 0, 0, 0, 0, 0, 0}

/* Prediction of T.81 Table H.1, written independently of the decoder (floor division). */
static inline int32_t lj_predict(uint32_t pv, int32_t ra, int32_t rb, int32_t rc)
{
    switch (pv) {
    case 1: return ra;
    case 2: return rb;
    case 3: return rc;
    case 4: return ra + rb - rc;
    case 5: return ra + (int32_t)floor((rb - rc) / 2.0);
    case 6: return rb + (int32_t)floor((ra - rc) / 2.0);
    case 7: return (int32_t)floor((ra + rb) / 2.0);
    default: return 0;
    }
}

static inline int lj_cat(int32_t d)
{
    if (d == 0) return 0;
    if (d == -32768) return 16;
    uint32_t a = (uint32_t)(d < 0 ? -d : d);
    int s = 0;
    while (a) { s++; a >>= 1; }
    return s;
}

/* Huffman code lengths of T.81 Annex K.2 (Figures K.1 to K.3), symbols 0..16. */
static inline void lj_optimal_table(const uint32_t freq_in[17], uint8_t bits[16], uint8_t vals[17], uint32_t *nvals)
{
    long freq[18];
    int codesize[18], others[18];
    for (int i = 0; i < 17; i++) freq[i] = freq_in[i];
    freq[17] = 1; /* reserved: no code is all 1-bits */
    for (int i = 0; i < 18; i++) { codesize[i] = 0; others[i] = -1; }
    for (;;) {
        int v1 = -1, v2 = -1;
        for (int i = 0; i < 18; i++)
            if (freq[i] > 0 && (v1 < 0 || freq[i] <= freq[v1])) v1 = i;
        for (int i = 0; i < 18; i++)
            if (i != v1 && freq[i] > 0 && (v2 < 0 || freq[i] <= freq[v2])) v2 = i;
        if (v2 < 0) break;
        freq[v1] += freq[v2];
        freq[v2] = 0;
        codesize[v1]++;
        while (others[v1] >= 0) { v1 = others[v1]; codesize[v1]++; }
        others[v1] = v2;
        codesize[v2]++;
        while (others[v2] >= 0) { v2 = others[v2]; codesize[v2]++; }
    }
    int b[40] = {0};
    for (int i = 0; i < 18; i++)
        if (codesize[i]) b[codesize[i]]++;
    for (int i = 39; i > 16; i--)
        while (b[i] > 0) {
            int j = i - 2;
            while (b[j] == 0) j--;
            b[i] -= 2;
            b[i - 1]++;
            b[j + 1] += 2;
            b[j]--;
        }
    int i = 16;
    while (b[i] == 0) i--;
    b[i]--; /* the reserved symbol */
    for (int l = 1; l <= 16; l++) bits[l - 1] = (uint8_t)b[l];
    /* HUFFVAL: by code size, then symbol (K.4); the reserved symbol (longest) is dropped. */
    uint32_t n = 0;
    for (int l = 1; l <= 32; l++)
        for (int s = 0; s < 17; s++)
            if (codesize[s] == l && freq_in[s] > 0) vals[n++] = (uint8_t)s;
    *nvals = n;
}

/* A fixed table: 14 categories with codes of 1..14 bits, three with 16 bits (none all 1-bits). */
static inline void lj_long_table(uint8_t bits[16], uint8_t vals[17], uint32_t *nvals)
{
    memset(bits, 0, 16);
    for (int l = 1; l <= 14; l++) bits[l - 1] = 1;
    bits[15] = 3;
    static const uint8_t order[17] = {3, 2, 4, 1, 5, 0, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    memcpy(vals, order, 17);
    *nvals = 17;
}

/* Code and length of each category from BITS / HUFFVAL (T.81 C.2). */
static inline void lj_codes(const uint8_t bits[16], const uint8_t *vals, uint32_t nvals, uint32_t code[17], int len[17])
{
    for (int s = 0; s < 17; s++) len[s] = 0;
    uint32_t c = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        for (uint32_t i = 0; i < bits[l - 1] && k < nvals; i++, k++) {
            if (vals[k] < 17) { code[vals[k]] = c; len[vals[k]] = l; }
            c++;
        }
        c <<= 1;
    }
}

static inline void lj_marker_fill(lj_out *o, const lj_enc *e)
{
    if (e->extras) lj_byte(o, 0xFF); /* a fill byte (B.1.1.2) */
}

/*
 * Encodes Y lines of X samples, each of e->ncomp components interleaved in scan order
 * (s[(y * X + x) * ncomp + c]). Samples are taken modulo 2^precision.
 */
static inline uint8_t *lj_encode(const uint16_t *s, uint32_t X, uint32_t Y, const lj_enc *e, size_t *len)
{
    const uint32_t nc = e->ncomp, P = e->precision;
    const uint32_t mask = P >= 16 ? 0xFFFF : (1u << (P < 1 ? 1 : P)) - 1;
    const size_t total = (size_t)X * Y * nc;
    int32_t *d = malloc(sizeof *d * (total ? total : 1));
    if (!d) return NULL;
    /* Differences (H.1.2.1), modulo 2^16, as signed values in [-32768, 32767]. */
    for (uint32_t y = 0; y < Y; y++) {
        const int restarted = y > 0 && e->restart && ((uint64_t)y * X) % e->restart == 0;
        const int first = y == 0 || (restarted && !e->libraw_restart);
        for (uint32_t x = 0; x < X; x++)
            for (uint32_t c = 0; c < nc; c++) {
                const size_t i = ((size_t)y * X + x) * nc + c;
                const int32_t v = s[i] & mask;
                int32_t px;
                if ((first || restarted) && x == 0) px = (int32_t)1 << (P - 1 - e->pt);
                else if (first) px = s[i - nc] & mask;
                else if (x == 0) px = s[i - (size_t)X * nc] & mask;
                else px = lj_predict(e->predictor, s[i - nc] & mask, s[i - (size_t)X * nc] & mask,
                                     s[i - (size_t)X * nc - nc] & mask);
                int32_t diff = (v - px) & 0xFFFF;
                if (diff >= 32768) diff -= 65536;
                d[i] = diff;
            }
    }
    /* Tables. */
    const uint32_t ntab = e->tables == 0 ? nc : 1;
    uint8_t bits[4][16], vals[4][17];
    uint32_t nvals[4];
    uint32_t code[4][17];
    int clen[4][17];
    for (uint32_t t = 0; t < ntab; t++) {
        if (e->tables == 2) {
            lj_long_table(bits[t], vals[t], &nvals[t]);
        } else {
            uint32_t freq[17] = {0};
            for (size_t i = 0; i < total; i++)
                if (ntab == 1 || i % nc == t) freq[lj_cat(d[i])]++;
            if (total == 0) freq[0] = 1;
            lj_optimal_table(freq, bits[t], vals[t], &nvals[t]);
        }
        lj_codes(bits[t], vals[t], nvals[t], code[t], clen[t]);
    }

    lj_out o = {0};
    lj_u16(&o, 0xFFD8);
    if (e->extras) { /* an APP1 and a COM segment, and a DQT, all skipped by a decoder */
        lj_u16(&o, 0xFFE1); lj_u16(&o, 6); lj_u16(&o, 0x4F4B); lj_u16(&o, 0x0000);
        lj_marker_fill(&o, e);
        lj_u16(&o, 0xFFFE); lj_u16(&o, 5); lj_byte(&o, 'o'); lj_byte(&o, 'k'); lj_byte(&o, 0xFF);
    }
    /* SOF (B.2.2). Component ids 1..nc in scan order. */
    lj_marker_fill(&o, e);
    lj_byte(&o, 0xFF);
    lj_byte(&o, e->sof);
    lj_u16(&o, 8 + 3 * nc);
    lj_byte(&o, (uint8_t)P);
    lj_u16(&o, e->height_field ? e->height_field : Y);
    lj_u16(&o, X);
    lj_byte(&o, (uint8_t)nc);
    for (uint32_t k = 0; k < nc; k++) {
        const uint32_t c = e->frame_perm ? nc - 1 - k : k;
        lj_byte(&o, (uint8_t)(c + 1));
        lj_byte(&o, c == 0 ? e->hv : 0x11);
        lj_byte(&o, 0);
    }
    /* DHT (B.2.4.2): all tables in one segment. */
    {
        size_t l = 2;
        for (uint32_t t = 0; t < ntab; t++) l += 17 + nvals[t];
        lj_u16(&o, 0xFFC4);
        lj_u16(&o, (uint32_t)l);
        for (uint32_t t = 0; t < ntab; t++) {
            lj_byte(&o, (uint8_t)t);
            for (int k = 0; k < 16; k++) {
                uint8_t b = bits[t][k];
                if (e->bad_table == 1 && k == 0) b = 3; /* three 1-bit codes */
                lj_byte(&o, b);
            }
            for (uint32_t k = 0; k < nvals[t]; k++)
                lj_byte(&o, e->bad_table == 2 && k == nvals[t] - 1 ? 17 : vals[t][k]);
        }
    }
    if (e->restart) {
        lj_u16(&o, 0xFFDD);
        lj_u16(&o, 4);
        lj_u16(&o, e->restart);
    }
    /* SOS (B.2.3). */
    const uint32_t ns = e->scan_ncomp ? (uint32_t)e->scan_ncomp : nc;
    lj_marker_fill(&o, e);
    lj_u16(&o, 0xFFDA);
    lj_u16(&o, 6 + 2 * ns);
    lj_byte(&o, (uint8_t)ns);
    for (uint32_t c = 0; c < ns; c++) {
        lj_byte(&o, (uint8_t)(c + 1));
        lj_byte(&o, (uint8_t)((ntab == 1 ? 0 : c) << 4));
    }
    lj_byte(&o, (uint8_t)e->predictor);
    lj_byte(&o, 0);
    lj_byte(&o, (uint8_t)e->pt);
    /* Entropy-coded data. */
    uint32_t rst = 0;
    for (size_t i = 0; i < total; i++) {
        const uint64_t mcu = i / nc;
        if (e->restart && i % nc == 0 && mcu && mcu % e->restart == 0) {
            lj_pad(&o);
            if (e->no_rst != 1) {
                lj_marker_fill(&o, e);
                lj_byte(&o, 0xFF);
                lj_byte(&o, (uint8_t)(0xD0 + ((rst + (e->no_rst == 2)) & 7)));
            }
            rst++;
        }
        const uint32_t t = ntab == 1 ? 0 : (uint32_t)(i % nc);
        const int32_t df = d[i];
        const int sc = lj_cat(df);
        lj_bits(&o, code[t][sc], clen[t][sc]);
        if (sc == 16) {
            if (e->ssss16_bits) lj_bits(&o, 0x8000, 16);
        } else if (sc) {
            const uint32_t v = df > 0 ? (uint32_t)df : (uint32_t)(df + (1 << sc) - 1);
            lj_bits(&o, v & ((1u << sc) - 1), sc);
        }
    }
    lj_pad(&o);
    if (!e->no_eoi) lj_u16(&o, 0xFFD9);
    free(d);
    *len = o.n;
    return o.p;
}

/* ---- a TIFF writer for files with many strips or tiles ---- */

#define LB_MAX_ENTRY 64

typedef struct lb_entry {
    uint16_t tag, type;
    uint32_t count;
    uint8_t *val;    /* little-endian value bytes                                      */
    size_t   vlen;
    int      chunks; /* 1: LONG offsets of the chunks, filled in at layout             */
} lb_entry;

typedef struct lb_file {
    lb_entry  e[LB_MAX_ENTRY];
    int       n;
    uint8_t **chunk;
    size_t   *chunk_len;
    uint32_t  nchunk;
} lb_file;

static inline void lb_add(lb_file *f, uint16_t tag, uint16_t type, uint32_t count, const void *val, size_t vlen)
{
    lb_entry *x = &f->e[f->n++];
    x->tag = tag;
    x->type = type;
    x->count = count;
    x->vlen = vlen;
    x->val = malloc(vlen ? vlen : 1);
    if (vlen && val) memcpy(x->val, val, vlen);
    x->chunks = 0;
}

static inline void lb_u16s(lb_file *f, uint16_t tag, uint32_t n, const uint16_t *v)
{
    uint8_t *b = malloc(2 * (size_t)n + 1);
    for (uint32_t i = 0; i < n; i++) { b[2 * i] = (uint8_t)v[i]; b[2 * i + 1] = (uint8_t)(v[i] >> 8); }
    lb_add(f, tag, 3, n, b, 2 * (size_t)n);
    free(b);
}

static inline void lb_u16(lb_file *f, uint16_t tag, uint32_t v)
{
    uint16_t x = (uint16_t)v;
    lb_u16s(f, tag, 1, &x);
}

static inline void lb_u32s(lb_file *f, uint16_t tag, uint32_t n, const uint32_t *v)
{
    uint8_t *b = malloc(4 * (size_t)n + 1);
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) b[4 * i + k] = (uint8_t)(v[i] >> (8 * k));
    lb_add(f, tag, 4, n, b, 4 * (size_t)n);
    free(b);
}

static inline void lb_u32(lb_file *f, uint16_t tag, uint32_t v) { lb_u32s(f, tag, 1, &v); }

static inline void lb_ascii(lb_file *f, uint16_t tag, const char *s)
{
    lb_add(f, tag, 2, (uint32_t)strlen(s) + 1, s, strlen(s) + 1);
}

static inline void lb_bytes(lb_file *f, uint16_t tag, uint32_t n, const uint8_t *v) { lb_add(f, tag, 1, n, v, n); }

static inline void lb_srat(lb_file *f, uint16_t tag, uint32_t n, const int32_t *num, int32_t den)
{
    uint8_t *b = malloc(8 * (size_t)n);
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) {
            b[8 * i + k] = (uint8_t)((uint32_t)num[i] >> (8 * k));
            b[8 * i + 4 + k] = (uint8_t)((uint32_t)den >> (8 * k));
        }
    lb_add(f, tag, 10, n, b, 8 * (size_t)n);
    free(b);
}

static inline void lb_rat(lb_file *f, uint16_t tag, uint32_t n, const uint32_t *num, uint32_t den)
{
    uint8_t *b = malloc(8 * (size_t)n);
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) {
            b[8 * i + k] = (uint8_t)(num[i] >> (8 * k));
            b[8 * i + 4 + k] = (uint8_t)(den >> (8 * k));
        }
    lb_add(f, tag, 5, n, b, 8 * (size_t)n);
    free(b);
}

/* The chunk table: offsets (filled in at layout) and byte counts (+ len_adjust). */
static inline void lb_chunk_tags(lb_file *f, uint16_t off_tag, uint16_t len_tag, int64_t len_adjust)
{
    lb_add(f, off_tag, 4, f->nchunk, NULL, 4 * (size_t)f->nchunk);
    f->e[f->n - 1].chunks = 1;
    uint32_t *l = malloc(sizeof *l * (f->nchunk + 1));
    for (uint32_t i = 0; i < f->nchunk; i++) l[i] = (uint32_t)((int64_t)f->chunk_len[i] + len_adjust);
    lb_u32s(f, len_tag, f->nchunk, l);
    free(l);
}

/* Writes "II", IFD0 (entries sorted), out-of-line values, then the chunks. Frees f's contents. */
static inline uint8_t *lb_layout(lb_file *f, size_t *len)
{
    for (int i = 1; i < f->n; i++)
        for (int j = i; j > 0 && f->e[j - 1].tag > f->e[j].tag; j--) {
            lb_entry t = f->e[j];
            f->e[j] = f->e[j - 1];
            f->e[j - 1] = t;
        }
    size_t pos = 8 + 2 + 12 * (size_t)f->n + 4;
    size_t *voff = malloc(sizeof *voff * (f->n + 1));
    for (int i = 0; i < f->n; i++) {
        voff[i] = 0;
        if (f->e[i].vlen > 4) {
            pos = (pos + 1) & ~(size_t)1;
            voff[i] = pos;
            pos += f->e[i].vlen;
        }
    }
    size_t *coff = malloc(sizeof *coff * (f->nchunk + 1));
    for (uint32_t i = 0; i < f->nchunk; i++) {
        pos = (pos + 1) & ~(size_t)1;
        coff[i] = pos;
        pos += f->chunk_len[i];
    }
    uint8_t *p = calloc(1, pos);
    p[0] = 'I'; p[1] = 'I'; p[2] = 42; p[4] = 8;
    p[8] = (uint8_t)f->n;
    p[9] = (uint8_t)(f->n >> 8);
    for (int i = 0; i < f->n; i++) {
        lb_entry *x = &f->e[i];
        if (x->chunks)
            for (uint32_t k = 0; k < f->nchunk; k++)
                for (int b = 0; b < 4; b++) x->val[4 * k + b] = (uint8_t)(coff[k] >> (8 * b));
        uint8_t *q = p + 10 + 12 * (size_t)i;
        q[0] = (uint8_t)x->tag; q[1] = (uint8_t)(x->tag >> 8);
        q[2] = (uint8_t)x->type; q[3] = (uint8_t)(x->type >> 8);
        for (int b = 0; b < 4; b++) q[4 + b] = (uint8_t)(x->count >> (8 * b));
        if (x->vlen <= 4) memcpy(q + 8, x->val, x->vlen);
        else {
            for (int b = 0; b < 4; b++) q[8 + b] = (uint8_t)(voff[i] >> (8 * b));
            memcpy(p + voff[i], x->val, x->vlen);
        }
        free(x->val);
    }
    for (uint32_t i = 0; i < f->nchunk; i++) {
        memcpy(p + coff[i], f->chunk[i], f->chunk_len[i]);
        free(f->chunk[i]);
    }
    free(f->chunk);
    free(f->chunk_len);
    free(voff);
    free(coff);
    *len = pos;
    return p;
}

/* ---- DNG and ARW files ---- */

typedef struct lb_opts {
    const char *make, *model;
    uint8_t     dng_version[4];  /* DNG only                                                  */
    uint32_t    tile_w, tile_h;  /* tiles when both are nonzero                               */
    uint32_t    rows_per_strip;  /* strips: 0 = one strip                                     */
    uint32_t    bps;             /* BitsPerSample tag (0: the precision)                      */
    uint8_t     cfa[4];
    lj_enc      enc;             /* precision, predictor, components, restart, tables, ...   */
    int         two_lines;       /* DNG: a JPEG line holds two rows of the chunk              */
    uint32_t    white;
    uint16_t    black[4];
    const uint16_t *lin;         /* LinearizationTable                                        */
    uint32_t    lin_n;
    int64_t     len_adjust;      /* added to every chunk byte count                           */
    int64_t     cut;             /* chunk 0 written this many bytes shorter (a damaged stream) */
    uint32_t    compression;     /* 7                                                         */
    uint32_t    photometric;     /* 32803                                                     */
    int         sony_uncompressed; /* ARW: 1 = 16-bit words, 2 = packed `bps` bits            */
    uint32_t    sony_type;       /* SonyRawFileType (0x7000), 0xFFFF = no tag                */
    uint16_t    pad;             /* value of padding photosites of edge tiles                 */
} lb_opts;

#define LB_DNG_DEFAULTS {"OKTEST", "OKTEST LJ92", {1, 4, 0, 0}, 0, 0, 0, 0, {1, 2, 0, 1}, LJ_ENC_DEFAULTS, 0, \
                         16383, {256, 256, 256, 256}, NULL, 0, 0, 0, 7, 32803, 0, 0xFFFF, 0x1234}

/* The colour tags LibRaw wants to see in a DNG before it unpacks it (an identity-ish matrix). */
static inline void lb_dng_colour(lb_file *f)
{
    static const int32_t cm[9] = {10000, 0, 0, 0, 10000, 0, 0, 0, 10000};
    lb_srat(f, 0xC621, 9, cm, 10000);
    lb_u16(f, 0xC65A, 21);
    lb_rat(f, 0xC628, 3, (uint32_t[]){5000, 10000, 6250}, 10000);
}

/* The chunks of a CFA as DNG lossless JPEG streams: the chunk raster (padded edge tiles get
   o->pad) is the stream's sample sequence. */
static inline int lb_dng_chunks(lb_file *f, const uint16_t *cfa, uint32_t W, uint32_t H, const lb_opts *o)
{
    const int tiled = o->tile_w && o->tile_h;
    const uint32_t cw = tiled ? o->tile_w : W, chh = tiled ? o->tile_h : (o->rows_per_strip ? o->rows_per_strip : H);
    const uint32_t across = tiled ? (W + cw - 1) / cw : 1, down = (H + chh - 1) / chh;
    f->nchunk = across * down;
    f->chunk = calloc(f->nchunk, sizeof *f->chunk);
    f->chunk_len = calloc(f->nchunk, sizeof *f->chunk_len);
    uint16_t *raster = malloc(sizeof *raster * (size_t)cw * chh);
    for (uint32_t ty = 0; ty < down; ty++)
        for (uint32_t tx = 0; tx < across; tx++) {
            const uint32_t rows = tiled ? chh : (ty * chh + chh > H ? H - ty * chh : chh);
            for (uint32_t r = 0; r < rows; r++)
                for (uint32_t c = 0; c < cw; c++) {
                    const uint32_t x = tx * cw + c, y = ty * chh + r;
                    raster[(size_t)r * cw + c] = x < W && y < H ? cfa[(size_t)y * W + x] : o->pad;
                }
            const uint32_t nc = o->enc.ncomp;
            uint32_t X = cw / nc, Y = rows;
            if (o->two_lines) { X = 2 * cw / nc; Y = rows / 2; }
            if (X * nc * Y != cw * rows) { free(raster); return -1; }
            size_t n;
            uint8_t *s = lj_encode(raster, X, Y, &o->enc, &n);
            const uint32_t k = ty * across + tx;
            if (k == 0 && o->cut) n = n > (size_t)o->cut ? n - (size_t)o->cut : 1;
            f->chunk[k] = s;
            f->chunk_len[k] = n;
        }
    free(raster);
    return 0;
}

static inline void lb_layout_tags(lb_file *f, uint32_t W, uint32_t H, const lb_opts *o)
{
    const int tiled = o->tile_w && o->tile_h;
    lb_u32(f, 0x0100, W);
    lb_u32(f, 0x0101, H);
    if (tiled) {
        lb_u32(f, 0x0142, o->tile_w);
        lb_u32(f, 0x0143, o->tile_h);
        lb_chunk_tags(f, 0x0144, 0x0145, o->len_adjust);
    } else {
        lb_u32(f, 0x0116, o->rows_per_strip ? o->rows_per_strip : H);
        lb_chunk_tags(f, 0x0111, 0x0117, o->len_adjust);
    }
}

static inline uint8_t *lb_dng(const uint16_t *cfa, uint32_t W, uint32_t H, const lb_opts *o, size_t *len)
{
    lb_file *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    if (lb_dng_chunks(f, cfa, W, H, o) != 0) {
        for (uint32_t i = 0; i < f->nchunk; i++) free(f->chunk[i]);
        free(f->chunk);
        free(f->chunk_len);
        free(f);
        return NULL;
    }
    lb_bytes(f, 0xC612, 4, o->dng_version);
    lb_ascii(f, 0x010F, o->make);
    lb_ascii(f, 0x0110, o->model);
    lb_ascii(f, 0xC614, o->model); /* UniqueCameraModel */
    lb_u32(f, 0x00FE, 0);
    lb_u16(f, 0x0102, o->bps ? o->bps : o->enc.precision);
    lb_u16(f, 0x0103, o->compression);
    lb_u16(f, 0x0106, o->photometric);
    lb_u16(f, 0x0112, 1);
    lb_u16(f, 0x0115, 1);
    lb_u16s(f, 0x828D, 2, (uint16_t[]){2, 2});
    lb_bytes(f, 0x828E, 4, o->cfa);
    lb_u16s(f, 0xC619, 2, (uint16_t[]){2, 2});
    lb_u16s(f, 0xC61A, 4, o->black);
    lb_u32(f, 0xC61D, o->white);
    if (o->lin && o->lin_n) lb_u16s(f, 0xC618, o->lin_n, o->lin);
    lb_dng_colour(f);
    lb_layout_tags(f, W, H, o);
    uint8_t *p = lb_layout(f, len);
    free(f);
    return p;
}

/*
 * An ARW (Make SONY, the raw image in IFD0 as the other synthetic ARWs of the tests) of a CFA:
 *   o->sony_uncompressed 0: Sony lossless, Compression 7, tiles of tile_w x tile_h whose
 *     streams have tile_w / 2 x tile_h / 2 samples of four components (the 2 x 2 quads);
 *   1: uncompressed, 16-bit little-endian words; 2: uncompressed, o->bps bits packed MSB first.
 */
static inline uint8_t *lb_arw(const uint16_t *cfa, uint32_t W, uint32_t H, const lb_opts *o, size_t *len)
{
    lb_file *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    const uint32_t bps = o->bps ? o->bps : o->enc.precision;
    if (o->sony_uncompressed) {
        const uint32_t rps = o->rows_per_strip ? o->rows_per_strip : H;
        const uint32_t n = (H + rps - 1) / rps;
        const size_t row_bytes = o->sony_uncompressed == 1 ? 2 * (size_t)W : ((size_t)W * bps + 7) / 8;
        f->nchunk = n;
        f->chunk = calloc(n, sizeof *f->chunk);
        f->chunk_len = calloc(n, sizeof *f->chunk_len);
        for (uint32_t s = 0; s < n; s++) {
            const uint32_t rows = s * rps + rps > H ? H - s * rps : rps;
            uint8_t *b = calloc(1, rows * row_bytes + 1);
            for (uint32_t r = 0; r < rows; r++) {
                const uint16_t *src = cfa + (size_t)(s * rps + r) * W;
                uint8_t *q = b + r * row_bytes;
                if (o->sony_uncompressed == 1) {
                    for (uint32_t x = 0; x < W; x++) { q[2 * x] = (uint8_t)src[x]; q[2 * x + 1] = (uint8_t)(src[x] >> 8); }
                } else {
                    uint64_t bit = 0;
                    for (uint32_t x = 0; x < W; x++)
                        for (int i = (int)bps - 1; i >= 0; i--, bit++)
                            if (src[x] >> i & 1) q[bit >> 3] |= (uint8_t)(0x80u >> (bit & 7));
                }
            }
            f->chunk[s] = b;
            f->chunk_len[s] = rows * row_bytes;
        }
    } else {
        const uint32_t across = (W + o->tile_w - 1) / o->tile_w, down = (H + o->tile_h - 1) / o->tile_h;
        f->nchunk = across * down;
        f->chunk = calloc(f->nchunk, sizeof *f->chunk);
        f->chunk_len = calloc(f->nchunk, sizeof *f->chunk_len);
        const uint32_t X = o->tile_w / 2, Y = o->tile_h / 2;
        uint16_t *q = malloc(sizeof *q * 4 * (size_t)X * Y + 1);
        for (uint32_t ty = 0; ty < down; ty++)
            for (uint32_t tx = 0; tx < across; tx++) {
                for (uint32_t jy = 0; jy < Y; jy++)
                    for (uint32_t jx = 0; jx < X; jx++)
                        for (uint32_t c = 0; c < 4; c++) {
                            const uint32_t x = tx * o->tile_w + 2 * jx + (c & 1), y = ty * o->tile_h + 2 * jy + (c >> 1);
                            q[((size_t)jy * X + jx) * 4 + c] = x < W && y < H ? cfa[(size_t)y * W + x] : o->pad;
                        }
                lj_enc e = o->enc;
                e.ncomp = 4;
                size_t n;
                const uint32_t k = ty * across + tx;
                f->chunk[k] = lj_encode(q, X, Y, &e, &n);
                if (k == 0 && o->cut) n = n > (size_t)o->cut ? n - (size_t)o->cut : 1;
                f->chunk_len[k] = n;
            }
        free(q);
    }
    lb_ascii(f, 0x010F, o->make);
    lb_ascii(f, 0x0110, o->model);
    lb_u32(f, 0x00FE, 0);
    lb_u16(f, 0x0102, bps);
    lb_u16(f, 0x0103, o->compression);
    lb_u16(f, 0x0106, o->photometric);
    lb_u16(f, 0x0112, 1);
    lb_u16(f, 0x0115, 1);
    lb_u16s(f, 0x828D, 2, (uint16_t[]){2, 2});
    lb_bytes(f, 0x828E, 4, o->cfa);
    if (o->sony_type != 0xFFFF) lb_u16(f, 0x7000, o->sony_type);
    lb_u16s(f, 0x7310, 4, o->black);
    lb_u16s(f, 0x7313, 4, (uint16_t[]){2400, 1024, 1024, 1700});
    lb_u16(f, 0xC61D, o->white);
    if (o->sony_uncompressed) {
        const uint32_t rps = o->rows_per_strip ? o->rows_per_strip : H;
        lb_u32(f, 0x0100, W);
        lb_u32(f, 0x0101, H);
        lb_u32(f, 0x0116, rps);
        lb_chunk_tags(f, 0x0111, 0x0117, o->len_adjust);
    } else {
        lb_u32(f, 0x0100, W);
        lb_u32(f, 0x0101, H);
        lb_u32(f, 0x0142, o->tile_w);
        lb_u32(f, 0x0143, o->tile_h);
        lb_chunk_tags(f, 0x0144, 0x0145, o->len_adjust);
    }
    uint8_t *p = lb_layout(f, len);
    free(f);
    return p;
}

#define LB_ARW_DEFAULTS {"SONY", "ILCE-7M4", {0, 0, 0, 0}, 512, 512, 0, 14, {0, 1, 1, 2}, LJ_ENC_DEFAULTS, 0, \
                         16383, {512, 512, 512, 512}, NULL, 0, 0, 0, 7, 32803, 0, 0xFFFF, 0x0123}

#endif /* LJ92_BUILD_H */
