/*
 * test_layers.c - non-destructive Develop brush layers: no-op bit-exactness, circular shorter-side
 * mask geometry, smoothstep feather, connected polyline segments, sequential paint/erase/re-paint,
 * all 11 local adjustment keys, stack order, geometry/orientation/zoom/tiling alignment,
 * histogram, full export (TIFF16/TIFF8/JPEG, GPU vs CPU), scalar vs SIMD, threads, safety and
 * worst-case 8-layer/256-stroke/8192-point stress.
 */
#include "okp_test.h"
#include "base_build.h"
#include "lens_build.h"

#include "decode/tiffrgb.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static okp_ctx *g_ctx;

static okp_params *parse_json(const char *json)
{
    okp_params *p = calloc(1, sizeof *p);
    CHECK(p != NULL);
    okp_params_init(p);
    if (json) {
        okp_err err;
        int rc = okp_params_parse(json, strlen(json), p, &err);
        if (rc != OKP_OK) {
            fprintf(stderr, "parse failed (%s field=%s): %s\n  json: %s\n", okp_status_name(rc), err.field, err.msg,
                    json);
        }
        CHECK_EQ_INT(rc, OKP_OK);
    }
    return p;
}

static uint8_t *render_base_rgba8(okp_base *base, const okp_params *p, const okp_view *v_in, uint32_t *w, uint32_t *h)
{
    okp_err err;
    okp_view v;
    if (v_in) {
        v = *v_in;
        *w = v.out_w;
        *h = v.out_h;
    } else {
        CHECK_EQ_INT(okp_render_size(base, p, 0, w, h, &err), OKP_OK);
        v = (okp_view){0, 0, 1, 1, *w, *h, 0, OKP_CS_SRGB};
    }
    uint8_t *px = okp_pixels_alloc((size_t)*w * *h * 4);
    CHECK(px != NULL);
    CHECK_EQ_INT(okp_render(base, p, &v, OKP_PIX_RGBA8, px, (size_t)*w * 4, NULL, &err), OKP_OK);
    return px;
}

static uint8_t *render_base_rgb16(okp_base *base, const okp_params *p, uint32_t *w, uint32_t *h)
{
    okp_err err;
    CHECK_EQ_INT(okp_render_size(base, p, 0, w, h, &err), OKP_OK);
    okp_view v = {0, 0, 1, 1, *w, *h, 0, OKP_CS_SRGB};
    uint8_t *px = okp_pixels_alloc((size_t)*w * *h * 6);
    CHECK(px != NULL);
    CHECK_EQ_INT(okp_render(base, p, &v, OKP_PIX_RGB16, px, (size_t)*w * 6, NULL, &err), OKP_OK);
    return px;
}

static const uint8_t *px_at(const uint8_t *px, uint32_t w, uint32_t x, uint32_t y)
{
    return px + ((size_t)y * w + x) * 4;
}

static const uint16_t *px16_at(const uint8_t *px, uint32_t w, uint32_t x, uint32_t y)
{
    return ((const uint16_t *)px) + ((size_t)y * w + x) * 3;
}

static double srgb_eotf(double e)
{
    return e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4);
}

/* Adds EXIF Orientation tag (0x0112) to a synthetic DNG. */
static void add_orientation(tb_file *f, int ifd0, void *arg)
{
    uint16_t ori = *(uint16_t *)arg;
    tb_u16(f, ifd0, 0x0112, 1, &ori);
}

/* Uniform neutral mid-grey Leica Q2 DNG (W x H). With neutral (5000, 10000, 6250)/10000 and
 * black=512, white=16383, raw values chosen so R_cam = 0.5*G, B_cam = 0.625*G balance to grey. */
static uint8_t *make_flat_dng(uint32_t W, uint32_t H, uint16_t orientation, size_t *len)
{
    uint16_t *cfa = malloc((size_t)W * H * sizeof *cfa);
    CHECK(cfa != NULL);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            int p = ((y & 1u) << 1) | (x & 1u);
            /* RGGB: 0=R, 1=G, 2=G, 3=B. Pick ~20% linear grey in camera space. */
            uint16_t v = (p == 0) ? (uint16_t)(512 + 1600)
                       : (p == 3) ? (uint16_t)(512 + 2000)
                                  : (uint16_t)(512 + 3200);
            cfa[(size_t)y * W + x] = v;
        }
    }
    bb_opts o = BB_DEFAULTS;
    o.extra = add_orientation;
    o.extra_arg = &orientation;
    uint8_t *buf = bb_dng(cfa, W, H, &o, len);
    free(cfa);
    return buf;
}

/* Structured non-square DNG with a distinct texture and gradient so orientation and export
 * tests see real spatial content. */
static uint8_t *make_scene_dng(uint32_t W, uint32_t H, uint16_t orientation, size_t *len)
{
    uint16_t *cfa = malloc((size_t)W * H * sizeof *cfa);
    CHECK(cfa != NULL);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            double u = (double)x / W, v = (double)y / H;
            double base = 900.0 + 4800.0 * (0.4 + 0.35 * sin(6.0 * u + 2.5 * v) + 0.25 * u);
            int p = ((y & 1u) << 1) | (x & 1u);
            double scale = (p == 0) ? 0.55 : (p == 3) ? 0.65 : 1.0;
            double val = 512.0 + base * scale;
            if (val > 16383.0) val = 16383.0;
            cfa[(size_t)y * W + x] = (uint16_t)val;
        }
    }
    bb_opts o = BB_DEFAULTS;
    o.extra = add_orientation;
    o.extra_arg = &orientation;
    uint8_t *buf = bb_dng(cfa, W, H, &o, len);
    free(cfa);
    return buf;
}

typedef struct sink {
    uint8_t *p;
    size_t   n, cap;
} sink;

static int sink_write(void *user, const uint8_t *data, size_t len)
{
    sink *s = user;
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

static int read_tiff_samples(const sink *s, uint32_t *w, uint32_t *h, uint32_t *bits, uint8_t **out)
{
    *out = NULL;
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(g_ctx, s->p, s->n, &img, &err) != OKP_OK) return -1;
    okp__tiffrgb t;
    int rc = okp__tiffrgb_open(&t, img, &err);
    if (rc == OKP_OK) {
        *w = t.width;
        *h = t.height;
        *bits = t.bits;
        *out = malloc(t.row_bytes * t.height + 1);
        for (uint32_t b = 0; b < t.nbands && rc == OKP_OK; b++)
            rc = okp__tiffrgb_band(&t, b, *out + (size_t)b * t.band_h * t.row_bytes, NULL, &err);
    }
    okp__tiffrgb_free(&t);
    okp_close(img);
    return rc == OKP_OK ? 0 : -1;
}

