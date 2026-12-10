/*
 * jpeg.c - baseline JPEG encoder (WP-A8a). Internal API and format notes: encode/okp_jpeg.h.
 *
 * Written from the specifications, no code taken from other encoders:
 *   ITU-T T.81 | ISO/IEC 10918-1 (1992), "Digital compression and coding of continuous-tone
 *     still images": A.3.3 FDCT, A.3.4 quantisation, A.3.6 zig-zag order (Figure A.6),
 *     Annex B (marker segments: B.2.2 SOF, B.2.3 SOS, B.2.4.1 DQT, B.2.4.2 DHT, B.1.1.5 byte
 *     stuffing), Annex C (Huffman code tables from BITS/HUFFVAL), F.1.2 (baseline Huffman coding
 *     of DC differences and AC run/size symbols), Annex K.1 (example quantisation tables),
 *     K.2 (optimal Huffman code lengths, Figures K.1 to K.4), K.3 (typical Huffman tables).
 *   JPEG File Interchange Format 1.02 (Hamilton, C-Cube, 1992; ITU-T T.871): the APP0 segment
 *     and the YCbCr <-> RGB equations with full-range 0..255 components.
 *   ICC.1:2010 Annex B.4: embedding an ICC profile in JPEG (APP2 "ICC_PROFILE" chunks).
 *   CIPA DC-008 (Exif 2.32) section 4.5.4: the APP1 "Exif\0\0" segment.
 *
 * Structure: rows -> colour conversion and 4:2:0 averaging, per MCU row -> FDCT + quantisation
 * (simd/fdct*.c) -> symbols ("tokens": table, Huffman symbol, extra bits) per MCU row, in
 * parallel -> DC prediction fixed up across MCU rows in order -> Huffman tables (optimised from
 * the symbol counts, or the typical tables) -> bit writer with byte stuffing -> okp_write_fn.
 * The output is independent of the thread count and of the SIMD level (the FDCT is bit-exact).
 */
#include "encode/okp_jpeg.h"
#include "encode/okp_resize.h"
#include "simd/okp_simd.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int okp__cap_jpeg(void)
{
    return 1;
}

/* ---------------------------------------------------------------------------------------- */
/* Tables                                                                                   */
/* ---------------------------------------------------------------------------------------- */

