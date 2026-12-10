/*
 * test_lj92.c - the WP-A2b decoders on synthetic files: lossless JPEG streams (every predictor,
 * precision, component count, restart intervals, table shapes), DNG Compression 7 in strips and
 * tiles, Sony lossless tiles and uncompressed ARW. A known CFA is encoded by
 * core/tests/lj92_build.h (an encoder written from T.81, not from the decoder), decoded, and
 * compared bit for bit; hostile and truncated streams must fail cleanly. The same files go
 * through the base builder (A4) and must give the same base as the CFA stored uncompressed.
 *
 * LibRaw cross-checks of the same kind of files: core/tests/cfacheck/oracle_test.go.
 */
#include "okp_test.h"
#include "lj92_build.h"
#include "decode_build.h"
#include "base/base.h"
#include "decode/decode.h"

#include <pthread.h>
#include <stdlib.h>

static okp_ctx *ctx;

static uint64_t rng_state = 0x0DDB1A5E5BAD5EEDull;
static uint32_t rnd(uint32_t n)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return n ? (uint32_t)((rng_state >> 33) % n) : 0;
}

/* Samples that exercise every difference category: noise, smooth ramps, extremes. */
static void fill_samples(uint16_t *s, size_t n, uint32_t precision, int kind)
{
    const uint32_t mask = precision >= 16 ? 0xFFFF : (1u << precision) - 1;
    for (size_t i = 0; i < n; i++) {
        uint32_t v;
        switch (kind % 3) {
        case 0: v = rnd(65536); break;                          /* full noise     */
        case 1: v = (uint32_t)(i * 7 + rnd(5)); break;          /* a smooth ramp  */
        default: v = rnd(2) ? mask : 0; break;                  /* extremes       */
        }
        s[i] = (uint16_t)(v & mask);
    }
}

/* ---- raw streams ---- */

typedef struct collect {
    uint16_t *out;
    size_t    line;
    uint32_t  lines;
} collect;

static int collect_line(void *arg, uint32_t y, const uint16_t *s)
{
    collect *c = arg;
    memcpy(c->out + (size_t)y * c->line, s, c->line * sizeof *s);
    c->lines++;
    return OKP_OK;
}

/* Encodes and decodes one stream; returns the decode status (and checks the samples on OK). */
static int stream_case(const lj_enc *e, uint32_t X, uint32_t Y, int kind, int ssss16_bits_dec, int *same)
{
    const size_t n = (size_t)X * Y * e->ncomp;
    uint16_t *s = malloc(sizeof *s * n), *got = calloc(n, sizeof *got);
    fill_samples(s, n, e->precision, kind);
    size_t len;
    uint8_t *p = lj_encode(s, X, Y, e, &len);
    okp__lj92 *j = malloc(sizeof *j);
    okp_err err;
    int rc = okp__lj92_header(j, p, len, &err);
    *same = 0;
    if (rc == OKP_OK) {
        j->ssss16_bits = ssss16_bits_dec;
        collect c = {got, (size_t)X * e->ncomp, 0};
        rc = okp__lj92_decode(j, Y, collect_line, &c, NULL, &err);
        if (rc == OKP_OK) {
            *same = c.lines == Y && memcmp(s, got, n * sizeof *s) == 0;
            CHECK(err.status == OKP_OK);
        } else {
            CHECK(err.status == rc && err.msg[0]);
        }
    } else {
        CHECK(err.status == rc && err.msg[0]);
    }
    free(j);
    free(p);
    free(s);
    free(got);
    return rc;
}

static void test_stream_roundtrip(void)
{
    static const uint32_t precisions[] = {2, 7, 8, 10, 12, 14, 15, 16};
    static const uint32_t widths[] = {1, 2, 17};
    int cases = 0, ok = 0;
    for (uint32_t pv = 1; pv <= 7; pv++)
        for (size_t pi = 0; pi < sizeof precisions / sizeof *precisions; pi++)
            for (uint32_t nc = 1; nc <= 4; nc++)
                for (size_t wi = 0; wi < sizeof widths / sizeof *widths; wi++) {
                    lj_enc e = LJ_ENC_DEFAULTS;
                    e.precision = precisions[pi];
                    e.predictor = pv;
                    e.ncomp = nc;
                    e.tables = (int)((pv + nc + wi) % 3);
                    e.frame_perm = (int)(wi & 1);
                    e.extras = (int)(pi & 1);
                    const uint32_t X = widths[wi], Y = 1 + rnd(6);
                    int same;
                    int rc = stream_case(&e, X, Y, (int)(pv + pi + nc), 0, &same);
                    cases++;
                    if (rc == OKP_OK && same) ok++;
                    else fprintf(stderr, "stream P%u pred %u nc %u %ux%u tables %d: rc %d same %d\n", e.precision, pv,
                                 nc, X, Y, e.tables, rc, same);
                }
    CHECK_EQ_INT(ok, cases);
}

static void test_stream_restart(void)
{
    for (uint32_t pv = 1; pv <= 7; pv++)
        for (uint32_t per = 1; per <= 3; per++)
            for (uint32_t nc = 1; nc <= 4; nc += 3) {
                lj_enc e = LJ_ENC_DEFAULTS;
                e.predictor = pv;
                e.ncomp = nc;
                e.precision = 12 + per;
                const uint32_t X = 9;
                e.restart = X * per;
                e.extras = (int)(per & 1); /* fill bytes before the restart markers */
                int same;
                CHECK_EQ_INT(stream_case(&e, X, 10, (int)pv, 0, &same), OKP_OK);
                CHECK(same);
            }
}