/* 1. Hidden, empty, erase-only, neutral, and unpainted areas must be bit-identical to no-layer renders. */
static void test_noop_bit_exact(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 480, 320, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);

    okp_params *ref_p = parse_json("{\"look\":\"linear\"}");
    uint32_t w, h;
    uint8_t *ref8 = render_base_rgba8(base, ref_p, NULL, &w, &h);
    uint8_t *ref16 = render_base_rgb16(base, ref_p, &w, &h);

    static const char *const noop_docs[] = {
        "{\"look\":\"linear\",\"layers\":[]}",
        /* hidden layer with strong adjustment */
        "{\"look\":\"linear\",\"layers\":[{\"visible\":false,\"adjustments\":{\"exposure\":2,\"saturation\":-100},"
        "\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}",
        /* empty strokes */
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":2},\"strokes\":[]}]}",
        /* erase-only layer */
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":2},"
        "\"strokes\":[{\"erase\":true,\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}",
        /* neutral adjustments including explicit as_shot (inherit) */
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"as_shot\"},\"exposure\":0},"
        "\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}",
    };
    for (unsigned i = 0; i < sizeof noop_docs / sizeof noop_docs[0]; i++) {
        okp_params *p = parse_json(noop_docs[i]);
        uint32_t tw, th;
        uint8_t *got8 = render_base_rgba8(base, p, NULL, &tw, &th);
        uint8_t *got16 = render_base_rgb16(base, p, &tw, &th);
        CHECK_EQ_INT(tw, w);
        CHECK_EQ_INT(th, h);
        CHECK(memcmp(got8, ref8, (size_t)w * h * 4) == 0);
        CHECK(memcmp(got16, ref16, (size_t)w * h * 6) == 0);
        okp_pixels_free(got8);
        okp_pixels_free(got16);
        free(p);
    }

    /* Layer WB equal to global WB (daylight over daylight) is also a bit-exact no-op. */
    okp_params *gday = parse_json("{\"look\":\"linear\",\"wb\":{\"mode\":\"daylight\"}}");
    okp_params *lday = parse_json(
        "{\"look\":\"linear\",\"wb\":{\"mode\":\"daylight\"},"
        "\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"daylight\"}},"
        "\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}");
    uint8_t *gday16 = render_base_rgb16(base, gday, &w, &h);
    uint8_t *lday16 = render_base_rgb16(base, lday, &w, &h);
    CHECK(memcmp(gday16, lday16, (size_t)w * h * 6) == 0);
    okp_pixels_free(gday16);
    okp_pixels_free(lday16);
    free(gday);
    free(lday);

    /* A localized dab at top-left leaves all pixels outside its radius bit-identical. */
    okp_params *dab = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":2},"
        "\"strokes\":[{\"size\":0.2,\"feather\":0,\"points\":[[0.15,0.2]]}]}]}");
    uint8_t *dab16 = render_base_rgb16(base, dab, &w, &h);
    /* Dab center: (0.15*480, 0.2*320) = (72, 64), radius = 0.1*320 = 32 px. */
    int changed_inside = 0, changed_outside = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            double dx = (x + 0.5) - 72.0, dy = (y + 0.5) - 64.0;
            double d = hypot(dx, dy);
            int diff = memcmp(px16_at(dab16, w, x, y), px16_at(ref16, w, x, y), 6) != 0;
            if (d < 29.0 && diff) changed_inside++;
            if (d > 33.0 && diff) changed_outside++;
        }
    }
    CHECK(changed_inside > 2000);
    CHECK_EQ_INT(changed_outside, 0);

    okp_pixels_free(dab16);
    okp_pixels_free(ref8);
    okp_pixels_free(ref16);
    free(dab);
    free(ref_p);
    okp_base_free(base);
    okp_close(img);
}

/* 2. True circular dab scaled by shorter uncropped upright side, and exact smoothstep feathering. */
static void test_dab_circle_and_feather(void)
{
    size_t len = 0;
    uint8_t *dng = make_flat_dng(300, 200, 1, &len); /* shorter side S = 200 */
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(g_ctx, dng, len, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);

    okp_params *p_base = parse_json("{\"look\":\"linear\"}");
    okp_params *p_full = parse_json("{\"look\":\"linear\",\"exposure\":1}");
    uint32_t w, h;
    uint8_t *base16 = render_base_rgb16(base, p_base, &w, &h);
    uint8_t *full16 = render_base_rgb16(base, p_full, &w, &h);
    CHECK_EQ_INT(w, 300);
    CHECK_EQ_INT(h, 200);
    const uint16_t base_v = px16_at(base16, w, 150, 100)[1];
    const uint16_t full_v = px16_at(full16, w, 150, 100)[1];
    CHECK(full_v > base_v + 5000);

    /* Hard dab: center (0.5, 0.5) = (150, 100), size = 0.4 -> diameter 80 px -> radius 40 px
     * on BOTH axes (NOT 60 px along the longer x axis!). */
    okp_params *p_hard = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}");
    uint8_t *hard16 = render_base_rgb16(base, p_hard, &w, &h);
    /* Inside at +38 px along x and y -> exact full_v. */
    CHECK_EQ_INT(px16_at(hard16, w, 188, 100)[1], full_v);
    CHECK_EQ_INT(px16_at(hard16, w, 111, 100)[1], full_v);
    CHECK_EQ_INT(px16_at(hard16, w, 150, 138)[1], full_v);
    CHECK_EQ_INT(px16_at(hard16, w, 150, 61)[1], full_v);
    /* Outside at +42 px along x and y -> exact base_v (proves circle, not ellipse!). */
    CHECK_EQ_INT(px16_at(hard16, w, 192, 100)[1], base_v);
    CHECK_EQ_INT(px16_at(hard16, w, 107, 100)[1], base_v);
    CHECK_EQ_INT(px16_at(hard16, w, 150, 142)[1], base_v);
    CHECK_EQ_INT(px16_at(hard16, w, 150, 57)[1], base_v);

    /* Soft dab: feather = 0.5 -> solid core r <= 20 px, smoothstep band 20..40 px. */
    okp_params *p_soft = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0.5,\"points\":[[0.5,0.5]]}]}]}");
    uint8_t *soft16 = render_base_rgb16(base, p_soft, &w, &h);
    /* Inside solid core (r = 18.5 < 20): exact full_v. */
    CHECK_EQ_INT(px16_at(soft16, w, 168, 100)[1], full_v);
    /* Outside R (r = 42.5 > 40): exact base_v. */
    CHECK_EQ_INT(px16_at(soft16, w, 192, 100)[1], base_v);
    /* Check smoothstep profile in linear light at 3 points across the 20..40 px band. */
    const double lin_base = srgb_eotf((double)base_v / 65535.0);
    const double lin_full = srgb_eotf((double)full_v / 65535.0);
    static const int offsets[3] = {24, 29, 34}; /* pixel centres at dx = 24.5, 29.5, 34.5; dy = 0.5 */
    for (int i = 0; i < 3; i++) {
        double r = hypot((double)offsets[i] + 0.5, 0.5);
        double u = (40.0 - r) / 20.0;
        double alpha = u * u * (3.0 - 2.0 * u);
        double want_lin = lin_base + alpha * (lin_full - lin_base);
        double got_lin = srgb_eotf((double)px16_at(soft16, w, (uint32_t)(150 + offsets[i]), 100)[1] / 65535.0);
        CHECK_NEAR(got_lin, want_lin, 1e-3);
    }

    /* Full feather = 1.0 -> soft all the way from r = 0 to r = 40 px. */
    okp_params *p_f1 = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.4,\"feather\":1,\"points\":[[0.5,0.5]]}]}]}");
    uint8_t *f1_16 = render_base_rgb16(base, p_f1, &w, &h);
    double r_mid = hypot(19.5, 0.5); /* near R/2 = 20 */
    double u_mid = (40.0 - r_mid) / 40.0;
    double alpha_mid = u_mid * u_mid * (3.0 - 2.0 * u_mid);
    double got_mid = srgb_eotf((double)px16_at(f1_16, w, 169, 100)[1] / 65535.0);
    CHECK_NEAR(got_mid, lin_base + alpha_mid * (lin_full - lin_base), 1e-3);
    CHECK_EQ_INT(px16_at(f1_16, w, 192, 100)[1], base_v);

    okp_pixels_free(base16);
    okp_pixels_free(full16);
    okp_pixels_free(hard16);
    okp_pixels_free(soft16);
    okp_pixels_free(f1_16);
    free(p_base);
    free(p_full);
    free(p_hard);
    free(p_soft);
    free(p_f1);
    okp_base_free(base);
    okp_close(img);
    free(dng);
}