/* zz[k]: natural (row-major) index of the k-th coefficient in zig-zag order, T.81 Figure A.6. */
static const uint8_t zz[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* T.81 Table K.1 (luminance) and K.2 (chrominance), natural order. */
static const uint8_t base_quant[2][64] = {
    {16, 11, 10, 16, 24,  40,  51,  61,
     12, 12, 14, 19, 26,  58,  60,  55,
     14, 13, 16, 24, 40,  57,  69,  56,
     14, 17, 22, 29, 51,  87,  80,  62,
     18, 22, 37, 56, 68,  109, 103, 77,
     24, 35, 55, 64, 81,  104, 113, 92,
     49, 64, 78, 87, 103, 121, 120, 101,
     72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99,
     18, 21, 26, 66, 99, 99, 99, 99,
     24, 26, 56, 99, 99, 99, 99, 99,
     47, 66, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99},
};

void okp__jpeg_quant_table(int quality, int tbl, uint16_t out[64])
{
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (int i = 0; i < 64; i++) {
        int q = (base_quant[tbl ? 1 : 0][i] * scale + 50) / 100;
        if (q < 1) q = 1;
        if (q > 255) q = 255;
        out[i] = (uint16_t)q;
    }
}

/* T.81 Annex K.3: Tables K.3 (DC luminance), K.5 (AC luminance), K.4 (DC chrominance) and
 * K.6 (AC chrominance), as BITS (counts per code length 1..16) and HUFFVAL. */
static const okp__jpeg_huff std_huff[4] = {
    {{0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
     {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}, 12},
    {{0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
     {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
      0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
      0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
      0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
      0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
      0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
      0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
      0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
      0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
      0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
      0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
     162},
    {{0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
     {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}, 12},
    {{0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
     {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
      0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
      0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
      0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
      0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63,
      0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
      0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
      0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
      0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
      0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
      0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
     162},
};

const okp__jpeg_huff *okp__jpeg_std_huff(int which)
{
    return &std_huff[which & 3];
}

/*
 * T.81 Annex K.2. Figure K.1 (code sizes by repeatedly merging the two least frequent entries;
 * a reserved symbol 256 of frequency 1 guarantees that no code is all ones), Figure K.2
 * (count per size), Figure K.3 (limit to 16 bits, then drop the reserved code) and Figure K.4
 * (HUFFVAL sorted by code size).
 */
void okp__jpeg_huff_optimal(const uint32_t freq_in[256], okp__jpeg_huff *out)
{
    enum { NSYM = 257, MAXLEN = 128 };
    uint64_t freq[NSYM];
    int codesize[NSYM], others[NSYM];
    for (int i = 0; i < 256; i++) freq[i] = freq_in[i];
    freq[256] = 1;
    for (int i = 0; i < NSYM; i++) {
        codesize[i] = 0;
        others[i] = -1;
    }
    for (;;) {
        /* V1: least nonzero frequency, the largest symbol among ties; V2: the next least. */
        int v1 = -1, v2 = -1;
        for (int i = 0; i < NSYM; i++)
            if (freq[i] && (v1 < 0 || freq[i] <= freq[v1])) v1 = i;
        for (int i = 0; i < NSYM; i++)
            if (freq[i] && i != v1 && (v2 < 0 || freq[i] <= freq[v2])) v2 = i;
        if (v2 < 0) break;
        freq[v1] += freq[v2];
        freq[v2] = 0;
        codesize[v1]++;
        while (others[v1] >= 0) {
            v1 = others[v1];
            codesize[v1]++;
        }
        others[v1] = v2;
        codesize[v2]++;
        while (others[v2] >= 0) {
            v2 = others[v2];
            codesize[v2]++;
        }
    }
    int bits[MAXLEN + 1];
    memset(bits, 0, sizeof bits);
    for (int i = 0; i < NSYM; i++)
        if (codesize[i]) bits[codesize[i] < MAXLEN ? codesize[i] : MAXLEN]++;
    /* K.3: move codes longer than 16 bits up the tree, two at a time. */
    for (int i = MAXLEN; i > 16; i--) {
        while (bits[i] > 0) {
            int j = i - 2;
            while (bits[j] == 0) j--;
            bits[i] -= 2;
            bits[i - 1] += 1;
            bits[j + 1] += 2;
            bits[j] -= 1;
        }
    }
    int last = 16;
    while (last > 0 && bits[last] == 0) last--;
    if (last > 0) bits[last]--; /* the reserved symbol's code, one of the longest */
    memset(out, 0, sizeof *out);
    for (int i = 1; i <= 16; i++) out->bits[i] = (uint8_t)bits[i];
    int k = 0;
    for (int size = 1; size <= MAXLEN; size++)
        for (int j = 0; j < 256; j++)
            if (codesize[j] == size) out->vals[k++] = (uint8_t)j;
    out->nvals = k;
}

/* Annex C: code words from BITS/HUFFVAL, as encoder lookup tables. */
static void huff_codes(const okp__jpeg_huff *h, uint16_t code[256], uint8_t len[256])
{
    memset(len, 0, 256);
    memset(code, 0, 256 * sizeof code[0]);
    uint32_t c = 0;
    int k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < h->bits[l]; i++, k++) {
            code[h->vals[k]] = (uint16_t)c++;
            len[h->vals[k]] = (uint8_t)l;
        }
        c <<= 1;
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Output: buffered writer and bit writer                                                    */
/* ---------------------------------------------------------------------------------------- */

#define OUTBUF_SIZE (1u << 16)

typedef struct outw {
    okp_write_fn write;
    void        *user;
    int          status; /* sticky: OKP_OK or OKP_E_IO */
    size_t       n;
    uint64_t     acc;    /* bit writer: pending bits in the low `nbits` bits */
    int          nbits;
    uint8_t      buf[OUTBUF_SIZE];
} outw;

static void out_flush(outw *o)
{
    if (o->n && o->status == OKP_OK && o->write(o->user, o->buf, o->n) != 0) o->status = OKP_E_IO;
    o->n = 0;
}

static inline void out_room(outw *o, size_t need)
{
    if (o->n + need > OUTBUF_SIZE) out_flush(o);
}

static void out_bytes(outw *o, const void *p, size_t len)
{
    const uint8_t *b = p;
    while (len) {
        out_room(o, 1);
        size_t take = OUTBUF_SIZE - o->n;
        if (take > len) take = len;
        memcpy(o->buf + o->n, b, take);
        o->n += take;
        b += take;
        len -= take;
    }
}

static void out_u8(outw *o, unsigned v)
{
    out_room(o, 1);
    o->buf[o->n++] = (uint8_t)v;
}

static void out_u16(outw *o, unsigned v)
{
    out_u8(o, (v >> 8) & 0xFF);
    out_u8(o, v & 0xFF);
}

static void out_marker(outw *o, unsigned m)
{
    out_u8(o, 0xFF);
    out_u8(o, m);
}

/* Emits 32 pending bits as four bytes, each 0xFF followed by a stuffed 0x00 (T.81 B.1.1.5). */
static inline void bits_flush32(outw *o)
{
    uint32_t w = (uint32_t)(o->acc >> (o->nbits - 32));
    o->nbits -= 32;
    out_room(o, 8);
    uint8_t *p = o->buf + o->n;
    /* Fast path: no byte equals 0xFF. */
    uint32_t inv = ~w;
    if (!((inv - 0x01010101u) & ~inv & 0x80808080u)) {
        p[0] = (uint8_t)(w >> 24);
        p[1] = (uint8_t)(w >> 16);
        p[2] = (uint8_t)(w >> 8);
        p[3] = (uint8_t)w;
        o->n += 4;
        return;
    }
    for (int s = 24; s >= 0; s -= 8) {
        uint8_t b = (uint8_t)(w >> s);
        *p++ = b;
        if (b == 0xFF) *p++ = 0;
    }
    o->n = (size_t)(p - o->buf);
}

/* Appends `n` (<= 32) bits; nbits stays below 32 between calls. */
static inline void bits_put(outw *o, uint32_t v, int n)
{
    o->acc = (o->acc << n) | v;
    o->nbits += n;
    if (o->nbits >= 32) bits_flush32(o);
}

/* Pads the last byte with one-bits (T.81 F.1.2.3) and emits the remaining bytes. */
static void bits_finish(outw *o)
{
    int pad = (8 - (o->nbits & 7)) & 7;
    if (pad) {
        o->acc = (o->acc << pad) | ((1u << pad) - 1);
        o->nbits += pad;
    }
    while (o->nbits >= 8) {
        uint8_t b = (uint8_t)(o->acc >> (o->nbits - 8));
        o->nbits -= 8;
        out_u8(o, b);
        if (b == 0xFF) out_u8(o, 0);
    }
    o->acc = 0;
    o->nbits = 0;
}

/* ---------------------------------------------------------------------------------------- */
/* Symbols                                                                                  */
/* ---------------------------------------------------------------------------------------- */

/*
 * One token per Huffman-coded symbol: [31:30] table (0 DC luma, 1 AC luma, 2 DC chroma,
 * 3 AC chroma), [29:22] symbol, [21:16] number of extra bits, [15:0] the extra bits (F.1.2.1).
 */
#define TOK(tbl, sym, size, bits) \
    (((uint32_t)(tbl) << 30) | ((uint32_t)(sym) << 22) | ((uint32_t)(size) << 16) | (uint32_t)(bits))
#define TOK_TBL(t)  ((t) >> 30)
#define TOK_SYM(t)  (((t) >> 22) & 0xFFu)
#define TOK_SIZE(t) (((t) >> 16) & 0x3Fu)
#define TOK_BITS(t) ((t) & 0xFFFFu)

typedef struct tokrow {
    uint32_t *t;
    size_t    n, cap;
    size_t    dc_idx[3];   /* index of the first DC token of each component       */
    int32_t   first_dc[3]; /* that block's DC value (it was coded against 0)       */
    int32_t   last_dc[3];  /* DC of the row's last block of each component         */
} tokrow;

static inline unsigned bitlen(uint32_t v)
{
    return v ? 32u - (unsigned)__builtin_clz(v) : 0u;
}

/* The size category and extra bits of a value (T.81 F.1.2.1 and F.1.2.2). */
static inline uint32_t val_token(unsigned tbl, unsigned runhi, int32_t v)
{
    uint32_t a = (uint32_t)(v < 0 ? -v : v);
    unsigned s = bitlen(a);
    uint32_t bits = v < 0 ? (uint32_t)(v - 1) & ((1u << s) - 1) : (uint32_t)v;
    return TOK(tbl, runhi | s, s, bits);
}

/* Tokens of one block; `t` has room for 64. Returns the number written. */
static inline size_t block_tokens(const int16_t c[64], unsigned tdc, int32_t pred, uint32_t *t)
{
    size_t n = 0;
    t[n++] = val_token(tdc, 0, c[0] - pred);
    unsigned tac = tdc + 1;
    unsigned run = 0;
    for (int k = 1; k < 64; k++) {
        int32_t v = c[zz[k]];
        if (v == 0) {
            run++;
            continue;
        }
        while (run >= 16) {
            t[n++] = TOK(tac, 0xF0, 0, 0); /* ZRL */
            run -= 16;
        }
        if (v > 1023) v = 1023; /* cannot happen for 8-bit input (|F| <= 1024 / Q); keeps the */
        if (v < -1023) v = -1023; /* baseline AC size limit of 10 regardless */
        t[n++] = val_token(tac, run << 4, v);
        run = 0;
    }
    if (run) t[n++] = TOK(tac, 0x00, 0, 0); /* EOB */
    return n;
}

/* ---------------------------------------------------------------------------------------- */
/* Encoder                                                                                  */
/* ---------------------------------------------------------------------------------------- */

typedef struct job {
    uint32_t       mcu_row;
    const uint8_t *row0;   /* first pixel row of this MCU row */
    size_t         stride;
    uint32_t       bpp;    /* 3 or 4 */
    uint32_t       nreal;  /* real rows (the rest repeat the last one) */
    tokrow        *out;
} job;

struct okp__jpeg_enc {
    uint32_t w, h;
    int      ss420;
    uint32_t mcu_px;            /* 8 (4:4:4) or 16 (4:2:0)                         */
    uint32_t mcus_x, mcu_rows;
    uint32_t pw;                /* padded width = mcus_x * mcu_px                   */
    int      optimise;
    uint32_t threads;
    const okp_cancel *cancel;
    okp__fdct_quant_fn fdct;
    okp__qtab qt[2];

    /* input bookkeeping */
    uint32_t rows_in;           /* rows received                                    */
    uint32_t next_mcu_row;      /* next MCU row to convert                          */
    uint8_t *carry;             /* partial MCU row, stored as RGB8                  */
    uint32_t carry_n;

    /* symbols */
    tokrow  *rows;              /* optimise: one per MCU row; fast: one batch       */
    uint32_t nrows_alloc;
    int32_t  last_dc[3];        /* DC predictor after the last coded MCU row        */
    uint32_t freq[4][256];

    /* Huffman */
    uint16_t code[4][256];
    uint8_t  len[4][256];

    int      status;            /* sticky error                                     */
    int      finished;
    outw    *o;
};

/* Per-thread scratch: colour planes for one MCU row and symbol counts. */
typedef struct scratch {
    int16_t *y, *cb, *cr;       /* level-shifted samples                            */
    uint32_t freq[4][256];
} scratch;

static int scratch_init(scratch *s, const okp__jpeg_enc *e)
{
    memset(s, 0, sizeof *s);
    size_t ny = (size_t)e->pw * e->mcu_px;
    size_t nc = e->ss420 ? (size_t)(e->pw / 2) * 8 : ny;
    s->y = okp__aligned_alloc(ny * sizeof(int16_t));
    s->cb = okp__aligned_alloc(nc * sizeof(int16_t));
    s->cr = okp__aligned_alloc(nc * sizeof(int16_t));
    return s->y && s->cb && s->cr ? OKP_OK : OKP_E_NOMEM;
}

static void scratch_free(scratch *s)
{
    okp__aligned_free(s->y);
    okp__aligned_free(s->cb);
    okp__aligned_free(s->cr);
}

static inline int16_t clamp_s8(int32_t v)
{
    return (int16_t)(v < -128 ? -128 : v > 127 ? 127 : v);
}

/*
 * JFIF colour conversion in 16.16 fixed point (coefficient rows sum to 65536 and 0 exactly):
 *   Y  =  0.299 R + 0.587 G + 0.114 B
 *   Cb = -0.168736 R - 0.331264 G + 0.5 B (+ 128)
 *   Cr =  0.5 R - 0.418688 G - 0.081312 B (+ 128)
 * The +128 offset and the -128 level shift (A.3.1) cancel for Cb and Cr.
 */
#define YR 19595
#define YG 38470
#define YB 7471
#define BR (-11059)
#define BG (-21709)
#define BB 32768
#define RR 32768
#define RG (-27439)
#define RB (-5329)

/* Converts the job's rows into the scratch planes (padded to whole blocks by repetition). */
static void convert_rows(const okp__jpeg_enc *e, const job *jb, scratch *s)
{
    const uint32_t w = e->w, pw = e->pw, bpp = jb->bpp;
    const uint32_t mh = e->mcu_px;
    for (uint32_t r = 0; r < mh; r++) {
        uint32_t sr = r < jb->nreal ? r : jb->nreal - 1;
        const uint8_t *p = jb->row0 + (size_t)sr * jb->stride;
        int16_t *yrow = s->y + (size_t)r * pw;
        for (uint32_t x = 0; x < w; x++, p += bpp) {
            int32_t R = p[0], G = p[1], B = p[2];
            yrow[x] = (int16_t)(((YR * R + YG * G + YB * B + 32768) >> 16) - 128);
        }
        for (uint32_t x = w; x < pw; x++) yrow[x] = yrow[w - 1];
        if (!e->ss420) {
            p = jb->row0 + (size_t)sr * jb->stride;
            int16_t *cbrow = s->cb + (size_t)r * pw, *crrow = s->cr + (size_t)r * pw;
            for (uint32_t x = 0; x < w; x++, p += bpp) {
                int32_t R = p[0], G = p[1], B = p[2];
                cbrow[x] = clamp_s8((BR * R + BG * G + BB * B + 32768) >> 16);
                crrow[x] = clamp_s8((RR * R + RG * G + RB * B + 32768) >> 16);
            }
            for (uint32_t x = w; x < pw; x++) {
                cbrow[x] = cbrow[w - 1];
                crrow[x] = crrow[w - 1];
            }
        }
    }
    if (e->ss420) {
        /* 2x2 averages of the unrounded values (JFIF: chroma sited between the luma samples). */
        const uint32_t cw = (w + 1) / 2, pcw = pw / 2;
        for (uint32_t r = 0; r < 8; r++) {
            uint32_t r0 = 2 * r < jb->nreal ? 2 * r : jb->nreal - 1;
            uint32_t r1 = 2 * r + 1 < jb->nreal ? 2 * r + 1 : jb->nreal - 1;
            const uint8_t *p0 = jb->row0 + (size_t)r0 * jb->stride;
            const uint8_t *p1 = jb->row0 + (size_t)r1 * jb->stride;
            int16_t *cbrow = s->cb + (size_t)r * pcw, *crrow = s->cr + (size_t)r * pcw;
            for (uint32_t cx = 0; cx < cw; cx++) {
                uint32_t x0 = 2 * cx, x1 = 2 * cx + 1 < w ? 2 * cx + 1 : w - 1;
                const uint8_t *a = p0 + (size_t)x0 * bpp, *b = p0 + (size_t)x1 * bpp;
                const uint8_t *c = p1 + (size_t)x0 * bpp, *d = p1 + (size_t)x1 * bpp;
                int32_t R = a[0] + b[0] + c[0] + d[0];
                int32_t G = a[1] + b[1] + c[1] + d[1];
                int32_t B = a[2] + b[2] + c[2] + d[2];
                cbrow[cx] = clamp_s8((BR * R + BG * G + BB * B + (1 << 17)) >> 18);
                crrow[cx] = clamp_s8((RR * R + RG * G + RB * B + (1 << 17)) >> 18);
            }
            for (uint32_t cx = cw; cx < pcw; cx++) {
                cbrow[cx] = cbrow[cw - 1];
                crrow[cx] = crrow[cw - 1];
            }
        }
    }
}

static int tokrow_reserve(tokrow *tr, size_t extra)
{
    if (tr->n + extra <= tr->cap) return OKP_OK;
    size_t cap = tr->cap ? tr->cap : 4096;
    while (cap < tr->n + extra) cap *= 2;
    uint32_t *t = realloc(tr->t, cap * sizeof *t);
    if (!t) return OKP_E_NOMEM;
    tr->t = t;
    tr->cap = cap;
    return OKP_OK;
}

/* Colour conversion, FDCT, quantisation and symbols of one MCU row. DC is predicted from 0 at
 * the row start; fix_dc() corrects the first block of each component later. */
static int run_job(const okp__jpeg_enc *e, const job *jb, scratch *s)
{
    convert_rows(e, jb, s);
    tokrow *tr = jb->out;
    tr->n = 0;
    const uint32_t blocks = e->ss420 ? 6 : 3;
    const size_t pw = e->pw, pcw = e->ss420 ? pw / 2 : pw;
    int32_t pred[3] = {0, 0, 0};
    int16_t coef[64] __attribute__((aligned(32)));
    for (uint32_t mx = 0; mx < e->mcus_x; mx++) {
        if (tokrow_reserve(tr, 64 * blocks) != OKP_OK) return OKP_E_NOMEM;
        uint32_t *t = tr->t + tr->n;
        size_t n = 0;
        for (uint32_t b = 0; b < blocks; b++) {
            int comp;
            const int16_t *src;
            size_t stride;
            if (e->ss420 && b < 4) {
                comp = 0;
                src = s->y + (size_t)(b >> 1) * 8 * pw + (size_t)mx * 16 + (b & 1) * 8;
                stride = pw;
            } else {
                comp = e->ss420 ? (int)b - 3 : (int)b;
                const int16_t *plane = comp == 0 ? s->y : comp == 1 ? s->cb : s->cr;
                src = plane + (size_t)mx * 8;
                stride = comp == 0 ? pw : pcw;
            }
            e->fdct(src, stride, &e->qt[comp ? 1 : 0], coef);
            if (mx == 0 && (comp != 0 || b == 0)) {
                tr->dc_idx[comp] = tr->n + n;
                tr->first_dc[comp] = coef[0];
            }
            n += block_tokens(coef, comp ? 2u : 0u, pred[comp], t + n);
            pred[comp] = coef[0];
        }
        for (size_t i = 0; i < n; i++) s->freq[TOK_TBL(t[i])][TOK_SYM(t[i])]++;
        tr->n += n;
    }
    for (int c = 0; c < 3; c++) tr->last_dc[c] = pred[c];
    return OKP_OK;
}

/* ---- parallel batches ---- */

typedef struct batch {
    okp__jpeg_enc *e;
    job           *jobs;
    uint32_t       njobs;
    atomic_uint    next;
    atomic_int     status;
} batch;

typedef struct worker {
    batch  *b;
    scratch s;
} worker;

static void *worker_main(void *arg)
{
    worker *wk = arg;
    batch *b = wk->b;
    for (;;) {
        if (atomic_load(&b->status) != OKP_OK) break;
        unsigned i = atomic_fetch_add(&b->next, 1u);
        if (i >= b->njobs) break;
        if (okp__cancelled(b->e->cancel)) {
            int expected = OKP_OK;
            atomic_compare_exchange_strong(&b->status, &expected, OKP_E_CANCELLED);
            break;
        }
        int st = run_job(b->e, &b->jobs[i], &wk->s);
        if (st != OKP_OK) {
            int expected = OKP_OK;
            atomic_compare_exchange_strong(&b->status, &expected, st);
            break;
        }
    }
    return NULL;
}

/* Fixes the DC difference of the first block of each component of `tr`, which was coded
 * against 0, to the true predictor (the previous row's last DC). */
static void fix_dc(okp__jpeg_enc *e, tokrow *tr)
{
    for (int c = 0; c < 3; c++) {
        unsigned tbl = c ? 2u : 0u;
        uint32_t old = tr->t[tr->dc_idx[c]];
        uint32_t neu = val_token(tbl, 0, tr->first_dc[c] - e->last_dc[c]);
        if (old != neu) {
            tr->t[tr->dc_idx[c]] = neu;
            e->freq[tbl][TOK_SYM(old)]--;
            e->freq[tbl][TOK_SYM(neu)]++;
        }
        e->last_dc[c] = tr->last_dc[c];
    }
}

static void emit_tokens(okp__jpeg_enc *e, const uint32_t *t, size_t n)
{
    outw *o = e->o;
    for (size_t i = 0; i < n; i++) {
        uint32_t tok = t[i];
        unsigned tbl = TOK_TBL(tok), sym = TOK_SYM(tok), size = TOK_SIZE(tok);
        unsigned l = e->len[tbl][sym];
        bits_put(o, ((uint32_t)e->code[tbl][sym] << size) | TOK_BITS(tok), (int)(l + size));
    }
}

static int run_batch(okp__jpeg_enc *e, job *jobs, uint32_t njobs)
{
    batch b;
    b.e = e;
    b.jobs = jobs;
    b.njobs = njobs;
    atomic_init(&b.next, 0u);
    atomic_init(&b.status, OKP_OK);
    uint32_t nw = e->threads < njobs ? e->threads : njobs;
    if (nw < 1) nw = 1;
    worker *wk = calloc(nw, sizeof *wk);
    pthread_t tid[64];
    int started[64];
    if (!wk) return OKP_E_NOMEM;
    int st = OKP_OK;
    uint32_t ninit = 0;
    for (uint32_t i = 0; i < nw; i++) {
        wk[i].b = &b;
        started[i] = 0;
        if (scratch_init(&wk[i].s, e) != OKP_OK) {
            scratch_free(&wk[i].s);
            st = OKP_E_NOMEM;
            break;
        }
        ninit++;
    }
    if (st == OKP_OK) {
        for (uint32_t i = 1; i < nw; i++)
            started[i] = pthread_create(&tid[i], NULL, worker_main, &wk[i]) == 0;
        worker_main(&wk[0]); /* the calling thread works too; jobs left by a failed create are
                                taken by the others */
        for (uint32_t i = 1; i < nw; i++)
            if (started[i]) pthread_join(tid[i], NULL);
        st = atomic_load(&b.status);
    }
    for (uint32_t i = 0; i < ninit; i++) {
        for (int t = 0; t < 4; t++)
            for (int s = 0; s < 256; s++) e->freq[t][s] += wk[i].s.freq[t][s];
        scratch_free(&wk[i].s);
    }
    free(wk);
    if (st != OKP_OK) return st;
    /* In order: DC prediction across rows, then (one-pass mode) the bits. */
    for (uint32_t i = 0; i < njobs; i++) {
        fix_dc(e, jobs[i].out);
        if (!e->optimise) emit_tokens(e, jobs[i].out->t, jobs[i].out->n);
    }
    return e->o->status;
}

/* Converts `nmcu` complete MCU rows starting at the next one, taken from `rows`. */
static int process_mcu_rows(okp__jpeg_enc *e, const uint8_t *rows, size_t stride, uint32_t bpp,
                            uint32_t nmcu)
{
    const uint32_t batch_max = e->optimise ? 64u : 4u * e->threads;
    job jobs[256];
    while (nmcu > 0) {
        uint32_t n = nmcu < batch_max ? nmcu : batch_max;
        if (n > 256) n = 256;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t r = e->next_mcu_row + i;
            uint32_t y0 = r * e->mcu_px;
            uint32_t left = e->h - y0;
            jobs[i].mcu_row = r;
            jobs[i].row0 = rows + (size_t)i * e->mcu_px * stride;
            jobs[i].stride = stride;
            jobs[i].bpp = bpp;
            jobs[i].nreal = left < e->mcu_px ? left : e->mcu_px;
            jobs[i].out = &e->rows[e->optimise ? r : i];
        }
        int st = run_batch(e, jobs, n);
        if (st != OKP_OK) return st;
        e->next_mcu_row += n;
        rows += (size_t)n * e->mcu_px * stride;
        nmcu -= n;
    }
    return OKP_OK;
}

static uint32_t auto_threads(uint32_t w, uint32_t h)
{
    if ((uint64_t)w * h < 4000000u) return 1;
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    return (uint32_t)n;
}

void okp__jpeg_cfg_init(okp__jpeg_cfg *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->quality = 90;
    cfg->subsampling = OKP_SS_AUTO;
    cfg->isa = -1;
}

void okp__jpeg_cfg_from_opts(okp__jpeg_cfg *cfg, const okp_jpeg_opts *opts)
{
    okp__jpeg_cfg_init(cfg);
    if (!opts) return;
    cfg->quality = opts->quality;
    cfg->subsampling = opts->subsampling;
    cfg->flags = opts->flags & OKP__JPEG_FAST_HUFFMAN;
    cfg->icc = opts->icc;
    cfg->icc_len = opts->icc_len;
    cfg->exif = opts->exif;
    cfg->exif_len = opts->exif_len;
    cfg->cancel = opts->cancel;
}

/* SOI, APP0/1/2/n, DQT, SOF0: everything that does not depend on the Huffman tables. */
static void write_header(okp__jpeg_enc *e, const okp__jpeg_cfg *cfg)
{
    outw *o = e->o;
    out_marker(o, 0xD8); /* SOI */
    if (!(cfg->flags & OKP__JPEG_NO_JFIF)) {
        out_marker(o, 0xE0);
        out_u16(o, 16);
        out_bytes(o, "JFIF", 5);
        out_u8(o, 1); /* version 1.02 */
        out_u8(o, 2);
        int dpi = cfg->density_x && cfg->density_y;
        out_u8(o, dpi ? 1 : 0);
        out_u16(o, dpi ? (cfg->density_x > 65535 ? 65535 : cfg->density_x) : 1);
        out_u16(o, dpi ? (cfg->density_y > 65535 ? 65535 : cfg->density_y) : 1);
        out_u8(o, 0); /* no thumbnail */
        out_u8(o, 0);
    }
    if (cfg->exif && cfg->exif_len) {
        out_marker(o, 0xE1);
        out_u16(o, (unsigned)(2 + 6 + cfg->exif_len));
        out_bytes(o, "Exif\0\0", 6);
        out_bytes(o, cfg->exif, cfg->exif_len);
    }
    if (cfg->icc && cfg->icc_len) {
        const size_t chunk = 65519;
        unsigned count = (unsigned)((cfg->icc_len + chunk - 1) / chunk);
        for (unsigned i = 0; i < count; i++) {
            size_t off = (size_t)i * chunk;
            size_t n = cfg->icc_len - off < chunk ? cfg->icc_len - off : chunk;
            out_marker(o, 0xE2);
            out_u16(o, (unsigned)(2 + 14 + n));
            out_bytes(o, "ICC_PROFILE", 12);
            out_u8(o, i + 1);
            out_u8(o, count);
            out_bytes(o, cfg->icc + off, n);
        }
    }
    for (size_t i = 0; i < cfg->n_apps; i++) {
        out_marker(o, cfg->apps[i].marker);
        out_u16(o, (unsigned)(2 + cfg->apps[i].len));
        out_bytes(o, cfg->apps[i].data, cfg->apps[i].len);
    }
    /* DQT: two 8-bit tables, zig-zag order (B.2.4.1). */
    out_marker(o, 0xDB);
    out_u16(o, 2 + 2 * 65);
    for (int t = 0; t < 2; t++) {
        out_u8(o, (unsigned)t);
        for (int k = 0; k < 64; k++) out_u8(o, e->qt[t].q[zz[k]]);
    }
    /* SOF0: baseline, 8-bit, 3 components (B.2.2). */
    out_marker(o, 0xC0);
    out_u16(o, 8 + 3 * 3);
    out_u8(o, 8);
    out_u16(o, e->h);
    out_u16(o, e->w);
    out_u8(o, 3);
    out_u8(o, 1);
    out_u8(o, e->ss420 ? 0x22 : 0x11);
    out_u8(o, 0);
    out_u8(o, 2);
    out_u8(o, 0x11);
    out_u8(o, 1);
    out_u8(o, 3);
    out_u8(o, 0x11);
    out_u8(o, 1);
}

/* DHT with the four tables, the code lookup tables, and SOS. */
static void write_tables_and_sos(okp__jpeg_enc *e, const okp__jpeg_huff h[4])
{
    outw *o = e->o;
    static const uint8_t ids[4] = {0x00, 0x10, 0x01, 0x11}; /* Tc << 4 | Th */
    size_t len = 2;
    for (int t = 0; t < 4; t++) len += 17 + (size_t)h[t].nvals;
    out_marker(o, 0xC4);
    out_u16(o, (unsigned)len);
    for (int t = 0; t < 4; t++) {
        out_u8(o, ids[t]);
        for (int l = 1; l <= 16; l++) out_u8(o, h[t].bits[l]);
        out_bytes(o, h[t].vals, (size_t)h[t].nvals);
        huff_codes(&h[t], e->code[t], e->len[t]);
    }
    out_marker(o, 0xDA); /* SOS (B.2.3) */
    out_u16(o, 6 + 2 * 3);
    out_u8(o, 3);
    out_u8(o, 1);
    out_u8(o, 0x00);
    out_u8(o, 2);
    out_u8(o, 0x11);
    out_u8(o, 3);
    out_u8(o, 0x11);
    out_u8(o, 0);  /* Ss */
    out_u8(o, 63); /* Se */
    out_u8(o, 0);  /* Ah, Al */
}

int okp__jpeg_enc_new(const okp__jpeg_cfg *cfg_in, uint32_t width, uint32_t height,
                      okp_write_fn write, void *user, okp__jpeg_enc **out, okp_err *err)
{
    okp__err_clear(err);
    if (!out || !write) return okp__fail(err, OKP_E_INVALID, "jpeg: NULL argument");
    *out = NULL;
    okp__jpeg_cfg cfg;
    if (cfg_in) cfg = *cfg_in;
    else okp__jpeg_cfg_init(&cfg);
    if (width == 0 || height == 0) return okp__fail(err, OKP_E_INVALID, "jpeg: empty image");
    if (width > 65535 || height > 65535)
        return okp__fail(err, OKP_E_LIMIT, "jpeg: %ux%u exceeds the JPEG limit of 65535",
                         (unsigned)width, (unsigned)height);
    if (cfg.quality == 0) cfg.quality = 90;
    if (cfg.quality < 1 || cfg.quality > 100)
        return okp__fail(err, OKP_E_INVALID, "jpeg: quality %d outside 1..100", (int)cfg.quality);
    if (cfg.subsampling > OKP_SS_420)
        return okp__fail(err, OKP_E_INVALID, "jpeg: unknown subsampling %u", (unsigned)cfg.subsampling);
    if (cfg.exif_len > 65527) return okp__fail(err, OKP_E_INVALID, "jpeg: EXIF block too large (%zu bytes)", cfg.exif_len);
    if (cfg.icc_len > (size_t)255 * 65519) return okp__fail(err, OKP_E_INVALID, "jpeg: ICC profile too large");
    if ((cfg.exif_len && !cfg.exif) || (cfg.icc_len && !cfg.icc) || (cfg.n_apps && !cfg.apps))
        return okp__fail(err, OKP_E_INVALID, "jpeg: metadata length without data");
    for (size_t i = 0; i < cfg.n_apps; i++)
        if (cfg.apps[i].marker < 0xE0 || cfg.apps[i].marker > 0xEF || cfg.apps[i].len > 65533 ||
            (cfg.apps[i].len && !cfg.apps[i].data))
            return okp__fail(err, OKP_E_INVALID, "jpeg: bad application segment %zu", i);
    if (cfg.isa > OKP__ISA_NEON) return okp__fail(err, OKP_E_INVALID, "jpeg: unknown isa %d", cfg.isa);

    okp__jpeg_enc *e = calloc(1, sizeof *e);
    if (!e) return okp__fail(err, OKP_E_NOMEM, "jpeg: out of memory");
    e->o = malloc(sizeof *e->o);
    if (!e->o) {
        free(e);
        return okp__fail(err, OKP_E_NOMEM, "jpeg: out of memory");
    }
    memset(e->o, 0, offsetof(outw, buf));
    e->o->write = write;
    e->o->user = user;
    e->w = width;
    e->h = height;
    uint32_t ss = cfg.subsampling;
    if (ss == OKP_SS_AUTO) ss = cfg.quality >= 90 ? OKP_SS_444 : OKP_SS_420;
    e->ss420 = ss == OKP_SS_420;
    e->mcu_px = e->ss420 ? 16 : 8;
    e->mcus_x = (width + e->mcu_px - 1) / e->mcu_px;
    e->mcu_rows = (height + e->mcu_px - 1) / e->mcu_px;
    e->pw = e->mcus_x * e->mcu_px;
    e->optimise = !(cfg.flags & OKP__JPEG_FAST_HUFFMAN);
    e->threads = cfg.threads ? cfg.threads : auto_threads(width, height);
    if (e->threads > 64) e->threads = 64;
    e->cancel = cfg.cancel;
    e->fdct = okp__fdct_quant_get(cfg.isa < 0 ? okp__simd_isa() : (okp__isa)cfg.isa);
    for (int t = 0; t < 2; t++) {
        okp__jpeg_quant_table(cfg.quality, t, e->qt[t].q);
        okp__qtab_init(&e->qt[t]);
    }
    e->nrows_alloc = e->optimise ? e->mcu_rows : 4 * e->threads;
    if (e->nrows_alloc > 256 && !e->optimise) e->nrows_alloc = 256;
    e->rows = calloc(e->nrows_alloc, sizeof *e->rows);
    e->carry = malloc((size_t)e->mcu_px * width * 3);
    if (!e->rows || !e->carry) {
        okp__jpeg_enc_free(e);
        return okp__fail(err, OKP_E_NOMEM, "jpeg: out of memory");
    }
    write_header(e, &cfg);
    if (!e->optimise) {
        okp__jpeg_huff h[4];
        for (int t = 0; t < 4; t++) h[t] = std_huff[t];
        write_tables_and_sos(e, h);
    }
    if (e->o->status != OKP_OK) {
        okp__jpeg_enc_free(e);
        return okp__fail(err, OKP_E_IO, "jpeg: the write function failed");
    }
    *out = e;
    return OKP_OK;
}

static int enc_error(okp__jpeg_enc *e, int st, okp_err *err)
{
    if (e) e->status = st;
    switch (st) {
    case OKP_E_NOMEM:     return okp__fail(err, st, "jpeg: out of memory");
    case OKP_E_IO:        return okp__fail(err, st, "jpeg: the write function failed");
    case OKP_E_CANCELLED: return okp__fail(err, st, "jpeg: cancelled");
    default:              return okp__fail(err, st, "jpeg: encoding failed");
    }
}

int okp__jpeg_enc_rows(okp__jpeg_enc *e, const uint8_t *rows, size_t stride, uint32_t fmt,
                       uint32_t nrows, okp_err *err)
{
    okp__err_clear(err);
    if (!e || !rows) return okp__fail(err, OKP_E_INVALID, "jpeg: NULL argument");
    if (e->status != OKP_OK) return enc_error(NULL, e->status, err);
    if (e->finished) return okp__fail(err, OKP_E_INVALID, "jpeg: already finished");
    if (fmt != OKP_PIX_RGB8 && fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "jpeg: pixel format must be rgb8 or rgba8");
    uint32_t bpp = fmt == OKP_PIX_RGB8 ? 3 : 4;
    if (stride < (size_t)e->w * bpp) return okp__fail(err, OKP_E_INVALID, "jpeg: stride too small");
    if (nrows == 0 || nrows > e->h - e->rows_in)
        return okp__fail(err, OKP_E_INVALID, "jpeg: %u rows given, %u expected at most",
                         (unsigned)nrows, (unsigned)(e->h - e->rows_in));
    if (okp__cancelled(e->cancel)) return enc_error(e, OKP_E_CANCELLED, err);
    int st;
    while (nrows > 0) {
        uint32_t y0 = e->next_mcu_row * e->mcu_px;
        uint32_t need = e->h - y0 < e->mcu_px ? e->h - y0 : e->mcu_px; /* rows of this MCU row */
        if (e->carry_n > 0 || nrows < need) {
            /* Complete (or start) the partial MCU row in the carry buffer, as RGB8. */
            uint32_t take = need - e->carry_n < nrows ? need - e->carry_n : nrows;
            for (uint32_t r = 0; r < take; r++) {
                const uint8_t *src = rows + (size_t)r * stride;
                uint8_t *dst = e->carry + (size_t)(e->carry_n + r) * e->w * 3;
                if (bpp == 3) {
                    memcpy(dst, src, (size_t)e->w * 3);
                } else {
                    for (uint32_t x = 0; x < e->w; x++) memcpy(dst + 3 * (size_t)x, src + 4 * (size_t)x, 3);
                }
            }
            e->carry_n += take;
            e->rows_in += take;
            rows += (size_t)take * stride;
            nrows -= take;
            if (e->carry_n == need) {
                if ((st = process_mcu_rows(e, e->carry, (size_t)e->w * 3, 3, 1)) != OKP_OK)
                    return enc_error(e, st, err);
                e->carry_n = 0;
            }
            continue;
        }
        /* Whole MCU rows straight from the caller's memory. The final MCU row may be short. */
        uint32_t full = nrows / e->mcu_px;
        uint32_t remaining_mcu = e->mcu_rows - e->next_mcu_row;
        uint32_t n = full;
        uint32_t used = full * e->mcu_px;
        if (n < remaining_mcu && nrows - used == e->h - (y0 + used) && nrows - used > 0) {
            n++; /* the short last MCU row is all here */
            used = nrows;
        }
        if (n > remaining_mcu) n = remaining_mcu;
        if (n == 0) return enc_error(e, OKP_E_INTERNAL, err); /* unreachable: nrows >= need */
        if ((st = process_mcu_rows(e, rows, stride, bpp, n)) != OKP_OK) return enc_error(e, st, err);
        if (used > nrows) used = nrows;
        e->rows_in += used;
        rows += (size_t)used * stride;
        nrows -= used;
    }
    return OKP_OK;
}

int okp__jpeg_enc_finish(okp__jpeg_enc *e, okp_err *err)
{
    okp__err_clear(err);
    if (!e) return okp__fail(err, OKP_E_INVALID, "jpeg: NULL argument");
    if (e->status != OKP_OK) return enc_error(NULL, e->status, err);
    if (e->finished) return okp__fail(err, OKP_E_INVALID, "jpeg: already finished");
    if (e->rows_in != e->h || e->next_mcu_row != e->mcu_rows)
        return okp__fail(err, OKP_E_INVALID, "jpeg: %u of %u rows given", (unsigned)e->rows_in,
                         (unsigned)e->h);
    if (okp__cancelled(e->cancel)) return enc_error(e, OKP_E_CANCELLED, err);
    if (e->optimise) {
        okp__jpeg_huff h[4];
        for (int t = 0; t < 4; t++) okp__jpeg_huff_optimal(e->freq[t], &h[t]);
        write_tables_and_sos(e, h);
        for (uint32_t r = 0; r < e->mcu_rows; r++) {
            emit_tokens(e, e->rows[r].t, e->rows[r].n);
            free(e->rows[r].t); /* give memory back as we go */
            e->rows[r].t = NULL;
            e->rows[r].cap = e->rows[r].n = 0;
            if (e->o->status != OKP_OK) break;
        }
    }
    bits_finish(e->o);
    out_marker(e->o, 0xD9); /* EOI */
    out_flush(e->o);
    e->finished = 1;
    if (e->o->status != OKP_OK) return enc_error(e, OKP_E_IO, err);
    return OKP_OK;
}

void okp__jpeg_enc_free(okp__jpeg_enc *e)
{
    if (!e) return;
    if (e->rows)
        for (uint32_t i = 0; i < e->nrows_alloc; i++) free(e->rows[i].t);
    free(e->rows);
    free(e->carry);
    free(e->o);
    free(e);
}

int okp__jpeg_encode(const okp_pixels *px, const okp__jpeg_cfg *cfg, okp_write_fn write,
                     void *user, okp_err *err)
{
    okp__err_clear(err);
    if (!px || !px->data || !write) return okp__fail(err, OKP_E_INVALID, "jpeg: NULL argument");
    if (px->fmt != OKP_PIX_RGB8 && px->fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "jpeg: pixel format must be rgb8 or rgba8");
    if (px->colorspace != OKP_CS_SRGB && px->colorspace != OKP_CS_DISPLAY_P3)
        return okp__fail(err, OKP_E_INVALID, "jpeg: unknown colour space %u", (unsigned)px->colorspace);
    okp__jpeg_enc *e = NULL;
    int st = okp__jpeg_enc_new(cfg, px->width, px->height, write, user, &e, err);
    if (st != OKP_OK) return st;
    st = okp__jpeg_enc_rows(e, px->data, px->stride, px->fmt, px->height, err);
    if (st == OKP_OK) st = okp__jpeg_enc_finish(e, err);
    okp__jpeg_enc_free(e);
    return st;
}

int okp_jpeg_encode(const okp_pixels *px, const okp_jpeg_opts *opts, okp_write_fn write,
                    void *user, okp_err *err)
{
    okp__err_clear(err);
    if (!px || !px->data || !write) return okp__fail(err, OKP_E_INVALID, "okp_jpeg_encode: NULL argument");
    if (px->fmt != OKP_PIX_RGB8 && px->fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "okp_jpeg_encode: pixel format must be rgb8 or rgba8");
    okp__jpeg_cfg cfg;
    okp__jpeg_cfg_from_opts(&cfg, opts);
    return okp__jpeg_encode(px, &cfg, write, user, err);
}

int okp__jpeg_encode_scaled(const okp_pixels *src, uint32_t max_w, uint32_t max_h,
                            const okp__jpeg_cfg *cfg, okp_write_fn write, void *user,
                            uint32_t *out_w, uint32_t *out_h, okp_err *err)
{
    okp__err_clear(err);
    if (!src || !src->data || !write) return okp__fail(err, OKP_E_INVALID, "jpeg: NULL argument");
    if (src->fmt != OKP_PIX_RGB8 && src->fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "jpeg: pixel format must be rgb8 or rgba8");
    uint32_t w, h;
    okp__fit_size(src->width, src->height, max_w, max_h, &w, &h);
    int st;
    if (w == src->width && h == src->height) {
        st = okp__jpeg_encode(src, cfg, write, user, err);
    } else {
        uint32_t bpp = src->fmt == OKP_PIX_RGB8 ? 3 : 4;
        size_t stride = (size_t)w * bpp;
        uint8_t *tmp = okp__aligned_alloc(stride * h);
        if (!tmp) return okp__fail(err, OKP_E_NOMEM, "jpeg: out of memory");
        st = okp__resize8(src, tmp, stride, w, h, 0, cfg ? cfg->cancel : NULL, err);
        if (st == OKP_OK) {
            okp_pixels small = {tmp, w, h, stride, src->fmt, src->colorspace};
            st = okp__jpeg_encode(&small, cfg, write, user, err);
        }
        okp__aligned_free(tmp);
    }
    if (st == OKP_OK) {
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
    }
    return st;
}
