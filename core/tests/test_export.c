/*
 * test_export.c - okp_export (WP-A8b; docs/PIPELINE.md section 19): the exported pixels against
 * okp_render of the same params (16-bit exactly, 8-bit to the dither), strips against the whole
 * image, thread counts, stage 14 (an independent double-precision unsharp mask, flat fields,
 * overshoot, monotony, amount 0), every size option, the ICC profile (structure, colorants,
 * curve), EXIF through the container parser (A1) for JPEG and TIFF (what is kept, what is
 * dropped, GPS on and off), TIFF sources (exact round trips, orientations, a colour profile),
 * cancellation, a failing write function and option validation. Decoding the files with
 * independent readers (Go image/jpeg, a Go TIFF check, PIL, lcms) is core/tests/exportcheck.
 */
#include "okp_test.h"
#include "base_build.h"
#include "tiffrgb_build.h"

#include "container/container.h"
#include "decode/tiffrgb.h"
#include "encode/okp_export.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

static okp_ctx *g_ctx;

/* ---- sinks ---- */

typedef struct sink {
    uint8_t    *p;
    size_t      n, cap;
    size_t      fail_after; /* the write function fails once this many bytes are written (0 = never) */
    okp_cancel *cancel;     /* raised at the first write                                      */
} sink;

static int sink_write(void *user, const uint8_t *data, size_t len)
{
    sink *s = user;
    if (s->cancel) okp_cancel_request(s->cancel);
    if (s->fail_after && s->n + len > s->fail_after) return 1;
    if (s->n + len > s->cap) {
        size_t c = s->cap ? s->cap : 4096;
        while (c < s->n + len) c *= 2;
        s->p = realloc(s->p, c);
        s->cap = c;
    }
    memcpy(s->p + s->n, data, len);
    s->n += len;
    return 0;
}

static okp_export_opts eopts(uint32_t format, uint32_t flags)
{
    okp_export_opts o;
    memset(&o, 0, sizeof o);
    o.format = format;
    o.flags = flags;
    return o;
}

static int export_to(okp_image *img, const okp_params *p, const okp_export_opts *o, sink *s)
{
    okp_err err;
    memset(s, 0, sizeof *s);
    int rc = okp_export(img, p, o, sink_write, s, &err);
    if (rc != OKP_OK) fprintf(stderr, "  okp_export: %s: %s\n", okp_status_name(rc), err.msg);
    return rc;
}

/* The pixels of an exported TIFF, read back with the baseline reader: RGB samples, 8 or 16 bit. */
typedef struct pixels {
    uint32_t w, h, bits;
    uint8_t *p; /* w * h * 3 samples */
} pixels;

static int read_tiff(const sink *s, pixels *out)
{
    memset(out, 0, sizeof *out);
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(g_ctx, s->p, s->n, &img, &err) != OKP_OK) return -1;
    okp__tiffrgb t;
    int rc = okp__tiffrgb_open(&t, img, &err);
    if (rc == OKP_OK) {
        out->w = t.width;
        out->h = t.height;
        out->bits = t.bits;
        out->p = malloc(t.row_bytes * t.height + 1);
        for (uint32_t b = 0; b < t.nbands && rc == OKP_OK; b++)
            rc = okp__tiffrgb_band(&t, b, out->p + (size_t)b * t.band_h * t.row_bytes, NULL, &err);
    }
    okp__tiffrgb_free(&t);
    okp_close(img);
    return rc == OKP_OK ? 0 : -1;
}

/* okp_render of the whole developed image at 1:1 from the scale-1 base. */
static uint8_t *render_full(okp_image *img, const okp_params *p, okp_pixfmt fmt, uint32_t *w, uint32_t *h)
{
    okp_base *base = NULL;
    okp_err err;
    if (okp_base_build(img, 1, okp_params_lens_flags(p), NULL, &base, &err) != OKP_OK) return NULL;
    okp_render_size(base, p, 0, w, h, &err);
    okp_view v = {0, 0, 1, 1, *w, *h, 0, OKP_CS_SRGB};
    size_t stride = (size_t)*w * okp_pixfmt_bytes(fmt);
    uint8_t *px = malloc(stride * *h);
    if (okp_render(base, p, &v, fmt, px, stride, NULL, &err) != OKP_OK) {
        free(px);
        px = NULL;
    }
    okp_base_free(base);
    return px;
}

static double srgb_oetf(double l);
static double srgb_eotf(double v);

/* ---- sources ---- */

/* A developable DNG (Leica Q2 profile) of W x H with photo-like content, and the metadata an
 * export keeps or drops: Exif (with a MakerNote, a serial number and a UserComment), GPS. */
static uint8_t *make_dng(uint32_t W, uint32_t H, uint32_t orientation, size_t *len)
{
    tb_file *f = calloc(1, sizeof *f);
    tb_init(f, 0);
    int ifd0 = tb_ifd(f), exif = tb_ifd(f), gps = tb_ifd(f);
    tb_chain(f, ifd0);
    uint8_t *strip = malloc((size_t)W * H * 2);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            double u = (double)x / W, v = (double)y / H;
            double val = 900 + 5000 * (0.5 + 0.5 * sin(7 * u + 3 * v)) * (((x / 13 + y / 11) & 1) ? 1.4 : 1.0);
            if (y < H / 8) val = 16383;
            uint16_t c = (uint16_t)(val > 16383 ? 16383 : val);
            strip[2 * ((size_t)y * W + x)] = (uint8_t)c;
            strip[2 * ((size_t)y * W + x) + 1] = (uint8_t)(c >> 8);
        }
    int blob = tb_blob(f, strip, (size_t)W * H * 2);
    uint32_t count = W * H * 2;
    tb_bytes(f, ifd0, 0xC612, 1, 4, (uint8_t[]){1, 4, 0, 0});
    tb_ascii(f, ifd0, 0x010F, "OKTEST");
    tb_ascii(f, ifd0, 0x0110, "LEICA Q2");
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){16});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){1});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){32803});
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    tb_ref(f, ifd0, 0x0111, TB_BLOB, blob);
    tb_u32(f, ifd0, 0x0116, 1, &H);
    tb_u32(f, ifd0, 0x0117, 1, &count);
    tb_u16(f, ifd0, 0x0112, 1, (uint16_t[]){(uint16_t)orientation});
    tb_ascii(f, ifd0, 0x013B, "Test Artist");
    tb_ascii(f, ifd0, 0x8298, "CC0");
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, (uint8_t[])BB_RGGB);
    tb_u16(f, ifd0, 0xC619, 2, (uint16_t[]){2, 2});
    tb_u16(f, ifd0, 0xC61A, 4, (uint16_t[]){512, 512, 512, 512});
    tb_u32(f, ifd0, 0xC61D, 1, (uint32_t[]){16383});
    tb_rat(f, ifd0, 0xC628, 5, 3, (int32_t[]){5000, 10000, 10000, 10000, 6250, 10000});
    tb_ref(f, ifd0, 0x8769, TB_IFD, exif);
    tb_ref(f, ifd0, 0x8825, TB_IFD, gps);
    tb_rat(f, exif, 0x829A, 5, 1, (int32_t[]){1, 250});
    tb_rat(f, exif, 0x829D, 5, 1, (int32_t[]){17, 10});
    tb_u16(f, exif, 0x8827, 1, (uint16_t[]){400});
    tb_ascii(f, exif, 0x9003, "2026:01:02 03:04:05");
    tb_ascii(f, exif, 0x9011, "+09:00");
    tb_ascii(f, exif, 0x9291, "42");
    tb_rat(f, exif, 0x920A, 5, 1, (int32_t[]){28, 1});
    tb_u16(f, exif, 0xA405, 1, (uint16_t[]){28});
    tb_ascii(f, exif, 0xA434, "OKTEST 1:1.7/28");
    tb_bytes(f, exif, 0x927C, 7, 16, "MAKERNOTE-BYTES!");
    tb_ascii(f, exif, 0xA431, "SERIAL-12345");
    tb_bytes(f, exif, 0x9286, 7, 12, "ASCII\0\0\0hey!");
    tb_bytes(f, gps, 0x0000, 1, 4, (uint8_t[]){2, 3, 0, 0});
    tb_ascii(f, gps, 0x0001, "N");
    tb_rat(f, gps, 0x0002, 5, 3, (int32_t[]){35, 1, 39, 1, 2952, 100});
    tb_ascii(f, gps, 0x0003, "E");
    tb_rat(f, gps, 0x0004, 5, 3, (int32_t[]){139, 1, 41, 1, 3000, 100});
    tb_bytes(f, gps, 0x0005, 1, 1, (uint8_t[]){0});
    tb_rat(f, gps, 0x0006, 5, 1, (int32_t[]){40, 1});
    uint8_t *p = tb_layout(f, len);
    free(strip);
    free(f);
    return p;
}