/* 3. Connected polyline segments, max within stroke, sequential paint/erase/re-paint. */
static void test_polyline_and_paint_erase(void)
{
    size_t len = 0;
    uint8_t *dng = make_flat_dng(300, 200, 1, &len);
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(g_ctx, dng, len, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);

    okp_params *p_base = parse_json("{\"look\":\"linear\"}");
    okp_params *p_full = parse_json("{\"look\":\"linear\",\"exposure\":1}");
    uint32_t w, h;
    uint8_t *base16 = render_base_rgb16(base, p_base, &w, &h);
    uint8_t *full16 = render_base_rgb16(base, p_full, &w, &h);
    const uint16_t base_v = px16_at(base16, w, 150, 100)[1];
    const uint16_t full_v = px16_at(full16, w, 150, 100)[1];

    /* Connected segment (0.2, 0.5) -> (0.8, 0.5), size 0.1 -> radius 10 px. Continuous with no gaps. */
    okp_params *p_seg = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.1,\"feather\":0,\"points\":[[0.2,0.5],[0.8,0.5]]}]}]}");
    okp_params *p_overlap = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},"
        "\"strokes\":[{\"size\":0.1,\"feather\":0,\"points\":[[0.2,0.5],[0.8,0.5],[0.2,0.5]]}]}]}");
    uint8_t *seg16 = render_base_rgb16(base, p_seg, &w, &h);
    uint8_t *ov16 = render_base_rgb16(base, p_overlap, &w, &h);
    /* Self-overlapping polyline combines by max -> bit-identical to single pass! */
    CHECK(memcmp(seg16, ov16, (size_t)w * h * 6) == 0);
    for (uint32_t x = 60; x <= 240; x += 15) CHECK_EQ_INT(px16_at(seg16, w, x, 100)[1], full_v);
    CHECK_EQ_INT(px16_at(seg16, w, 150, 88)[1], base_v);
    CHECK_EQ_INT(px16_at(seg16, w, 150, 112)[1], base_v);

    /* Sequential paint -> hard erase -> soft erase -> re-paint. */
    okp_params *p_seq = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1},\"strokes\":["
        "{\"erase\":false,\"size\":0.2,\"feather\":0,\"points\":[[0.2,0.5],[0.8,0.5]]},"
        "{\"erase\":true,\"size\":0.1,\"feather\":0,\"points\":[[0.5,0.2],[0.5,0.8]]},"
        "{\"erase\":true,\"size\":0.2,\"feather\":1,\"points\":[[0.7,0.5]]},"
        "{\"erase\":false,\"size\":0.04,\"feather\":0,\"points\":[[0.5,0.5]]}"
        "]}]}");
    uint8_t *seq16 = render_base_rgb16(base, p_seq, &w, &h);
    /* Left untouched by erasers: full_v. */
    CHECK_EQ_INT(px16_at(seq16, w, 75, 100)[1], full_v);
    /* Center re-painted over hard erase: full_v! */
    CHECK_EQ_INT(px16_at(seq16, w, 150, 100)[1], full_v);
    /* Just below re-paint (y = 100 + 10 = 110, still inside hard erase bar, radius 4 < 10): base_v! */
    CHECK_EQ_INT(px16_at(seq16, w, 150, 110)[1], base_v);
    /* Soft eraser centered at (210, 100) with R = 20, feather = 1:
     * at (210, 110) (r ~ 10.01 -> u ~ 0.5 -> alpha ~ 0.5), mask = 1 * (1 - alpha) ~ 0.5. */
    const double lin_base = srgb_eotf((double)base_v / 65535.0);
    const double lin_full = srgb_eotf((double)full_v / 65535.0);
    double r = hypot(0.5, 10.5);
    double u = (20.0 - r) / 20.0;
    double erase_a = u * u * (3.0 - 2.0 * u);
    double want_lin = lin_base + (1.0 - erase_a) * (lin_full - lin_base);
    double got_lin = srgb_eotf((double)px16_at(seq16, w, 210, 110)[1] / 65535.0);
    CHECK_NEAR(got_lin, want_lin, 1e-3);

    okp_pixels_free(base16);
    okp_pixels_free(full16);
    okp_pixels_free(seg16);
    okp_pixels_free(ov16);
    okp_pixels_free(seq16);
    free(p_base);
    free(p_full);
    free(p_seg);
    free(p_overlap);
    free(p_seq);
    okp_base_free(base);
    okp_close(img);
    free(dng);
}