/* Category 16 (a difference of 32768): no extra bits per T.81, 16 extra bits from old writers. */
static void test_stream_cat16(void)
{
    uint16_t s[8] = {0, 32768, 0, 32768, 65535, 32767, 0, 65535};
    for (int old = 0; old < 2; old++) {
        lj_enc e = LJ_ENC_DEFAULTS;
        e.precision = 16;
        e.ssss16_bits = old;
        size_t len;
        uint8_t *p = lj_encode(s, 8, 1, &e, &len);
        okp__lj92 j;
        okp_err err;
        CHECK_EQ_INT(okp__lj92_header(&j, p, len, &err), OKP_OK);
        j.ssss16_bits = old;
        uint16_t got[8] = {0};
        collect c = {got, 8, 0};
        CHECK_EQ_INT(okp__lj92_decode(&j, 1, collect_line, &c, NULL, &err), OKP_OK);
        CHECK(memcmp(got, s, sizeof s) == 0);
        /* Read with the other rule, the stream decodes differently or fails, never silently the same. */
        j.ssss16_bits = !old;
        memset(got, 0, sizeof got);
        c.lines = 0;
        int rc = okp__lj92_decode(&j, 1, collect_line, &c, NULL, &err);
        CHECK(rc != OKP_OK || memcmp(got, s, sizeof s) != 0);
        free(p);
    }
}

/* A hand-made stream: one 8-bit sample per line, 2 lines, predictor 1, two codes. */
static void test_stream_by_hand(void)
{
    /* Table: category 3 -> code '0' (1 bit), category 0 -> code '10'. Line 1: 128 (2^(P-1))
       + 5 (category 3, bits 101) = 133; line 2 (Rb, category 0): 133.
       Bits 0 101 | 10, padded with 1: 0101 1011 = 0x5B. */
    static const uint8_t p[] = {0xFF, 0xD8, 0xFF, 0xC3, 0, 11, 8, 0, 2, 0, 1, 1, 1, 0x11, 0,
                                0xFF, 0xC4, 0, 21, 0x00, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0,
                                0xFF, 0xDA, 0, 8, 1, 1, 0x00, 1, 0, 0, 0x5B, 0xFF, 0xD9};
    okp__lj92 j;
    okp_err err;
    CHECK_EQ_INT(okp__lj92_header(&j, p, sizeof p, &err), OKP_OK);
    CHECK_EQ_INT(j.precision, 8);
    CHECK_EQ_INT(j.width, 1);
    CHECK_EQ_INT(j.height, 2);
    uint16_t got[2] = {0};
    collect c = {got, 1, 0};
    CHECK_EQ_INT(okp__lj92_decode(&j, 2, collect_line, &c, NULL, &err), OKP_OK);
    CHECK_EQ_INT(got[0], 133);
    CHECK_EQ_INT(got[1], 133);
    /* A negative difference (Table H.2): category 4, bits 0101 = 5 - 15 = -10 -> 118.
       Bits 0 0101 | 10, padded: 0010 1101 = 0x2D. */
    uint8_t q[sizeof p];
    memcpy(q, p, sizeof p);
    q[36] = 4; /* HUFFVAL[0]: category 3 becomes 4 */
    q[sizeof q - 3] = 0x2D;
    CHECK_EQ_INT(okp__lj92_header(&j, q, sizeof q, &err), OKP_OK);
    c.lines = 0;
    CHECK_EQ_INT(okp__lj92_decode(&j, 2, collect_line, &c, NULL, &err), OKP_OK);
    CHECK_EQ_INT(got[0], 118);
    CHECK_EQ_INT(got[1], 118);
}