static okp_image *open_bytes(const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(g_ctx, p, n, &img, &err) != OKP_OK) {
        fprintf(stderr, "  open: %s\n", err.msg);
        return NULL;
    }
    return img;
}

static okp_params params_nosharpen(void)
{
    okp_params p;
    okp_params_init(&p);
    p.sharpen_amount = 0;
    return p;
}

/* ---- export against okp_render ---- */

static void compare_with_render(okp_image *img, const okp_params *p, const char *what)
{
    uint32_t w, h;
    uint8_t *ref16 = render_full(img, p, OKP_PIX_RGB16, &w, &h), *ref8 = render_full(img, p, OKP_PIX_RGB8, &w, &h);
    CHECK(ref16 && ref8);
    sink s;
    okp_export_opts o = eopts(OKP_EXPORT_TIFF16, OKP_EXPORT_NO_SHARPEN);
    CHECK_EQ_INT(export_to(img, p, &o, &s), OKP_OK);
    pixels px;
    CHECK_EQ_INT(read_tiff(&s, &px), 0);
    CHECK_EQ_INT(px.w, w);
    CHECK_EQ_INT(px.h, h);
    if (ref16 && px.p && px.w == w && px.h == h) {
        int same = memcmp(px.p, ref16, (size_t)w * h * 6) == 0;
        CHECK(same);
        if (!same) fprintf(stderr, "  %s: 16-bit export differs from okp_render\n", what);
    }
    free(px.p);
    free(s.p);
    /* 8 bit: the export quantises the 16-bit render with the same dither at the same pixel
     * positions; it can differ from a direct 8-bit render by one code where the 16-bit rounding
     * crosses a decision point. */
    o = eopts(OKP_EXPORT_TIFF8, OKP_EXPORT_NO_SHARPEN);
    CHECK_EQ_INT(export_to(img, p, &o, &s), OKP_OK);
    CHECK_EQ_INT(read_tiff(&s, &px), 0);
    if (ref8 && px.p && px.w == w && px.h == h) {
        size_t n = (size_t)w * h * 3, diff = 0;
        int worst = 0;
        for (size_t i = 0; i < n; i++) {
            int d = abs((int)px.p[i] - (int)ref8[i]);
            if (d) diff++;
            if (d > worst) worst = d;
        }
        CHECK(worst <= 1);
        CHECK(diff * 200 <= n); /* at most 0.5 % of the samples */
        if (worst > 1 || diff * 200 > n) fprintf(stderr, "  %s: 8-bit worst %d, %zu of %zu differ\n", what, worst, diff, n);
    }
    free(px.p);
    free(s.p);
    free(ref16);
    free(ref8);
}

static void test_matches_render(void)
{
    /* The chart (a base held whole), 300 rows: more than one strip. */
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 200, 300, &chart, &err), OKP_OK);
    okp_params p = params_nosharpen();
    compare_with_render(chart, &p, "chart defaults");
    p.rotate = 90;
    p.flip_h = 1;
    p.crop_x = 0.1f;
    p.crop_w = 0.7f;
    p.crop_h = 0.8f;
    compare_with_render(chart, &p, "chart crop rotate flip");
    p.crop_angle = 7.5f; /* the affine sampler: okp_render itself */
    compare_with_render(chart, &p, "chart crop angle");
    okp_close(chart);

    /* A DNG: the tile-based scale-1 base, read in windows on several threads. */
    size_t len;
    uint8_t *dng = make_dng(150, 330, 6, &len);
    okp_image *img = open_bytes(dng, len);
    CHECK(img != NULL);
    if (img) {
        okp_params q = params_nosharpen();
        q.exposure = 0.7f;
        q.saturation = 20;
        compare_with_render(img, &q, "dng orientation 6");
        q.crop_angle = -4.0f;
        compare_with_render(img, &q, "dng crop angle");
        okp_close(img);
    }
    free(dng);
}

/* ---- threads, strips ---- */

static void test_threads_identical(void)
{
    size_t len;
    uint8_t *dng = make_dng(130, 290, 1, &len);
    okp_params p;
    okp_params_init(&p);
    p.sharpen_amount = 120;
    p.sharpen_radius = 1.7f;
    for (int f = OKP_EXPORT_JPEG; f <= OKP_EXPORT_TIFF16; f++)
        for (int resized = 0; resized <= 1; resized++) {
            sink s[2];
            for (int k = 0; k < 2; k++) {
                okp_ctx_opts co = {0};
                co.threads = k ? 7 : 1;
                okp_ctx *c = okp_ctx_new(&co);
                okp_image *img = NULL;
                okp_err err;
                CHECK_EQ_INT(okp_open_mem(c, dng, len, &img, &err), OKP_OK);
                okp_export_opts o = eopts((uint32_t)f, 0);
                if (resized) o.max_width = 77;
                CHECK_EQ_INT(export_to(img, &p, &o, &s[k]), OKP_OK);
                okp_close(img);
                okp_ctx_free(c);
            }
            CHECK(s[0].n == s[1].n && memcmp(s[0].p, s[1].p, s[0].n) == 0);
            free(s[0].p);
            free(s[1].p);
        }
    free(dng);
}

/* ---- stage 14 ---- */

/* The unsharp mask of docs/PIPELINE.md 19.3 in double precision, directly in 2-D. */
static void ref_sharpen(const uint16_t *in, uint32_t w, uint32_t h, double amount, double radius, double *out)
{
    int T = (int)ceil(3 * radius);
    double wt[64], sum = 0;
    for (int i = -T; i <= T; i++) sum += (wt[i + T] = exp(-0.5 * i * i / (radius * radius)));
    for (int i = 0; i <= 2 * T; i++) wt[i] /= sum;
    double *Y = malloc(sizeof *Y * w * h);
    for (size_t i = 0; i < (size_t)w * h; i++)
        Y[i] = (0.2126 * in[3 * i] + 0.7152 * in[3 * i + 1] + 0.0722 * in[3 * i + 2]) / 65535.0;
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++) {
            double b = 0;
            for (int j = -T; j <= T; j++)
                for (int i = -T; i <= T; i++) {
                    int xx = x + i < 0 ? 0 : x + i >= (int)w ? (int)w - 1 : x + i;
                    int yy = y + j < 0 ? 0 : y + j >= (int)h ? (int)h - 1 : y + j;
                    b += wt[i + T] * wt[j + T] * Y[(size_t)yy * w + xx];
                }
            double d = Y[(size_t)y * w + x] - b;
            for (int c = 0; c < 3; c++) {
                double v = in[3 * ((size_t)y * w + x) + c] / 65535.0 + amount / 100.0 * d;
                out[3 * ((size_t)y * w + x) + c] = v < 0 ? 0 : v > 1 ? 1 : v;
            }
        }
    free(Y);
}

