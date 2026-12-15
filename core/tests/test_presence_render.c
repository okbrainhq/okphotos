/*
 * test_presence_render.c - black-box integration regression coverage for signed Texture, Clarity
 * and Dehaze in okp_params and okp_layer_adjustments via okp_render / okp_export on synthetic DNGs.
 */
#include "okp_test.h"
#include "base_build.h"
#include "decode/tiffrgb.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static okp_ctx *g_ctx;
typedef struct { uint8_t *dng; size_t len; okp_image *img; okp_base *b1, *b2; } fixture;
static fixture g_fix;    /* 640x576 upright (crosses 512 tile edge), EXIF orientation 1 */
static fixture g_fix_r6; /* 512x640 sensor -> 640x512 upright, EXIF orientation 6 */

static void add_ori_tag(tb_file *f, int ifd0, void *arg) { tb_u16(f, ifd0, 0x0112, 1, (const uint16_t *)arg); }

/* Synthetic 16-bit RGGB DNG: hazy sky (v < 0.18) + midtone foreground with broad 240-px waves
 * (clarity), medium 80-px detail (10 cells on scale-8 overview -> texture passband), colour
 * variation, and distance-varying haze (dehaze). */
static void fixture_init(fixture *f, uint32_t W, uint32_t H, uint16_t ori, int with_b2)
{
    okp_err err;
    memset(f, 0, sizeof *f);
    uint16_t *cfa = malloc((size_t)W * H * sizeof *cfa);
    CHECK(cfa != NULL);
    for (uint32_t y = 0; y < H; y++) {
        double v = ((double)y + 0.5) / H;
        for (uint32_t x = 0; x < W; x++) {
            double u = ((double)x + 0.5) / W, r, g, b;
            if (v < 0.18) {
                double s = 0.72 + 0.06 * sin(6.0 * u + 2.0 * v);
                r = s * 0.94; g = s * 0.98; b = s * 1.04;
            } else {
                double mid = 0.28 * sin(2.0 * M_PI * x / 240.0) * cos(2.0 * M_PI * y / 240.0);
                double fine = 0.36 * sin(2.0 * M_PI * x / 80.0) * cos(2.0 * M_PI * y / 80.0);
                double j = 0.20 * (1.0 + mid + fine), t = 0.56 + 0.16 * (v - 0.18) / 0.82, air = 0.38;
                r = t * j * (1.0 + 0.20 * sin(2.0 * M_PI * u)) + (1.0 - t) * air;
                g = t * j * (1.0 + 0.10 * cos(2.0 * M_PI * v)) + (1.0 - t) * air;
                b = t * j * (1.0 - 0.18 * sin(2.0 * M_PI * u)) + (1.0 - t) * air;
            }
            int p = ((y & 1u) << 1) | (x & 1u);
            double code = 512.0 + ((p == 0) ? r * 0.50 : (p == 3) ? b * 0.625 : g) * 15871.0;
            cfa[(size_t)y * W + x] = (uint16_t)(code < 512.0 ? 512.0 : (code > 16383.0 ? 16383.0 : code + 0.5));
        }
    }
    bb_opts o = BB_DEFAULTS;
    o.extra = add_ori_tag;
    o.extra_arg = &ori;
    f->dng = bb_dng(cfa, W, H, &o, &f->len);
    free(cfa);
    CHECK(f->dng != NULL);
    CHECK_EQ_INT(okp_open_mem(g_ctx, f->dng, f->len, &f->img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f->img, 1, 0, NULL, &f->b1, &err), OKP_OK);
    if (with_b2) CHECK_EQ_INT(okp_base_build(f->img, 2, 0, NULL, &f->b2, &err), OKP_OK);
}

static void fixture_free(fixture *f)
{
    okp_base_free(f->b1); okp_base_free(f->b2); okp_close(f->img); free(f->dng);
}

static okp_params *parse_json(const char *json)
{
    okp_params *p = calloc(1, sizeof *p);
    CHECK(p != NULL);
    okp_params_init(p);
    if (json) {
        okp_err err;
        CHECK_EQ_INT(okp_params_parse(json, strlen(json), p, &err), OKP_OK);
    }
    return p;
}

