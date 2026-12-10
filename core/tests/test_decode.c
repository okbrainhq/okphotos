/*
 * test_decode.c - the stage-1 decoders (WP-A2) on synthetic files: a known CFA is encoded as
 * packed DNG or ARW2 by core/tests/decode_build.h, decoded, and compared. Real samples are
 * covered by the Go test core/tests/cfacheck (bit-identical to the LibRaw oracle).
 */
#include "okp_test.h"
#include "decode_build.h"
#include "decode/decode.h"

#include <stdatomic.h>
#include <stdlib.h>

static okp_ctx *ctx;

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return n ? (uint32_t)((rng_state >> 33) % n) : 0;
}

static okp_image *open_mem(const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    int rc = okp_open_mem(ctx, p, n, &img, &err);
    if (rc != OKP_OK) {
        fprintf(stderr, "open: %s\n", err.msg);
        return NULL;
    }
    return img;
}

/* Decodes a random region on `threads` threads and compares it with the whole CFA. */
static int region_matches(const okp_image *img, const okp__cfa *c, uint32_t threads)
{
    uint32_t x = rnd(c->width), y = rnd(c->height);
    uint32_t w = 1 + rnd(c->width - x), h = 1 + rnd(c->height - y);
    size_t stride = w + rnd(5);
    uint16_t *buf = malloc(sizeof *buf * stride * h);
    okp_err err;
    int ok = okp__decode_region(okp__image_container(img), x, y, w, h, buf, stride, threads, NULL, &err) == OKP_OK;
    for (uint32_t j = 0; ok && j < h; j++)
        for (uint32_t i = 0; ok && i < w; i++)
            if (buf[j * stride + i] != c->px[(y + j) * c->stride + x + i]) {
                fprintf(stderr, "region %u,%u %ux%u: (%u,%u) = %u, whole decode %u\n", x, y, w, h, x + i, y + j,
                        buf[j * stride + i], c->px[(y + j) * c->stride + x + i]);
                ok = 0;
            }
    free(buf);
    return ok;
}

/* Decodes the whole file and compares with want[] (W x H, no padding). */
static int decode_equals(const uint8_t *p, size_t n, const uint16_t *want, uint32_t W, uint32_t H)
{
    okp_image *img = open_mem(p, n);
    if (!img) return 0;
    okp__cfa c;
    okp_err err;
    int ok = okp__decode_cfa(img, NULL, &c, &err) == OKP_OK;
    if (!ok) fprintf(stderr, "decode: %s\n", err.msg);
    ok = ok && c.width == W && c.height == H && c.stride >= W && c.stride % 32 == 0
         && ((uintptr_t)c.px & 63) == 0;
    for (uint32_t y = 0; ok && y < H; y++)
        for (uint32_t x = 0; ok && x < W; x++)
            if (c.px[y * c.stride + x] != want[(size_t)y * W + x]) {
                fprintf(stderr, "(%u,%u) = %u, want %u\n", x, y, c.px[y * c.stride + x], want[(size_t)y * W + x]);
                ok = 0;
            }
    for (int i = 0; ok && i < 12; i++) ok = region_matches(img, &c, 1 + (uint32_t)i % 4);
    if (ok) okp__cfa_free(&c);
    okp_close(img);
    return ok;
}

static void test_capability(void)
{
    CHECK(okp_capabilities() & OKP_CAP_DECODE);
    CHECK_STR(okp_capability_name(OKP_CAP_DECODE), "decode");
}

/* ---- packed DNG ---- */