static void test_sharpen_streamed_equals_whole(void)
{
    size_t len;
    uint8_t *dng = make_dng(90, 300, 1, &len);
    okp_image *img = open_bytes(dng, len);
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 160, 280, &chart, &err), OKP_OK);
    static const double CASES[3][2] = {{40, 1.0}, {150, 2.3}, {75, 0.5}};
    for (int src = 0; src < 2; src++)
        for (int k = 0; k < 3; k++) {
            okp_image *im = src ? chart : img;
            okp_params p;
            okp_params_init(&p);
            uint32_t w, h;
            uint16_t *ref = (uint16_t *)render_full(im, &p, OKP_PIX_RGB16, &w, &h);
            p.sharpen_amount = (float)CASES[k][0];
            p.sharpen_radius = (float)CASES[k][1];
            double *want = malloc(sizeof *want * w * h * 3);
            ref_sharpen(ref, w, h, p.sharpen_amount, p.sharpen_radius, want);
            sink s;
            okp_export_opts o = eopts(OKP_EXPORT_TIFF16, 0);
            CHECK_EQ_INT(export_to(im, &p, &o, &s), OKP_OK);
            pixels px;
            CHECK_EQ_INT(read_tiff(&s, &px), 0);
            int worst = 0;
            size_t changed = 0;
            for (size_t i = 0; px.p && i < (size_t)w * h * 3; i++) {
                int got = ((uint16_t *)(void *)px.p)[i];
                int d = abs(got - (int)lround(want[i] * 65535.0));
                if (d > worst) worst = d;
                changed += got != ref[i];
            }
            CHECK(worst <= 1); /* float against double */
            CHECK(changed > 0); /* it did sharpen */
            if (worst > 1) fprintf(stderr, "  sharpen src %d case %d: worst %d codes\n", src, k, worst);
            free(px.p);
            free(s.p);
            free(want);
            free(ref);
        }
    okp_close(chart);
    okp_close(img);
    free(dng);
}

static void test_sharpen_properties(void)
{
    okp__sharpen sh;
    CHECK_EQ_INT(okp__sharpen_init(&sh, 0, 1), 0);
    CHECK_EQ_INT(okp__sharpen_init(&sh, 40, 1), 1);
    CHECK_EQ_INT(sh.taps, 3);
    float sum = sh.w[0];
    for (uint32_t i = 1; i <= sh.taps; i++) sum += 2 * sh.w[i];
    CHECK_NEAR(sum, 1.0, 1e-6);

    /* One row through the kernels: a flat field, and a vertical step edge of height 0.5. */
    enum { N = 64 };
    double last_over = 0;
    for (int a = 0; a < 4; a++) {
        okp__sharpen_init(&sh, a == 0 ? 25 : a * 50.0, 1.5);
        float rgb[N * 3], flat[N * 3], y[N], hd[N], out[N * 3];
        const float *rows[64], *hrows[64];
        for (int x = 0; x < N; x++)
            for (int c = 0; c < 3; c++) {
                rgb[3 * x + c] = x < N / 2 ? 0.2f : 0.7f;
                flat[3 * x + c] = c == 0 ? 0.37f : c == 1 ? 0.41f : 0.29f;
            }
        /* flat: every row identical */
        okp__sharpen_luma(flat, y, N);
        okp__sharpen_hdiff(&sh, y, hd, N);
        for (uint32_t j = 0; j <= 2 * sh.taps; j++) {
            rows[j] = y;
            hrows[j] = hd;
        }
        okp__sharpen_row(&sh, rows, hrows, flat, out, N);
        CHECK(memcmp(out, flat, sizeof out) == 0); /* exactly untouched */
        /* step */
        okp__sharpen_luma(rgb, y, N);
        okp__sharpen_hdiff(&sh, y, hd, N);
        okp__sharpen_row(&sh, rows, hrows, rgb, out, N);
        double over = 0, under = 0;
        for (int x = 0; x < N; x++) {
            if (out[3 * x] > 0.7f) over = fmax(over, out[3 * x] - 0.7);
            if (out[3 * x] < 0.2f) under = fmax(under, 0.2 - out[3 * x]);
            CHECK(out[3 * x] == out[3 * x + 1] && out[3 * x] == out[3 * x + 2]); /* grey stays grey */
        }
        CHECK(over > 0 && under > 0);
        CHECK(over <= sh.k * 0.5 * 0.5 + 1e-6); /* at most k * step / 2 */
        CHECK(under <= sh.k * 0.5 * 0.5 + 1e-6);
        CHECK(over > last_over);                 /* monotone in amount */
        last_over = over;
        /* Far from the edge nothing changes. */
        CHECK(out[0] == 0.2f && out[3 * (N - 1)] == 0.7f);
    }

    /* Through okp_export: amount 0 is the same file as NO_SHARPEN; sharpening keeps flat areas
     * (the chart's flat patches, black and white) exactly. */
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 240, 160, &chart, &err), OKP_OK);
    okp_params p0;
    okp_params_init(&p0);
    p0.sharpen_amount = 0;
    sink a, b;
    okp_export_opts o = eopts(OKP_EXPORT_TIFF16, 0);
    CHECK_EQ_INT(export_to(chart, &p0, &o, &a), OKP_OK);
    p0.sharpen_amount = 150;
    o.flags = OKP_EXPORT_NO_SHARPEN;
    CHECK_EQ_INT(export_to(chart, &p0, &o, &b), OKP_OK);
    CHECK(a.n == b.n && memcmp(a.p, b.p, a.n) == 0);
    free(b.p);
    o.flags = 0;
    CHECK_EQ_INT(export_to(chart, &p0, &o, &b), OKP_OK);
    pixels pa, pb;
    read_tiff(&a, &pa);
    read_tiff(&b, &pb);
    /* The interior of the black bar (top row of bars, 8th of 8) and of the dark grey patch. */
    int flat_same = 1, edge_diff = 0;
    for (uint32_t yy = 10; yy < 40; yy++)
        for (uint32_t xx = 215; xx < 230; xx++)
            for (int c = 0; c < 3; c++) {
                size_t i = ((size_t)yy * 240 + xx) * 3 + c;
                flat_same &= ((uint16_t *)(void *)pa.p)[i] == ((uint16_t *)(void *)pb.p)[i];
            }
    for (size_t i = 0; i < (size_t)240 * 160 * 3; i++) edge_diff |= ((uint16_t *)(void *)pa.p)[i] != ((uint16_t *)(void *)pb.p)[i];
    CHECK(flat_same);
    CHECK(edge_diff);
    free(pa.p);
    free(pb.p);
    free(a.p);
    free(b.p);
    okp_close(chart);
}

/* ---- sizes ---- */

static void jpeg_size(const sink *s, uint32_t *w, uint32_t *h)
{
    *w = *h = 0;
    okp__jpeg_size(s->p, s->n, w, h);
}

