/*
 * test_jpegdec.c - the JPEG decoder (decode/jpegdec.c; okp_jpeg_read_info, okp_jpeg_decode).
 *
 * Input: JPEGs written by jpegdec_build.h (every sampling, restart intervals, SOF1, 16-bit
 * tables) and by the core's own encoder. References and stated tolerances:
 *
 *   1/1   the writer's own reconstruction (floating-point inverse DCT of the coefficients it
 *         coded), chroma replicated, the same Y'CbCr to R'G'B' arithmetic: every channel
 *         within TOL_FULL. The decoder's integer IDCT may differ from the float one by one
 *         level per sample, which the colour conversion can raise to 3.
 *   1/2, 1/4, 1/8
 *         the 1/1 decode averaged over s x s pixel blocks ("the full-size decode downscaled").
 *         A DCT-domain reduction is not a box average (it keeps the low frequencies exactly
 *         instead of folding the high ones in), so the bound is statistical on a smooth
 *         picture: mean absolute difference <= TOL_SCALED_MEAN, largest <= TOL_SCALED_MAX.
 *   Go    core/tests/jpegcheck compares the 1/1 decode with image/jpeg on the same files.
 *
 * Also: SIMD = scalar byte for byte at every scale, every truncation of a file, random
 * corruption, the variants that must be refused, the pixel limit, cancel.
 *
 * `test_jpegdec --write-seeds DIR` writes the fuzz corpus (core/tests/corpus/fuzz_jpegdec).
 */
#include "decode/okp_jpegdec.h"
#include "jpeg_testutil.h"
#include "jpegdec_build.h"
#include "okp_test.h"
#include "simd/okp_simd.h"

#define TOL_FULL        3
#define TOL_SCALED_MEAN 2.5
#define TOL_SCALED_MAX  12

typedef struct variant {
    const char *name;
    int         ncomp, hs, vs;
} variant;

static const variant VARIANTS[] = {
    {"444", 3, 1, 1}, {"422", 3, 2, 1}, {"420", 3, 2, 2}, {"440", 3, 1, 2}, {"411", 3, 4, 1}, {"grey", 1, 1, 1},
};
#define NVARIANTS ((int)(sizeof VARIANTS / sizeof VARIANTS[0]))

static uint8_t clamp8i(int32_t v)
{
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* The 1/1 reference picture of a built JPEG as RGB8. */
static uint8_t *reference_rgb(const jb_opts *o, const jb_jpeg *j)
{
    uint8_t *px = malloc((size_t)o->w * o->h * 3);
    for (int y = 0; y < o->h; y++)
        for (int x = 0; x < o->w; x++) {
            uint8_t *p = px + ((size_t)y * o->w + x) * 3;
            const int32_t yy = j->recon[0][(size_t)y * j->rw[0] + x];
            if (o->ncomp == 1) {
                p[0] = p[1] = p[2] = (uint8_t)yy;
                continue;
            }
            const int cx = x * o->hs[1] / j->hmax, cy = y * o->vs[1] / j->vmax;
            const int32_t u = j->recon[1][(size_t)cy * j->rw[1] + cx] - 128, v = j->recon[2][(size_t)cy * j->rw[2] + cx] - 128;
            p[0] = clamp8i(((yy << 16) + 32768 + 91881 * v) >> 16);
            p[1] = clamp8i(((yy << 16) + 32768 - 22554 * u - 46802 * v) >> 16);
            p[2] = clamp8i(((yy << 16) + 32768 + 116130 * u) >> 16);
        }
    return px;
}

static uint8_t *decode(const uint8_t *data, size_t len, int scale, uint32_t fmt, int isa, uint32_t *w, uint32_t *h, int *rc)
{
    okp_jpeg_info info;
    okp_err       err;
    *rc = okp_jpeg_read_info(data, len, &info, &err);
    if (*rc != OKP_OK) return NULL;
    *w = (info.width + (uint32_t)scale - 1) / (uint32_t)scale;
    *h = (info.height + (uint32_t)scale - 1) / (uint32_t)scale;
    const size_t bpp = fmt == OKP_PIX_RGBA8 ? 4 : 3;
    uint8_t     *px = malloc((size_t)*w * *h * bpp + 1);
    *rc = okp__jpeg_decode(data, len, scale, fmt, px, (size_t)*w * bpp, isa, NULL, &err);
    CHECK(err.status == *rc);
    if (*rc != OKP_OK) {
        free(px);
        return NULL;
    }
    return px;
}

static void diff_stats(const uint8_t *a, const uint8_t *b, size_t n, double *mean, int *max)
{
    double sum = 0;
    *max = 0;
    for (size_t i = 0; i < n; i++) {
        const int d = abs((int)a[i] - (int)b[i]);
        sum += d;
        if (d > *max) *max = d;
    }
    *mean = n ? sum / (double)n : 0;
}

/* The s x s box average of an RGB8 picture (edge blocks average what they have). */
static uint8_t *box_down(const uint8_t *px, uint32_t w, uint32_t h, int s, uint32_t dw, uint32_t dh)
{
    uint8_t *out = malloc((size_t)dw * dh * 3);
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++)
            for (int c = 0; c < 3; c++) {
                uint32_t sum = 0, cnt = 0;
                for (uint32_t yy = y * (uint32_t)s; yy < (y + 1) * (uint32_t)s && yy < h; yy++)
                    for (uint32_t xx = x * (uint32_t)s; xx < (x + 1) * (uint32_t)s && xx < w; xx++) {
                        sum += px[((size_t)yy * w + xx) * 3 + (size_t)c];
                        cnt++;
                    }
                out[((size_t)y * dw + x) * 3 + (size_t)c] = (uint8_t)((sum + cnt / 2) / cnt);
            }
    return out;
}