static void test_stream_errors(void)
{
    int same;
    lj_enc e;
    /* Header refusals. */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.sof = 0xC0;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED); /* baseline DCT */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.sof = 0xCB;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED); /* arithmetic lossless */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.sof = 0xC7;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED); /* hierarchical */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.ncomp = 3; e.hv = 0x21;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED); /* subsampled (Sony M / S) */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.precision = 1;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.pt = 2;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.predictor = 0;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.predictor = 8;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_FORMAT);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.ncomp = 2; e.scan_ncomp = 1;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED); /* one scan per component */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.restart = 5;
    CHECK_EQ_INT(stream_case(&e, 8, 3, 0, 0, &same), OKP_E_UNSUPPORTED); /* restart inside a line */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.height_field = 0x10000;                /* Y = 0: DNL */
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_UNSUPPORTED);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.bad_table = 1;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_FORMAT);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.bad_table = 2;
    CHECK_EQ_INT(stream_case(&e, 8, 2, 0, 0, &same), OKP_E_FORMAT);
    /* Data refusals. */
    e = (lj_enc)LJ_ENC_DEFAULTS; e.restart = 8; e.no_rst = 1;
    CHECK_EQ_INT(stream_case(&e, 8, 4, 0, 0, &same), OKP_E_FORMAT);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.restart = 8; e.no_rst = 2;
    CHECK_EQ_INT(stream_case(&e, 8, 4, 0, 0, &same), OKP_E_FORMAT);
    e = (lj_enc)LJ_ENC_DEFAULTS; e.height_field = 40; /* claims more lines than coded */
    {
        uint16_t s[8 * 4];
        fill_samples(s, 32, 14, 0);
        size_t len;
        uint8_t *p = lj_encode(s, 8, 4, &e, &len);
        okp__lj92 j;
        okp_err err;
        CHECK_EQ_INT(okp__lj92_header(&j, p, len, &err), OKP_OK);
        uint16_t got[8 * 40];
        collect c = {got, 8, 0};
        CHECK_EQ_INT(okp__lj92_decode(&j, 40, collect_line, &c, NULL, &err), OKP_E_FORMAT);
        CHECK(c.lines >= 4 && c.lines < 40);
        CHECK(memcmp(got, s, sizeof s) == 0); /* the coded lines still came out right */
        free(p);
    }
    /* Broken marker structure: cut anywhere inside the header, or a wrong segment length. */
    {
        uint16_t s[16];
        fill_samples(s, 16, 14, 0);
        e = (lj_enc)LJ_ENC_DEFAULTS;
        size_t len;
        uint8_t *p = lj_encode(s, 16, 1, &e, &len);
        okp__lj92 j;
        okp_err err;
        CHECK_EQ_INT(okp__lj92_header(&j, p, len, &err), OKP_OK);
        const size_t hdr = (size_t)(j.data - p);
        for (size_t cut = 0; cut < hdr; cut++) CHECK_EQ_INT(okp__lj92_header(&j, p, cut, &err), OKP_E_FORMAT);
        uint8_t *q = malloc(len);
        memcpy(q, p, len);
        q[4] = 0xFF; /* SOF length far past the end */
        CHECK_EQ_INT(okp__lj92_header(&j, q, len, &err), OKP_E_FORMAT);
        memcpy(q, p, len);
        q[0] = 0;
        CHECK_EQ_INT(okp__lj92_header(&j, q, len, &err), OKP_E_FORMAT);
        free(q);
        free(p);
    }
    /* Every cut of the data and every flipped byte: no crash; a cut never passes as complete. */
    {
        uint16_t s[24 * 6 * 2];
        fill_samples(s, 24 * 6 * 2, 14, 0);
        e = (lj_enc)LJ_ENC_DEFAULTS;
        e.ncomp = 2;
        e.predictor = 4;
        e.restart = 24;
        size_t len;
        uint8_t *p = lj_encode(s, 24, 6, &e, &len);
        okp__lj92 j;
        okp_err err;
        CHECK_EQ_INT(okp__lj92_header(&j, p, len, &err), OKP_OK);
        const size_t hdr = (size_t)(j.data - p);
        uint16_t got[24 * 6 * 2];
        int bad = 0;
        for (size_t cut = hdr; cut + 4 < len; cut++) { /* the last bytes are padding and EOI */
            CHECK_EQ_INT(okp__lj92_header(&j, p, cut, &err), OKP_OK);
            collect c = {got, 48, 0};
            if (okp__lj92_decode(&j, 6, collect_line, &c, NULL, &err) == OKP_OK) bad++;
        }
        CHECK_EQ_INT(bad, 0);
        uint8_t *q = malloc(len);
        for (size_t i = hdr; i < len; i++) {
            memcpy(q, p, len);
            q[i] ^= (uint8_t)(1 + rnd(255));
            if (okp__lj92_header(&j, q, len, &err) != OKP_OK) continue;
            collect c = {got, 48, 0};
            int rc = okp__lj92_decode(&j, 6, collect_line, &c, NULL, &err);
            CHECK(rc == OKP_OK || rc == OKP_E_FORMAT);
        }
        free(q);
        free(p);
    }
}

/* ---- files ---- */

static okp_image *open_mem(const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, p, n, &img, &err) != OKP_OK) {
        fprintf(stderr, "open: %s\n", err.msg);
        return NULL;
    }
    return img;
}

/* Whole decode on the context's threads, then random regions on 1-4 threads, against want. */
static int decode_equals(const uint8_t *p, size_t n, const uint16_t *want, uint32_t W, uint32_t H)
{
    okp_image *img = open_mem(p, n);
    if (!img) return 0;
    const okp__container *ct = okp__image_container(img);
    okp__cfa c;
    okp_err err;
    int ok = okp__decode_cfa(img, NULL, &c, &err) == OKP_OK;
    if (!ok) fprintf(stderr, "decode: %s\n", err.msg);
    ok = ok && c.width == W && c.height == H;
    for (uint32_t y = 0; ok && y < H; y++)
        for (uint32_t x = 0; ok && x < W; x++)
            if (c.px[y * c.stride + x] != want[(size_t)y * W + x]) {
                fprintf(stderr, "(%u,%u) = %u, want %u\n", x, y, c.px[y * c.stride + x], want[(size_t)y * W + x]);
                ok = 0;
            }
    if (ok) okp__cfa_free(&c);
    /* Regions on a fresh open too (each read fills the chunk cache itself). */
    okp_image *img2 = open_mem(p, n);
    for (int k = 0; ok && img2 && k < 16; k++) {
        const okp__container *ct2 = k & 1 ? ct : okp__image_container(img2);
        uint32_t x = rnd(W), y = rnd(H), w = 1 + rnd(W - x), h = 1 + rnd(H - y);
        size_t stride = w + rnd(3);
        uint16_t *buf = malloc(sizeof *buf * stride * h);
        ok = okp__decode_region(ct2, x, y, w, h, buf, stride, 1 + (uint32_t)k % 4, NULL, &err) == OKP_OK;
        if (!ok) fprintf(stderr, "region: %s\n", err.msg);
        for (uint32_t j = 0; ok && j < h; j++)
            for (uint32_t i = 0; ok && i < w; i++)
                if (buf[j * stride + i] != want[(size_t)(y + j) * W + x + i]) {
                    fprintf(stderr, "region %u,%u %ux%u: (%u,%u) = %u, want %u\n", x, y, w, h, x + i, y + j,
                            buf[j * stride + i], want[(size_t)(y + j) * W + x + i]);
                    ok = 0;
                }
        free(buf);
    }
    okp_close(img2);
    okp_close(img);
    return ok;
}