static void *render_px(okp_base *base, const okp_params *p, const okp_view *v_in, okp_pixfmt fmt, uint32_t *w,
                       uint32_t *h)
{
    okp_err err;
    okp_view v;
    if (v_in) { v = *v_in; *w = v.out_w; *h = v.out_h; }
    else { CHECK_EQ_INT(okp_render_size(base, p, 0, w, h, &err), OKP_OK); v = (okp_view){0, 0, 1, 1, *w, *h, 0, OKP_CS_SRGB}; }
    size_t bpp = okp_pixfmt_bytes(fmt);
    uint8_t *px = okp_pixels_alloc((size_t)*w * *h * bpp);
    CHECK(px != NULL);
    CHECK_EQ_INT(okp_render(base, p, &v, fmt, px, (size_t)*w * bpp, NULL, &err), OKP_OK);
    return px;
}

static void *render_doc(okp_base *base, const char *doc, okp_pixfmt fmt, uint32_t *w, uint32_t *h)
{
    okp_params *p = parse_json(doc);
    void *px = render_px(base, p, NULL, fmt, w, h);
    free(p);
    return px;
}

/* ---- ROI & direction helpers ---- */

static inline double luma16(const uint16_t *px, uint32_t w, uint32_t x, uint32_t y)
{
    const uint16_t *p = px + ((size_t)y * w + x) * 3;
    return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
}

static double roi_diff16(const uint16_t *a, const uint16_t *b, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1,
                         uint32_t y1, int *max_out)
{
    double sum = 0.0;
    size_t n = 0;
    int worst = 0;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++)
            for (int c = 0; c < 3; c++, n++) {
                int d = abs((int)a[((size_t)y * w + x) * 3 + c] - b[((size_t)y * w + x) * 3 + c]);
                sum += d;
                if (d > worst) worst = d;
            }
    if (max_out) *max_out = worst;
    return n ? sum / (double)n : 0.0;
}

enum { DIR_FINE = 0, DIR_MID = 1, DIR_HAZE_STD = 2, DIR_HAZE_MEAN = 3 };

static double dir_metric(const uint16_t *px, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, int kind)
{
    double s1 = 0.0, s2 = 0.0;
    size_t n = 0;
    if (kind == DIR_FINE) {
        const uint32_t st = 40;
        for (uint32_t y = y0 + st; y + st < y1; y += 2)
            for (uint32_t x = x0 + st; x + st < x1; x += 2, n++)
                s1 += fabs(luma16(px, w, x, y) - 0.25 * (luma16(px, w, x - st, y) + luma16(px, w, x + st, y) +
                                                         luma16(px, w, x, y - st) + luma16(px, w, x, y + st)));
        return n ? s1 / (double)n : 0.0;
    }
    uint32_t step = (kind == DIR_MID) ? 80 : 1;
    for (uint32_t y = y0; y + step <= y1; y += step)
        for (uint32_t x = x0; x + step <= x1; x += step, n++) {
            double v = 0.0;
            for (uint32_t dy = 0; dy < step; dy++)
                for (uint32_t dx = 0; dx < step; dx++) v += luma16(px, w, x + dx, y + dy);
            v /= (double)(step * step);
            s1 += v; s2 += v * v;
        }
    double m = n ? s1 / (double)n : 0.0;
    if (kind == DIR_HAZE_MEAN) return m;
    double var = n ? (s2 / (double)n - m * m) : 0.0;
    return var > 0.0 ? sqrt(var) : 0.0;
}

/* ---- 1. Neutral byte identity ---- */