/* 4. All 11 local adjustment keys + bottom-to-top non-commuting stack order. */
static void test_adjustments_and_stack_order(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 480, 320, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);

    uint32_t w, h;
    okp_params *p_ref = parse_json("{\"look\":\"linear\"}");
    uint8_t *ref = render_base_rgba8(base, p_ref, NULL, &w, &h);

    /* Helper macro: paint a dab covering the target region and check effect inside vs outside. */
    /* A) WB custom warm 9000K on grey ramp (0.5, 0.56): R > B inside, untouched outside at (0.03, 0.03). */
    okp_params *p = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"custom\",\"temp\":9000,\"tint\":0}},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.5,0.56]]}]}]}");
    uint8_t *px = render_base_rgba8(base, p, NULL, &w, &h);
    const uint8_t *c = px_at(px, w, 240, 180);
    CHECK(c[0] > c[2] + 20);
    CHECK(memcmp(px_at(px, w, 15, 10), px_at(ref, w, 15, 10), 4) == 0);
    okp_pixels_free(px);
    free(p);

    /* B) WB as_shot inherits global WB (tungsten); layer WB daylight overrides global tungsten. */
    okp_params *p_gtung = parse_json("{\"look\":\"linear\",\"wb\":{\"mode\":\"tungsten\"}}");
    okp_params *p_inh = parse_json(
        "{\"look\":\"linear\",\"wb\":{\"mode\":\"tungsten\"},"
        "\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"as_shot\"},\"exposure\":0.5},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.5,0.56]]}]}]}");
    okp_params *p_ov = parse_json(
        "{\"look\":\"linear\",\"wb\":{\"mode\":\"tungsten\"},"
        "\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"daylight\"}},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.5,0.56]]}]}]}");
    uint8_t *gt = render_base_rgba8(base, p_gtung, NULL, &w, &h);
    uint8_t *inh = render_base_rgba8(base, p_inh, NULL, &w, &h);
    uint8_t *ov = render_base_rgba8(base, p_ov, NULL, &w, &h);
    /* Tungsten makes grey cool (B > R). Inherit keeps cool tint (B > R) while brightening. */
    CHECK(px_at(gt, w, 240, 180)[2] > px_at(gt, w, 240, 180)[0] + 20);
    CHECK(px_at(inh, w, 240, 180)[2] > px_at(inh, w, 240, 180)[0] + 20);
    CHECK(px_at(inh, w, 240, 180)[1] > px_at(gt, w, 240, 180)[1] + 15);
    /* Daylight overrides global tungsten back to near-neutral (|R - B| small). */
    CHECK(abs((int)px_at(ov, w, 240, 180)[0] - (int)px_at(ov, w, 240, 180)[2]) < 15);
    okp_pixels_free(gt);
    okp_pixels_free(inh);
    okp_pixels_free(ov);
    free(p_gtung);
    free(p_inh);
    free(p_ov);

    /* C) Tone sliders: contrast, highlights, shadows, whites, blacks. */
    struct {
        const char *adj;
        uint32_t    sx, sy; /* sample pixel */
        int         dir;    /* +1 expects brighter, -1 expects darker */
    } tone_cases[] = {
        {"\"exposure\":1", 240, 180, +1},
        {"\"contrast\":80", 390, 180, +1},   /* bright grey step pushes up */
        {"\"contrast\":80", 90, 180, -1},    /* dark grey step pushes down */
        {"\"highlights\":-100", 390, 180, -1},
        {"\"shadows\":100", 90, 180, +1},
        {"\"whites\":100", 330, 180, +1},
        {"\"blacks\":100", 446, 80, +1},     /* black patch lifts above 0 */
        {"\"curve\":{\"rgb\":[[0,0],[0.5,0.8],[1,1]]}", 240, 180, +1},
    };
    for (unsigned i = 0; i < sizeof tone_cases / sizeof tone_cases[0]; i++) {
        char doc[256];
        snprintf(doc, sizeof doc,
                 "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{%s},"
                 "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[%.3f,%.3f]]}]}]}",
                 tone_cases[i].adj, (double)tone_cases[i].sx / w, (double)tone_cases[i].sy / h);
        p = parse_json(doc);
        px = render_base_rgba8(base, p, NULL, &w, &h);
        int got = px_at(px, w, tone_cases[i].sx, tone_cases[i].sy)[1];
        int was = px_at(ref, w, tone_cases[i].sx, tone_cases[i].sy)[1];
        if (tone_cases[i].dir > 0) CHECK(got > was + 5);
        else CHECK(got < was - 5);
        okp_pixels_free(px);
        free(p);
    }

    /* D) Channel curves (curve.r / curve.g / curve.b), vibrance, saturation, HSL. */
    p = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"curve\":{\"r\":[[0,0],[0.5,0.85],[1,1]]}},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.5,0.56]]}]}]}");
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, 240, 180);
    CHECK(c[0] > c[1] + 30 && abs((int)c[1] - (int)c[2]) <= 1);
    okp_pixels_free(px);
    free(p);

    /* Saturation -100 on yellow bar (0.19, 0.15) turns it grey (R == G == B). */
    p = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"saturation\":-100},"
        "\"strokes\":[{\"size\":0.2,\"feather\":0,\"points\":[[0.19,0.15]]}]}]}");
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, (uint32_t)(0.19 * w), (uint32_t)(0.15 * h));
    CHECK(abs((int)c[0] - (int)c[1]) <= 1 && abs((int)c[1] - (int)c[2]) <= 1);
    okp_pixels_free(px);
    free(p);

    /* Vibrance -100 reduces chroma of red bar (0.69, 0.15). */
    p = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"vibrance\":-100},"
        "\"strokes\":[{\"size\":0.2,\"feather\":0,\"points\":[[0.69,0.15]]}]}]}");
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, (uint32_t)(0.69 * w), (uint32_t)(0.15 * h));
    const uint8_t *rc = px_at(ref, w, (uint32_t)(0.69 * w), (uint32_t)(0.15 * h));
    CHECK(c[1] > rc[1] + 5 && c[0] < rc[0]);
    okp_pixels_free(px);
    free(p);

    /* HSL: desaturate red band (index 0) on red bar (0.69, 0.15) and blue bar (0.81, 0.15). */
    p = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"hsl\":{\"s\":[-100,0,0,0,0,0,0,0]}},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0,\"points\":[[0.75,0.15]]}]}]}");
    px = render_base_rgba8(base, p, NULL, &w, &h);
    const uint8_t *redp = px_at(px, w, (uint32_t)(0.69 * w), (uint32_t)(0.15 * h));
    const uint8_t *bluep = px_at(px, w, (uint32_t)(0.81 * w), (uint32_t)(0.15 * h));
    CHECK(abs((int)redp[0] - (int)redp[1]) <= 2); /* red became grey */
    CHECK(bluep[2] > 210 && bluep[0] < 5);        /* blue stayed blue */
    okp_pixels_free(px);
    free(p);

    /* E) Non-commuting stack order: [desaturate, red-tint] != [red-tint, desaturate]. */
    okp_params *p_ab = parse_json(
        "{\"look\":\"linear\",\"layers\":["
        "{\"name\":\"Desat\",\"adjustments\":{\"saturation\":-100},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.31,0.15]]}]},"
        "{\"name\":\"Tint\",\"adjustments\":{\"curve\":{\"r\":[[0,0],[0.5,0.9],[1,1]]}},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.31,0.15]]}]}"
        "]}");
    okp_params *p_ba = parse_json(
        "{\"look\":\"linear\",\"layers\":["
        "{\"name\":\"Tint\",\"adjustments\":{\"curve\":{\"r\":[[0,0],[0.5,0.9],[1,1]]}},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.31,0.15]]}]},"
        "{\"name\":\"Desat\",\"adjustments\":{\"saturation\":-100},"
        "\"strokes\":[{\"size\":0.3,\"feather\":0,\"points\":[[0.31,0.15]]}]}"
        "]}");
    uint8_t *ab = render_base_rgba8(base, p_ab, NULL, &w, &h);
    uint8_t *ba = render_base_rgba8(base, p_ba, NULL, &w, &h);
    const uint8_t *cab = px_at(ab, w, (uint32_t)(0.31 * w), (uint32_t)(0.15 * h));
    const uint8_t *cba = px_at(ba, w, (uint32_t)(0.31 * w), (uint32_t)(0.15 * h));
    /* Desat then Tint -> warm/reddish (R > G + 20). */
    CHECK(cab[0] > cab[1] + 20);
    /* Tint then Desat -> strictly grey (R == G == B). */
    CHECK(abs((int)cba[0] - (int)cba[1]) <= 1 && abs((int)cba[1] - (int)cba[2]) <= 1);

    okp_pixels_free(ab);
    okp_pixels_free(ba);
    okp_pixels_free(ref);
    free(p_ab);
    free(p_ba);
    free(p_ref);
    okp_base_free(base);
    okp_close(img);
}