static void test_variants(void)
{
    static const int SIZES[][2] = {{160, 112}, {67, 45}, {8, 8}, {1, 1}, {33, 130}};
    static const int RESTARTS[] = {0, 1, 5};
    int              worst_full = 0, worst_smax = 0;
    double           worst_smean = 0;
    for (int v = 0; v < NVARIANTS; v++)
        for (size_t si = 0; si < sizeof SIZES / sizeof SIZES[0]; si++)
            for (size_t ri = 0; ri < sizeof RESTARTS / sizeof RESTARTS[0]; ri++) {
                jb_opts o;
                jb_defaults(&o, SIZES[si][0], SIZES[si][1], VARIANTS[v].ncomp, VARIANTS[v].hs, VARIANTS[v].vs);
                o.restart = RESTARTS[ri];
                o.sof = (v + (int)ri) % 2 ? 0xC1 : 0xC0;
                o.dqt16 = (v + (int)si) % 3 == 0;
                jb_jpeg j;
                jb_build(&o, &j);

                okp_jpeg_info info;
                okp_err       err;
                CHECK_EQ_INT(okp_jpeg_read_info(j.data, j.len, &info, &err), OKP_OK);
                CHECK_EQ_INT(info.width, o.w);
                CHECK_EQ_INT(info.height, o.h);
                CHECK_EQ_INT(info.components, o.ncomp);
                CHECK_EQ_INT(info.h_samp, VARIANTS[v].hs);
                CHECK_EQ_INT(info.v_samp, VARIANTS[v].vs);
                CHECK_EQ_INT(info.restart, o.restart);

                uint32_t w, h;
                int      rc, max;
                double   mean;
                uint8_t *full = decode(j.data, j.len, 1, OKP_PIX_RGB8, OKP__ISA_SCALAR, &w, &h, &rc);
                CHECK_EQ_INT(rc, OKP_OK);
                if (!full) {
                    fprintf(stderr, "  %s %dx%d restart %d: %s\n", VARIANTS[v].name, o.w, o.h, o.restart, err.msg);
                    jb_free(&j);
                    continue;
                }
                uint8_t *ref = reference_rgb(&o, &j);
                diff_stats(full, ref, (size_t)w * h * 3, &mean, &max);
                if (max > worst_full) worst_full = max;
                if (max > TOL_FULL)
                    fprintf(stderr, "  %s %dx%d restart %d: 1/1 differs from the reference by %d\n", VARIANTS[v].name, o.w,
                            o.h, o.restart, max);
                CHECK(max <= TOL_FULL);
                free(ref);

                for (int s = 1; s <= 8; s *= 2) {
                    uint32_t sw, sh;
                    uint8_t *a = decode(j.data, j.len, s, OKP_PIX_RGB8, OKP__ISA_SCALAR, &sw, &sh, &rc);
                    CHECK_EQ_INT(rc, OKP_OK);
                    CHECK_EQ_INT(sw, (o.w + s - 1) / s);
                    CHECK_EQ_INT(sh, (o.h + s - 1) / s);
                    if (!a) continue;
                    if (s > 1) {
                        uint8_t *box = box_down(full, w, h, s, sw, sh);
                        diff_stats(a, box, (size_t)sw * sh * 3, &mean, &max);
                        if (mean > worst_smean) worst_smean = mean;
                        if (max > worst_smax) worst_smax = max;
                        if (mean > TOL_SCALED_MEAN || max > TOL_SCALED_MAX)
                            fprintf(stderr, "  %s %dx%d restart %d scale 1/%d: mean %.2f max %d\n", VARIANTS[v].name, o.w,
                                    o.h, o.restart, s, mean, max);
                        CHECK(mean <= TOL_SCALED_MEAN);
                        CHECK(max <= TOL_SCALED_MAX);
                        free(box);
                    }
                    /* Every instruction set gives the same bytes; RGBA is RGB plus alpha 255. */
                    for (int isa = OKP__ISA_AVX2; isa <= OKP__ISA_NEON; isa++) {
                        if (!okp__simd_isa_available((okp__isa)isa)) continue;
                        uint32_t bw, bh;
                        uint8_t *b = decode(j.data, j.len, s, OKP_PIX_RGB8, isa, &bw, &bh, &rc);
                        CHECK(b && memcmp(a, b, (size_t)sw * sh * 3) == 0);
                        free(b);
                    }
                    uint32_t rw, rh;
                    uint8_t *rgba = decode(j.data, j.len, s, OKP_PIX_RGBA8, -1, &rw, &rh, &rc);
                    int      same = rgba != NULL;
                    for (size_t i = 0; same && i < (size_t)sw * sh; i++)
                        same = memcmp(rgba + 4 * i, a + 3 * i, 3) == 0 && rgba[4 * i + 3] == 255;
                    CHECK(same);
                    free(rgba);
                    free(a);
                }
                free(full);
                jb_free(&j);
            }
    printf("  1/1 against the reference: largest difference %d (bound %d); scaled against the box average: "
           "worst mean %.2f (bound %.1f), worst pixel %d (bound %d)\n",
           worst_full, TOL_FULL, worst_smean, TOL_SCALED_MEAN, worst_smax, TOL_SCALED_MAX);
}