static void dng_case(uint32_t W, uint32_t H, uint32_t bps, int be, uint32_t fill, uint32_t rps, uint32_t tw,
                     uint32_t th)
{
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    uint32_t mask = bps >= 16 ? 0xFFFF : (1u << bps) - 1;
    for (size_t i = 0; i < (size_t)W * H; i++) cfa[i] = (uint16_t)(rnd(65536) & mask);
    cfa[0] = (uint16_t)mask; /* the extremes */
    if ((size_t)W * H > 1) cfa[1] = 0;
    db_dng_opts o = DB_DNG_DEFAULTS;
    o.bps = bps;
    o.be = be;
    o.fill_order = fill;
    o.rows_per_strip = rps;
    o.tile_w = tw;
    o.tile_h = th;
    size_t n;
    uint8_t *p = db_dng(cfa, W, H, &o, &n);
    CHECK(p != NULL);
    int ok = p && decode_equals(p, n, cfa, W, H);
    if (!ok)
        fprintf(stderr, "packed DNG %ux%u, %u bits, %s, fill %u, rps %u, tiles %ux%u failed\n", W, H, bps, be ? "MM" : "II",
                fill, rps, tw, th);
    CHECK(ok);
    free(p);
    free(cfa);
}

static void test_dng_packed(void)
{
    static const uint32_t depths[] = {14, 12, 10, 16, 8, 1, 7, 13, 15, 11};
    for (size_t d = 0; d < sizeof depths / sizeof depths[0]; d++)
        for (int be = 0; be < 2; be++) {
            dng_case(37, 13, depths[d], be, 0, 0, 0, 0);    /* one strip                  */
            dng_case(37, 13, depths[d], be, 1, 3, 0, 0);    /* five strips, last partial  */
            dng_case(37, 13, depths[d], be, 2, 4, 0, 0);    /* FillOrder 2                */
            dng_case(37, 13, depths[d], be, 0, 0, 16, 8);   /* 3 x 2 tiles, padded edges  */
        }
    dng_case(8424 / 8, 24, 14, 0, 1, 7, 0, 0); /* a Q2-shaped row width (1053 samples) */
    dng_case(1, 1, 14, 1, 0, 0, 0, 0);
}

/* The bit layout itself, written by hand: 14-bit samples 0x3FFF, 0x0001, 0x2AAA, 0x1555 are
   the 56 bits FF FC 00 1A AA 95 55, most significant bit first. */
static void test_dng_bits_by_hand(void)
{
    uint16_t cfa[4] = {0x3FFF, 0x0001, 0x2AAA, 0x1555};
    db_dng_opts o = DB_DNG_DEFAULTS;
    size_t n;
    uint8_t *p = db_dng(cfa, 4, 1, &o, &n);
    static const uint8_t want[7] = {0xFF, 0xFC, 0x00, 0x1A, 0xAA, 0x95, 0x55};
    int found = 0;
    for (size_t i = 0; p && i + 7 <= n; i++) found |= memcmp(p + i, want, 7) == 0;
    CHECK(found);
    CHECK(p && decode_equals(p, n, cfa, 4, 1));
    free(p);
}

/* ---- ARW2 ---- */

static void test_arw2_curve(void)
{
    okp__raw r;
    memset(&r, 0, sizeof r);
    uint16_t lut[2048];
    /* No tone curve: the identity on the 12-bit index. */
    okp__arw2_build_lut(&r, lut);
    for (uint32_t c = 0; c < 2048; c++) CHECK_EQ_INT(lut[c], 2 * c);
    /* The Sony curve of the v1 bodies. */
    r.has_tone_curve = 1;
    for (int i = 0; i < 4; i++) r.tone_curve[i] = db_sony_knots[i];
    okp__arw2_build_lut(&r, lut);
    int bad = 0;
    for (uint32_t c = 0; c < 2048; c++) bad += lut[c] != db_curve_value(db_sony_knots, c);
    CHECK_EQ_INT(bad, 0);
    CHECK_EQ_INT(lut[256], 512);    /* black level of the A7 bodies    */
    CHECK_EQ_INT(lut[400], 800);    /* black level of the RX100 VII    */
    CHECK_EQ_INT(lut[1000], 2000);  /* first knot                      */
    CHECK_EQ_INT(lut[1300], 3200);  /* 2000 + 2 * (2600 - 2000)        */
    CHECK_EQ_INT(lut[2047], 17204); /* the largest code                */
    for (uint32_t c = 1; c < 2048; c++) CHECK(lut[c] > lut[c - 1]);
    /* Knots out of order or at the ends: no overflow, a deterministic table. */
    static const uint32_t odd[][4] = {{0, 0, 0, 0}, {65535, 65535, 65535, 65535}, {14100, 12900, 10400, 8000},
                                      {4, 4, 16380, 8}};
    for (size_t k = 0; k < sizeof odd / sizeof odd[0]; k++) {
        memcpy(r.tone_curve, odd[k], sizeof odd[k]);
        okp__arw2_build_lut(&r, lut);
        CHECK(lut[2047] <= 65520);
    }
}