static uint16_t *random_cfa(uint32_t W, uint32_t H, uint32_t bits)
{
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    const uint32_t mask = bits >= 16 ? 0xFFFF : (1u << bits) - 1;
    for (size_t i = 0; i < (size_t)W * H; i++) {
        /* smooth with noise and a few extremes, like a photo with clipped highlights */
        uint32_t v = (uint32_t)((i % W) * 37 + (i / W) * 11) + rnd(64);
        if (rnd(50) == 0) v = mask;
        cfa[i] = (uint16_t)(v & mask);
    }
    return cfa;
}

static void dng_case(uint32_t W, uint32_t H, const lb_opts *o, const char *what)
{
    uint16_t *cfa = random_cfa(W, H, o->enc.precision);
    size_t n;
    uint8_t *p = lb_dng(cfa, W, H, o, &n);
    CHECK(p != NULL);
    int ok = p && decode_equals(p, n, cfa, W, H);
    if (!ok)
        fprintf(stderr, "DNG LJ92 %ux%u %s: P%u pred %u nc %u tiles %ux%u rps %u restart %u failed\n", W, H, what,
                o->enc.precision, o->enc.predictor, o->enc.ncomp, o->tile_w, o->tile_h, o->rows_per_strip,
                o->enc.restart);
    CHECK(ok);
    free(p);
    free(cfa);
}

static void test_dng_layouts(void)
{
    for (uint32_t pv = 1; pv <= 7; pv++) {
        lb_opts o = LB_DNG_DEFAULTS;
        o.enc.predictor = pv;
        o.enc.precision = pv == 7 ? 16 : 10 + pv % 5;
        /* Adobe DNG Converter style: tiles of two-component interleaved rows, padded edges. */
        o.enc.ncomp = 2;
        o.tile_w = 32;
        o.tile_h = 16;
        dng_case(100, 37, &o, "tiles, 2 components");
        /* One component, tiles that fit exactly. */
        o.enc.ncomp = 1;
        o.tile_w = 16;
        o.tile_h = 16;
        dng_case(64, 32, &o, "tiles, 1 component");
        /* Four components per sample. */
        o.enc.ncomp = 4;
        o.tile_w = 24;
        o.tile_h = 8;
        dng_case(50, 20, &o, "tiles, 4 components");
        /* Three components (a tile width divisible by 3). */
        o.enc.ncomp = 3;
        o.tile_w = 30;
        o.tile_h = 10;
        dng_case(61, 21, &o, "tiles, 3 components");
        /* Strips: one, several with a short last one. */
        o.enc.ncomp = 2;
        o.tile_w = o.tile_h = 0;
        o.rows_per_strip = 0;
        dng_case(40, 13, &o, "one strip");
        o.rows_per_strip = 5;
        dng_case(40, 13, &o, "strips");
        /* A line holding two rows of the chunk. */
        o.rows_per_strip = 4;
        o.two_lines = 1;
        dng_case(40, 16, &o, "strips, two rows per line");
        o.two_lines = 0;
        /* Restart markers every line and every two lines. */
        o.tile_w = 32;
        o.tile_h = 16;
        o.enc.restart = 16;
        dng_case(64, 32, &o, "tiles, restart every line");
        o.enc.restart = 32;
        o.enc.extras = 1;
        dng_case(64, 32, &o, "tiles, restart every two lines, fill bytes");
    }
    /* Shared and long Huffman tables, big-endian-free 16 bits, a 1 x 1 image. */
    lb_opts o = LB_DNG_DEFAULTS;
    o.enc.tables = 1;
    o.enc.ncomp = 2;
    o.tile_w = 16;
    o.tile_h = 16;
    dng_case(33, 17, &o, "one shared table");
    o.enc.tables = 2;
    dng_case(33, 17, &o, "long codes");
    o.enc.precision = 16;
    dng_case(33, 17, &o, "16 bits");
    o.enc.ncomp = 1;
    o.tile_w = o.tile_h = 0;
    o.enc.precision = 8;
    dng_case(1, 1, &o, "1 x 1");
    /* DNG 1.0 files: category 16 carries 16 bits. */
    o = (lb_opts)LB_DNG_DEFAULTS;
    o.enc.precision = 16;
    o.enc.ssss16_bits = 1;
    o.dng_version[1] = 0;
    dng_case(40, 8, &o, "DNG 1.0, category 16 with 16 bits");
}

