/*
 * test_jpeg.c - JPEG encoder (WP-A8a): FDCT accuracy and SIMD == scalar, quantiser reciprocals,
 * Huffman tables, file structure, determinism across threads / SIMD / streaming, error paths,
 * resize. Decoding and PSNR are checked in Go (core/tests/jpegcheck) with image/jpeg.
 */
#include "okp_test.h"
#include "jpeg_testutil.h"

#include "encode/okp_jpeg.h"
#include "encode/okp_resize.h"
#include "simd/okp_simd.h"

#include <math.h>
#include <stdlib.h>

/* ---- FDCT ---- */

static void test_basis_table(void)
{
    for (int u = 0; u < 8; u++)
        for (int x = 0; x < 8; x++) {
            double a = u == 0 ? sqrt(1.0 / 8.0) : 0.5;
            long want = lround(16384.0 * a * cos((2 * x + 1) * u * M_PI / 16.0));
            CHECK_EQ_INT(okp__fdct_basis[u][x], want);
        }
}

/* floor(n * mul >> shift) == floor(n / 8q) for every quantiser and every n the kernel can see. */
static void test_quant_reciprocal(void)
{
    okp__qtab t;
    for (int q0 = 1; q0 <= 255; q0 += 1) {
        for (int i = 0; i < 64; i++) t.q[i] = (uint16_t)q0;
        okp__qtab_init(&t);
        uint32_t d = 8u * (uint32_t)q0;
        int bad = 0;
        for (uint32_t n = 0; n < 32768u; n++) {
            uint64_t prod = (uint64_t)n * t.mul[0];
            if (prod >> 32) bad++;
            if ((uint32_t)((uint32_t)prod >> t.shift[0]) != n / d) bad++;
        }
        if (bad) fprintf(stderr, "q=%d: %d bad\n", q0, bad);
        CHECK_EQ_INT(bad, 0);
    }
}

static void random_block(int16_t *b, size_t stride, int kind)
{
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            int v;
            switch (kind) {
            case 0: v = (int)(tu_rand() % 256) - 128; break;               /* noise           */
            case 1: v = -128; break;                                        /* black           */
            case 2: v = 127; break;                                         /* white           */
            case 3: v = ((x + y) & 1) ? 127 : -128; break;                  /* checkerboard    */
            case 4: v = (int)(x * 32 + y * 4) - 128 + (int)(tu_rand() % 5); /* ramp + noise   */
                if (v > 127) v = 127;
                break;
            case 5: v = (x < 4) == (y < 4) ? 127 : -128; break;             /* quadrants      */
            default: v = (tu_rand() & 1) ? 127 : -128; break;               /* binary noise   */
            }
            b[y * stride + x] = (int16_t)v;
        }
}

/* The fixed-point FDCT against the double-precision definition of T.81 A.3.3, with all-ones
 * quantisers (quality 100), where the output is round(F(u,v)). */
static void test_fdct_accuracy(void)
{
    okp__qtab q;
    for (int i = 0; i < 64; i++) q.q[i] = 1;
    okp__qtab_init(&q);
    double maxerr = 0;
    int16_t blk[64], out[64];
    for (int iter = 0; iter < 3000; iter++) {
        random_block(blk, 8, iter % 7);
        okp__fdct_quant_scalar(blk, 8, &q, out);
        for (int v = 0; v < 8; v++)
            for (int u = 0; u < 8; u++) {
                double s = 0;
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 8; x++)
                        s += blk[y * 8 + x] * cos((2 * x + 1) * u * M_PI / 16) * cos((2 * y + 1) * v * M_PI / 16);
                double cu = u ? 1 : M_SQRT1_2, cv = v ? 1 : M_SQRT1_2;
                double f = 0.25 * cu * cv * s;
                double e = fabs(out[v * 8 + u] - f);
                if (e > maxerr) maxerr = e;
            }
    }
    /* 0.5 is the rounding itself; the fixed point adds at most ~0.12 (pass 1 keeps 5 fraction
     * bits in int16), an eighth of the finest possible quantiser step. */
    printf("     fdct: max |quantised(q=1) - F| = %.4f (0.5 is exact rounding)\n", maxerr);
    CHECK(maxerr < 0.65);
}

