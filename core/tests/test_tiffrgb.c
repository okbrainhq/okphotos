/*
 * test_tiffrgb.c - the baseline TIFF reader and its codecs (WP-A8b): inflate against vectors made
 * by zlib, LZW against a strip made by libtiff, PackBits against the example of the TIFF 6.0
 * specification; round trips through the test encoders of tiffrgb_build.h; every supported
 * combination of the reader (8/16 bit, RGB/grey/inverted/extra samples, strips/tiles,
 * none/LZW/Deflate/PackBits, predictor 1/2, both byte orders); and hostile input: truncated,
 * inconsistent and unsupported files, cut and corrupted streams.
 */
#include "okp_test.h"
#include "tiffrgb_build.h"

#include "container/container.h"
#include "decode/tiffrgb.h"
#include "encode/okp_export.h"

#include <stdlib.h>

/* ---- vectors ---- */

/* The text the zlib vectors compress (also generated this way in the vector's Python). */
static size_t vec_text(uint8_t *out, size_t n)
{
    static const char *const W[12] = {"okphotos", "export", "tiff", "deflate", "lanczos", "sharpen",
                                      "film",     "scan",   "the",  "of",      "\n",      "  "};
    size_t len = 0;
    uint64_t x = 12345;
    while (len < n) {
        x = (x * 1103515245u + 12345u) & 0x7fffffffu;
        const char *w = W[(x >> 16) % 12];
        for (size_t i = 0; w[i] && len < n; i++) out[len++] = (uint8_t)w[i];
        if (((x >> 8) & 7) == 0 && len < n) out[len++] = (uint8_t)((x >> 3) & 0xff);
    }
    return n;
}

/* zlib.compress(b"", 6), (b"hello hello hello hello", 9): fixed Huffman with a long match. */
static const uint8_t Z_EMPTY[] = {0x78, 0x9c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01};
static const uint8_t Z_HELLO[] = {0x78, 0xda, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x27, 0x01, 0x68, 0x03, 0x08, 0xb1};
/* zlib.compress(vec_text(400), 9): a dynamic Huffman block. */
static const uint8_t Z_DYN[] = {
    0x78, 0xda, 0x55, 0x50, 0x41, 0x0e, 0xc3, 0x30, 0x08, 0xbb, 0xb3, 0x53, 0x26, 0xb5, 0x5a, 0x0f, 0x93, 0xf2, 0xb5, 0xaa,
    0x0b, 0x4a, 0xb5, 0xae, 0x54, 0x4d, 0x0e, 0xd3, 0x5e, 0x3f, 0x08, 0xae, 0xb6, 0x1e, 0x02, 0x02, 0x63, 0xe3, 0x20, 0xcf,
    0x2d, 0x4b, 0x95, 0xb2, 0x8c, 0xeb, 0xf4, 0x91, 0x92, 0xde, 0x9b, 0xec, 0x95, 0xe7, 0xe5, 0x55, 0xa6, 0x71, 0xf5, 0xca,
    0x63, 0x9d, 0x99, 0x49, 0x18, 0x73, 0x86, 0x5a, 0xe7, 0x91, 0xb4, 0x53, 0x13, 0xd2, 0x49, 0xa4, 0xe6, 0x24, 0x7c, 0x11,
    0xe8, 0xff, 0xe4, 0xee, 0x31, 0x2a, 0x54, 0xf2, 0xb8, 0x6f, 0x69, 0x05, 0xe3, 0x86, 0x8c, 0x24, 0x7c, 0xa5, 0x18, 0xcd,
    0x05, 0x1a, 0x5e, 0x04, 0xc2, 0x1e, 0x13, 0xa3, 0x16, 0x54, 0xa9, 0x17, 0x16, 0x36, 0x2f, 0x41, 0x53, 0x6e, 0x18, 0x58,
    0xc1, 0x17, 0x06, 0xec, 0xea, 0x9a, 0x23, 0x61, 0xef, 0x0e, 0x31, 0x76, 0xed, 0x4f, 0x64, 0xd1, 0x58, 0x87, 0x55, 0xc7,
    0x8f, 0xb9, 0x7f, 0x04, 0xba, 0xd4, 0x3b, 0x84, 0x52, 0x65, 0xdd, 0x9f, 0x3d, 0xf5, 0x7d, 0xdc, 0x46, 0x77, 0x9d, 0x79,
    0xf0, 0xe1, 0x64, 0x42, 0x65, 0xd3, 0xe6, 0xcc, 0x18, 0x7a, 0x99, 0x2f, 0xf4, 0xe3, 0x9c, 0x6f};