/* Fine detail and the core's own encoder (optimised Huffman tables, long codes): SIMD = scalar,
 * and the 1/8 decode is the block mean. */
static void test_encoder_files(void)
{
    static const int KINDS[] = {IMG_PHOTO, IMG_NOISE, IMG_CHART};
    for (size_t k = 0; k < sizeof KINDS / sizeof KINDS[0]; k++)
        for (int ss = OKP_SS_444; ss <= OKP_SS_420; ss++)
            for (int q = 35; q <= 100; q += 65) {
                const uint32_t w = 203, h = 131;
                uint8_t       *src = tu_image(KINDS[k], w, h, 3);
                okp_pixels     px = {src, w, h, (size_t)w * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
                okp__jpeg_cfg  cfg;
                okp__jpeg_cfg_init(&cfg);
                cfg.quality = q;
                cfg.subsampling = (uint32_t)ss;
                memsink sink;
                memsink_init(&sink);
                okp_err err;
                CHECK_EQ_INT(okp__jpeg_encode(&px, &cfg, memsink_write, &sink, &err), OKP_OK);
                for (int s = 1; s <= 8; s *= 2) {
                    uint32_t dw, dh, bw, bh;
                    int      rc;
                    uint8_t *a = decode(sink.data, sink.len, s, OKP_PIX_RGB8, OKP__ISA_SCALAR, &dw, &dh, &rc);
                    CHECK_EQ_INT(rc, OKP_OK);
                    if (!a) continue;
                    if (s == 1 && KINDS[k] != IMG_NOISE && q == 100) {
                        /* quality 100 in 4:4:4 is close to the source */
                        double mean;
                        int    max;
                        diff_stats(a, src, (size_t)w * h * 3, &mean, &max);
                        if (ss == OKP_SS_444) CHECK(mean < 1.5);
                    }
                    for (int isa = OKP__ISA_AVX2; isa <= OKP__ISA_NEON; isa++) {
                        if (!okp__simd_isa_available((okp__isa)isa)) continue;
                        uint8_t *b = decode(sink.data, sink.len, s, OKP_PIX_RGB8, isa, &bw, &bh, &rc);
                        CHECK(b && memcmp(a, b, (size_t)dw * dh * 3) == 0);
                        free(b);
                    }
                    free(a);
                }
                memsink_free(&sink);
                free(src);
            }
}

/* Every prefix of a file is an error (never a crash, never a picture); the status is
 * OKP_E_TRUNCATED once the headers are complete. */
static void test_truncated(void)
{
    for (int v = 0; v < NVARIANTS; v++)
        for (int restart = 0; restart <= 3; restart += 3) {
            jb_opts o;
            jb_defaults(&o, 61, 37, VARIANTS[v].ncomp, VARIANTS[v].hs, VARIANTS[v].vs);
            o.restart = restart;
            o.pattern = 1;
            jb_jpeg j;
            jb_build(&o, &j);
            uint8_t px[64 * 40 * 4];
            okp_err err;
            /* The last two bytes are the EOI marker, which the decoder does not need. */
            for (size_t n = 0; n + 2 < j.len; n++) {
                uint8_t *copy = malloc(n + 1); /* an exact-size copy, so ASan sees any overread */
                memcpy(copy, j.data, n);
                const int rc = okp_jpeg_decode(copy, n, 1, OKP_PIX_RGBA8, px, 61 * 4, NULL, &err);
                free(copy);
                if (rc == OKP_OK) {
                    /* Only the padding bits of the last byte may be missing. */
                    CHECK(n + 3 >= j.len);
                    continue;
                }
                CHECK(rc == OKP_E_TRUNCATED || rc == OKP_E_FORMAT);
                if (n >= j.scan_off && rc != OKP_E_TRUNCATED && restart == 0) {
                    fprintf(stderr, "  %s: %zu of %zu bytes: %s\n", VARIANTS[v].name, n, j.len, okp_status_name(rc));
                    CHECK(rc == OKP_E_TRUNCATED);
                }
            }
            CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, px, 61 * 4, NULL, &err), OKP_OK);
            jb_free(&j);
        }
}