static void test_sizes(void)
{
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 300, 200, &chart, &err), OKP_OK);
    static const uint32_t CASES[][4] = {
        /* max_w, max_h, want w, h */
        {0, 0, 300, 200},   {150, 0, 150, 100},  {0, 50, 75, 50},     {100, 100, 100, 67}, {1000, 1000, 300, 200},
        {300, 200, 300, 200}, {299, 0, 299, 199}, {1, 1, 1, 1},       {16, 0, 16, 11},     {0, 199, 299, 199},
    };
    okp_params p;
    okp_params_init(&p);
    for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++)
        for (int f = OKP_EXPORT_JPEG; f <= OKP_EXPORT_TIFF16; f++) {
            okp_export_opts o = eopts((uint32_t)f, 0);
            o.max_width = CASES[i][0];
            o.max_height = CASES[i][1];
            sink s;
            CHECK_EQ_INT(export_to(chart, &p, &o, &s), OKP_OK);
            uint32_t w = 0, h = 0;
            if (f == OKP_EXPORT_JPEG) {
                jpeg_size(&s, &w, &h);
            } else {
                pixels px;
                read_tiff(&s, &px);
                w = px.w;
                h = px.h;
                free(px.p);
            }
            CHECK_EQ_INT(w, CASES[i][2]);
            CHECK_EQ_INT(h, CASES[i][3]);
            free(s.p);
        }

    /* A resized export against a render at the same size, on the smooth rows of the chart
     * (ramp, grey steps' insides, hue sweep): the filters differ (Lanczos-3 in linear light
     * against the render's box), so this is a tolerance, not equality. */
    okp_params q = params_nosharpen();
    q.look = OKP_LOOK_LINEAR;
    okp_export_opts o = eopts(OKP_EXPORT_TIFF8, OKP_EXPORT_NO_SHARPEN);
    o.max_width = 150;
    sink s;
    CHECK_EQ_INT(export_to(chart, &q, &o, &s), OKP_OK);
    pixels px;
    read_tiff(&s, &px);
    okp_base *base = NULL;
    okp_base_build(chart, 1, 0, NULL, &base, &err);
    okp_view v = {0, 0, 1, 1, 150, 100, 0, OKP_CS_SRGB};
    uint8_t *ref = malloc(150 * 100 * 3);
    CHECK_EQ_INT(okp_render(base, &q, &v, OKP_PIX_RGB8, ref, 450, NULL, &err), OKP_OK);
    int worst = 0;
    for (uint32_t y = 34; y < 39; y++) /* the inside of the linear ramp (v = 0.30 .. 0.42) */
        for (uint32_t x = 4; x < 146; x++)
            for (int c = 0; c < 3; c++) {
                int d = abs((int)px.p[(y * 150 + x) * 3 + c] - (int)ref[(y * 150 + x) * 3 + c]);
                if (d > worst) worst = d;
            }
    CHECK(worst <= 2);
    if (worst > 2) fprintf(stderr, "  resized ramp: worst %d\n", worst);
    free(ref);
    free(px.p);
    free(s.p);
    okp_base_free(base);
    okp_close(chart);
}

/* The resize against the documented filter, in double precision: Lanczos-3 widened by the
 * reduction factor, output pixel i centred on source (i + 0.5) * in / out - 0.5, taps past the
 * edge dropped and the weights renormalised, in linear light, clamped (docs/PIPELINE.md 19.2).
 * A 16-bit sRGB TIFF source passes through the export without any other change. */
static double lanczos3(double x)
{
    x = fabs(x);
    if (x < 1e-12) return 1;
    if (x >= 3) return 0;
    const double pi = 3.14159265358979323846;
    return 3 * sin(pi * x) * sin(pi * x / 3) / (pi * pi * x * x);
}

static void ref_axis(uint32_t in, uint32_t out, uint32_t i, double *w, int *lo, int *hi)
{
    double scale = (double)in / out, f = scale > 1 ? scale : 1, c = (i + 0.5) * scale - 0.5, sum = 0;
    *lo = (int)floor(c - 3 * f) + 1;
    *hi = (int)ceil(c + 3 * f) - 1;
    if (*lo < 0) *lo = 0;
    if (*hi > (int)in - 1) *hi = (int)in - 1;
    for (int k = *lo; k <= *hi; k++) sum += (w[k - *lo] = lanczos3((k - c) / f));
    for (int k = *lo; k <= *hi; k++) w[k - *lo] /= sum;
}

static void test_resize_reference(void)
{
    const uint32_t W = 90, H = 70, OW = 37, OH = 29;
    rb_opts o = RB_DEFAULTS;
    o.width = W;
    o.height = H;
    o.bits = 16;
    uint16_t *px = malloc(sizeof *px * W * H * 3);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) {
                double v = 0.5 + 0.4 * sin(x * 0.37 + c) * cos(y * 0.23);
                if ((x / 7 + y / 5) % 2) v *= 0.3; /* hard edges: ringing to clamp */
                px[(y * W + x) * 3 + c] = (uint16_t)lround(v * 65535);
            }
    size_t len;
    uint8_t *f = rb_tiff(px, &o, &len);
    okp_image *img = open_bytes(f, len);
    okp_params p = params_nosharpen();
    okp_export_opts eo = eopts(OKP_EXPORT_TIFF16, 0);
    eo.max_width = OW;
    sink s;
    CHECK_EQ_INT(export_to(img, &p, &eo, &s), OKP_OK);
    pixels out;
    read_tiff(&s, &out);
    CHECK_EQ_INT(out.w, OW);
    CHECK_EQ_INT(out.h, OH);
    double wx[64], wy[64], worst = 0;
    for (uint32_t oy = 0; out.p && oy < OH; oy++) {
        int ylo, yhi;
        ref_axis(H, OH, oy, wy, &ylo, &yhi);
        for (uint32_t ox = 0; ox < OW; ox++) {
            int xlo, xhi;
            ref_axis(W, OW, ox, wx, &xlo, &xhi);
            for (int c = 0; c < 3; c++) {
                double acc = 0;
                for (int y = ylo; y <= yhi; y++)
                    for (int x = xlo; x <= xhi; x++)
                        acc += wy[y - ylo] * wx[x - xlo] * srgb_eotf(px[((size_t)y * W + x) * 3 + c] / 65535.0);
                double want = srgb_oetf(acc < 0 ? 0 : acc > 1 ? 1 : acc) * 65535.0;
                double d = fabs(((uint16_t *)(void *)out.p)[(oy * OW + ox) * 3 + c] - want);
                if (d > worst) worst = d;
            }
        }
    }
    CHECK(worst <= 8); /* float rows and tables against double: 0.012 % */
    if (worst > 8) fprintf(stderr, "  resize reference: worst %.1f codes\n", worst);
    free(out.p);
    free(s.p);
    okp_close(img);
    free(f);
    free(px);
}