static void test_fdct_simd_equals_scalar(void)
{
    okp__isa best = okp__simd_isa();
    printf("     simd: best isa here = %s\n", okp__simd_isa_name(best));
    static const okp__isa isas[] = {OKP__ISA_AVX2, OKP__ISA_NEON};
    int tested = 0;
    for (size_t k = 0; k < sizeof isas / sizeof isas[0]; k++) {
        if (!okp__simd_isa_available(isas[k])) continue;
        okp__fdct_quant_fn fn = okp__fdct_quant_get(isas[k]);
        CHECK(fn != okp__fdct_quant_scalar);
        tested++;
        static const int qualities[] = {1, 5, 25, 50, 75, 90, 95, 100};
        long diffs = 0, blocks = 0;
        int16_t buf[8 * 24], a[64], b[64];
        for (size_t qi = 0; qi < sizeof qualities / sizeof qualities[0]; qi++)
            for (int t = 0; t < 2; t++) {
                okp__qtab q;
                okp__jpeg_quant_table(qualities[qi], t, q.q);
                okp__qtab_init(&q);
                for (int iter = 0; iter < 20000; iter++) {
                    size_t stride = 8 + (size_t)(iter % 3) * 8; /* 8, 16, 24 */
                    random_block(buf, stride, iter % 7);
                    okp__fdct_quant_scalar(buf, stride, &q, a);
                    fn(buf, stride, &q, b);
                    blocks++;
                    if (memcmp(a, b, sizeof a) != 0) diffs++;
                }
            }
        printf("     simd: %s vs scalar: %ld blocks, %ld differ\n", okp__simd_isa_name(isas[k]), blocks, diffs);
        CHECK_EQ_INT(diffs, 0);
    }
    if (!tested) printf("     simd: no SIMD kernel on this CPU/build; only the scalar path was tested\n");
    /* Asking for an ISA that is not available gives the scalar kernel. */
    if (!okp__simd_isa_available(OKP__ISA_NEON)) CHECK(okp__fdct_quant_get(OKP__ISA_NEON) == okp__fdct_quant_scalar);
    CHECK(okp__fdct_quant_get(OKP__ISA_SCALAR) == okp__fdct_quant_scalar);
}

/* ---- Huffman ---- */

/* Sum of 2^-len over all codes, in units of 2^-16; must be < 65536 (no all-ones code). */
static long kraft(const okp__jpeg_huff *h)
{
    long s = 0;
    int n = 0;
    for (int l = 1; l <= 16; l++) {
        s += (long)h->bits[l] << (16 - l);
        n += h->bits[l];
    }
    CHECK_EQ_INT(n, h->nvals);
    return s;
}

static void test_huff_std(void)
{
    for (int t = 0; t < 4; t++) {
        const okp__jpeg_huff *h = okp__jpeg_std_huff(t);
        CHECK(kraft(h) < 65536);
        int seen[256] = {0};
        for (int i = 0; i < h->nvals; i++) seen[h->vals[i]]++;
        int count = 0;
        for (int s = 0; s < 256; s++) {
            int want;
            if (t == 0 || t == 2) want = s <= 11;
            else want = s == 0x00 || s == 0xF0 || ((s & 15) >= 1 && (s & 15) <= 10);
            if (seen[s] != want) count++;
        }
        CHECK_EQ_INT(count, 0);
    }
}

static void check_optimal(const uint32_t freq[256])
{
    okp__jpeg_huff h;
    okp__jpeg_huff_optimal(freq, &h);
    CHECK(kraft(&h) < 65536);
    int seen[256] = {0}, bad = 0;
    for (int i = 0; i < h.nvals; i++) seen[h.vals[i]]++;
    for (int s = 0; s < 256; s++)
        if (seen[s] != (freq[s] ? 1 : 0)) bad++;
    CHECK_EQ_INT(bad, 0);
}

static void test_huff_optimal(void)
{
    uint32_t f[256];
    /* one symbol */
    memset(f, 0, sizeof f);
    f[7] = 100;
    check_optimal(f);
    /* all equal */
    for (int i = 0; i < 256; i++) f[i] = 5;
    check_optimal(f);
    /* Fibonacci frequencies: unconstrained code lengths far above 16 */
    memset(f, 0, sizeof f);
    uint32_t a = 1, b = 1;
    for (int i = 0; i < 40; i++) {
        f[i * 3] = a;
        uint32_t c = a + b;
        a = b;
        b = c;
    }
    check_optimal(f);
    okp__jpeg_huff h;
    okp__jpeg_huff_optimal(f, &h);
    int maxlen = 0;
    for (int l = 1; l <= 16; l++)
        if (h.bits[l]) maxlen = l;
    CHECK_EQ_INT(maxlen, 16);
    /* random distributions; the optimal table never costs more than the typical one */
    for (int iter = 0; iter < 200; iter++) {
        const okp__jpeg_huff *std = okp__jpeg_std_huff(1);
        memset(f, 0, sizeof f);
        for (int i = 0; i < std->nvals; i++)
            if (tu_rand() % 3) f[std->vals[i]] = tu_rand() % (iter % 2 ? 1000000 : 50);
        f[0] += 1;
        check_optimal(f);
        okp__jpeg_huff_optimal(f, &h);
        int lo[256] = {0}, ls[256] = {0};
        for (int l = 1, k = 0; l <= 16; l++)
            for (int i = 0; i < h.bits[l]; i++) lo[h.vals[k++]] = l;
        for (int l = 1, k = 0; l <= 16; l++)
            for (int i = 0; i < std->bits[l]; i++) ls[std->vals[k++]] = l;
        uint64_t co = 0, cs = 0;
        for (int s = 0; s < 256; s++) {
            co += (uint64_t)f[s] * lo[s];
            cs += (uint64_t)f[s] * ls[s];
        }
        CHECK(co <= cs);
    }
}