static void test_neutral_byte_identity(void)
{
    static const struct { const char *ref, *doc; } cases[] = {
        {NULL, "{\"texture\":0,\"clarity\":0,\"dehaze\":0}"},
        {NULL, "{\"texture\":-0.0,\"clarity\":-0.0,\"dehaze\":-0.0}"},
        {NULL, "{\"layers\":[{\"visible\":false,\"adjustments\":{\"texture\":85,\"clarity\":-85,\"dehaze\":80},\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}"},
        {NULL, "{\"layers\":[{\"adjustments\":{\"texture\":85,\"clarity\":85,\"dehaze\":80},\"strokes\":[]}]}"},
        {NULL, "{\"layers\":[{\"adjustments\":{\"texture\":-85,\"clarity\":85,\"dehaze\":-80},\"strokes\":[{\"erase\":true,\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}"},
        {NULL, "{\"layers\":[{\"adjustments\":{\"texture\":90,\"clarity\":-90,\"dehaze\":85},\"strokes\":[{\"size\":0.25,\"feather\":0.3,\"points\":[[0.5,0.6]]},{\"erase\":true,\"size\":0.35,\"feather\":0,\"points\":[[0.5,0.6]]}]}]}"},
        {NULL, "{\"layers\":[{\"adjustments\":{\"texture\":0,\"clarity\":-0.0,\"dehaze\":0},\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]}]}"},
        {"{\"exposure\":0.35,\"shadows\":35}", "{\"exposure\":0.35,\"shadows\":35,\"texture\":-0.0,\"clarity\":0,\"dehaze\":0}"},
        {"{\"texture\":50,\"clarity\":40,\"dehaze\":35}",
         "{\"texture\":50,\"clarity\":40,\"dehaze\":35,\"layers\":[{\"visible\":false,\"adjustments\":{\"texture\":-80,\"clarity\":80,\"dehaze\":-80},\"strokes\":[{\"size\":1,\"feather\":0,\"points\":[[0.5,0.5]]}]},{\"adjustments\":{\"texture\":80,\"clarity\":-80,\"dehaze\":80},\"strokes\":[]}]}"},
    };
    uint32_t w, h, tw, th;
    uint8_t *def8 = render_doc(g_fix.b1, NULL, OKP_PIX_RGBA8, &w, &h);
    uint16_t *def16 = render_doc(g_fix.b1, NULL, OKP_PIX_RGB16, &w, &h);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t *r8 = cases[i].ref ? render_doc(g_fix.b1, cases[i].ref, OKP_PIX_RGBA8, &w, &h) : def8;
        uint16_t *r16 = cases[i].ref ? render_doc(g_fix.b1, cases[i].ref, OKP_PIX_RGB16, &w, &h) : def16;
        uint8_t *g8 = render_doc(g_fix.b1, cases[i].doc, OKP_PIX_RGBA8, &tw, &th);
        uint16_t *g16 = render_doc(g_fix.b1, cases[i].doc, OKP_PIX_RGB16, &tw, &th);
        CHECK(tw == w && th == h && memcmp(g8, r8, (size_t)w * h * 4) == 0 && memcmp(g16, r16, (size_t)w * h * 6) == 0);
        okp_pixels_free(g8); okp_pixels_free((uint8_t *)g16);
        if (cases[i].ref) { okp_pixels_free(r8); okp_pixels_free((uint8_t *)r16); }
    }
    /* Neutral re-render after active presence on same base + scale-2 whole base identity. */
    uint8_t *after8 = render_doc(g_fix.b1, NULL, OKP_PIX_RGBA8, &tw, &th);
    CHECK(memcmp(after8, def8, (size_t)w * h * 4) == 0);
    uint16_t *b2a = render_doc(g_fix.b2, NULL, OKP_PIX_RGB16, &tw, &th);
    uint16_t *b2b = render_doc(g_fix.b2, cases[1].doc, OKP_PIX_RGB16, &tw, &th);
    CHECK(memcmp(b2a, b2b, (size_t)tw * th * 6) == 0);
    okp_pixels_free(after8); okp_pixels_free((uint8_t *)b2a); okp_pixels_free((uint8_t *)b2b);
    okp_pixels_free(def8); okp_pixels_free((uint8_t *)def16);
}

/* ---- 2. Global signed effects ---- */