/* ---- ICC ---- */

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void test_icc(void)
{
    size_t n, n2;
    const uint8_t *icc = okp__icc_profile(OKP_CS_SRGB, &n);
    CHECK(icc != NULL && n > 132 && n < 4096);
    CHECK_EQ_INT(be32(icc), n);
    CHECK_EQ_INT(be32(icc + 8), 0x02100000u);
    CHECK(memcmp(icc + 12, "mntrRGB XYZ ", 12) == 0);
    CHECK(memcmp(icc + 36, "acsp", 4) == 0);
    CHECK_EQ_INT(be32(icc + 68), 0xF6D6);  /* D50: 0.9642 */
    CHECK_EQ_INT(be32(icc + 72), 0x10000); /* 1.0 */
    CHECK_EQ_INT(be32(icc + 76), 0xD32D);  /* 0.8249 */
    uint32_t count = be32(icc + 128);
    CHECK_EQ_INT(count, 9);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off = be32(icc + 132 + 12 * i + 4), size = be32(icc + 132 + 12 * i + 8);
        CHECK(off >= 132 + 12 * count && off % 4 == 0 && off + size <= n);
    }
    okp__icc_info info;
    CHECK_EQ_INT(okp__icc_parse(icc, n, &info), 0);
    CHECK_EQ_INT(info.kind, OKP__ICC_RGB);
    CHECK_EQ_INT(okp__icc_is_srgb(&info), 1);
    /* Colorants: the published D50 values of sRGB (IEC 61966-2-1 Amendment 1, Bradford). */
    static const double WANT[9] = {0.4361, 0.3851, 0.1431, 0.2225, 0.7169, 0.0606, 0.0139, 0.0971, 0.7141};
    for (int i = 0; i < 9; i++) CHECK_NEAR(info.colorant[i], WANT[i], 2e-4);
    /* R = G = B = 1 is the PCS white exactly: the s15Fixed16 colorants sum to the header's D50
     * (0xF6D6, 0x10000, 0xD32D) without a rounding residue. */
    static const double PCS[3] = {0xF6D6, 0x10000, 0xD32D};
    for (int r = 0; r < 3; r++)
        CHECK_EQ_INT(lround((info.colorant[3 * r] + info.colorant[3 * r + 1] + info.colorant[3 * r + 2]) * 65536.0), PCS[r]);
    for (int k = 0; k <= 100; k++) {
        double x = k / 100.0, want = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
        CHECK_NEAR(okp__icc_curve_eval(&info.trc[1], x), want, 2e-5);
    }
    /* Deterministic: the same bytes every time; Display P3 is a different, valid profile. */
    const uint8_t *p3 = okp__icc_profile(OKP_CS_DISPLAY_P3, &n2);
    CHECK(p3 && n2 > 132);
    CHECK_EQ_INT(okp__icc_parse(p3, n2, &info), 0);
    CHECK_EQ_INT(info.kind, OKP__ICC_RGB);
    CHECK_EQ_INT(okp__icc_is_srgb(&info), 0);
    CHECK(okp__icc_profile(99, &n2) == NULL);
    /* Malformed profiles are refused without reading past the end. */
    uint8_t bad[4096];
    memcpy(bad, icc, n);
    CHECK_EQ_INT(okp__icc_parse(bad, 100, &info), -1);
    bad[3] += 1; /* declared size larger than the bytes */
    CHECK_EQ_INT(okp__icc_parse(bad, n, &info), -1);
    memcpy(bad, icc, n);
    bad[132 + 12 * 3 + 4] = 0xff; /* rXYZ's offset past the end: no matrix / TRC model */
    CHECK_EQ_INT(okp__icc_parse(bad, n, &info), 0);
    CHECK_EQ_INT(info.kind, OKP__ICC_UNKNOWN);
    for (size_t k = 0; k < n; k += 7) (void)okp__icc_parse(icc, k, &info);
}

/* ---- JPEG markers ---- */

/* Finds APPn segment with the identifier `id`; returns its payload after the identifier. */
static const uint8_t *find_app(const sink *s, uint8_t marker, const char *id, size_t idlen, size_t *len)
{
    size_t i = 2;
    while (i + 4 <= s->n && s->p[i] == 0xFF) {
        uint8_t m = s->p[i + 1];
        size_t l = ((size_t)s->p[i + 2] << 8) | s->p[i + 3];
        if (m == 0xDA) break;
        if (m == marker && l >= 2 + idlen && memcmp(s->p + i + 4, id, idlen) == 0) {
            *len = l - 2 - idlen;
            return s->p + i + 4 + idlen;
        }
        i += 2 + l;
    }
    return NULL;
}

/* Metadata JSON of a TIFF structure (an exported TIFF, or the EXIF block of a JPEG). */
static char *meta_of(const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(g_ctx, p, n, &img, &err) != OKP_OK) return NULL;
    okp_buf b = OKP_BUF_INIT;
    char *s = NULL;
    if (okp_meta_json(img, &b, &err) == OKP_OK) s = strdup((const char *)b.data);
    okp_buf_free(&b);
    okp_close(img);
    return s;
}

static int has(const char *json, const char *want)
{
    int ok = json && strstr(json, want) != NULL;
    if (!ok) fprintf(stderr, "  metadata lacks %s: %s\n", want, json ? json : "(none)");
    return ok;
}

static void check_dropped(const uint8_t *p, size_t n)
{
    okp__container ct;
    okp_err err;
    okp_ctx_opts lim = {0};
    lim.max_pixels = 1u << 30;
    CHECK_EQ_INT(okp__container_parse(&ct, p, n, &lim, &err), OKP_OK);
    CHECK(ct.exif_ifd >= 0);
    CHECK(okp__tiff_find(&ct.tiff, ct.exif_ifd, 0x927C) == NULL); /* MakerNote */
    CHECK(okp__tiff_find(&ct.tiff, ct.exif_ifd, 0xA431) == NULL); /* BodySerialNumber */
    CHECK(okp__tiff_find(&ct.tiff, ct.exif_ifd, 0x9286) == NULL); /* UserComment */
    CHECK(okp__tiff_find(&ct.tiff, ct.exif_ifd, 0x9291) != NULL); /* SubSecTimeOriginal kept */
    char sw[64];
    CHECK(okp__tiff_tag_str(&ct.tiff, 0, 0x0131, sw, sizeof sw) > 0 && strncmp(sw, "OKPhotos ", 9) == 0);
    CHECK(okp__tiff_tag_str(&ct.tiff, 0, 0x013B, sw, sizeof sw) > 0 && strcmp(sw, "Test Artist") == 0);
    uint32_t v = 0;
    CHECK(okp__tiff_tag_u32(&ct.tiff, ct.exif_ifd, 0xA001, &v) == 0 && v == 1); /* ColorSpace sRGB */
    /* No thumbnail IFD: the chain ends at IFD0. */
    int chain = 0;
    for (uint32_t i = 0; i < ct.tiff.nifd; i++) chain += ct.tiff.ifd[i].role == OKP__IFD_CHAIN;
    CHECK_EQ_INT(chain, 1);
    okp__container_free(&ct);
}