/* The LZW strip libtiff (through Pillow) writes for an 8 x 4 RGB image with pixel (x, y) =
 * ((37x + 11y) & 255, (x^2 + 3y) & 255, (200 - 5x - 7y) & 255). */
static const uint8_t LZW_LIBTIFF[] = {
    0x80, 0x00, 0x00, 0x0c, 0x81, 0x28, 0x05, 0x86, 0x4a, 0x02, 0x2f, 0x8d, 0xe0, 0x95, 0xca, 0x50, 0x20, 0xb4, 0x5c, 0x86,
    0x55, 0xed, 0xe1, 0x22, 0xa8, 0x06, 0x31, 0x52, 0x82, 0xc0, 0x6c, 0x11, 0x80, 0x11, 0x78, 0x55, 0x03, 0xad, 0xcf, 0x40,
    0xc5, 0x92, 0x7c, 0x26, 0xad, 0x62, 0x07, 0x15, 0x0e, 0x91, 0x3a, 0x8c, 0x1c, 0x34, 0x4f, 0x05, 0x80, 0xcb, 0xa1, 0xd8,
    0x1d, 0x6a, 0x60, 0x05, 0x2c, 0x10, 0xa0, 0xf5, 0x5a, 0xa8, 0x2c, 0xa6, 0x67, 0x87, 0xd4, 0x2f, 0x41, 0x52, 0x70, 0x32,
    0x37, 0x4b, 0x88, 0x41, 0x2b, 0x32, 0x30, 0x29, 0x5c, 0x6b, 0x06, 0xaa, 0x52, 0x01, 0x25, 0x22, 0xd4, 0x32, 0x9f, 0x6d,
    0x08, 0x93, 0x4f, 0xf1, 0x6a, 0x54, 0x48, 0x3a, 0x48, 0x40, 0x40};

static void test_inflate_vectors(void)
{
    uint8_t out[1024], want[512];
    size_t n;
    CHECK_EQ_INT(okp__inflate(Z_EMPTY, sizeof Z_EMPTY, out, sizeof out, &n, 1), 0);
    CHECK_EQ_INT(n, 0);
    CHECK_EQ_INT(okp__inflate(Z_HELLO, sizeof Z_HELLO, out, sizeof out, &n, 1), 0);
    CHECK_EQ_INT(n, 23);
    CHECK(memcmp(out, "hello hello hello hello", 23) == 0);
    vec_text(want, 400);
    CHECK_EQ_INT(okp__inflate(Z_DYN, sizeof Z_DYN, out, sizeof out, &n, 1), 0);
    CHECK_EQ_INT(n, 400);
    CHECK(memcmp(out, want, 400) == 0);
    /* Raw deflate: the same stream without the zlib wrapper (the checksum is then not read). */
    CHECK_EQ_INT(okp__inflate(Z_DYN + 2, sizeof Z_DYN - 6, out, sizeof out, &n, 0), 0);
    CHECK_EQ_INT(n, 400);
    CHECK(memcmp(out, want, 400) == 0);
    /* A smaller output buffer cuts the data, without error. */
    CHECK_EQ_INT(okp__inflate(Z_DYN, sizeof Z_DYN, out, 100, &n, 1), 0);
    CHECK_EQ_INT(n, 100);
    CHECK(memcmp(out, want, 100) == 0);
}