/* ---- file structure ---- */

typedef struct seg {
    int      marker;
    size_t   off, len; /* payload (after the length field) */
} seg;

/* Walks the marker segments up to SOS; checks the scan data and EOI. Returns segment count. */
static int parse_jpeg(const uint8_t *d, size_t n, seg *segs, int max, uint32_t *w, uint32_t *h, int *ss)
{
    int k = 0;
    CHECK(n >= 4 && d[0] == 0xFF && d[1] == 0xD8);
    size_t p = 2;
    for (;;) {
        if (p + 4 > n || d[p] != 0xFF) {
            CHECK(!"marker expected");
            return k;
        }
        int m = d[p + 1];
        size_t len = ((size_t)d[p + 2] << 8) | d[p + 3];
        if (len < 2 || p + 2 + len > n) {
            CHECK(!"segment length");
            return k;
        }
        if (k < max) segs[k++] = (seg){m, p + 4, len - 2};
        if (m == 0xC0) {
            *h = ((uint32_t)d[p + 5] << 8) | d[p + 6];
            *w = ((uint32_t)d[p + 7] << 8) | d[p + 8];
            *ss = d[p + 11];
        }
        p += 2 + len;
        if (m == 0xDA) break;
        CHECK(m != 0xC2 && m != 0xC1); /* baseline only */
    }
    /* Entropy-coded data: 0xFF is always followed by a stuffed 0x00, until EOI at the very end. */
    int bad = 0;
    for (; p + 2 < n; p++)
        if (d[p] == 0xFF) {
            if (d[p + 1] != 0x00) bad++;
            p++;
        }
    CHECK_EQ_INT(bad, 0);
    CHECK(n >= 2 && d[n - 2] == 0xFF && d[n - 1] == 0xD9);
    return k;
}

static int encode_cfg(const uint8_t *px, uint32_t w, uint32_t h, uint32_t bpp, const okp__jpeg_cfg *cfg, memsink *m)
{
    okp_pixels pix = {px, w, h, (size_t)w * bpp, bpp == 3 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8, OKP_CS_SRGB};
    okp_err err;
    memsink_init(m);
    int st = okp__jpeg_encode(&pix, cfg, memsink_write, m, &err);
    if (st != OKP_OK) fprintf(stderr, "encode: %s\n", err.msg);
    return st;
}

static void test_structure(void)
{
    static const uint32_t sizes[][2] = {{1, 1}, {2, 3}, {7, 5}, {8, 8}, {15, 17}, {16, 16}, {17, 33}, {100, 75}};
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        for (uint32_t ssm = OKP_SS_444; ssm <= OKP_SS_420; ssm++) {
            uint32_t w = sizes[i][0], h = sizes[i][1];
            uint8_t *px = tu_image(IMG_PHOTO, w, h, 3);
            okp__jpeg_cfg cfg;
            okp__jpeg_cfg_init(&cfg);
            cfg.subsampling = ssm;
            memsink m;
            CHECK_EQ_INT(encode_cfg(px, w, h, 3, &cfg, &m), OKP_OK);
            seg s[16];
            uint32_t pw = 0, ph = 0;
            int sf = 0;
            int ns = parse_jpeg(m.data, m.len, s, 16, &pw, &ph, &sf);
            CHECK_EQ_INT(pw, w);
            CHECK_EQ_INT(ph, h);
            CHECK_EQ_INT(sf, ssm == OKP_SS_420 ? 0x22 : 0x11);
            /* APP0 JFIF, DQT, SOF0, DHT, SOS in this order */
            CHECK_EQ_INT(ns, 5);
            CHECK_EQ_INT(s[0].marker, 0xE0);
            CHECK(memcmp(m.data + s[0].off, "JFIF\0", 5) == 0);
            CHECK_EQ_INT(s[1].marker, 0xDB);
            CHECK_EQ_INT(s[2].marker, 0xC0);
            CHECK_EQ_INT(s[3].marker, 0xC4);
            CHECK_EQ_INT(s[4].marker, 0xDA);
            memsink_free(&m);
            free(px);
        }
}