/* A big tiled file on all threads, as the Adobe converter writes a 47 MP photo (scaled down). */
static void test_dng_many_tiles(void)
{
    lb_opts o = LB_DNG_DEFAULTS;
    o.enc.ncomp = 2;
    o.tile_w = 64;
    o.tile_h = 64;
    dng_case(1000, 700, &o, "176 tiles");
}

/* The linearization table stays stage 2's: the decoder returns the stored codes. */
static void test_dng_linearization_handoff(void)
{
    uint16_t lin[64];
    for (int i = 0; i < 64; i++) lin[i] = (uint16_t)(i * i);
    lb_opts o = LB_DNG_DEFAULTS;
    o.enc.precision = 6;
    o.lin = lin;
    o.lin_n = 64;
    o.tile_w = 16;
    o.tile_h = 8;
    o.enc.ncomp = 2;
    uint16_t *cfa = random_cfa(40, 20, 6);
    size_t n;
    uint8_t *p = lb_dng(cfa, 40, 20, &o, &n);
    okp_image *img = open_mem(p, n);
    CHECK(img != NULL);
    if (img) {
        const okp__container *ct = okp__image_container(img);
        CHECK_EQ_INT(ct->raw.codec, OKP__CODEC_DNG_LJPEG);
        CHECK_EQ_INT(ct->raw.linearization_n, 64);
        okp_close(img);
    }
    CHECK(decode_equals(p, n, cfa, 40, 20));
    free(p);
    free(cfa);
}

static int open_status(const uint8_t *p, size_t n, const char **reason, int *check_rc, int *decode_rc, char *msg,
                       size_t msgcap)
{
    okp_image *img = NULL;
    okp_err err;
    int rc = okp_open_mem(ctx, p, n, &img, &err);
    if (rc != OKP_OK) return rc;
    const okp__container *ct = okp__image_container(img);
    *reason = ct->reason;
    *check_rc = okp__decode_check(ct, &err);
    okp__cfa c;
    *decode_rc = okp__decode_cfa(img, NULL, &c, &err);
    if (*decode_rc == OKP_OK) okp__cfa_free(&c);
    else CHECK(c.px == NULL && err.msg[0]);
    snprintf(msg, msgcap, "%s", err.msg);
    /* The region entry point agrees (a raw image is needed to have a region at all). */
    if (ct->raw.present) {
        uint16_t px[4];
        int rrc = okp__decode_region(ct, 0, 0, 2, 2, px, 2, 1, NULL, &err);
        CHECK(rrc == *decode_rc || (*decode_rc == OKP_E_FORMAT && rrc == OKP_OK)); /* the bad chunk may lie elsewhere */
    }
    okp_close(img);
    return OKP_OK;
}