static void test_exif_and_icc_in_files(void)
{
    size_t len, icc_len;
    const uint8_t *icc = okp__icc_profile(OKP_CS_SRGB, &icc_len);
    uint8_t *dng = make_dng(60, 40, 6, &len);
    okp_image *img = open_bytes(dng, len);
    CHECK(img != NULL);
    okp_params p;
    okp_params_init(&p);
    for (int nogps = 0; nogps <= 1; nogps++) {
        /* JPEG: APP1 Exif and APP2 ICC_PROFILE */
        sink s;
        okp_export_opts o = eopts(OKP_EXPORT_JPEG, nogps ? OKP_EXPORT_NO_GPS : 0);
        o.max_width = 30;
        CHECK_EQ_INT(export_to(img, &p, &o, &s), OKP_OK);
        size_t n;
        const uint8_t *exif = find_app(&s, 0xE1, "Exif\0\0", 6, &n);
        CHECK(exif != NULL);
        char *m = exif ? meta_of(exif, n) : NULL;
        CHECK(has(m, "\"make\":\"OKTEST\"") && has(m, "\"model\":\"LEICA Q2\"") && has(m, "\"lens\":\"OKTEST 1:1.7/28\""));
        CHECK(has(m, "\"captured_at\":\"2026-01-02T03:04:05\"") && has(m, "\"utc_offset\":\"+09:00\""));
        CHECK(has(m, "\"iso\":400") && has(m, "\"shutter\":0.004") && has(m, "\"aperture\":1.7") && has(m, "\"focal\":28"));
        CHECK(has(m, "\"focal35\":28") && has(m, "\"orientation\":1"));
        if (nogps) CHECK(has(m, "\"gps\":null"));
        else CHECK(has(m, "\"gps\":{\"lat\":35.6582") && has(m, "\"lon\":139.6916") && has(m, "\"alt\":40"));
        free(m);
        if (exif) check_dropped(exif, n);
        const uint8_t *ip = find_app(&s, 0xE2, "ICC_PROFILE\0", 12, &n);
        CHECK(ip != NULL && n == icc_len + 2 && ip[0] == 1 && ip[1] == 1 && memcmp(ip + 2, icc, icc_len) == 0);
        uint32_t w, h;
        jpeg_size(&s, &w, &h);
        /* Orientation 6: the developed image is turned, 40 x 60 at full size, 30 x 45 here. */
        CHECK_EQ_INT(w, 30);
        CHECK_EQ_INT(h, 45);
        free(s.p);

        /* TIFF: the same tags in IFD0 and the Exif / GPS IFDs, ICC as tag 34675. */
        o = eopts(OKP_EXPORT_TIFF16, nogps ? OKP_EXPORT_NO_GPS : 0);
        CHECK_EQ_INT(export_to(img, &p, &o, &s), OKP_OK);
        m = meta_of(s.p, s.n);
        CHECK(has(m, "\"format\":\"tiff\"") && has(m, "\"model\":\"LEICA Q2\"") && has(m, "\"iso\":400"));
        CHECK(has(m, "\"width\":40") && has(m, "\"height\":60") && has(m, "\"orientation\":1"));
        if (nogps) CHECK(has(m, "\"gps\":null"));
        else CHECK(has(m, "\"lat\":35.6582"));
        free(m);
        check_dropped(s.p, s.n);
        okp_image *out = open_bytes(s.p, s.n);
        okp__tiffrgb t;
        CHECK(out && okp__tiffrgb_open(&t, out, NULL) == OKP_OK);
        CHECK(t.icc && t.icc_len == icc_len && memcmp(t.icc, icc, icc_len) == 0);
        CHECK_EQ_INT(t.bits, 16);
        okp__tiffrgb_free(&t);
        okp_close(out);
        free(s.p);
    }
    /* NO_EXIF and NO_ICC: neither segment, neither tag. */
    sink s;
    okp_export_opts o = eopts(OKP_EXPORT_JPEG, OKP_EXPORT_NO_EXIF | OKP_EXPORT_NO_ICC);
    CHECK_EQ_INT(export_to(img, &p, &o, &s), OKP_OK);
    size_t n;
    CHECK(find_app(&s, 0xE1, "Exif\0\0", 6, &n) == NULL);
    CHECK(find_app(&s, 0xE2, "ICC_PROFILE\0", 12, &n) == NULL);
    free(s.p);
    o = eopts(OKP_EXPORT_TIFF8, OKP_EXPORT_NO_EXIF | OKP_EXPORT_NO_ICC);
    CHECK_EQ_INT(export_to(img, &p, &o, &s), OKP_OK);
    char *m = meta_of(s.p, s.n);
    CHECK(has(m, "\"model\":null") && has(m, "\"gps\":null"));
    free(m);
    free(s.p);
    okp_close(img);
    free(dng);

    /* The synthetic chart has no camera metadata: only the generated tags. */
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 64, 48, &chart, &err), OKP_OK);
    o = eopts(OKP_EXPORT_JPEG, 0);
    CHECK_EQ_INT(export_to(chart, &p, &o, &s), OKP_OK);
    const uint8_t *exif = find_app(&s, 0xE1, "Exif\0\0", 6, &n);
    m = exif ? meta_of(exif, n) : NULL;
    CHECK(has(m, "\"make\":null") && has(m, "\"orientation\":1"));
    free(m);
    free(s.p);
    okp_close(chart);
}

/* ---- TIFF sources ---- */

static void test_tiff_sources(void)
{
    okp_params p = params_nosharpen();
    for (int bits = 8; bits <= 16; bits += 8)
        for (int kind = 0; kind < 3; kind++) { /* RGB, grey, grey inverted */
            rb_opts o = RB_DEFAULTS;
            o.width = 45;
            o.height = 150;
            o.bits = (uint32_t)bits;
            o.spp = kind ? 1 : 3;
            o.photometric = kind == 0 ? 2 : kind == 1 ? 1 : 0;
            o.compression = 8;
            o.predictor = 2;
            o.rps = 7;
            size_t n = (size_t)o.width * o.height * o.spp;
            void *px = malloc(n * 2);
            for (size_t i = 0; i < n; i++) {
                uint32_t v = (uint32_t)(i * 2654435761u >> 7);
                if (bits == 8) ((uint8_t *)px)[i] = (uint8_t)v;
                else ((uint16_t *)px)[i] = (uint16_t)v;
            }
            size_t len;
            uint8_t *f = rb_tiff(px, &o, &len);
            okp_image *img = open_bytes(f, len);
            sink s;
            okp_export_opts eo = eopts(bits == 8 ? OKP_EXPORT_TIFF8 : OKP_EXPORT_TIFF16, 0);
            CHECK_EQ_INT(export_to(img, &p, &eo, &s), OKP_OK);
            pixels out;
            CHECK_EQ_INT(read_tiff(&s, &out), 0);
            CHECK_EQ_INT(out.w, o.width);
            CHECK_EQ_INT(out.h, o.height);
            size_t bad = 0;
            const uint32_t maxv = bits == 8 ? 255u : 65535u;
            for (size_t i = 0; out.p && i < (size_t)o.width * o.height; i++)
                for (int c = 0; c < 3; c++) {
                    uint32_t want = bits == 8 ? ((uint8_t *)px)[kind ? i : 3 * i + c] : ((uint16_t *)px)[kind ? i : 3 * i + c];
                    if (kind == 2) want = maxv - want;
                    uint32_t got = bits == 8 ? out.p[3 * i + c] : ((uint16_t *)(void *)out.p)[3 * i + c];
                    bad += got != want;
                }
            CHECK_EQ_INT(bad, 0); /* exact: an untagged scan is sRGB, nothing is converted */
            free(out.p);
            free(s.p);
            okp_close(img);
            free(f);
            free(px);
        }
}

static void test_tiff_orientations(void)
{
    okp_params p = params_nosharpen();
    rb_opts o = RB_DEFAULTS;
    o.width = 7;
    o.height = 5;
    o.compression = 32773;
    uint8_t px[7 * 5 * 3];
    for (int i = 0; i < 7 * 5 * 3; i++) px[i] = (uint8_t)(i * 5 + 1);
    for (uint32_t orient = 1; orient <= 8; orient++) {
        o.orientation = orient;
        size_t len;
        uint8_t *f = rb_tiff(px, &o, &len);
        okp_image *img = open_bytes(f, len);
        sink s;
        okp_export_opts eo = eopts(OKP_EXPORT_TIFF8, 0);
        CHECK_EQ_INT(export_to(img, &p, &eo, &s), OKP_OK);
        pixels out;
        read_tiff(&s, &out);
        const uint32_t W = 7, H = 5, ow = orient >= 5 ? H : W, oh = orient >= 5 ? W : H;
        CHECK_EQ_INT(out.w, ow);
        CHECK_EQ_INT(out.h, oh);
        int bad = 0;
        for (uint32_t y = 0; out.p && y < oh; y++)
            for (uint32_t x = 0; x < ow; x++) {
                /* docs/PIPELINE.md section 6, step 4, at pixel centres */
                uint32_t bx, by;
                switch (orient) {
                case 1: bx = x; by = y; break;
                case 2: bx = W - 1 - x; by = y; break;
                case 3: bx = W - 1 - x; by = H - 1 - y; break;
                case 4: bx = x; by = H - 1 - y; break;
                case 5: bx = y; by = x; break;
                case 6: bx = y; by = H - 1 - x; break;
                case 7: bx = W - 1 - y; by = H - 1 - x; break;
                default: bx = W - 1 - y; by = x; break;
                }
                bad += memcmp(out.p + (y * ow + x) * 3, px + (by * W + bx) * 3, 3) != 0;
            }
        CHECK_EQ_INT(bad, 0);
        if (bad) fprintf(stderr, "  orientation %u wrong\n", (unsigned)orient);
        free(out.p);
        free(s.p);
        okp_close(img);
        free(f);
    }
}