static void test_metadata_segments(void)
{
    uint8_t *px = tu_image(IMG_GRADIENT, 40, 30, 3);
    size_t icc_len = 150000; /* three APP2 chunks */
    uint8_t *icc = malloc(icc_len);
    for (size_t i = 0; i < icc_len; i++) icc[i] = (uint8_t)(i * 7 + 3);
    static const uint8_t exif[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 0};
    static const uint8_t xmp[] = "http://ns.adobe.com/xap/1.0/\0<x/>";
    okp__jpeg_app app = {0xE1, xmp, sizeof xmp};
    okp__jpeg_cfg cfg;
    okp__jpeg_cfg_init(&cfg);
    cfg.icc = icc;
    cfg.icc_len = icc_len;
    cfg.exif = exif;
    cfg.exif_len = sizeof exif;
    cfg.apps = &app;
    cfg.n_apps = 1;
    cfg.density_x = cfg.density_y = 300;
    memsink m;
    CHECK_EQ_INT(encode_cfg(px, 40, 30, 3, &cfg, &m), OKP_OK);
    seg s[16];
    uint32_t w, h;
    int sf;
    int ns = parse_jpeg(m.data, m.len, s, 16, &w, &h, &sf);
    CHECK_EQ_INT(ns, 10); /* JFIF, Exif, 3 x ICC, XMP, DQT, SOF0, DHT, SOS */
    CHECK_EQ_INT(s[0].marker, 0xE0);
    CHECK_EQ_INT(m.data[s[0].off + 7], 1); /* units: dpi */
    CHECK_EQ_INT((m.data[s[0].off + 8] << 8) | m.data[s[0].off + 9], 300);
    CHECK_EQ_INT(s[1].marker, 0xE1);
    CHECK_EQ_INT(s[1].len, 6 + sizeof exif);
    CHECK(memcmp(m.data + s[1].off, "Exif\0\0", 6) == 0);
    CHECK(memcmp(m.data + s[1].off + 6, exif, sizeof exif) == 0);
    uint8_t *re = malloc(icc_len);
    size_t got = 0;
    for (int i = 0; i < 3; i++) {
        CHECK_EQ_INT(s[2 + i].marker, 0xE2);
        const uint8_t *p = m.data + s[2 + i].off;
        CHECK(memcmp(p, "ICC_PROFILE\0", 12) == 0);
        CHECK_EQ_INT(p[12], i + 1);
        CHECK_EQ_INT(p[13], 3);
        size_t n = s[2 + i].len - 14;
        if (got + n <= icc_len) memcpy(re + got, p + 14, n);
        got += n;
    }
    CHECK_EQ_INT(got, icc_len);
    CHECK(memcmp(re, icc, icc_len) == 0);
    CHECK_EQ_INT(s[5].marker, 0xE1);
    CHECK_EQ_INT(s[5].len, sizeof xmp);
    CHECK_EQ_INT(s[6].marker, 0xDB);
    memsink_free(&m);

    /* Public API: ICC and EXIF from okp_jpeg_opts; NULL opts = defaults. */
    okp_jpeg_opts o = {0};
    o.exif = exif;
    o.exif_len = sizeof exif;
    o.icc = icc;
    o.icc_len = 1000;
    okp_pixels pix = {px, 40, 30, 120, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_err err;
    memsink_init(&m);
    CHECK_EQ_INT(okp_jpeg_encode(&pix, &o, memsink_write, &m, &err), OKP_OK);
    ns = parse_jpeg(m.data, m.len, s, 16, &w, &h, &sf);
    CHECK_EQ_INT(ns, 7);
    CHECK_EQ_INT(s[1].marker, 0xE1);
    CHECK_EQ_INT(s[2].marker, 0xE2);
    memsink_free(&m);
    memsink_init(&m);
    CHECK_EQ_INT(okp_jpeg_encode(&pix, NULL, memsink_write, &m, &err), OKP_OK);
    ns = parse_jpeg(m.data, m.len, s, 16, &w, &h, &sf);
    CHECK_EQ_INT(sf, 0x11); /* default quality 90 -> 4:4:4 */
    memsink_free(&m);
    o = (okp_jpeg_opts){0};
    o.quality = 80;
    memsink_init(&m);
    CHECK_EQ_INT(okp_jpeg_encode(&pix, &o, memsink_write, &m, &err), OKP_OK);
    ns = parse_jpeg(m.data, m.len, s, 16, &w, &h, &sf);
    CHECK_EQ_INT(sf, 0x22); /* auto below 90 -> 4:2:0 */
    memsink_free(&m);
    CHECK(okp_capabilities() & OKP_CAP_JPEG);
    free(re);
    free(icc);
    free(px);
}

/* ---- determinism and sizes ---- */

static void test_optimised_smaller(void)
{
    static const uint32_t sizes[][2] = {{64, 64}, {333, 217}, {1200, 800}};
    static const int kinds[] = {IMG_CHART, IMG_GRADIENT, IMG_PHOTO, IMG_NOISE};
    static const int quals[] = {50, 75, 90, 100};
    for (size_t i = 0; i < 3; i++)
        for (size_t k = 0; k < 4; k++)
            for (size_t qi = 0; qi < 4; qi++)
                for (uint32_t ssm = OKP_SS_444; ssm <= OKP_SS_420; ssm++) {
                    uint32_t w = sizes[i][0], h = sizes[i][1];
                    uint8_t *px = tu_image(kinds[k], w, h, 3);
                    okp__jpeg_cfg cfg;
                    okp__jpeg_cfg_init(&cfg);
                    cfg.quality = quals[qi];
                    cfg.subsampling = ssm;
                    memsink a, b;
                    CHECK_EQ_INT(encode_cfg(px, w, h, 3, &cfg, &a), OKP_OK);
                    cfg.flags |= OKP__JPEG_FAST_HUFFMAN;
                    CHECK_EQ_INT(encode_cfg(px, w, h, 3, &cfg, &b), OKP_OK);
                    CHECK(a.len < b.len);
                    if (i == 2 && qi == 2)
                        printf("     huffman: %ux%u kind %d q%d %s: optimised %zu, typical %zu bytes (%.1f%% smaller)\n",
                               w, h, kinds[k], quals[qi], ssm == OKP_SS_420 ? "4:2:0" : "4:4:4", a.len, b.len,
                               100.0 * (double)(b.len - a.len) / (double)b.len);
                    memsink_free(&a);
                    memsink_free(&b);
                    free(px);
                }
}

static void test_deterministic(void)
{
    static const uint32_t sizes[][2] = {{1, 1}, {31, 47}, {517, 389}, {2100, 1333}};
    for (size_t i = 0; i < 4; i++)
        for (uint32_t ssm = OKP_SS_444; ssm <= OKP_SS_420; ssm++)
            for (int fast = 0; fast < 2; fast++) {
                uint32_t w = sizes[i][0], h = sizes[i][1];
                uint8_t *px3 = tu_image(IMG_PHOTO, w, h, 3);
                uint8_t *px4 = malloc((size_t)w * h * 4);
                for (size_t p = 0; p < (size_t)w * h; p++) {
                    memcpy(px4 + 4 * p, px3 + 3 * p, 3);
                    px4[4 * p + 3] = (uint8_t)p; /* alpha is ignored */
                }
                okp__jpeg_cfg cfg;
                okp__jpeg_cfg_init(&cfg);
                cfg.subsampling = ssm;
                cfg.quality = 85;
                if (fast) cfg.flags |= OKP__JPEG_FAST_HUFFMAN;
                cfg.threads = 1;
                cfg.isa = OKP__ISA_SCALAR;
                memsink ref;
                CHECK_EQ_INT(encode_cfg(px3, w, h, 3, &cfg, &ref), OKP_OK);
                /* threads and SIMD */
                static const uint32_t th[] = {2, 5, 16};
                for (int t = 0; t < 3; t++) {
                    cfg.threads = th[t];
                    cfg.isa = -1;
                    memsink m;
                    CHECK_EQ_INT(encode_cfg(px3, w, h, 3, &cfg, &m), OKP_OK);
                    CHECK(m.len == ref.len && memcmp(m.data, ref.data, m.len) == 0);
                    memsink_free(&m);
                }
                /* RGBA input */
                memsink m4;
                CHECK_EQ_INT(encode_cfg(px4, w, h, 4, &cfg, &m4), OKP_OK);
                CHECK(m4.len == ref.len && memcmp(m4.data, ref.data, m4.len) == 0);
                memsink_free(&m4);
                /* streaming in uneven strips, mixing formats */
                static const uint32_t strips[] = {1, 7, 13, 16, 40, 3};
                okp__jpeg_enc *e = NULL;
                okp_err err;
                memsink ms;
                memsink_init(&ms);
                CHECK_EQ_INT(okp__jpeg_enc_new(&cfg, w, h, memsink_write, &ms, &e, &err), OKP_OK);
                uint32_t y = 0;
                for (int k = 0; y < h; k++) {
                    uint32_t n = strips[k % 6];
                    if (n > h - y) n = h - y;
                    int st = (k & 1) ? okp__jpeg_enc_rows(e, px4 + (size_t)y * w * 4, (size_t)w * 4, OKP_PIX_RGBA8, n, &err)
                                     : okp__jpeg_enc_rows(e, px3 + (size_t)y * w * 3, (size_t)w * 3, OKP_PIX_RGB8, n, &err);
                    CHECK_EQ_INT(st, OKP_OK);
                    if (st != OKP_OK) break;
                    y += n;
                }
                CHECK_EQ_INT(okp__jpeg_enc_finish(e, &err), OKP_OK);
                okp__jpeg_enc_free(e);
                CHECK(ms.len == ref.len && memcmp(ms.data, ref.data, ms.len) == 0);
                memsink_free(&ms);
                memsink_free(&ref);
                free(px3);
                free(px4);
            }
}

/* ---- errors ---- */

static void test_errors(void)
{
    uint8_t *px = tu_image(IMG_PHOTO, 300, 200, 3);
    okp_pixels pix = {px, 300, 200, 900, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_err err;
    memsink m;
    okp__jpeg_cfg cfg;
    /* the write function fails at various points: header, middle, last flush */
    for (int fast = 0; fast < 2; fast++) {
        long points[] = {0, 10, 600, 5000, -2};
        for (int i = 0; i < 5; i++) {
            okp__jpeg_cfg_init(&cfg);
            if (fast) cfg.flags |= OKP__JPEG_FAST_HUFFMAN;
            memsink_init(&m);
            CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_OK);
            size_t full = m.len;
            memsink_free(&m);
            memsink_init(&m);
            m.fail_after = points[i] >= 0 ? points[i] : (long)full - 1;
            CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_IO);
            CHECK_EQ_INT(err.status, OKP_E_IO);
            memsink_free(&m);
        }
    }
    /* cancel */
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    okp__jpeg_cfg_init(&cfg);
    cfg.cancel = c;
    memsink_init(&m);
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_CANCELLED);
    memsink_free(&m);
    okp_jpeg_opts o = {0};
    o.cancel = c;
    memsink_init(&m);
    CHECK_EQ_INT(okp_jpeg_encode(&pix, &o, memsink_write, &m, &err), OKP_E_CANCELLED);
    memsink_free(&m);
    okp_cancel_free(c);
    /* invalid arguments */
    okp__jpeg_cfg_init(&cfg);
    memsink_init(&m);
    cfg.quality = 101;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    cfg.quality = -1;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    okp__jpeg_cfg_init(&cfg);
    cfg.subsampling = 3;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    okp__jpeg_cfg_init(&cfg);
    cfg.exif = px;
    cfg.exif_len = 70000;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    okp__jpeg_cfg_init(&cfg);
    cfg.icc_len = 10;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    okp__jpeg_cfg_init(&cfg);
    okp__jpeg_app bad = {0xC0, px, 4};
    cfg.apps = &bad;
    cfg.n_apps = 1;
    CHECK_EQ_INT(okp__jpeg_encode(&pix, &cfg, memsink_write, &m, &err), OKP_E_INVALID);
    okp_pixels p2 = pix;
    p2.stride = 899;
    CHECK_EQ_INT(okp__jpeg_encode(&p2, NULL, memsink_write, &m, &err), OKP_E_INVALID);
    p2 = pix;
    p2.width = 0;
    CHECK_EQ_INT(okp__jpeg_encode(&p2, NULL, memsink_write, &m, &err), OKP_E_INVALID);
    p2 = pix;
    p2.colorspace = 7;
    CHECK_EQ_INT(okp__jpeg_encode(&p2, NULL, memsink_write, &m, &err), OKP_E_INVALID);
    okp__jpeg_enc *e = NULL;
    CHECK_EQ_INT(okp__jpeg_enc_new(NULL, 70000, 10, memsink_write, &m, &e, &err), OKP_E_LIMIT);
    CHECK(e == NULL);
    /* streaming misuse */
    CHECK_EQ_INT(okp__jpeg_enc_new(NULL, 300, 200, memsink_write, &m, &e, &err), OKP_OK);
    CHECK_EQ_INT(okp__jpeg_enc_rows(e, px, 900, OKP_PIX_RGB8, 201, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__jpeg_enc_rows(e, px, 900, OKP_PIX_RGB16, 10, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__jpeg_enc_rows(e, px, 900, OKP_PIX_RGB8, 100, &err), OKP_OK);
    CHECK_EQ_INT(okp__jpeg_enc_finish(e, &err), OKP_E_INVALID); /* 100 of 200 rows */
    CHECK_EQ_INT(okp__jpeg_enc_rows(e, px, 900, OKP_PIX_RGB8, 100, &err), OKP_OK);
    CHECK_EQ_INT(okp__jpeg_enc_finish(e, &err), OKP_OK);
    CHECK_EQ_INT(okp__jpeg_enc_finish(e, &err), OKP_E_INVALID);
    okp__jpeg_enc_free(e);
    okp__jpeg_enc_free(NULL);
    memsink_free(&m);
    free(px);
}

/* ---- resize ---- */

static void test_fit_size(void)
{
    uint32_t w, h;
    okp__fit_size(8368, 5584, 2048, 2048, &w, &h);
    CHECK_EQ_INT(w, 2048);
    CHECK_EQ_INT(h, 1367);
    okp__fit_size(5584, 8368, 384, 384, &w, &h);
    CHECK_EQ_INT(w, 256);
    CHECK_EQ_INT(h, 384);
    okp__fit_size(100, 50, 2048, 2048, &w, &h); /* never enlarges */
    CHECK_EQ_INT(w, 100);
    CHECK_EQ_INT(h, 50);
    okp__fit_size(100, 50, 0, 10, &w, &h);
    CHECK_EQ_INT(w, 20);
    CHECK_EQ_INT(h, 10);
    okp__fit_size(10000, 1, 100, 100, &w, &h);
    CHECK_EQ_INT(w, 100);
    CHECK_EQ_INT(h, 1);
}

static uint8_t *resize(const uint8_t *src, uint32_t w, uint32_t h, uint32_t bpp, uint32_t dw, uint32_t dh, uint32_t flags)
{
    okp_pixels p = {src, w, h, (size_t)w * bpp, bpp == 3 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8, OKP_CS_SRGB};
    uint8_t *dst = malloc((size_t)dw * dh * bpp);
    okp_err err;
    int st = okp__resize8(&p, dst, (size_t)dw * bpp, dw, dh, flags, NULL, &err);
    CHECK_EQ_INT(st, OKP_OK);
    if (st != OKP_OK) fprintf(stderr, "resize %ux%u -> %ux%u: %s\n", w, h, dw, dh, err.msg);
    return dst;
}

static void test_resize_constant(void)
{
    static const uint32_t to[][2] = {{1, 1}, {13, 7}, {40, 30}, {41, 29}, {97, 61}, {200, 150}};
    for (uint32_t mode = 0; mode < 2; mode++)
        for (int c = 0; c < 256; c += 1) {
            uint32_t w = 97, h = 61;
            uint8_t *src = malloc((size_t)w * h * 3);
            memset(src, c, (size_t)w * h * 3);
            int bad = 0;
            for (size_t i = 0; i < sizeof to / sizeof to[0]; i++) {
                uint8_t *d = resize(src, w, h, 3, to[i][0], to[i][1], mode ? OKP__RESIZE_GAMMA : 0);
                for (size_t k = 0; k < (size_t)to[i][0] * to[i][1] * 3; k++)
                    if (d[k] != c) bad++;
                free(d);
            }
            if (bad) fprintf(stderr, "constant %d mode %u: %d bad\n", c, mode, bad);
            CHECK_EQ_INT(bad, 0);
            free(src);
        }
}

static void test_resize_values(void)
{
    /* 1-pixel checkerboard of 0 and 255 halved: the mean of linear light is 0.5 -> code 188;
     * averaged codes (gamma mode) give 127 or 128. */
    uint32_t w = 64, h = 64;
    uint8_t *src = malloc((size_t)w * h * 3);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) memset(src + ((size_t)y * w + x) * 3, ((x ^ y) & 1) ? 255 : 0, 3);
    uint8_t *d = resize(src, w, h, 3, 16, 16, 0);
    CHECK_NEAR(d[(8 * 16 + 8) * 3], 188, 1);
    free(d);
    d = resize(src, w, h, 3, 16, 16, OKP__RESIZE_GAMMA);
    CHECK_NEAR(d[(8 * 16 + 8) * 3], 127.5, 1);
    free(d);
    d = resize(src, w, h, 3, 1, 1, 0);
    CHECK_NEAR(d[0], 188, 1);
    free(d);
    free(src);

    /* A horizontal ramp keeps its values at the matching positions (gamma mode is linear in
     * codes): output pixel i samples source position (i + 0.5) * 4 - 0.5. */
    w = 256;
    h = 8;
    src = malloc((size_t)w * h * 3);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) memset(src + ((size_t)y * w + x) * 3, (int)x, 3);
    d = resize(src, w, h, 3, 64, 2, OKP__RESIZE_GAMMA);
    int bad = 0;
    for (uint32_t i = 4; i < 60; i++)
        if (abs(d[(64 + i) * 3] - (int)(4 * i + 1.5)) > 1) bad++;
    CHECK_EQ_INT(bad, 0);
    free(d);
    /* enlargement */
    d = resize(src, w, h, 3, 1024, 32, OKP__RESIZE_GAMMA);
    bad = 0;
    for (uint32_t i = 16; i < 1000; i++)
        if (abs(d[(1024 * 16 + i) * 3] - (int)((i + 0.5) / 4 - 0.5 + 0.5)) > 1) bad++;
    CHECK_EQ_INT(bad, 0);
    free(d);
    /* identity */
    d = resize(src, w, h, 3, w, h, 0);
    CHECK(memcmp(d, src, (size_t)w * h * 3) == 0);
    free(d);
    free(src);

    /* RGBA: transparent pixels do not bleed their colour; alpha is averaged. */
    w = 32;
    h = 32;
    src = malloc((size_t)w * h * 4);
    for (size_t p = 0; p < (size_t)w * h; p++) {
        uint8_t *o = src + 4 * p;
        if (p % 2) {
            o[0] = 255, o[1] = 0, o[2] = 0, o[3] = 0; /* invisible red */
        } else {
            o[0] = 0, o[1] = 0, o[2] = 255, o[3] = 255;
        }
    }
    d = resize(src, w, h, 4, 8, 8, 0);
    const uint8_t *c = d + (4 * 8 + 4) * 4;
    CHECK_NEAR(c[0], 0, 1);
    CHECK_NEAR(c[2], 255, 1);
    CHECK_NEAR(c[3], 128, 1);
    free(d);
    free(src);

    /* very large reduction and thin images */
    uint8_t *big = tu_image(IMG_PHOTO, 4000, 3, 3);
    d = resize(big, 4000, 3, 3, 1, 1, 0);
    free(d);
    d = resize(big, 4000, 3, 3, 3, 7, 0);
    free(d);
    free(big);
}