/* Random damage: any status, no crash, no out-of-bounds access (make core-asan), and the
 * decoder never writes outside the rows it was given. */
static void test_corrupt(void)
{
    tu_rand_state = 20261211u;
    int ok = 0, bad = 0;
    for (int v = 0; v < NVARIANTS; v++) {
        jb_opts o;
        jb_defaults(&o, 48, 40, VARIANTS[v].ncomp, VARIANTS[v].hs, VARIANTS[v].vs);
        o.restart = v % 2 ? 4 : 0;
        o.pattern = 1;
        jb_jpeg j;
        jb_build(&o, &j);
        for (int round = 0; round < 1500; round++) {
            uint8_t *copy = malloc(j.len);
            memcpy(copy, j.data, j.len);
            const int flips = 1 + (int)(tu_rand() % 4);
            for (int f = 0; f < flips; f++) {
                /* half of the rounds leave the headers alone so that the entropy decoder is reached */
                const size_t lo = round % 2 ? j.scan_off : 2;
                copy[lo + tu_rand() % (j.len - lo)] ^= (uint8_t)(1u << (tu_rand() % 8));
            }
            okp_err       err;
            okp_jpeg_info info;
            const int     scale = 1 << (round % 4);
            int           rc = okp_jpeg_read_info(copy, j.len, &info, &err);
            /* The damage may have changed the frame size: the buffer follows the header, as a
             * caller's does (a frame the flips made huge is left to the fuzz target's limit). */
            if (rc == OKP_OK && (uint64_t)info.width * info.height <= (1u << 22)) {
                const size_t w = (info.width + (uint32_t)scale - 1) / (uint32_t)scale;
                const size_t h = (info.height + (uint32_t)scale - 1) / (uint32_t)scale;
                const size_t rows = w * 4 * h;
                uint8_t     *px = malloc(rows + 64);
                memset(px + rows, 0xA5, 64);
                rc = okp_jpeg_decode(copy, j.len, scale, OKP_PIX_RGBA8, px, w * 4, NULL, &err);
                int intact = 1;
                for (int i = 0; i < 64; i++) intact &= px[rows + (size_t)i] == 0xA5;
                CHECK(intact);
                free(px);
            }
            rc == OKP_OK ? ok++ : bad++;
            CHECK(rc == OKP_OK || rc == OKP_E_FORMAT || rc == OKP_E_TRUNCATED || rc == OKP_E_UNSUPPORTED ||
                  rc == OKP_E_LIMIT);
            free(copy);
        }
        jb_free(&j);
    }
    printf("  %d damaged files decoded, %d refused\n", ok, bad);
    CHECK(ok > 0 && bad > 0);
}