static void test_inflate_hostile(void)
{
    uint8_t out[512], bad[sizeof Z_DYN];
    size_t n;
    /* Bad headers. */
    static const uint8_t H1[] = {0x78, 0x9d, 0x03, 0x00}, H2[] = {0x79, 0x9c, 0x03, 0x00}, H3[] = {0x78, 0xbb, 0x03, 0x00};
    CHECK_EQ_INT(okp__inflate(H1, sizeof H1, out, sizeof out, &n, 1), -1);
    CHECK_EQ_INT(okp__inflate(H2, sizeof H2, out, sizeof out, &n, 1), -1);
    CHECK_EQ_INT(okp__inflate(H3, sizeof H3, out, sizeof out, &n, 1), -1); /* preset dictionary */
    /* A wrong checksum. */
    memcpy(bad, Z_DYN, sizeof bad);
    bad[sizeof bad - 1] ^= 1;
    CHECK_EQ_INT(okp__inflate(bad, sizeof bad, out, sizeof out, &n, 1), -1);
    /* Every prefix: an error or a short result, never more than was there. */
    for (size_t k = 0; k < sizeof Z_DYN - 4; k++) {
        int rc = okp__inflate(Z_DYN, k, out, sizeof out, &n, 1);
        CHECK(rc == -1 || n < 400);
    }
    /* Every single-bit flip of the body decodes or fails cleanly (ASan watches the bounds). */
    for (size_t i = 2; i < sizeof Z_DYN; i++)
        for (int b = 0; b < 8; b++) {
            memcpy(bad, Z_DYN, sizeof bad);
            bad[i] ^= (uint8_t)(1u << b);
            (void)okp__inflate(bad, sizeof bad, out, sizeof out, &n, 1);
            CHECK(n <= sizeof out);
        }
    /* A back reference before the start of the output; block type 3. */
    rb_buf s = {0};
    rb_bits w = {&s, 0, 0};
    rb_lsb(&w, 1, 1);
    rb_lsb(&w, 1, 2);
    rb_fixed_sym(&w, 'a');
    rb_fixed_sym(&w, 257);   /* length 3 */
    rb_lsb(&w, 0x08 >> 0, 5); /* distance code 2 reversed = 01000: distance 3 */
    rb_fixed_sym(&w, 256);
    rb_lsb_flush(&w);
    CHECK_EQ_INT(okp__inflate(s.p, s.n, out, sizeof out, &n, 0), -1);
    free(s.p);
    static const uint8_t T3[] = {0x07};
    CHECK_EQ_INT(okp__inflate(T3, 1, out, sizeof out, &n, 0), -1);
}

static uint32_t lcg(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

static void test_codec_round_trips(void)
{
    const size_t N = 200000;
    uint8_t *src = malloc(N), *out = malloc(N + 64);
    uint32_t seed = 7;
    for (int kind = 0; kind < 4; kind++) {
        /* random, runs, a smooth ramp, text */
        for (size_t i = 0; i < N; i++) {
            switch (kind) {
            case 0: src[i] = (uint8_t)lcg(&seed); break;
            case 1: src[i] = (uint8_t)((i / 300) * 13); break;
            case 2: src[i] = (uint8_t)(i * 3 / 7 + (lcg(&seed) & 3)); break;
            default: break;
            }
        }
        if (kind == 3) vec_text(src, N);
        for (int codec = 0; codec < 4; codec++) {
            rb_buf c = {0};
            size_t n = 0;
            int rc;
            if (codec == 0) {
                rb_zlib(&c, src, N, 0);
                rc = okp__inflate(c.p, c.n, out, N, &n, 1);
            } else if (codec == 1) {
                rb_zlib(&c, src, N, 1);
                rc = okp__inflate(c.p, c.n, out, N, &n, 1);
            } else if (codec == 2) {
                rb_lzw(&c, src, N);
                rc = okp__lzw_decode(c.p, c.n, out, N, &n);
            } else {
                rb_packbits(&c, src, N);
                rc = okp__packbits_decode(c.p, c.n, out, N, &n);
            }
            CHECK_EQ_INT(rc, 0);
            CHECK_EQ_INT(n, N);
            CHECK(memcmp(out, src, N) == 0);
            if (rc || n != N || memcmp(out, src, N)) fprintf(stderr, "  round trip: data %d codec %d\n", kind, codec);
            /* Cut streams decode or fail, within the buffer. */
            for (size_t k = 0; k < c.n; k += c.n / 37 + 1) {
                if (codec <= 1) (void)okp__inflate(c.p, k, out, N, &n, 1);
                else if (codec == 2) (void)okp__lzw_decode(c.p, k, out, N, &n);
                else (void)okp__packbits_decode(c.p, k, out, N, &n);
                CHECK(n <= N);
            }
            free(c.p);
        }
    }
    free(src);
    free(out);
}

static void test_lzw_packbits_vectors(void)
{
    uint8_t out[128], want[96];
    size_t n;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 8; x++) {
            uint8_t *p = want + (y * 8 + x) * 3;
            p[0] = (uint8_t)((37 * x + 11 * y) & 255);
            p[1] = (uint8_t)((x * x + 3 * y) & 255);
            p[2] = (uint8_t)((200 - 5 * x - 7 * y) & 255);
        }
    CHECK_EQ_INT(okp__lzw_decode(LZW_LIBTIFF, sizeof LZW_LIBTIFF, out, sizeof out, &n), 0);
    CHECK_EQ_INT(n, 96);
    CHECK(memcmp(out, want, 96) == 0);
    /* Old-style LZW (pre-6.0, LSB first) is refused; a code past the table is an error. */
    static const uint8_t OLD[] = {0x00, 0x01, 0x02};
    CHECK_EQ_INT(okp__lzw_decode(OLD, sizeof OLD, out, sizeof out, &n), -1);
    rb_buf s = {0};
    rb_bits w = {&s, 0, 0};
    rb_msb(&w, 256, 9);
    rb_msb(&w, 300, 9);
    rb_msb_flush(&w);
    CHECK_EQ_INT(okp__lzw_decode(s.p, s.n, out, sizeof out, &n), -1);
    free(s.p);
    /* PackBits: the example of TIFF 6.0 section 9. */
    static const uint8_t PB[] = {0xFE, 0xAA, 0x02, 0x80, 0x00, 0x2A, 0xFD, 0xAA, 0x03, 0x80, 0x00, 0x2A, 0x22, 0xF7, 0xAA};
    static const uint8_t PBW[] = {0xAA, 0xAA, 0xAA, 0x80, 0x00, 0x2A, 0xAA, 0xAA, 0xAA, 0xAA, 0x80, 0x00,
                                  0x2A, 0x22, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA};
    CHECK_EQ_INT(okp__packbits_decode(PB, sizeof PB, out, sizeof out, &n), 0);
    CHECK_EQ_INT(n, sizeof PBW);
    CHECK(memcmp(out, PBW, sizeof PBW) == 0);
}