static void test_global_presence_effects(void)
{
    uint32_t w, h, tw, th;
    uint16_t *ref16 = render_doc(g_fix.b1, NULL, OKP_PIX_RGB16, &w, &h);
    const uint32_t x0 = 32, x1 = w - 32, y0 = (uint32_t)(0.24 * h), y1 = h - 32;

    static const struct { const char *key; int metric, check_veil; } ctrls[] = {
        {"texture", DIR_FINE, 0}, {"clarity", DIR_MID, 0}, {"dehaze", DIR_HAZE_STD, 1},
    };
    for (size_t i = 0; i < 3; i++) {
        char dp[64], dn[64];
        snprintf(dp, sizeof dp, "{\"%s\":80}", ctrls[i].key);
        snprintf(dn, sizeof dn, "{\"%s\":-80}", ctrls[i].key);
        uint16_t *pos16 = render_doc(g_fix.b1, dp, OKP_PIX_RGB16, &tw, &th);
        uint16_t *neg16 = render_doc(g_fix.b1, dn, OKP_PIX_RGB16, &tw, &th);
        double dot = 0.0, np = 0.0, nn = 0.0;
        for (uint32_t y = y0; y < y1; y++)
            for (uint32_t x = x0; x < x1; x++)
                for (int c = 0; c < 3; c++) {
                    size_t idx = ((size_t)y * w + x) * 3 + c;
                    double a = (double)pos16[idx] - ref16[idx], b = (double)neg16[idx] - ref16[idx];
                    dot += a * b; np += a * a; nn += b * b;
                }
        CHECK(roi_diff16(pos16, ref16, w, x0, y0, x1, y1, NULL) >= 250.0);
        CHECK(roi_diff16(neg16, ref16, w, x0, y0, x1, y1, NULL) >= 250.0);
        CHECK((np > 0.0 && nn > 0.0 ? dot / sqrt(np * nn) : 0.0) < -0.3);
        double mr = dir_metric(ref16, w, x0, y0, x1, y1, ctrls[i].metric);
        CHECK(dir_metric(pos16, w, x0, y0, x1, y1, ctrls[i].metric) > mr &&
              dir_metric(neg16, w, x0, y0, x1, y1, ctrls[i].metric) < mr);
        if (ctrls[i].check_veil) {
            double lr = dir_metric(ref16, w, x0, y0, x1, y1, DIR_HAZE_MEAN);
            CHECK(dir_metric(pos16, w, x0, y0, x1, y1, DIR_HAZE_MEAN) < lr &&
                  dir_metric(neg16, w, x0, y0, x1, y1, DIR_HAZE_MEAN) > lr);
        }
        okp_pixels_free((uint8_t *)pos16); okp_pixels_free((uint8_t *)neg16);
    }

    /* Combined presence on scale-2 whole base + determinism. */
    const char *all_doc = "{\"texture\":55,\"clarity\":45,\"dehaze\":60}";
    uint16_t *r2 = render_doc(g_fix.b2, NULL, OKP_PIX_RGB16, &tw, &th);
    uint16_t *a2 = render_doc(g_fix.b2, all_doc, OKP_PIX_RGB16, &tw, &th);
    uint16_t *b2 = render_doc(g_fix.b2, all_doc, OKP_PIX_RGB16, &tw, &th);
    CHECK(roi_diff16(a2, r2, tw, tw / 10, th / 4, tw - tw / 10, th - th / 10, NULL) >= 250.0);
    CHECK(memcmp(a2, b2, (size_t)tw * th * 6) == 0);
    okp_pixels_free((uint8_t *)r2); okp_pixels_free((uint8_t *)a2); okp_pixels_free((uint8_t *)b2);
    okp_pixels_free((uint8_t *)ref16);
}

/* ---- 3. Brush-layer mask isolation ---- */