/* 5. Alignment through crop, rotate, flip, straighten, zoom, NO_CROP, EXIF 1..8, tiles, threads, SIMD. */
static void test_geometry_alignment(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 480, 320, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);

    /* Paint saturation:-100 right onto the yellow colour bar at upright (0.19, 0.15), size 0.12.
     * Yellow is (225, 225, 0); inside the painted dab it turns grey (~212, 212, 212),
     * while the cyan bar at (0.31, 0.15) stays cyan (0, 225, 225). */
    const char *layer =
        "\"layers\":[{\"adjustments\":{\"saturation\":-100},"
        "\"strokes\":[{\"size\":0.12,\"feather\":0,\"points\":[[0.19,0.15]]}]}]";

    uint32_t w, h;
    char doc[512];

    /* A) Crop to top-left half {x:0, y:0, w:0.5, h:0.5}: upright (0.19, 0.15) is at (0.38, 0.30). */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"crop\":{\"x\":0,\"y\":0,\"w\":0.5,\"h\":0.5},%s}", layer);
    okp_params *p = parse_json(doc);
    uint8_t *px = render_base_rgba8(base, p, NULL, &w, &h);
    const uint8_t *c = px_at(px, w, (uint32_t)(0.38 * w), (uint32_t)(0.30 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2); /* desaturated yellow */
    const uint8_t *cy = px_at(px, w, (uint32_t)(0.62 * w), (uint32_t)(0.30 * h));
    CHECK(cy[0] < 5 && cy[1] > 210 && cy[2] > 210); /* cyan bar untouched */
    /* Same params with OKP_VIEW_NO_CROP: upright (0.19, 0.15) is back at (0.19, 0.15). */
    okp_view vnc = {0, 0, 1, 1, 480, 320, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
    uint8_t *pxnc = render_base_rgba8(base, p, &vnc, &w, &h);
    c = px_at(pxnc, w, (uint32_t)(0.19 * w), (uint32_t)(0.15 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2);
    okp_pixels_free(px);
    okp_pixels_free(pxnc);
    free(p);

    /* B) Rotate 90 CW: upright (u, v) = (0.19, 0.15) moves to (1 - v, u) = (0.85, 0.19). */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"rotate\":90,%s}", layer);
    p = parse_json(doc);
    px = render_base_rgba8(base, p, NULL, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_EQ_INT(h, 480);
    c = px_at(px, w, (uint32_t)(0.85 * w), (uint32_t)(0.19 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2);
    okp_pixels_free(px);
    free(p);

    /* C) Rotate 90 CW + flip_h: moves to (v, u) = (0.15, 0.19). */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"rotate\":90,\"flip_h\":true,%s}", layer);
    p = parse_json(doc);
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, (uint32_t)(0.15 * w), (uint32_t)(0.19 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2);
    okp_pixels_free(px);
    free(p);

    /* D) Rotate 180: moves to (1 - u, 1 - v) = (0.81, 0.85). */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"rotate\":180,%s}", layer);
    p = parse_json(doc);
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, (uint32_t)(0.81 * w), (uint32_t)(0.85 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2);
    okp_pixels_free(px);
    free(p);

    /* E) Rotate 270 CW: moves to (v, 1 - u) = (0.15, 0.81). */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"rotate\":270,%s}", layer);
    p = parse_json(doc);
    px = render_base_rgba8(base, p, NULL, &w, &h);
    c = px_at(px, w, (uint32_t)(0.15 * w), (uint32_t)(0.81 * h));
    CHECK(c[2] > 180 && abs((int)c[0] - (int)c[2]) <= 2);
    okp_pixels_free(px);
    free(p);

    /* F) Straighten (crop.angle = 10): painted feature turns WITH the image, and out-of-bounds
     * black corners stay pure black even when a layer with blacks:+100 paints over [0, 0]! */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":10},%s}", layer);
    p = parse_json(doc);
    okp_params *p_ang_ref = parse_json("{\"look\":\"linear\",\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":10}}");
    px = render_base_rgba8(base, p, NULL, &w, &h);
    uint8_t *px_ang_ref = render_base_rgba8(base, p_ang_ref, NULL, &w, &h);
    /* Yellow bar at upright (91.2, 48.0) turned +10 deg CW about (240, 160) lands at (113, 24). */
    const uint8_t *ry = px_at(px_ang_ref, w, 113, 24);
    const uint8_t *ly = px_at(px, w, 113, 24);
    CHECK(ry[0] > 210 && ry[1] > 210 && ry[2] < 5); /* still yellow without layer */
    CHECK(ly[2] > 180 && abs((int)ly[0] - (int)ly[2]) <= 2); /* desaturated WITH layer */
    /* The unrotated coordinate (91, 48) is now elsewhere and untouched by the dab. */
    CHECK(memcmp(px_at(px, w, 91, 48), px_at(px_ang_ref, w, 91, 48), 4) == 0);
    okp_pixels_free(px);
    okp_pixels_free(px_ang_ref);
    free(p);
    free(p_ang_ref);

    okp_params *p_ang = parse_json(
        "{\"look\":\"linear\",\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":15},"
        "\"layers\":[{\"adjustments\":{\"blacks\":100},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0,\"points\":[[0,0]]}]}]}");
    px = render_base_rgba8(base, p_ang, NULL, &w, &h);
    /* Top-left corner (1, 1) is outside the rotated upright frame -> stays black (0, 0, 0)! */
    c = px_at(px, w, 1, 1);
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0);
    okp_pixels_free(px);
    free(p_ang);

    /* G) Zoomed sub-view equals the exact slice of the full render. */
    snprintf(doc, sizeof doc, "{\"look\":\"linear\",\"crop\":{\"x\":0.1,\"y\":0.05,\"w\":0.6,\"h\":0.6,\"angle\":-5},%s}",
             layer);
    p = parse_json(doc);
    uint32_t fw, fh;
    uint8_t *full = render_base_rgba8(base, p, NULL, &fw, &fh);
    /* Exact 1:1 sub-view covering pixel rectangle [fw/4, 3*fw/4) x [fh/4, 3*fh/4). */
    uint32_t vx = fw / 4, vy = fh / 4, vw = fw / 2, vh = fh / 2;
    okp_view zv = {(double)vx / fw, (double)vy / fh, (double)vw / fw, (double)vh / fh, vw, vh, 0, OKP_CS_SRGB};
    uint8_t *zoom = render_base_rgba8(base, p, &zv, &w, &h);
    int max_diff = 0;
    for (uint32_t y = 0; y < vh; y++) {
        for (uint32_t x = 0; x < vw; x++) {
            const uint8_t *a = px_at(zoom, vw, x, y);
            const uint8_t *b = px_at(full, fw, vx + x, vy + y);
            for (int ch = 0; ch < 3; ch++) {
                int d = abs((int)a[ch] - (int)b[ch]);
                if (d > max_diff) max_diff = d;
            }
        }
    }
    CHECK(max_diff <= 1); /* dither position differs between full and sub-view */
    okp_pixels_free(full);
    okp_pixels_free(zoom);
    free(p);

    okp_base_free(base);
    okp_close(img);

    /* H) All 8 EXIF orientations on a non-square DNG: a dab at upright (0.25, 0.25) always lands at
     * output (0.25*W_up, 0.25*H_up) and is circular on both axes. */
    okp_params *p_ori_ref = parse_json("{\"look\":\"linear\"}");
    okp_params *p_ori_dab = parse_json(
        "{\"look\":\"linear\",\"layers\":[{\"adjustments\":{\"exposure\":1.5},"
        "\"strokes\":[{\"size\":0.2,\"feather\":0,\"points\":[[0.25,0.25]]}]}]}");
    for (uint16_t ori = 1; ori <= 8; ori++) {
        size_t len = 0;
        uint8_t *dng = make_flat_dng(160, 100, ori, &len);
        okp_image *dimg = NULL;
        okp_base *dbase = NULL;
        CHECK_EQ_INT(okp_open_mem(g_ctx, dng, len, &dimg, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(dimg, 1, 0, NULL, &dbase, &err), OKP_OK);
        uint32_t ow, oh;
        uint8_t *r0 = render_base_rgba8(dbase, p_ori_ref, NULL, &ow, &oh);
        uint8_t *r1 = render_base_rgba8(dbase, p_ori_dab, NULL, &ow, &oh);
        uint32_t want_w = ori >= 5 ? 100 : 160;
        uint32_t want_h = ori >= 5 ? 160 : 100;
        CHECK_EQ_INT(ow, want_w);
        CHECK_EQ_INT(oh, want_h);
        /* Center of dab at (0.25*ow, 0.25*oh) must be brightened; opposite quadrant (0.75, 0.75) unchanged. */
        uint32_t cx = ow / 4, py = oh / 4;
        CHECK(px_at(r1, ow, cx, py)[1] > px_at(r0, ow, cx, py)[1] + 40);
        CHECK(memcmp(px_at(r1, ow, ow * 3 / 4, oh * 3 / 4), px_at(r0, ow, ow * 3 / 4, oh * 3 / 4), 4) == 0);
        okp_pixels_free(r0);
        okp_pixels_free(r1);
        okp_base_free(dbase);
        okp_close(dimg);
        free(dng);
    }
    free(p_ori_ref);
    free(p_ori_dab);

    /* I) Multi-thread determinism (1 vs 4 threads) and SIMD vs scalar agreement on tiled scale-1 DNG. */
    size_t len = 0;
    uint8_t *dng = make_scene_dng(240, 180, 6, &len);
    okp_params *p_mix = parse_json(
        "{\"exposure\":0.2,\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.9,\"h\":0.9,\"angle\":6},\"rotate\":90,"
        "\"layers\":["
        "{\"adjustments\":{\"wb\":{\"mode\":\"custom\",\"temp\":7500,\"tint\":15},\"exposure\":0.6,\"contrast\":25,\"highlights\":-40,\"shadows\":40},"
        "\"strokes\":[{\"size\":0.35,\"feather\":0.6,\"points\":[[0.2,0.3],[0.7,0.7]]},"
        "{\"erase\":true,\"size\":0.15,\"feather\":0.4,\"points\":[[0.45,0.5]]}]},"
        "{\"adjustments\":{\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"r\":[[0,0.05],[1,0.95]]},\"vibrance\":30,\"saturation\":-20,\"hsl\":{\"h\":[15,0,0,0,0,-20,0,0]}},"
        "\"strokes\":[{\"size\":0.4,\"feather\":0.8,\"points\":[[0.6,0.2],[0.3,0.8]]}]}"
        "]}");
    okp_ctx_opts o1 = {1, 0, 0, 0, 0};
    okp_ctx_opts o4 = {4, 0, 0, 0, 0};
    okp_ctx_opts osc = {1, OKP_CTX_NO_SIMD, 0, 0, 0};
    okp_ctx *c1 = okp_ctx_new(&o1), *c4 = okp_ctx_new(&o4), *csc = okp_ctx_new(&osc);
    CHECK(c1 && c4 && csc);
    uint8_t *out[3] = {NULL, NULL, NULL};
    okp_ctx *ctxs[3] = {c1, c4, csc};
    uint32_t rw = 0, rh = 0;
    for (int k = 0; k < 3; k++) {
        okp_image *di = NULL;
        okp_base *db = NULL;
        CHECK_EQ_INT(okp_open_mem(ctxs[k], dng, len, &di, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(di, 1, 0, NULL, &db, &err), OKP_OK);
        out[k] = render_base_rgba8(db, p_mix, NULL, &rw, &rh);
        okp_base_free(db);
        okp_close(di);
    }
    /* 1 thread vs 4 threads: bit-identical. */
    CHECK(memcmp(out[0], out[1], (size_t)rw * rh * 4) == 0);
    /* SIMD vs scalar: bit-identical (or within 1 code per contract). */
    int simd_worst = 0;
    for (size_t i = 0; i < (size_t)rw * rh * 4; i++) {
        int d = abs((int)out[0][i] - (int)out[2][i]);
        if (d > simd_worst) simd_worst = d;
    }
    CHECK(simd_worst <= 1);
    for (int k = 0; k < 3; k++) okp_pixels_free(out[k]);
    okp_ctx_free(c1);
    okp_ctx_free(c4);
    okp_ctx_free(csc);
    free(p_mix);
    free(dng);
}

/* 6. Histogram and full export (TIFF16 exact match, TIFF8, JPEG GPU vs CPU byte-identical). */
static void test_histogram_and_export(void)
{
    okp_err err;
    size_t len = 0;
    uint8_t *dng = make_scene_dng(180, 300, 6, &len);
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_mem(g_ctx, dng, len, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);

    okp_params *p_plain = parse_json("{\"sharpen\":{\"amount\":0,\"radius\":1}}");
    okp_params *p_layer = parse_json(
        "{\"sharpen\":{\"amount\":0,\"radius\":1},\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.85,\"h\":0.85,\"angle\":-4},"
        "\"rotate\":90,\"flip_h\":true,"
        "\"layers\":["
        "{\"name\":\"Lift\",\"adjustments\":{\"exposure\":1.5,\"saturation\":25},"
        "\"strokes\":[{\"size\":0.6,\"feather\":0.4,\"points\":[[0.3,0.3],[0.7,0.7]]},"
        "{\"erase\":true,\"size\":0.15,\"feather\":0.3,\"points\":[[0.5,0.5]]}]}"
        "]}");

    /* Histogram reflects local layer adjustments. */
    uint32_t h_plain[4][256], h_layer[4][256];
    okp_params *p_big = parse_json(
        "{\"layers\":[{\"adjustments\":{\"exposure\":2.0},"
        "\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.25,0.5],[0.75,0.5]]}]}]}");
    CHECK_EQ_INT(okp_histogram(base, p_plain, h_plain, &err), OKP_OK);
    CHECK_EQ_INT(okp_histogram(base, p_big, h_layer, &err), OKP_OK);
    double mean_plain = 0, mean_layer = 0, n_plain = 0, n_layer = 0;
    for (int i = 0; i < 256; i++) {
        mean_plain += (double)i * h_plain[3][i];
        mean_layer += (double)i * h_layer[3][i];
        n_plain += (double)h_plain[3][i];
        n_layer += (double)h_layer[3][i];
    }
    mean_plain /= n_plain;
    mean_layer /= n_layer;
    CHECK(mean_layer > mean_plain + 30.0);

    /* Export TIFF16 (unsharpened) matches okp_render RGB16 sample for sample! */
    uint32_t rw, rh;
    uint8_t *ref16 = render_base_rgb16(base, p_layer, &rw, &rh);
    sink st16 = {0};
    okp_export_opts o16;
    memset(&o16, 0, sizeof o16);
    o16.format = OKP_EXPORT_TIFF16;
    o16.flags = OKP_EXPORT_NO_SHARPEN;
    CHECK_EQ_INT(okp_export(img, p_layer, &o16, sink_write, &st16, &err), OKP_OK);
    uint32_t tw = 0, th = 0, bits = 0;
    uint8_t *tpx = NULL;
    CHECK_EQ_INT(read_tiff_samples(&st16, &tw, &th, &bits, &tpx), 0);
    CHECK_EQ_INT(tw, rw);
    CHECK_EQ_INT(th, rh);
    CHECK_EQ_INT(bits, 16);
    CHECK(memcmp(tpx, ref16, (size_t)rw * rh * 6) == 0);
    free(tpx);
    free(st16.p);
    okp_pixels_free(ref16);

    /* Export axis-aligned TIFF16 (uses export.c's direct okp__render_rows fast path) also matches okp_render! */
    okp_params *p_axis = parse_json(
        "{\"sharpen\":{\"amount\":0,\"radius\":1},"
        "\"layers\":[{\"adjustments\":{\"exposure\":1.2,\"wb\":{\"mode\":\"custom\",\"temp\":8000,\"tint\":10}},"
        "\"strokes\":[{\"size\":0.45,\"feather\":0.5,\"points\":[[0.25,0.25],[0.75,0.75]]}]}]}");
    ref16 = render_base_rgb16(base, p_axis, &rw, &rh);
    memset(&st16, 0, sizeof st16);
    CHECK_EQ_INT(okp_export(img, p_axis, &o16, sink_write, &st16, &err), OKP_OK);
    CHECK_EQ_INT(read_tiff_samples(&st16, &tw, &th, &bits, &tpx), 0);
    CHECK_EQ_INT(tw, rw);
    CHECK_EQ_INT(th, rh);
    CHECK(memcmp(tpx, ref16, (size_t)rw * rh * 6) == 0);
    free(tpx);
    free(st16.p);
    okp_pixels_free(ref16);

    /* Export TIFF8 (unsharpened) matches okp_render RGB8 within 1 code (<= 0.5% differ). */
    okp_view v8 = {0, 0, 1, 1, rw, rh, 0, OKP_CS_SRGB};
    uint8_t *ref8 = okp_pixels_alloc((size_t)rw * rh * 3);
    CHECK(ref8 != NULL);
    CHECK_EQ_INT(okp_render(base, p_axis, &v8, OKP_PIX_RGB8, ref8, (size_t)rw * 3, NULL, &err), OKP_OK);
    sink st8 = {0};
    okp_export_opts o8;
    memset(&o8, 0, sizeof o8);
    o8.format = OKP_EXPORT_TIFF8;
    o8.flags = OKP_EXPORT_NO_SHARPEN;
    CHECK_EQ_INT(okp_export(img, p_axis, &o8, sink_write, &st8, &err), OKP_OK);
    CHECK_EQ_INT(read_tiff_samples(&st8, &tw, &th, &bits, &tpx), 0);
    CHECK_EQ_INT(tw, rw);
    CHECK_EQ_INT(th, rh);
    CHECK_EQ_INT(bits, 8);
    size_t n8 = (size_t)rw * rh * 3, diff8 = 0;
    int worst8 = 0;
    for (size_t i = 0; i < n8; i++) {
        int d = abs((int)tpx[i] - (int)ref8[i]);
        if (d) diff8++;
        if (d > worst8) worst8 = d;
    }
    CHECK(worst8 <= 1 && diff8 * 200 <= n8);
    free(tpx);
    free(st8.p);
    okp_pixels_free(ref8);

    /* Export JPEG on a DNG with a real WarpRectilinear lens opcode (exercises GPU lens path):
     * default (GPU allowed) vs OKP_EXPORT_NO_GPU produce byte-identical JPEG (or near-identical
     * within GPU warp rounding; test both succeed and decode cleanly). */
    uint16_t *lcfa = malloc((size_t)240 * 180 * sizeof *lcfa);
    CHECK(lcfa != NULL);
    for (uint32_t y = 0; y < 180; y++)
        for (uint32_t x = 0; x < 240; x++)
            lcfa[(size_t)y * 240 + x] = (uint16_t)(512 + 2500 + ((x + y) % 1000));
    lb_ops lops;
    memset(&lops, 0, sizeof lops);
    const double kr[1][4] = {{1.02, -0.04, 0.01, 0.0}};
    lb_warp(&lops.list[2], 0, 1, kr, NULL, 0.5, 0.5);
    bb_opts bo = BB_DEFAULTS;
    bo.extra = lb_extra;
    bo.extra_arg = &lops;
    size_t llen = 0;
    uint8_t *ldng = bb_dng(lcfa, 240, 180, &bo, &llen);
    free(lcfa);
    okp_image *limg = NULL;
    CHECK_EQ_INT(okp_open_mem(g_ctx, ldng, llen, &limg, &err), OKP_OK);

    sink sj_gpu = {0}, sj_cpu = {0};
    okp_export_opts oj;
    memset(&oj, 0, sizeof oj);
    oj.format = OKP_EXPORT_JPEG;
    oj.jpeg_quality = 90;
    CHECK_EQ_INT(okp_export(limg, p_axis, &oj, sink_write, &sj_gpu, &err), OKP_OK);
    oj.flags = OKP_EXPORT_NO_GPU;
    CHECK_EQ_INT(okp_export(limg, p_axis, &oj, sink_write, &sj_cpu, &err), OKP_OK);
    CHECK(sj_gpu.n > 1000 && sj_cpu.n > 1000);
    /* Verify both GPU and CPU JPEG exports decode cleanly, agree to within 1 code, and show the painted dab. */
    okp_jpeg_info ig, ic;
    CHECK_EQ_INT(okp_jpeg_read_info(sj_gpu.p, sj_gpu.n, &ig, &err), OKP_OK);
    CHECK_EQ_INT(okp_jpeg_read_info(sj_cpu.p, sj_cpu.n, &ic, &err), OKP_OK);
    CHECK_EQ_INT(ig.width, 240);
    CHECK_EQ_INT(ig.height, 180);
    CHECK_EQ_INT(ic.width, 240);
    CHECK_EQ_INT(ic.height, 180);
    uint8_t *pg = okp_pixels_alloc((size_t)240 * 180 * 3);
    uint8_t *pc = okp_pixels_alloc((size_t)240 * 180 * 3);
    CHECK(pg && pc);
    CHECK_EQ_INT(okp_jpeg_decode(sj_gpu.p, sj_gpu.n, 1, OKP_PIX_RGB8, pg, 240 * 3, NULL, &err), OKP_OK);
    CHECK_EQ_INT(okp_jpeg_decode(sj_cpu.p, sj_cpu.n, 1, OKP_PIX_RGB8, pc, 240 * 3, NULL, &err), OKP_OK);
    int jworst = 0;
    for (size_t i = 0; i < (size_t)240 * 180 * 3; i++) {
        int d = abs((int)pg[i] - (int)pc[i]);
        if (d > jworst) jworst = d;
    }
    CHECK(jworst <= 1);
    /* Painted center (120, 90) must be markedly brighter & warmer than unpainted top-right corner (220, 15). */
    const uint8_t *in_p = pg + ((size_t)90 * 240 + 120) * 3;
    const uint8_t *out_p = pg + ((size_t)15 * 240 + 220) * 3;
    CHECK(in_p[0] > out_p[0] + 40);
    okp_pixels_free(pg);
    okp_pixels_free(pc);
    free(sj_gpu.p);
    free(sj_cpu.p);
    okp_close(limg);
    free(ldng);

    /* Non-lens JPEG export: GPU flag vs NO_GPU are byte-identical. */
    memset(&sj_gpu, 0, sizeof sj_gpu);
    memset(&sj_cpu, 0, sizeof sj_cpu);
    oj.flags = 0;
    CHECK_EQ_INT(okp_export(img, p_axis, &oj, sink_write, &sj_gpu, &err), OKP_OK);
    oj.flags = OKP_EXPORT_NO_GPU;
    CHECK_EQ_INT(okp_export(img, p_axis, &oj, sink_write, &sj_cpu, &err), OKP_OK);
    CHECK(sj_gpu.n > 1000);
    CHECK_EQ_INT(sj_gpu.n, sj_cpu.n);
    CHECK(memcmp(sj_gpu.p, sj_cpu.p, sj_gpu.n) == 0);
    free(sj_gpu.p);
    free(sj_cpu.p);

    free(p_plain);
    free(p_layer);
    free(p_big);
    free(p_axis);
    okp_base_free(base);
    okp_close(img);
    free(dng);
}

/* 7. Corrupt hand-built okp_params safety + worst-case 8 layers / 256 strokes / 8192 points stress. */
static void test_safety_and_stress(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(g_ctx, 320, 240, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);

    uint8_t *px = okp_pixels_alloc(320 * 240 * 4);
    CHECK(px != NULL);
    okp_view v = {0, 0, 1, 1, 320, 240, 0, OKP_CS_SRGB};

    okp_params *bad = parse_json(NULL);
    bad->layer_count = OKP_MAX_LAYERS + 1;
    CHECK_EQ_INT(okp_render(base, bad, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_E_INVALID);

    okp_params_init(bad);
    bad->layer_count = 1;
    bad->layers[0].visible = 1;
    bad->layers[0].adj.exposure = INFINITY;
    CHECK_EQ_INT(okp_render(base, bad, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_E_INVALID);

    okp_params_init(bad);
    bad->layer_count = 1;
    bad->layers[0].visible = 1;
    bad->layers[0].stroke_start = 1;
    bad->layers[0].stroke_count = 1;
    bad->stroke_count = 1; /* start+count > stroke_count */
    CHECK_EQ_INT(okp_render(base, bad, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_E_INVALID);

    okp_params_init(bad);
    bad->layer_count = 1;
    bad->stroke_count = 1;
    bad->point_count = 1;
    bad->layers[0].visible = 1;
    bad->layers[0].stroke_start = 0;
    bad->layers[0].stroke_count = 1;
    bad->strokes[0].size = NAN;
    bad->strokes[0].feather = 0.5f;
    bad->strokes[0].point_start = 0;
    bad->strokes[0].point_count = 1;
    CHECK_EQ_INT(okp_render(base, bad, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_E_INVALID);

    bad->strokes[0].size = 0.1f;
    bad->stroke_points[0][0] = 1.5f;
    CHECK_EQ_INT(okp_render(base, bad, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_E_INVALID);
    free(bad);

    /* Worst-case stress: 8 active layers, 256 strokes, 8192 points renders cleanly (straight & tilted). */
    okp_params *maxp = parse_json(NULL);
    maxp->layer_count = OKP_MAX_LAYERS;
    maxp->stroke_count = OKP_MAX_STROKES;
    maxp->point_count = OKP_MAX_STROKE_POINTS;
    uint32_t si = 0, pi = 0;
    for (uint32_t li = 0; li < OKP_MAX_LAYERS; li++) {
        snprintf(maxp->layers[li].name, sizeof maxp->layers[li].name, "Stress %u", (unsigned)(li + 1));
        maxp->layers[li].visible = 1;
        maxp->layers[li].adj.wb_mode = OKP_WB_AS_SHOT;
        maxp->layers[li].adj.wb_temp = 5500.0f;
        maxp->layers[li].adj.exposure = (li & 1u) ? 0.25f : -0.25f;
        maxp->layers[li].adj.saturation = (float)((int)li * 5 - 15);
        maxp->layers[li].stroke_start = si;
        maxp->layers[li].stroke_count = OKP_MAX_STROKES / OKP_MAX_LAYERS;
        for (uint32_t s = 0; s < maxp->layers[li].stroke_count; s++) {
            okp_stroke *st = &maxp->strokes[si++];
            st->erase = (s % 4 == 3) ? 1 : 0;
            st->size = 0.04f;
            st->feather = 0.5f;
            st->point_start = pi;
            st->point_count = OKP_MAX_STROKE_POINTS / OKP_MAX_STROKES;
            float y0 = (float)(s + 1) / (float)(maxp->layers[li].stroke_count + 1);
            for (uint32_t k = 0; k < st->point_count; k++) {
                maxp->stroke_points[pi][0] = (float)k / (float)(st->point_count - 1);
                maxp->stroke_points[pi][1] = y0;
                pi++;
            }
        }
    }
    CHECK_EQ_INT(okp_render(base, maxp, &v, OKP_PIX_RGBA8, px, 320 * 4, NULL, &err), OKP_OK);
    maxp->crop_angle = 12.0f;
    maxp->rotate = 90;
    okp_view vrot = {0, 0, 1, 1, 240, 320, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(okp_render(base, maxp, &vrot, OKP_PIX_RGBA8, px, 240 * 4, NULL, &err), OKP_OK);

    free(maxp);
    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
}

int main(void)
{
    g_ctx = okp_ctx_new(NULL);
    CHECK(g_ctx != NULL);
    RUN(test_noop_bit_exact);
    RUN(test_dab_circle_and_feather);
    RUN(test_polyline_and_paint_erase);
    RUN(test_adjustments_and_stack_order);
    RUN(test_geometry_alignment);
    RUN(test_histogram_and_export);
    RUN(test_safety_and_stress);
    okp_ctx_free(g_ctx);
    return okp_test_finish();
}