/* 16 codes a block can hold: a random min, a max in the band of a random shift, the others on
   the shift grid (some past 0x7FF, which the decoder limits). */
static void random_block(uint16_t codes[16], unsigned *imax, unsigned *imin)
{
    static const int lo[5] = {0, 128, 256, 512, 1024}, hi[5] = {127, 255, 511, 1023, 2047};
    int sh = (int)rnd(5);
    int min = (int)rnd(2048 - (unsigned)lo[sh]);
    int span = lo[sh] + (int)rnd((unsigned)(hi[sh] - lo[sh] + 1));
    if (min + span > 2047) span = 2047 - min;
    while (sh > 0 && span < lo[sh]) sh--; /* min was high: a smaller band */
    int max = min + span;
    *imax = rnd(16);
    do *imin = rnd(16); while (*imin == *imax);
    for (unsigned i = 0; i < 16; i++) {
        int v = min + ((int)rnd(128) << sh);
        codes[i] = (uint16_t)v; /* may exceed 0x7FF: the decoder clamps */
    }
    codes[*imax] = (uint16_t)max;
    codes[*imin] = (uint16_t)min;
}

/* Builds an ARW2 strip of W x H with random blocks and the values a decoder must produce. */
static void arw2_strip(uint32_t W, uint32_t H, const uint16_t *knots, uint8_t *strip, uint16_t *want)
{
    for (size_t i = 0; i < (size_t)W * H; i++) strip[i] = (uint8_t)rnd(256), want[i] = 0;
    for (uint32_t y = 0; y < H; y++)
        for (uint64_t k = 0; 32 * k + 30 < W; k++)
            for (int half = 0; half < 2; half++) {
                uint64_t c0 = 32 * k + (uint64_t)half;
                if (c0 + 30 >= W) break;
                uint16_t codes[16];
                unsigned imax, imin;
                random_block(codes, &imax, &imin);
                db_arw2_block(strip + (size_t)y * W + 32 * k + 16 * (uint64_t)half, codes, imax, imin);
                for (unsigned i = 0; i < 16; i++) {
                    uint32_t c = codes[i] > 0x7FF ? 0x7FF : codes[i];
                    want[(size_t)y * W + c0 + 2 * i] = (uint16_t)(knots ? db_curve_value(knots, c) : 2 * c);
                }
            }
}

static void arw2_case(uint32_t W, uint32_t H, const uint16_t *knots, uint32_t rps)
{
    uint8_t *strip = malloc((size_t)W * H);
    uint16_t *want = malloc(sizeof *want * W * H);
    arw2_strip(W, H, knots, strip, want);
    size_t n;
    uint8_t *p = db_arw(strip, W, H, knots, rps, &n);
    int ok = p && decode_equals(p, n, want, W, H);
    if (!ok) fprintf(stderr, "ARW2 %ux%u, rps %u failed\n", W, H, rps);
    CHECK(ok);
    free(p);
    free(strip);
    free(want);
}

static void test_arw2(void)
{
    arw2_case(96, 6, db_sony_knots, 0);    /* three whole block pairs per row               */
    arw2_case(95, 5, db_sony_knots, 2);    /* last pair has only its even block; 3 strips   */
    arw2_case(94, 3, db_sony_knots, 0);    /* last pair has no block: 30 columns of 0       */
    arw2_case(20, 4, db_sony_knots, 0);    /* narrower than a block: all 0                   */
    arw2_case(7040 / 10 + 4, 9, NULL, 4);  /* no tone curve; a width that is not k * 32     */
    arw2_case(256, 33, db_sony_knots, 11); /* rows across strip and piece boundaries        */
}