static void test_brush_layer_mask_isolation(void)
{
    uint32_t w, h;
    uint8_t *ref8 = render_doc(g_fix.b1, NULL, OKP_PIX_RGBA8, &w, &h);
    uint16_t *ref16 = render_doc(g_fix.b1, NULL, OKP_PIX_RGB16, &w, &h);
    static const char *const keys[] = {"texture", "clarity", "dehaze"};
    const double cx = 0.30 * w, cy = 0.58 * h, R = 0.5 * 0.35 * (w < h ? w : h);

    for (size_t k = 0; k < 3; k++) {
        char dp[200], dn[200];
        snprintf(dp, sizeof dp, "{\"layers\":[{\"adjustments\":{\"%s\":80},\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.30,0.58]]}]}]}", keys[k]);
        snprintf(dn, sizeof dn, "{\"layers\":[{\"adjustments\":{\"%s\":-80},\"strokes\":[{\"size\":0.35,\"feather\":0,\"points\":[[0.30,0.58]]}]}]}", keys[k]);
        uint8_t *p8 = render_doc(g_fix.b1, dp, OKP_PIX_RGBA8, &w, &h);
        uint16_t *p16 = render_doc(g_fix.b1, dp, OKP_PIX_RGB16, &w, &h);
        uint16_t *n16 = render_doc(g_fix.b1, dn, OKP_PIX_RGB16, &w, &h);
        double sp = 0.0, sn = 0.0, dot = 0.0, np = 0.0, nn = 0.0;
        int out_diff = 0;
        size_t in_n = 0;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                double d = hypot((x + 0.5) - cx, (y + 0.5) - cy);
                size_t i3 = ((size_t)y * w + x) * 3, i4 = ((size_t)y * w + x) * 4;
                if (d < R - 2.0) {
                    for (int c = 0; c < 3; c++, in_n++) {
                        double a = (double)p16[i3 + c] - ref16[i3 + c], b = (double)n16[i3 + c] - ref16[i3 + c];
                        sp += fabs(a); sn += fabs(b); dot += a * b; np += a * a; nn += b * b;
                    }
                } else if (d > R + 2.0 && (memcmp(p16 + i3, ref16 + i3, 6) || memcmp(n16 + i3, ref16 + i3, 6) ||
                                           memcmp(p8 + i4, ref8 + i4, 4))) {
                    out_diff++;
                }
            }
        CHECK(in_n > 1000 && sp / (double)in_n >= 250.0 && sn / (double)in_n >= 250.0);
        CHECK((np > 0.0 && nn > 0.0 ? dot / sqrt(np * nn) : 0.0) < -0.3);
        CHECK_EQ_INT(out_diff, 0);
        okp_pixels_free(p8); okp_pixels_free((uint8_t *)p16); okp_pixels_free((uint8_t *)n16);
    }

    /* Feathered polyline with hard-erased center hole: wings change, hole & sky stay byte-exact. */
    uint16_t *h16 = render_doc(g_fix.b1,
        "{\"layers\":[{\"adjustments\":{\"texture\":75,\"clarity\":75,\"dehaze\":65},\"strokes\":["
        "{\"size\":0.30,\"feather\":0.5,\"points\":[[0.20,0.60],[0.80,0.60]]},{\"erase\":true,\"size\":0.16,\"feather\":0,\"points\":[[0.50,0.60]]}]}]}",
        OKP_PIX_RGB16, &w, &h);
    int hole_diff = 0, sky_diff = 0;
    CHECK(roi_diff16(h16, ref16, w, w / 5, (uint32_t)(0.54 * h), w / 3, (uint32_t)(0.66 * h), NULL) >= 250.0);
    roi_diff16(h16, ref16, w, (uint32_t)(0.47 * w), (uint32_t)(0.55 * h), (uint32_t)(0.53 * w), (uint32_t)(0.65 * h), &hole_diff);
    roi_diff16(h16, ref16, w, 0, 0, w, (uint32_t)(0.18 * h), &sky_diff);
    CHECK(hole_diff == 0 && sky_diff == 0);
    okp_pixels_free((uint8_t *)h16); okp_pixels_free(ref8); okp_pixels_free((uint8_t *)ref16);
}

/* ---- 4. Crop, rotation, strip & sub-view alignment ---- */

static void compare_subrect(okp_base *base, const okp_params *p, const uint16_t *w16, const uint8_t *w8, uint32_t w,
                            uint32_t h, uint32_t vx, uint32_t vy, uint32_t vw, uint32_t vh, int *w16_max, int *w8_max)
{
    okp_view sv = {(double)vx / w, (double)vy / h, (double)vw / w, (double)vh / h, vw, vh, 0, OKP_CS_SRGB};
    uint32_t sw, sh;
    uint16_t *s16 = render_px(base, p, &sv, OKP_PIX_RGB16, &sw, &sh);
    uint8_t *s8 = render_px(base, p, &sv, OKP_PIX_RGBA8, &sw, &sh);
    for (uint32_t y = 0; y < vh; y++)
        for (uint32_t x = 0; x < vw; x++)
            for (int c = 0; c < 3; c++) {
                int d16 = abs((int)s16[((size_t)y * vw + x) * 3 + c] - w16[((size_t)(vy + y) * w + vx + x) * 3 + c]);
                int d8 = abs((int)s8[((size_t)y * vw + x) * 4 + c] - w8[((size_t)(vy + y) * w + vx + x) * 4 + c]);
                if (d16 > *w16_max) *w16_max = d16;
                if (d8 > *w8_max) *w8_max = d8;
            }
    okp_pixels_free((uint8_t *)s16); okp_pixels_free(s8);
}