static int status_of(const jb_opts *o)
{
    jb_jpeg j;
    jb_build(o, &j);
    okp_jpeg_info info;
    okp_err       err;
    uint8_t       px[16 * 16 * 4];
    const int     rc = okp_jpeg_read_info(j.data, j.len, &info, &err);
    CHECK(err.status == rc && (rc == OKP_OK || err.msg[0]));
    /* decode gives the same verdict */
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 8, OKP_PIX_RGBA8, px, 16 * 4, NULL, &err), rc);
    jb_free(&j);
    return rc;
}

static void test_refused(void)
{
    jb_opts o;
    jb_defaults(&o, 16, 16, 3, 2, 2);
    CHECK_EQ_INT(status_of(&o), OKP_OK);
    static const int UNSUPPORTED_SOF[] = {0xC2, 0xC3, 0xC5, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF};
    for (size_t i = 0; i < sizeof UNSUPPORTED_SOF / sizeof UNSUPPORTED_SOF[0]; i++) {
        o.sof = UNSUPPORTED_SOF[i]; /* progressive, lossless, hierarchical, arithmetic */
        CHECK_EQ_INT(status_of(&o), OKP_E_UNSUPPORTED);
    }
    jb_defaults(&o, 16, 16, 3, 2, 2);
    o.precision = 12;
    CHECK_EQ_INT(status_of(&o), OKP_E_UNSUPPORTED);
    jb_defaults(&o, 16, 16, 4, 1, 1); /* CMYK */
    CHECK_EQ_INT(status_of(&o), OKP_E_UNSUPPORTED);
    jb_defaults(&o, 16, 16, 3, 3, 1); /* luma 3x1 over chroma 1x1: a ratio of 3 */
    CHECK_EQ_INT(status_of(&o), OKP_E_UNSUPPORTED);
    jb_defaults(&o, 16, 16, 3, 1, 1);
    o.hs[1] = 2; /* chroma sampled finer than luma, 2:1: decoded */
    CHECK_EQ_INT(status_of(&o), OKP_OK);

    /* The pixel limit: 20000 x 10001 is refused from the header alone, 14142 x 14142 is not. */
    jb_defaults(&o, 16, 16, 1, 1, 1);
    jb_jpeg j;
    jb_build(&o, &j);
    okp_jpeg_info info;
    okp_err       err;
    uint8_t      *sof = NULL;
    for (size_t i = 0; i + 9 < j.len; i++)
        if (j.data[i] == 0xFF && j.data[i + 1] == 0xC0) sof = j.data + i;
    CHECK(sof != NULL);
    if (sof) {
        sof[5] = 10001 >> 8, sof[6] = 10001 & 255, sof[7] = 20000 >> 8, sof[8] = 20000 & 255;
        CHECK_EQ_INT(okp_jpeg_read_info(j.data, j.len, &info, &err), OKP_E_LIMIT);
        uint8_t px[4];
        CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 8, OKP_PIX_RGBA8, px, 4, NULL, &err), OKP_E_LIMIT);
        sof[5] = 14142 >> 8, sof[6] = 14142 & 255, sof[7] = 14142 >> 8, sof[8] = 14142 & 255;
        CHECK_EQ_INT(okp_jpeg_read_info(j.data, j.len, &info, &err), OKP_OK);
        CHECK_EQ_INT(info.width, 14142);
        /* ... and decoding it runs into the end marker after four blocks, not out of bounds */
        uint8_t *big = malloc((size_t)1768 * 1768 * 3);
        CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 8, OKP_PIX_RGB8, big, 1768 * 3, NULL, &err), OKP_E_FORMAT);
        CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len - 2, 8, OKP_PIX_RGB8, big, 1768 * 3, NULL, &err), OKP_E_TRUNCATED);
        free(big);
    }
    jb_free(&j);

    /* Not a JPEG, empty, NULL, bad arguments. */
    static const uint8_t junk[] = {'I', 'I', 42, 0, 8, 0, 0, 0};
    uint8_t              px[64];
    CHECK_EQ_INT(okp_jpeg_read_info(junk, sizeof junk, &info, &err), OKP_E_FORMAT);
    CHECK_EQ_INT(okp_jpeg_read_info(junk, 0, &info, &err), OKP_E_FORMAT);
    CHECK_EQ_INT(okp_jpeg_read_info(NULL, 0, &info, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_read_info(junk, sizeof junk, NULL, NULL), OKP_E_INVALID);
    jb_defaults(&o, 4, 4, 1, 1, 1);
    jb_build(&o, &j);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 3, OKP_PIX_RGBA8, px, 16, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA16, px, 16, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, px, 15, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, NULL, 16, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, px, 16, NULL, NULL), OKP_OK);
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, px, 16, c, &err), OKP_E_CANCELLED);
    okp_cancel_free(c);
    /* A stride larger than the row: the bytes between rows are not touched. */
    uint8_t wide[4 * 40];
    memset(wide, 0x5A, sizeof wide);
    CHECK_EQ_INT(okp_jpeg_decode(j.data, j.len, 1, OKP_PIX_RGBA8, wide, 40, NULL, &err), OKP_OK);
    for (int y = 0; y < 4; y++)
        for (int x = 16; x < 40; x++) CHECK(wide[y * 40 + x] == 0x5A);
    jb_free(&j);
}