/* A block written by hand: max 1000 at index 3, min 900 at index 12, so sh = 0; delta k is k. */
static void test_arw2_block_by_hand(void)
{
    uint8_t blk[32];
    uint16_t codes[16];
    for (unsigned i = 0, k = 0; i < 16; i++)
        if (i != 3 && i != 12) codes[i] = (uint16_t)(900 + k++);
    codes[3] = 1000;
    codes[12] = 900;
    db_arw2_block(blk, codes, 3, 12);
    /* header: 1000 | 900 << 11 | 3 << 22 | 12 << 26 = 0x30DC23E8; then the deltas 0, 1, 2, 3
       at bits 30, 37, 44, 51 */
    CHECK_EQ_INT(blk[0], 0xE8);
    CHECK_EQ_INT(blk[1], 0x23);
    CHECK_EQ_INT(blk[2], 0xDC);
    CHECK_EQ_INT(blk[3], 0x30);
    CHECK_EQ_INT(blk[4], 0x20); /* bit 37: delta 1        */
    CHECK_EQ_INT(blk[5], 0x20); /* bit 45: delta 2        */
    CHECK_EQ_INT(blk[6], 0x18); /* bits 51, 52: delta 3   */
    memcpy(blk + 16, blk, 16);
    uint16_t want[32];
    for (unsigned i = 0; i < 16; i++) want[2 * i] = want[2 * i + 1] = db_curve_value(db_sony_knots, codes[i]);
    size_t n;
    uint8_t *p = db_arw(blk, 32, 1, db_sony_knots, 0, &n);
    CHECK(p && decode_equals(p, n, want, 32, 1));
    free(p);
}

/* Damaged blocks: equal indexes (fifteen deltas, the last from the byte after the block, 0 at
   the end of the row) and min above max (shift 0). */