static void test_crop_rotate_and_strip_alignment(void)
{
    static const struct { int use_b2; const char *doc; } cases[] = {
        {0, "{\"texture\":65,\"clarity\":-55,\"dehaze\":50,\"crop\":{\"x\":0.08,\"y\":0.06,\"w\":0.80,\"h\":0.84},\"rotate\":90,\"flip_h\":true,"
            "\"layers\":[{\"adjustments\":{\"texture\":-60,\"clarity\":70,\"dehaze\":-45},\"strokes\":[{\"size\":0.40,\"feather\":0.5,\"points\":[[0.25,0.40],[0.75,0.75]]}]}]}"},
        {0, "{\"texture\":-55,\"clarity\":65,\"dehaze\":-45,\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.88,\"h\":0.88,\"angle\":-6.5},"
            "\"layers\":[{\"adjustments\":{\"texture\":70,\"clarity\":-50,\"dehaze\":60},\"strokes\":[{\"size\":0.38,\"feather\":0.4,\"points\":[[0.30,0.65],[0.70,0.45]]}]}]}"},
        {1, "{\"texture\":55,\"clarity\":-45,\"dehaze\":50,\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.88,\"h\":0.88,\"angle\":-6.5}}"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp_base *base = cases[i].use_b2 ? g_fix.b2 : g_fix_r6.b1;
        okp_params *p = parse_json(cases[i].doc);
        uint32_t w, h;
        uint16_t *w16 = render_px(base, p, NULL, OKP_PIX_RGB16, &w, &h);
        uint8_t *w8 = render_px(base, p, NULL, OKP_PIX_RGBA8, &w, &h);
        int s16 = 0, s8 = 0, v16 = 0, v8 = 0;
        for (uint32_t y0 = 0; y0 < h; y0 += 16)
            compare_subrect(base, p, w16, w8, w, h, 0, y0, w, (y0 + 16 <= h) ? 16 : (h - y0), &s16, &s8);
        compare_subrect(base, p, w16, w8, w, h, w / 4, h / 4, w / 2, h / 2, &v16, &v8);
        CHECK(s16 <= 4 && s8 <= 1 && v16 <= 4 && v8 <= 1);
        okp_pixels_free((uint8_t *)w16); okp_pixels_free(w8); free(p);
    }

    /* Rotated+flipped brush dab lands at (v, u) = (0.55, 0.25); opposite corner untouched; OOB corner black. */
    uint32_t rw, rh;
    uint16_t *r16 = render_doc(g_fix.b1, "{\"rotate\":90,\"flip_h\":true}", OKP_PIX_RGB16, &rw, &rh);
    uint16_t *d16 = render_doc(g_fix.b1, "{\"rotate\":90,\"flip_h\":true,\"layers\":[{\"adjustments\":{\"texture\":80,\"clarity\":80,\"dehaze\":70},\"strokes\":[{\"size\":0.26,\"feather\":0,\"points\":[[0.25,0.55]]}]}]}", OKP_PIX_RGB16, &rw, &rh);
    uint32_t tx = (uint32_t)(0.55 * rw), ty = (uint32_t)(0.25 * rh);
    int miss = 0;
    CHECK(roi_diff16(d16, r16, rw, tx - rw / 16, ty - rh / 16, tx + rw / 16, ty + rh / 16, NULL) >= 250.0);
    roi_diff16(d16, r16, rw, 10, rh - rh / 6, rw / 6, rh - 10, &miss);
    CHECK_EQ_INT(miss, 0);
    okp_pixels_free((uint8_t *)r16); okp_pixels_free((uint8_t *)d16);

    uint8_t *oob = render_doc(g_fix.b1, "{\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":15},\"layers\":[{\"adjustments\":{\"dehaze\":-100},\"strokes\":[{\"size\":0.4,\"feather\":0,\"points\":[[0,0]]}]}]}", OKP_PIX_RGBA8, &rw, &rh);
    const uint8_t *c = oob + ((size_t)rw + 1) * 4;
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0);
    okp_pixels_free(oob);
}

/* ---- 5. TIFF16 export parity (path selection with presence on) ---- */

typedef struct { uint8_t *p; size_t n, cap; } sink;