/* ---- the reader ---- */

static okp_ctx *g_ctx;

/* Pixels of a test image: a formula of (x, y, sample) with full use of the bit depth. */
static uint32_t pix(uint32_t x, uint32_t y, uint32_t s, uint32_t bits)
{
    uint32_t v = (x * 2654435761u) ^ (y * 40503u) ^ (s * 97u + 13u);
    v = (v ^ (v >> 13)) * 0x5bd1e995u;
    v ^= v >> 15;
    return bits == 8 ? (v & 0xff) : (v & 0xffff);
}

static void *make_pixels(const rb_opts *o)
{
    size_t n = (size_t)o->width * o->height * o->spp;
    if (o->bits == 8) {
        uint8_t *p = malloc(n);
        for (uint32_t y = 0; y < o->height; y++)
            for (uint32_t x = 0; x < o->width; x++)
                for (uint32_t s = 0; s < o->spp; s++) p[((size_t)y * o->width + x) * o->spp + s] = (uint8_t)pix(x, y, s, 8);
        return p;
    }
    uint16_t *p = malloc(n * 2);
    for (uint32_t y = 0; y < o->height; y++)
        for (uint32_t x = 0; x < o->width; x++)
            for (uint32_t s = 0; s < o->spp; s++) p[((size_t)y * o->width + x) * o->spp + s] = (uint16_t)pix(x, y, s, 16);
    return p;
}

/* Opens `file` and decodes every band; compares with the pixels. Returns the open status. */
static int read_back(const uint8_t *file, size_t len, const rb_opts *o, const void *px)
{
    okp_image *img = NULL;
    okp_err err;
    int rc = okp_open_mem(g_ctx, file, len, &img, &err);
    CHECK_EQ_INT(rc, OKP_OK);
    if (rc != OKP_OK) return rc;
    okp__tiffrgb t;
    rc = okp__tiffrgb_open(&t, img, &err);
    if (rc == OKP_OK) {
        CHECK_EQ_INT(t.width, o->width);
        CHECK_EQ_INT(t.height, o->height);
        uint8_t *band = malloc(t.row_bytes * t.band_h), *scratch = malloc(okp__tiffrgb_scratch_bytes(&t) + 1);
        size_t bad = 0;
        for (uint32_t b = 0; b < t.nbands; b++) {
            CHECK_EQ_INT(okp__tiffrgb_band(&t, b, band, scratch, &err), OKP_OK);
            for (uint32_t r = 0; r < okp__tiffrgb_band_rows(&t, b); r++) {
                uint32_t y = b * t.band_h + r;
                size_t n = (size_t)o->width * o->spp, off = (size_t)y * n;
                if (o->bits == 8) bad += memcmp(band + r * t.row_bytes, (const uint8_t *)px + off, n) != 0;
                else bad += memcmp(band + r * t.row_bytes, (const uint16_t *)px + off, 2 * n) != 0;
            }
        }
        CHECK_EQ_INT(bad, 0);
        free(band);
        free(scratch);
        okp__tiffrgb_free(&t);
    }
    okp_close(img);
    return rc;
}