static double srgb_oetf(double l)
{
    return l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055;
}
static double srgb_eotf(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static void test_tiff_icc(void)
{
    /* A 16-bit scan tagged Display P3: converted to sRGB (in-gamut colours, so no clipping);
     * the same pixels tagged sRGB pass unchanged. */
    size_t p3_len, s_len;
    const uint8_t *p3 = okp__icc_profile(OKP_CS_DISPLAY_P3, &p3_len), *srgb = okp__icc_profile(OKP_CS_SRGB, &s_len);
    okp__icc_info i3, is;
    okp__icc_parse(p3, p3_len, &i3);
    okp__icc_parse(srgb, s_len, &is);
    double inv[9], m[9];
    /* sRGB colorants inverted: XYZ D50 -> linear sRGB, the independent route of the check. */
    {
        const double *a = is.colorant;
        double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
        inv[0] = (a[4] * a[8] - a[5] * a[7]) / det;
        inv[1] = (a[2] * a[7] - a[1] * a[8]) / det;
        inv[2] = (a[1] * a[5] - a[2] * a[4]) / det;
        inv[3] = (a[5] * a[6] - a[3] * a[8]) / det;
        inv[4] = (a[0] * a[8] - a[2] * a[6]) / det;
        inv[5] = (a[2] * a[3] - a[0] * a[5]) / det;
        inv[6] = (a[3] * a[7] - a[4] * a[6]) / det;
        inv[7] = (a[1] * a[6] - a[0] * a[7]) / det;
        inv[8] = (a[0] * a[4] - a[1] * a[3]) / det;
    }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            m[i * 3 + j] = inv[i * 3] * i3.colorant[j] + inv[i * 3 + 1] * i3.colorant[3 + j] + inv[i * 3 + 2] * i3.colorant[6 + j];
    okp_params p = params_nosharpen();
    rb_opts o = RB_DEFAULTS;
    o.width = 32;
    o.height = 4;
    o.bits = 16;
    uint16_t px[32 * 4 * 3];
    for (int i = 0; i < 32 * 4; i++) {
        /* greys and gently saturated colours */
        px[3 * i] = (uint16_t)(20000 + 1300 * (i % 32));
        px[3 * i + 1] = (uint16_t)(18000 + 1100 * (i % 32) + 900 * (i / 32));
        px[3 * i + 2] = (uint16_t)(16000 + 1200 * (i % 32));
    }
    for (int tagged = 0; tagged < 2; tagged++) {
        o.icc = tagged ? p3 : srgb;
        o.icc_len = tagged ? p3_len : s_len;
        size_t len;
        uint8_t *f = rb_tiff(px, &o, &len);
        okp_image *img = open_bytes(f, len);
        sink s;
        okp_export_opts eo = eopts(OKP_EXPORT_TIFF16, 0);
        CHECK_EQ_INT(export_to(img, &p, &eo, &s), OKP_OK);
        pixels out;
        read_tiff(&s, &out);
        double worst = 0;
        for (int i = 0; out.p && i < 32 * 4; i++) {
            double lin[3], want[3];
            for (int c = 0; c < 3; c++) lin[c] = srgb_eotf(px[3 * i + c] / 65535.0);
            for (int c = 0; c < 3; c++) {
                double l = tagged ? m[c * 3] * lin[0] + m[c * 3 + 1] * lin[1] + m[c * 3 + 2] * lin[2] : lin[c];
                want[c] = tagged ? srgb_oetf(l < 0 ? 0 : l > 1 ? 1 : l) * 65535.0 : px[3 * i + c];
                double d = fabs(((uint16_t *)(void *)out.p)[3 * i + c] - want[c]);
                if (d > worst) worst = d;
            }
        }
        if (tagged) CHECK(worst < 40); /* 0.06 %: float LUTs and the profiles' s15Fixed16 colorants */
        else CHECK(worst == 0);        /* sRGB: recognised, passed through */
        if (tagged ? worst >= 40 : worst != 0) fprintf(stderr, "  tagged %d: worst %.1f codes\n", tagged, worst);
        free(out.p);
        free(s.p);
        okp_close(img);
        free(f);
    }
}

static void test_tiff_source_resize_jpeg(void)
{
    rb_opts o = RB_DEFAULTS;
    o.width = 400;
    o.height = 300;
    o.compression = 5;
    o.tile_w = o.tile_h = 64;
    uint8_t *px = malloc(400 * 300 * 3);
    for (int i = 0; i < 400 * 300 * 3; i++) px[i] = (uint8_t)((i / 3 % 400) * 255 / 399);
    size_t len;
    uint8_t *f = rb_tiff(px, &o, &len);
    okp_image *img = open_bytes(f, len);
    okp_params p;
    okp_params_init(&p);
    sink s;
    okp_export_opts eo = eopts(OKP_EXPORT_JPEG, 0);
    eo.max_width = eo.max_height = 128;
    CHECK_EQ_INT(export_to(img, &p, &eo, &s), OKP_OK);
    uint32_t w, h;
    jpeg_size(&s, &w, &h);
    CHECK_EQ_INT(w, 128);
    CHECK_EQ_INT(h, 96);
    free(s.p);
    okp_close(img);
    free(f);
    free(px);
}

/* ---- errors ---- */

static void test_errors(void)
{
    okp_image *chart = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 300, 300, &chart, &err), OKP_OK);
    okp_params p;
    okp_params_init(&p);
    okp_export_opts o = eopts(OKP_EXPORT_JPEG, 0);
    sink s = {0};
    CHECK_EQ_INT(okp_export(NULL, &p, &o, sink_write, &s, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_export(chart, NULL, &o, sink_write, &s, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_export(chart, &p, NULL, sink_write, &s, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_export(chart, &p, &o, NULL, &s, &err), OKP_E_INVALID);
    static const struct { uint32_t format; int32_t q; uint32_t ss, flags, cs; int want; } BAD[] = {
        {0, 0, 0, 0, 0, OKP_E_INVALID},   {4, 0, 0, 0, 0, OKP_E_INVALID},        {1, -1, 0, 0, 0, OKP_E_INVALID},
        {1, 101, 0, 0, 0, OKP_E_INVALID}, {1, 0, 3, 0, 0, OKP_E_INVALID},        {1, 0, 0, 0x20, 0, OKP_E_INVALID},
        {1, 0, 0, 0, 2, OKP_E_INVALID},   {2, 0, 0, 0, OKP_CS_DISPLAY_P3, OKP_E_UNSUPPORTED},
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        okp_export_opts b = eopts(BAD[i].format, BAD[i].flags);
        b.jpeg_quality = BAD[i].q;
        b.jpeg_subsampling = BAD[i].ss;
        b.colorspace = BAD[i].cs;
        CHECK_EQ_INT(okp_export(chart, &p, &b, sink_write, &s, &err), BAD[i].want);
        CHECK_EQ_INT(s.n, 0); /* nothing written */
    }
    okp_params q = p;
    q.sharpen_amount = 151;
    CHECK_EQ_INT(okp_export(chart, &q, &o, sink_write, &s, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "sharpen.amount");
    q = p;
    q.sharpen_radius = NAN;
    CHECK_EQ_INT(okp_export(chart, &q, &o, sink_write, &s, &err), OKP_E_PARAMS);
    q = p;
    q.rotate = 45;
    CHECK_EQ_INT(okp_export(chart, &q, &o, sink_write, &s, &err), OKP_E_INVALID);

    /* Cancel: raised before, and raised by the first write (after the header). */
    okp_cancel *c = okp_cancel_new();
    for (int f = OKP_EXPORT_JPEG; f <= OKP_EXPORT_TIFF16; f++) {
        okp_cancel_reset(c);
        okp_cancel_request(c);
        okp_export_opts b = eopts((uint32_t)f, 0);
        b.cancel = c;
        memset(&s, 0, sizeof s);
        CHECK_EQ_INT(okp_export(chart, &p, &b, sink_write, &s, &err), OKP_E_CANCELLED);
        CHECK_EQ_INT(s.n, 0);
        okp_cancel_reset(c);
        if (f != OKP_EXPORT_JPEG) {
            /* The TIFF writer writes its header first: the first write raises the flag. (The
             * JPEG encoder buffers its output and writes at the end; see test_cancel_thread.) */
            s.cancel = c;
            CHECK_EQ_INT(okp_export(chart, &p, &b, sink_write, &s, &err), OKP_E_CANCELLED);
            free(s.p);
        }
        /* A failing write function: at once, and in the middle of the pixels. */
        memset(&s, 0, sizeof s);
        s.fail_after = 1;
        b.cancel = NULL;
        CHECK_EQ_INT(okp_export(chart, &p, &b, sink_write, &s, &err), OKP_E_IO);
        free(s.p);
        memset(&s, 0, sizeof s);
        s.fail_after = f == OKP_EXPORT_JPEG ? 20000 : 150000;
        CHECK_EQ_INT(okp_export(chart, &p, &b, sink_write, &s, &err), OKP_E_IO);
        free(s.p);
    }
    okp_cancel_free(c);
    okp_close(chart);

    /* Images that cannot be developed give the base's error. */
    uint16_t cfa[64 * 64] = {0};
    bb_opts bo = BB_DEFAULTS;
    bo.len_adjust = 1000;
    size_t len;
    uint8_t *trunc = bb_dng(cfa, 64, 64, &bo, &len);
    okp_image *img = open_bytes(trunc, len);
    memset(&s, 0, sizeof s);
    CHECK_EQ_INT(okp_export(img, &p, &o, sink_write, &s, &err), OKP_E_TRUNCATED);
    okp_close(img);
    free(trunc);
    bo = (bb_opts)BB_DEFAULTS;
    bo.model = "NO SUCH CAMERA";
    uint8_t *unk = bb_dng(cfa, 64, 64, &bo, &len);
    img = open_bytes(unk, len);
    CHECK_EQ_INT(okp_export(img, &p, &o, sink_write, &s, &err), OKP_E_UNSUPPORTED);
    okp_close(img);
    free(unk);
    /* A TIFF the reader does not read: unsupported, not a crash. */
    rb_opts ro = RB_DEFAULTS;
    ro.compression = 7;
    uint8_t px[16 * 8 * 3] = {0};
    uint8_t *f = rb_tiff(px, &ro, &len);
    img = open_bytes(f, len);
    CHECK_EQ_INT(okp_export(img, &p, &o, sink_write, &s, &err), OKP_E_UNSUPPORTED);
    okp_close(img);
    free(f);
    free(s.p);
}

/* Cancel from another thread during a larger export, every format: returns promptly. */
typedef struct canceller {
    okp_cancel *c;
    double      delay;
} canceller;

static void *cancel_later(void *arg)
{
    canceller *k = arg;
    struct timespec ts = {0, (long)(k->delay * 1e9)};
    nanosleep(&ts, NULL);
    okp_cancel_request(k->c);
    return NULL;
}

static void test_cancel_thread(void)
{
    size_t len;
    uint8_t *dng = make_dng(2400, 2000, 1, &len);
    okp_image *img = open_bytes(dng, len);
    okp_params p;
    okp_params_init(&p);
    for (int f = OKP_EXPORT_JPEG; f <= OKP_EXPORT_TIFF16; f++) {
        canceller k = {okp_cancel_new(), 0.005};
        okp_export_opts o = eopts((uint32_t)f, 0);
        o.cancel = k.c;
        o.max_width = f == OKP_EXPORT_TIFF8 ? 700 : 0; /* the resize path too */
        pthread_t t;
        pthread_create(&t, NULL, cancel_later, &k);
        sink s = {0};
        okp_err err;
        int rc = okp_export(img, &p, &o, sink_write, &s, &err);
        pthread_join(t, NULL);
        CHECK_EQ_INT(rc, OKP_E_CANCELLED);
        free(s.p);
        okp_cancel_free(k.c);
    }
    okp_close(img);
    free(dng);
}

/* The TIFF writer's arithmetic: what a 47 MP 16-bit file and the largest renderable image need. */
static void test_tiff_writer_limits(void)
{
    sink s = {0};
    s.fail_after = 1; /* stop at the first write: only the size checks run */
    okp__tiffw *w = NULL;
    okp_err err;
    CHECK_EQ_INT(okp__tiffw_new(8368, 5584, 16, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_E_IO); /* fits */
    CHECK_EQ_INT(okp__tiffw_new(16384, 16384, 16, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_E_IO);
    CHECK_EQ_INT(okp__tiffw_new(30000, 30000, 16, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_E_LIMIT); /* 5.4 GB */
    CHECK_EQ_INT(okp__tiffw_new(0, 10, 8, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__tiffw_new(10, 10, 12, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_E_INVALID);
    s.fail_after = 0;
    CHECK_EQ_INT(okp__tiffw_new(3, 2, 8, NULL, NULL, 0, sink_write, &s, &w, &err), OKP_OK);
    uint8_t row[18] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    CHECK_EQ_INT(okp__tiffw_finish(w, &err), OKP_E_INVALID); /* rows missing */
    CHECK_EQ_INT(okp__tiffw_rows(w, row, 9, 2, &err), OKP_OK);
    CHECK_EQ_INT(okp__tiffw_rows(w, row, 9, 1, &err), OKP_E_INVALID); /* one too many */
    CHECK_EQ_INT(okp__tiffw_finish(w, &err), OKP_OK);
    okp__tiffw_free(w);
    free(s.p);
}

int main(void)
{
    g_ctx = okp_ctx_new(NULL);
    RUN(test_matches_render);
    RUN(test_threads_identical);
    RUN(test_sharpen_streamed_equals_whole);
    RUN(test_sharpen_properties);
    RUN(test_sizes);
    RUN(test_resize_reference);
    RUN(test_icc);
    RUN(test_exif_and_icc_in_files);
    RUN(test_tiff_sources);
    RUN(test_tiff_orientations);
    RUN(test_tiff_icc);
    RUN(test_tiff_source_resize_jpeg);
    RUN(test_errors);
    RUN(test_cancel_thread);
    RUN(test_tiff_writer_limits);
    okp_ctx_free(g_ctx);
    return okp_test_finish();
}