static void test_arw2_damaged_blocks(void)
{
    uint8_t strip[64];
    for (int i = 0; i < 64; i++) strip[i] = (uint8_t)(0x5A + 37 * i);
    /* block 0 (cols 0, 2, ..): imax = imin = 5, max 700, min 650 */
    uint64_t h = 700 | (uint64_t)650 << 11 | (uint64_t)5 << 22 | (uint64_t)5 << 26;
    for (int i = 0; i < 4; i++) strip[i] = (uint8_t)(h >> (8 * i));
    strip[3] = (uint8_t)((strip[3] & 0xC0) | (h >> 24 & 0x3F));
    /* block 3 (cols 33, 35, ..; last in the row): imax = imin = 0, and block 2 has min > max */
    uint64_t h3 = 100 | (uint64_t)90 << 11;
    for (int i = 0; i < 3; i++) strip[48 + i] = (uint8_t)(h3 >> (8 * i));
    strip[51] &= 0xC0;
    uint64_t h2 = 10 | (uint64_t)2000 << 11 | (uint64_t)1 << 22 | (uint64_t)2 << 26;
    for (int i = 0; i < 3; i++) strip[32 + i] = (uint8_t)(h2 >> (8 * i));
    strip[35] = (uint8_t)((strip[35] & 0xC0) | (h2 >> 24 & 0x3F));

    /* Reference: read the row as one little-endian bit string. */
    uint16_t want[64];
    memset(want, 0, sizeof want);
    for (int b = 0; b < 4; b++) {
        const uint8_t *q = strip + 16 * b;
        uint32_t v = (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
        int max = (int)(v & 0x7FF), min = (int)(v >> 11 & 0x7FF), imax = (int)(v >> 22 & 15), imin = (int)(v >> 26 & 15);
        int sh = 0;
        while (sh < 4 && (0x80 << sh) <= max - min) sh++;
        int pos = 30;
        int col0 = 32 * (b / 2) + (b & 1);
        for (int i = 0; i < 16; i++) {
            int c;
            if (i == imax) c = max;
            else if (i == imin) c = min;
            else {
                int d = 0;
                for (int k = 0; k < 7; k++) {
                    int bit = 16 * b * 8 + pos + k; /* bit index in the row */
                    int byte = bit >> 3;
                    if (byte < 64 && (strip[byte] >> (bit & 7) & 1)) d |= 1 << k;
                }
                c = (d << sh) + min;
                if (c > 0x7FF) c = 0x7FF;
                pos += 7;
            }
            want[col0 + 2 * i] = (uint16_t)db_curve_value(db_sony_knots, (uint32_t)c);
        }
    }
    size_t n;
    uint8_t *p = db_arw(strip, 64, 1, db_sony_knots, 0, &n);
    CHECK(p && decode_equals(p, n, want, 64, 1));
    free(p);
}

/* ---- errors ---- */

static int decode_status(const uint8_t *p, size_t n, int *open_rc)
{
    okp_image *img = NULL;
    okp_err err;
    *open_rc = okp_open_mem(ctx, p, n, &img, &err);
    if (*open_rc != OKP_OK) return -1;
    okp__cfa c;
    int rc = okp__decode_cfa(img, NULL, &c, &err);
    if (rc == OKP_OK) okp__cfa_free(&c);
    else CHECK(c.px == NULL && err.status == rc && err.msg[0]);
    int rc2 = okp__decode_check(okp__image_container(img), &err);
    CHECK_EQ_INT(rc2, rc);
    uint16_t px[4];
    int rc3 = okp__decode_region(okp__image_container(img), 0, 0, 2, 2, px, 2, 1, NULL, &err);
    CHECK_EQ_INT(rc3, rc);
    okp_close(img);
    return rc;
}

static void test_errors(void)
{
    uint16_t cfa[64 * 8];
    for (int i = 0; i < 64 * 8; i++) cfa[i] = (uint16_t)(i * 31 & 0x3FFF);
    db_dng_opts o = DB_DNG_DEFAULTS;
    size_t n;
    int orc;
    uint8_t *p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_OK);

    /* Cut inside the pixel data: the file opens (A1 flags it) and every decode is TRUNCATED. */
    for (size_t cut = n - 1; cut > n - 64 * 8 * 14 / 8; cut -= 97) {
        CHECK_EQ_INT(decode_status(p, cut, &orc), OKP_E_TRUNCATED);
        CHECK_EQ_INT(orc, OKP_OK);
    }
    free(p);

    /* A strip byte count smaller than its rows: FORMAT. Larger is fine. */
    o.len_adjust = -1;
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);
    o.len_adjust = 0;
    o.rows_per_strip = 3;
    o.len_adjust = -2;
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);
    o = (db_dng_opts)DB_DNG_DEFAULTS;
    o.tile_w = 32;
    o.tile_h = 16;
    o.len_adjust = -1;
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);

    /* Formats this package does not decode. */
    o = (db_dng_opts)DB_DNG_DEFAULTS;
    o.compression = 7; /* lossless JPEG DNG (read since WP-A2b): packed bytes are no JPEG stream */
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);
    o = (db_dng_opts)DB_DNG_DEFAULTS;
    o.photometric = 34892; /* LinearRaw */
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_UNSUPPORTED);
    free(p);
    o = (db_dng_opts)DB_DNG_DEFAULTS;
    o.bps = 20;
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_UNSUPPORTED);
    free(p);
    o = (db_dng_opts)DB_DNG_DEFAULTS;
    o.fill_order = 3;
    p = db_dng(cfa, 64, 8, &o, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);

    uint8_t strip[64 * 8];
    memset(strip, 0x11, sizeof strip);
    p = db_arw(strip, 64, 8, db_sony_knots, 0, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_OK);
    CHECK_EQ_INT(decode_status(p, n - 100, &orc), OKP_E_TRUNCATED);
    free(p);
    p = db_arw_ex(strip, 64, 8, db_sony_knots, 3, -1, 2, &n);
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);
    p = db_arw_ex(strip, 32, 8, db_sony_knots, 0, 0, 0, &n); /* uncompressed (WP-A2b): 1 byte per pixel is too short */
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_FORMAT);
    free(p);
    p = db_arw_ex(strip, 32, 8, db_sony_knots, 0, 0, 4, &n); /* lossless type with Compression 32767: not read */
    CHECK_EQ_INT(decode_status(p, n, &orc), OKP_E_UNSUPPORTED);
    free(p);
}