static int sink_write(void *user, const uint8_t *data, size_t len)
{
    sink *s = user;
    if (s->n + len > s->cap) {
        size_t c = s->cap ? s->cap : 4096;
        while (c < s->n + len) c *= 2;
        s->p = realloc(s->p, c); s->cap = c;
    }
    memcpy(s->p + s->n, data, len);
    s->n += len;
    return 0;
}

static uint16_t *read_tiff16(const sink *s, uint32_t *w, uint32_t *h)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(g_ctx, s->p, s->n, &img, &err) != OKP_OK) return NULL;
    okp__tiffrgb t;
    uint16_t *out = NULL;
    if (okp__tiffrgb_open(&t, img, &err) == OKP_OK && t.bits == 16) {
        *w = t.width; *h = t.height;
        uint8_t *buf = malloc(t.row_bytes * t.height + 1);
        int rc = buf ? OKP_OK : OKP_E_NOMEM;
        for (uint32_t b = 0; b < t.nbands && rc == OKP_OK; b++)
            rc = okp__tiffrgb_band(&t, b, buf + (size_t)b * t.band_h * t.row_bytes, NULL, &err);
        if (rc == OKP_OK) out = (uint16_t *)(void *)buf;
        else free(buf);
    }
    okp__tiffrgb_free(&t);
    okp_close(img);
    return out;
}

static void test_tiff16_export_parity(void)
{
    static const char *const docs[] = {
        /* Axis-aligned global presence (export.c strip fast-path selection with presence on). */
        "{\"sharpen\":{\"amount\":0,\"radius\":1},\"texture\":60,\"clarity\":50,\"dehaze\":45}",
        /* Axis-aligned brush-layer presence only (strip fast-path selection for layer presence). */
        "{\"sharpen\":{\"amount\":0,\"radius\":1},\"layers\":[{\"adjustments\":{\"texture\":-60,\"clarity\":70,\"dehaze\":-45},\"strokes\":[{\"size\":0.45,\"feather\":0.5,\"points\":[[0.25,0.35],[0.75,0.75]]}]}]}",
        /* Affine crop.angle + rotate + flip with combined global & brush presence. */
        "{\"sharpen\":{\"amount\":0,\"radius\":1},\"texture\":-60,\"clarity\":-45,\"dehaze\":-35,\"crop\":{\"x\":0.05,\"y\":0.05,\"w\":0.85,\"h\":0.85,\"angle\":5.5},\"rotate\":90,\"flip_h\":true,\"layers\":[{\"adjustments\":{\"texture\":75,\"clarity\":60,\"dehaze\":55},\"strokes\":[{\"size\":0.40,\"feather\":0.4,\"points\":[[0.30,0.40],[0.70,0.70]]}]}]}",
    };
    okp_err err;
    for (size_t i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        okp_params *p = parse_json(docs[i]);
        uint32_t rw, rh, tw = 0, th = 0;
        uint16_t *ref16 = render_px(g_fix_r6.b1, p, NULL, OKP_PIX_RGB16, &rw, &rh);
        sink st = {0};
        okp_export_opts o = {0};
        o.format = OKP_EXPORT_TIFF16;
        o.flags = OKP_EXPORT_NO_SHARPEN;
        CHECK_EQ_INT(okp_export(g_fix_r6.img, p, &o, sink_write, &st, &err), OKP_OK);
        uint16_t *got16 = read_tiff16(&st, &tw, &th);
        CHECK(got16 && tw == rw && th == rh);
        if (got16 && tw == rw && th == rh) {
            int worst = 0;
            roi_diff16(got16, ref16, rw, 0, 0, rw, rh, &worst);
            CHECK(worst <= 4);
        }
        free(got16); free(st.p); okp_pixels_free((uint8_t *)ref16); free(p);
    }
}

int main(void)
{
    g_ctx = okp_ctx_new(NULL);
    CHECK(g_ctx != NULL);
    fixture_init(&g_fix, 640, 576, 1, 1);
    fixture_init(&g_fix_r6, 512, 640, 6, 0);

    RUN(test_neutral_byte_identity);
    RUN(test_global_presence_effects);
    RUN(test_brush_layer_mask_isolation);
    RUN(test_crop_rotate_and_strip_alignment);
    RUN(test_tiff16_export_parity);

    fixture_free(&g_fix_r6); fixture_free(&g_fix); okp_ctx_free(g_ctx);
    return okp_test_finish();
}