static void test_reader_combinations(void)
{
    static const uint32_t COMP[4] = {1, 5, 8, 32773};
    int cases = 0;
    for (int bits = 8; bits <= 16; bits += 8)
        for (int kind = 0; kind < 4; kind++)           /* RGB, RGBA, grey, grey inverted */
            for (int layout = 0; layout < 3; layout++) /* strips of 5 rows, one strip, 16 x 16 tiles */
                for (int c = 0; c < 4; c++)
                    for (uint32_t pred = 1; pred <= 2; pred++)
                        for (int be = 0; be <= 1; be++) {
                            rb_opts o = RB_DEFAULTS;
                            o.width = 37;
                            o.height = 23;
                            o.bits = (uint32_t)bits;
                            o.spp = kind == 0 ? 3 : kind == 1 ? 4 : 1;
                            o.photometric = kind == 3 ? 0 : kind == 2 ? 1 : 2;
                            o.compression = COMP[c];
                            o.predictor = pred;
                            o.be = be;
                            o.rps = layout == 0 ? 5 : 0;
                            if (layout == 2) o.tile_w = o.tile_h = 16;
                            void *px = make_pixels(&o);
                            size_t len;
                            uint8_t *f = rb_tiff(px, &o, &len);
                            int rc = read_back(f, len, &o, px);
                            CHECK_EQ_INT(rc, OKP_OK);
                            if (rc != OKP_OK)
                                fprintf(stderr, "  bits %d kind %d layout %d comp %u pred %u be %d\n", bits, kind, layout,
                                        (unsigned)o.compression, (unsigned)pred, be);
                            free(f);
                            free(px);
                            cases++;
                        }
    CHECK_EQ_INT(cases, 384);
}

static int open_status(const rb_opts *o, int mutate, int *band_status)
{
    void *px = make_pixels(o);
    size_t len;
    uint8_t *f = rb_tiff(px, o, &len);
    if (mutate == 1) len -= 7;                   /* the last strip runs past the end */
    if (mutate == 2) f[len - 20] ^= 0x55;         /* corrupt the last compressed strip */
    okp_image *img = NULL;
    okp_err err;
    int rc = okp_open_mem(g_ctx, f, len, &img, &err);
    *band_status = -1;
    if (rc == OKP_OK) {
        okp__tiffrgb t;
        rc = okp__tiffrgb_open(&t, img, &err);
        if (rc == OKP_OK) {
            uint8_t *band = malloc(t.row_bytes * t.band_h), *scratch = malloc(okp__tiffrgb_scratch_bytes(&t) + 1);
            *band_status = OKP_OK;
            for (uint32_t b = 0; b < t.nbands && *band_status == OKP_OK; b++)
                *band_status = okp__tiffrgb_band(&t, b, band, scratch, &err);
            free(band);
            free(scratch);
        }
        okp__tiffrgb_free(&t);
        okp_close(img);
    }
    free(f);
    free(px);
    return rc;
}