static void test_api_errors(void)
{
    okp_err err;
    okp__cfa c;
    okp_image *syn = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 64, &syn, &err), OKP_OK);
    CHECK_EQ_INT(okp__decode_cfa(syn, NULL, &c, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_cfa(NULL, NULL, &c, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_cfa(syn, NULL, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_check(NULL, &err), OKP_E_INVALID);
    okp_close(syn);
    okp__cfa_free(NULL);

    uint16_t cfa[64 * 8] = {0};
    db_dng_opts o = DB_DNG_DEFAULTS;
    size_t n;
    uint8_t *p = db_dng(cfa, 64, 8, &o, &n);
    okp_image *img = open_mem(p, n);
    const okp__container *ct = okp__image_container(img);
    uint16_t buf[64 * 8];
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 65, 1, buf, 65, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 60, 0, 5, 1, buf, 5, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 7, 1, 2, buf, 1, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 0, 1, buf, 1, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 4, 1, buf, 3, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 4, 1, NULL, 4, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(NULL, 0, 0, 4, 1, buf, 4, 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 64, 8, buf, 64, 3, NULL, &err), OKP_OK);
    CHECK_EQ_INT(err.status, OKP_OK);
    okp_cancel *cancel = okp_cancel_new();
    okp_cancel_request(cancel);
    CHECK_EQ_INT(okp__decode_region(ct, 0, 0, 64, 8, buf, 64, 3, cancel, &err), OKP_E_CANCELLED);
    CHECK_EQ_INT(okp__decode_cfa(img, cancel, &c, &err), OKP_E_CANCELLED);
    CHECK(c.px == NULL);
    okp_cancel_free(cancel);
    okp_close(img);
    free(p);
}

/* ---- the row split ---- */

typedef struct cover {
    atomic_int hits[1000];
    uint32_t   fail_at;
} cover;

static int cover_fn(void *arg, uint32_t b, uint32_t e)
{
    cover *c = arg;
    for (uint32_t i = b; i < e; i++) {
        if (i == c->fail_at) return OKP_E_FORMAT;
        atomic_fetch_add(&c->hits[i], 1);
    }
    return OKP_OK;
}

static void test_parallel(void)
{
    static const uint32_t ns[] = {1, 7, 32, 999, 1000};
    static const uint32_t grains[] = {0, 1, 5, 32, 2000};
    static const uint32_t threads[] = {0, 1, 3, 24, 200};
    for (size_t a = 0; a < 5; a++)
        for (size_t g = 0; g < 5; g++)
            for (size_t t = 0; t < 5; t++) {
                static cover c;
                for (int i = 0; i < 1000; i++) atomic_init(&c.hits[i], 0);
                c.fail_at = UINT32_MAX;
                CHECK_EQ_INT(okp__parallel_ranges(ns[a], grains[g], threads[t], cover_fn, &c, NULL), OKP_OK);
                int bad = 0;
                for (uint32_t i = 0; i < 1000; i++) bad += atomic_load(&c.hits[i]) != (i < ns[a] ? 1 : 0);
                CHECK_EQ_INT(bad, 0);
            }
    static cover c;
    c.fail_at = 500;
    CHECK_EQ_INT(okp__parallel_ranges(1000, 10, 8, cover_fn, &c, NULL), OKP_E_FORMAT);
    CHECK_EQ_INT(okp__parallel_ranges(0, 10, 8, cover_fn, &c, NULL), OKP_OK);
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    if (!ctx) return 1;
    RUN(test_capability);
    RUN(test_dng_packed);
    RUN(test_dng_bits_by_hand);
    RUN(test_arw2_curve);
    RUN(test_arw2);
    RUN(test_arw2_block_by_hand);
    RUN(test_arw2_damaged_blocks);
    RUN(test_errors);
    RUN(test_api_errors);
    RUN(test_parallel);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