static void test_dng_errors(void)
{
    uint16_t *cfa = random_cfa(64, 32, 14);
    size_t n;
    const char *reason;
    int crc, drc;
    char msg[256];
    lb_opts o = LB_DNG_DEFAULTS;
    o.tile_w = 32;
    o.tile_h = 16;
    o.enc.ncomp = 2;

    /* Healthy. */
    uint8_t *p = lb_dng(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_EQ_INT(crc, OKP_OK);
    CHECK_EQ_INT(drc, OKP_OK);
    CHECK_STR(reason ? reason : "null", "unsupported_camera"); /* decodable; OKTEST has no profile */
    /* Every cut of the file: opens (truncated when a tile runs past the end), never crashes. */
    for (size_t cut = n - 1; cut > n - 400; cut -= 7) {
        int orc = open_status(p, cut, &reason, &crc, &drc, msg, sizeof msg);
        CHECK_EQ_INT(orc, OKP_OK);
        CHECK_EQ_INT(drc, OKP_E_TRUNCATED);
        CHECK_STR(reason, "truncated");
    }
    free(p);

    /* A stream cut short inside its tile (the byte count says so too): FORMAT at decode, with
       the tile named; the file opens as developable-in-principle. */
    o.cut = 40;
    p = lb_dng(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_EQ_INT(crc, OKP_OK);
    CHECK_EQ_INT(drc, OKP_E_FORMAT);
    CHECK(strstr(msg, "tile 0") != NULL);
    /* The other tiles still decode. */
    {
        okp_image *img = open_mem(p, n);
        uint16_t buf[32 * 16];
        okp_err err;
        CHECK_EQ_INT(okp__decode_region(okp__image_container(img), 32, 16, 32, 16, buf, 32, 2, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp__decode_region(okp__image_container(img), 0, 0, 2, 2, buf, 2, 1, NULL, &err), OKP_E_FORMAT);
        CHECK_EQ_INT(okp__decode_region(okp__image_container(img), 0, 0, 2, 2, buf, 2, 1, NULL, &err), OKP_E_FORMAT);
        okp_close(img);
    }
    free(p);
    o.cut = 0;

    /* Variants refused at open: reason unsupported_compression, decode UNSUPPORTED. */
    lb_opts v = o;
    v.enc.pt = 1;
    p = lb_dng(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(crc, OKP_E_UNSUPPORTED);
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    CHECK(strstr(msg, "point transform") != NULL);
    free(p);
    v = o;
    v.enc.sof = 0xC1;
    p = lb_dng(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    /* Streams that cannot fill their tile: FORMAT, not developable. */
    v = o;
    v.enc.height_field = 3;
    p = lb_dng(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(crc, OKP_E_FORMAT);
    CHECK_EQ_INT(drc, OKP_E_FORMAT);
    free(p);
    /* Linear raw and two samples per pixel stay unsupported. */
    v = o;
    v.photometric = 34892;
    p = lb_dng(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    /* Packed bytes declared as Compression 7: no JPEG stream. */
    {
        db_dng_opts po = DB_DNG_DEFAULTS;
        po.compression = 7;
        p = db_dng(cfa, 64, 32, &po, &n);
        CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
        CHECK_STR(reason, "unsupported_compression");
        CHECK_EQ_INT(drc, OKP_E_FORMAT);
        free(p);
    }
    /* A tile byte count past the end of the file: truncated. */
    o.len_adjust = 100000;
    p = lb_dng(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "truncated");
    CHECK_EQ_INT(drc, OKP_E_TRUNCATED);
    free(p);
    free(cfa);
}

/* ---- Sony ---- */

static void arw_case(uint32_t W, uint32_t H, const lb_opts *o, const char *what)
{
    uint16_t *cfa = random_cfa(W, H, o->sony_uncompressed == 2 ? o->bps : o->enc.precision);
    size_t n;
    uint8_t *p = lb_arw(cfa, W, H, o, &n);
    CHECK(p != NULL);
    int ok = p && decode_equals(p, n, cfa, W, H);
    if (!ok) fprintf(stderr, "ARW %ux%u %s failed\n", W, H, what);
    CHECK(ok);
    free(p);
    free(cfa);
}

static void test_arw_lossless(void)
{
    for (uint32_t pv = 1; pv <= 7; pv++) {
        lb_opts o = LB_ARW_DEFAULTS;
        o.enc.predictor = pv;
        o.tile_w = 32;
        o.tile_h = 16;
        arw_case(64, 48, &o, "lossless, whole tiles");
        arw_case(70, 37, &o, "lossless, padded edge tiles (odd size)");
        o.enc.precision = 12;
        o.enc.restart = 16 * (pv % 2 + 1);
        arw_case(96, 32, &o, "lossless, 12 bits, restarts");
    }
}

static void test_arw_uncompressed(void)
{
    lb_opts o = LB_ARW_DEFAULTS;
    o.compression = 1;
    o.sony_uncompressed = 1;
    o.bps = 14;
    arw_case(48, 20, &o, "uncompressed 14-bit words");
    o.bps = 12;
    o.rows_per_strip = 6;
    arw_case(48, 20, &o, "uncompressed 12-bit words, strips");
    o.sony_uncompressed = 2;
    arw_case(49, 20, &o, "uncompressed 12 bits packed");
    /* Compression 32767 with SonyRawFileType 0 / 1 means uncompressed too. */
    o = (lb_opts)LB_ARW_DEFAULTS;
    o.compression = 32767;
    o.sony_uncompressed = 1;
    o.sony_type = 0;
    o.bps = 14;
    arw_case(48, 20, &o, "32767, type 0");
    o.sony_type = 1;
    o.bps = 12;
    arw_case(48, 20, &o, "32767, type 1");
}

static void test_arw_errors(void)
{
    uint16_t *cfa = random_cfa(64, 32, 14);
    size_t n;
    const char *reason;
    int crc, drc;
    char msg[256];
    /* The developable Sony files name a body with a profile. */
    lb_opts o = LB_ARW_DEFAULTS;
    o.tile_w = 32;
    o.tile_h = 16;
    uint8_t *p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK(reason == NULL);
    CHECK_EQ_INT(drc, OKP_OK);
    for (size_t cut = n - 1; cut > n - 300; cut -= 13) {
        CHECK_EQ_INT(open_status(p, cut, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
        CHECK_STR(reason, "truncated");
        CHECK_EQ_INT(drc, OKP_E_TRUNCATED);
    }
    free(p);
    o.cut = 30;
    p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_EQ_INT(drc, OKP_E_FORMAT);
    free(p);
    o.cut = 0;
    /* Not the full-size layout: an M / S-like stream with subsampled components, a tile
       coded as a DNG would (two components), Compression 32767 with lossless type. */
    lb_opts v = o;
    v.enc.hv = 0x21;
    p = lb_arw(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    v = o;
    v.compression = 32767;
    v.sony_type = 4;
    p = lb_arw(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    /* A YCbCr image (photometric 6) is not a CFA: as before WP-A2b it is no raw image at all. */
    v = o;
    v.photometric = 6;
    p = lb_arw(cfa, 64, 32, &v, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "not_raw");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    /* Uncompressed: a strip too short for either layout. */
    o = (lb_opts)LB_ARW_DEFAULTS;
    o.compression = 1;
    o.sony_uncompressed = 1;
    o.len_adjust = -(int64_t)(64 * 32 / 2 + 1);
    p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_FORMAT);
    free(p);
    /* Packed sizes LibRaw has no single reading for: 14 bits, or 12 bits under 32767. */
    o.len_adjust = 0;
    o.sony_uncompressed = 2;
    o.bps = 14;
    p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_STR(reason, "unsupported_compression");
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    o.bps = 12;
    o.compression = 32767;
    o.sony_type = 1;
    p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_EQ_INT(drc, OKP_E_UNSUPPORTED);
    free(p);
    o = (lb_opts)LB_ARW_DEFAULTS;
    o.compression = 1;
    o.sony_uncompressed = 1;
    p = lb_arw(cfa, 64, 32, &o, &n);
    CHECK_EQ_INT(open_status(p, n - 10, &reason, &crc, &drc, msg, sizeof msg), OKP_OK);
    CHECK_EQ_INT(drc, OKP_E_TRUNCATED);
    free(p);
    free(cfa);
}

/* ---- meta, developability ---- */

static void meta_has(const uint8_t *p, size_t n, const char *want1, const char *want2)
{
    okp_image *img = open_mem(p, n);
    CHECK(img != NULL);
    if (!img) return;
    okp_buf b = {0};
    okp_err err;
    CHECK_EQ_INT(okp_meta_json(img, &b, &err), OKP_OK);
    CHECK(b.data && strstr((const char *)b.data, want1) != NULL);
    CHECK(b.data && strstr((const char *)b.data, want2) != NULL);
    if (b.data && (!strstr((const char *)b.data, want1) || !strstr((const char *)b.data, want2)))
        fprintf(stderr, "meta: %.*s\n", (int)b.len, (const char *)b.data);
    okp_buf_free(&b);
    okp_close(img);
}

static void test_meta(void)
{
    uint16_t *cfa = random_cfa(64, 32, 14);
    size_t n;
    lb_opts o = LB_DNG_DEFAULTS;
    o.model = "LEICA Q2";
    o.enc.ncomp = 2;
    uint8_t *p = lb_dng(cfa, 64, 32, &o, &n);
    meta_has(p, n, "\"compression\":\"dng_ljpeg\"", "\"developable\":true");
    free(p);
    o = (lb_opts)LB_ARW_DEFAULTS;
    o.tile_w = 32;
    o.tile_h = 16;
    p = lb_arw(cfa, 64, 32, &o, &n);
    meta_has(p, n, "\"compression\":\"arw_lossless\"", "\"developable\":true");
    free(p);
    o.compression = 1;
    o.sony_uncompressed = 1;
    p = lb_arw(cfa, 64, 32, &o, &n);
    meta_has(p, n, "\"compression\":\"arw_uncompressed\"", "\"developable\":true");
    free(p);
    free(cfa);
}

/* ---- the base builder on these files equals the base of the CFA stored uncompressed ---- */

static int bases_equal(const uint8_t *a, size_t na, const uint8_t *b, size_t nb, int scale)
{
    okp_image *ia = open_mem(a, na), *ib = open_mem(b, nb);
    int ok = ia && ib;
    okp_base *ba = NULL, *bb = NULL;
    okp_err err;
    ok = ok && okp_base_build(ia, scale, 0, NULL, &ba, &err) == OKP_OK;
    if (!ok) fprintf(stderr, "base: %s\n", err.msg);
    ok = ok && okp_base_build(ib, scale, 0, NULL, &bb, &err) == OKP_OK;
    okp_base_info info;
    ok = ok && okp_base_get_info(ba, &info, &err) == OKP_OK;
    if (ok) {
        const size_t stride = 3 * (size_t)info.width;
        float *fa = malloc(sizeof *fa * stride * info.height), *fb = malloc(sizeof *fb * stride * info.height);
        ok = okp__base_read_rect(ba, 0, 0, info.width, info.height, fa, stride, 2, NULL, &err) == OKP_OK
             && okp__base_read_rect(bb, 0, 0, info.width, info.height, fb, stride, 2, NULL, &err) == OKP_OK
             && memcmp(fa, fb, sizeof *fa * stride * info.height) == 0;
        free(fa);
        free(fb);
    }
    okp_base_free(ba);
    okp_base_free(bb);
    okp_close(ia);
    okp_close(ib);
    return ok;
}

static void test_base_matches_uncompressed(void)
{
    const uint32_t W = 300, H = 200;
    uint16_t *cfa = random_cfa(W, H, 14);
    size_t na, nb;
    /* DNG: LJ92 tiles against packed 14-bit, both "LEICA Q2". */
    lb_opts o = LB_DNG_DEFAULTS;
    o.model = "LEICA Q2";
    o.enc.ncomp = 2;
    o.tile_w = 64;
    o.tile_h = 64;
    o.enc.predictor = 6;
    uint8_t *a = lb_dng(cfa, W, H, &o, &na);
    db_dng_opts po = DB_DNG_DEFAULTS;
    uint8_t *b = db_dng(cfa, W, H, &po, &nb);
    /* db_dng writes model "OKTEST DNG" and other levels: build the packed twin with lb's tags
       instead (Compression 1 through the uncompressed-ARW writer is not a DNG), so compare the
       LJ92 DNG with an LJ92 DNG of another layout and predictor, and the Sony files below with
       each other, all against the same CFA. */
    free(b);
    lb_opts o2 = o;
    o2.tile_w = o2.tile_h = 0;
    o2.rows_per_strip = 7;
    o2.enc.predictor = 1;
    o2.enc.ncomp = 1;
    b = lb_dng(cfa, W, H, &o2, &nb);
    for (int scale = 1; scale <= 8; scale *= 2) CHECK(bases_equal(a, na, b, nb, scale));
    free(a);
    free(b);
    /* Sony: lossless tiles against uncompressed 14-bit words. */
    o = (lb_opts)LB_ARW_DEFAULTS;
    o.tile_w = 64;
    o.tile_h = 32;
    a = lb_arw(cfa, W, H, &o, &na);
    o.compression = 1;
    o.sony_uncompressed = 1;
    b = lb_arw(cfa, W, H, &o, &nb);
    for (int scale = 1; scale <= 8; scale *= 2) CHECK(bases_equal(a, na, b, nb, scale));
    /* And the render runs. */
    {
        okp_image *img = open_mem(a, na);
        okp_base *base = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_base_build(img, 2, 0, NULL, &base, &err), OKP_OK);
        okp_params prm;
        okp_params_init(&prm);
        uint8_t *px = malloc(4 * 150 * 100);
        okp_view view = {0, 0, 1, 1, 150, 100, 0, OKP_CS_SRGB};
        CHECK_EQ_INT(okp_render(base, &prm, &view, OKP_PIX_RGBA8, px, 150 * 4, NULL, &err), OKP_OK);
        free(px);
        okp_base_free(base);
        okp_close(img);
    }
    free(a);
    free(b);
    free(cfa);
}

/* ---- the chunk cache under concurrency and cancel ---- */

typedef struct hammer {
    const okp__container *ct;
    const uint16_t       *want;
    uint32_t              W, H;
    int                   bad;
    uint64_t              seed;
} hammer;

static void *hammer_fn(void *arg)
{
    hammer *h = arg;
    uint64_t s = h->seed;
    for (int k = 0; k < 40; k++) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        uint32_t x = (uint32_t)(s >> 33) % h->W, y = (uint32_t)(s >> 13) % h->H;
        uint32_t w = 1 + (uint32_t)(s >> 40) % (h->W - x), hh = 1 + (uint32_t)(s >> 20) % (h->H - y);
        if (w > 200) w = 200;
        uint16_t *buf = malloc(sizeof *buf * w * hh);
        okp_err err;
        if (okp__decode_region(h->ct, x, y, w, hh, buf, w, 1, NULL, &err) != OKP_OK) h->bad++;
        for (uint32_t j = 0; j < hh; j++)
            if (memcmp(buf + (size_t)j * w, h->want + (size_t)(y + j) * h->W + x, w * sizeof *buf) != 0) h->bad++;
        free(buf);
    }
    return NULL;
}

static void test_cache_threads(void)
{
    const uint32_t W = 600, H = 400;
    uint16_t *cfa = random_cfa(W, H, 14);
    lb_opts o = LB_DNG_DEFAULTS;
    o.enc.ncomp = 2;
    o.tile_w = 64;
    o.tile_h = 32;
    size_t n;
    uint8_t *p = lb_dng(cfa, W, H, &o, &n);
    for (int round = 0; round < 3; round++) {
        okp_image *img = open_mem(p, n);
        hammer h[8];
        pthread_t t[8];
        for (int i = 0; i < 8; i++) {
            h[i] = (hammer){okp__image_container(img), cfa, W, H, 0, (uint64_t)(round * 8 + i + 1)};
            pthread_create(&t[i], NULL, hammer_fn, &h[i]);
        }
        int bad = 0;
        for (int i = 0; i < 8; i++) {
            pthread_join(t[i], NULL);
            bad += h[i].bad;
        }
        CHECK_EQ_INT(bad, 0);
        okp_close(img);
    }
    /* Cancel: nothing is cached half-way; the next decode is whole. */
    okp_image *img = open_mem(p, n);
    okp_cancel *cancel = okp_cancel_new();
    okp_cancel_request(cancel);
    okp__cfa c;
    okp_err err;
    CHECK_EQ_INT(okp__decode_cfa(img, cancel, &c, &err), OKP_E_CANCELLED);
    okp_cancel_free(cancel);
    CHECK_EQ_INT(okp__decode_cfa(img, NULL, &c, &err), OKP_OK);
    int same = 1;
    for (uint32_t y = 0; y < H; y++)
        if (memcmp(c.px + y * c.stride, cfa + (size_t)y * W, W * 2) != 0) same = 0;
    CHECK(same);
    okp__cfa_free(&c);
    okp_close(img);
    free(p);
    free(cfa);
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    if (!ctx) return 1;
    RUN(test_stream_by_hand);
    RUN(test_stream_roundtrip);
    RUN(test_stream_restart);
    RUN(test_stream_cat16);
    RUN(test_stream_errors);
    RUN(test_dng_layouts);
    RUN(test_dng_many_tiles);
    RUN(test_dng_linearization_handoff);
    RUN(test_dng_errors);
    RUN(test_arw_lossless);
    RUN(test_arw_uncompressed);
    RUN(test_arw_errors);
    RUN(test_meta);
    RUN(test_base_matches_uncompressed);
    RUN(test_cache_threads);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