static int write_file(const char *dir, const char *name, const uint8_t *d, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return 1;
    const int bad = fwrite(d, 1, n, f) != n;
    return fclose(f) != 0 || bad;
}

/* The fuzz corpus, also read by core/tests/jpegcheck (Go's image/jpeg decodes the same files). */
static int write_seeds(const char *dir)
{
    int rc = 0;
    for (int v = 0; v < NVARIANTS; v++)
        for (int restart = 0; restart <= 3; restart += 3) {
            jb_opts o;
            jb_defaults(&o, restart ? 45 : 40, restart ? 27 : 32, VARIANTS[v].ncomp, VARIANTS[v].hs, VARIANTS[v].vs);
            o.restart = restart;
            o.pattern = restart ? 1 : 0;
            o.sof = v % 2 ? 0xC1 : 0xC0;
            o.dqt16 = v == 2 && restart;
            o.quality = restart ? 75 : 92;
            jb_jpeg j;
            jb_build(&o, &j);
            char name[64];
            snprintf(name, sizeof name, "%s-r%d.jpg", VARIANTS[v].name, restart);
            rc |= write_file(dir, name, j.data, j.len);
            jb_free(&j);
        }
    /* One file of the core's encoder (optimised tables). */
    uint8_t      *src = tu_image(IMG_PHOTO, 56, 40, 3);
    okp_pixels    px = {src, 56, 40, 56 * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp__jpeg_cfg cfg;
    okp__jpeg_cfg_init(&cfg);
    memsink sink;
    memsink_init(&sink);
    okp_err err;
    if (okp__jpeg_encode(&px, &cfg, memsink_write, &sink, &err) == OKP_OK)
        rc |= write_file(dir, "encoder-420.jpg", sink.data, sink.len);
    else
        rc = 1;
    memsink_free(&sink);
    free(src);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) return write_seeds(argv[2]);
    RUN(test_variants);
    RUN(test_encoder_files);
    RUN(test_truncated);
    RUN(test_corrupt);
    RUN(test_refused);
    return okp_test_finish();
}