static void test_resize_errors(void)
{
    uint8_t px[12] = {0};
    okp_pixels p = {px, 2, 2, 6, OKP_PIX_RGB8, OKP_CS_SRGB};
    uint8_t out[64];
    okp_err err;
    CHECK_EQ_INT(okp__resize8(&p, out, 3, 0, 1, 0, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__resize8(&p, out, 2, 1, 1, 0, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__resize8(&p, out, 3, 1, 1, 0x80, NULL, &err), OKP_E_INVALID);
    p.fmt = OKP_PIX_RGB16;
    CHECK_EQ_INT(okp__resize8(&p, out, 6, 1, 1, 0, NULL, &err), OKP_E_INVALID);
    uint8_t *big = tu_image(IMG_PHOTO, 300, 300, 3);
    okp_pixels b = {big, 300, 300, 900, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    uint8_t *dst = malloc(100 * 100 * 3);
    CHECK_EQ_INT(okp__resize8(&b, dst, 300, 100, 100, 0, c, &err), OKP_E_CANCELLED);
    okp_cancel_free(c);
    free(dst);
    free(big);
}

static void test_encode_scaled(void)
{
    uint8_t *px = tu_image(IMG_CHART, 1500, 1000, 4);
    okp_pixels p = {px, 1500, 1000, 6000, OKP_PIX_RGBA8, OKP_CS_SRGB};
    memsink m;
    memsink_init(&m);
    okp_err err;
    uint32_t w = 0, h = 0;
    CHECK_EQ_INT(okp__jpeg_encode_scaled(&p, 384, 384, NULL, memsink_write, &m, &w, &h, &err), OKP_OK);
    CHECK_EQ_INT(w, 384);
    CHECK_EQ_INT(h, 256);
    seg s[16];
    uint32_t pw, ph;
    int sf;
    parse_jpeg(m.data, m.len, s, 16, &pw, &ph, &sf);
    CHECK_EQ_INT(pw, 384);
    CHECK_EQ_INT(ph, 256);
    memsink_free(&m);
    memsink_init(&m);
    CHECK_EQ_INT(okp__jpeg_encode_scaled(&p, 2048, 2048, NULL, memsink_write, &m, &w, &h, &err), OKP_OK);
    CHECK_EQ_INT(w, 1500);
    CHECK_EQ_INT(h, 1000);
    memsink_free(&m);
    free(px);
}

int main(void)
{
    RUN(test_basis_table);
    RUN(test_quant_reciprocal);
    RUN(test_fdct_accuracy);
    RUN(test_fdct_simd_equals_scalar);
    RUN(test_huff_std);
    RUN(test_huff_optimal);
    RUN(test_structure);
    RUN(test_metadata_segments);
    RUN(test_optimised_smaller);
    RUN(test_deterministic);
    RUN(test_errors);
    RUN(test_fit_size);
    RUN(test_resize_constant);
    RUN(test_resize_values);
    RUN(test_resize_errors);
    RUN(test_encode_scaled);
    return okp_test_finish();
}