static void test_reader_hostile(void)
{
    int bs;
    rb_opts o = RB_DEFAULTS;
    o.rps = 4;
    o.compression = 8;
    CHECK_EQ_INT(open_status(&o, 1, &bs), OKP_E_TRUNCATED);
    CHECK_EQ_INT(open_status(&o, 2, &bs), OKP_OK);
    CHECK(bs == OKP_E_FORMAT || bs == OKP_OK); /* a flipped byte may still decode */
    o.compression = 7; /* JPEG-in-TIFF */
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o.compression = 1;
    o.predictor = 3;
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o.predictor = 1;
    o.photometric = 5; /* CMYK */
    o.spp = 4;
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o = (rb_opts)RB_DEFAULTS;
    o.extra_tag = 0x011C; /* planar RGB */
    o.extra_value = 2;
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o.extra_tag = 0x0153; /* floating point samples */
    o.extra_value = 3;
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o.extra_tag = 0x010A; /* FillOrder 2 */
    o.extra_value = 2;
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_UNSUPPORTED);
    o = (rb_opts)RB_DEFAULTS;
    o.photometric = 2;
    o.spp = 2; /* RGB with two samples */
    CHECK_EQ_INT(open_status(&o, 0, &bs), OKP_E_FORMAT);

    /* Every cut of a valid Deflate TIFF: opens or fails, never crashes; decodes or fails. */
    o = (rb_opts)RB_DEFAULTS;
    o.compression = 8;
    o.predictor = 2;
    o.rps = 3;
    void *px = make_pixels(&o);
    size_t len;
    uint8_t *f = rb_tiff(px, &o, &len);
    for (size_t k = 0; k <= len; k++) {
        uint8_t *cut = malloc(k + 1);
        memcpy(cut, f, k);
        okp_image *img = NULL;
        okp_err err;
        if (okp_open_mem(g_ctx, cut, k, &img, &err) == OKP_OK) {
            okp__tiffrgb t;
            if (okp__tiffrgb_open(&t, img, &err) == OKP_OK) {
                uint8_t *band = malloc(t.row_bytes * t.band_h);
                for (uint32_t b = 0; b < t.nbands; b++) (void)okp__tiffrgb_band(&t, b, band, NULL, &err);
                free(band);
            }
            okp__tiffrgb_free(&t);
            okp_close(img);
        }
        free(cut);
    }
    free(f);
    free(px);
}

/* The pixel limit is the container's: a TIFF above it does not open at all. */
static void test_reader_limits(void)
{
    okp_ctx_opts co = {0};
    co.max_pixels = 100;
    okp_ctx *small = okp_ctx_new(&co);
    rb_opts o = RB_DEFAULTS; /* 16 x 8 */
    void *px = make_pixels(&o);
    size_t len;
    uint8_t *f = rb_tiff(px, &o, &len);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(small, f, len, &img, &err), OKP_E_LIMIT);
    okp_ctx_free(small);
    free(f);
    free(px);
    /* A RAW image is not a plain TIFF for the reader. */
    okp__tiffrgb t;
    okp_image *chart = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 32, 32, &chart, &err), OKP_OK);
    CHECK_EQ_INT(okp__tiffrgb_open(&t, chart, &err), OKP_E_INVALID);
    okp__tiffrgb_free(&t);
    okp_close(chart);
}

/* Seeds for core/tests/fuzz_tiffrgb.c: small TIFFs of every codec and layout, a profile. */
static int write_seeds(const char *dir)
{
    static const uint32_t COMP[4] = {1, 5, 8, 32773};
    char path[1024];
    int k = 0;
    for (int c = 0; c < 4; c++)
        for (int v = 0; v < 3; v++) {
            rb_opts o = RB_DEFAULTS;
            o.compression = COMP[c];
            o.predictor = v == 1 ? 2 : 1;
            o.bits = v == 2 ? 16 : 8;
            o.be = v == 2;
            if (v == 1) o.tile_w = o.tile_h = 16;
            o.rps = 3;
            o.orientation = v == 2 ? 6 : 0;
            if (c == 2 && v == 0) {
                o.icc = okp__icc_profile(OKP_CS_DISPLAY_P3, &o.icc_len);
            }
            void *px = make_pixels(&o);
            size_t len;
            uint8_t *f = rb_tiff(px, &o, &len);
            snprintf(path, sizeof path, "%s/tiff-%u-%d.bin", dir, (unsigned)o.compression, v);
            FILE *fp = fopen(path, "wb");
            if (!fp || fwrite(f, 1, len, fp) != len || fclose(fp) != 0) return 1;
            free(f);
            free(px);
            k++;
        }
    printf("%d seeds written to %s\n", k, dir);
    return 0;
}

int main(int argc, char **argv)
{
    g_ctx = okp_ctx_new(NULL);
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) {
        int rc = write_seeds(argv[2]);
        okp_ctx_free(g_ctx);
        return rc;
    }
    RUN(test_inflate_vectors);
    RUN(test_inflate_hostile);
    RUN(test_codec_round_trips);
    RUN(test_lzw_packbits_vectors);
    RUN(test_reader_combinations);
    RUN(test_reader_hostile);
    RUN(test_reader_limits);
    okp_ctx_free(g_ctx);
    return okp_test_finish();
}
