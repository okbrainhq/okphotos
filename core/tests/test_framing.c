/*
 * test_framing.c - what the user sees of a file's picture (WP-A7): the crop the camera
 * recorded as the image-default crop, okp_render_size against what okp_render draws for every
 * combination of EXIF orientation, crop, crop angle, quarter turns and flip, and the
 * white-balance picker's coordinates under that geometry on a lens-corrected base.
 *
 * Synthetic files only (base_build.h, lens_build.h).
 */
#include "okp_test.h"

#include "lens_build.h"

#include "base/base.h"

#include <stdlib.h>

#define RAW_W 256u
#define RAW_H 176u
#define CROP_X 8u
#define CROP_Y 8u
#define BASE_W 240u
#define BASE_H 160u

/* AsShotNeutral of BB_DEFAULTS. */
static const double NEUTRAL[3] = {0.5, 1.0, 0.625};

/* A grey picture with one bright warm patch: base pixels [24, 72) x [16, 48), up and to the
 * left of the middle, so every flip and turn puts it somewhere else. */
#define PATCH_X0 24.0
#define PATCH_X1 72.0
#define PATCH_Y0 16.0
#define PATCH_Y1 48.0

static uint16_t *marker_cfa(void)
{
    uint16_t *cfa = malloc((size_t)RAW_W * RAW_H * sizeof *cfa);
    for (uint32_t y = 0; y < RAW_H; y++)
        for (uint32_t x = 0; x < RAW_W; x++) {
            static const int colour[4] = {0, 1, 1, 2};
            static const double patch[3] = {0.60, 0.48, 0.36}, grey[3] = {0.10, 0.10, 0.10};
            const int c = colour[(x & 1) + 2 * (y & 1)];
            const double bx = x + 0.5 - CROP_X, by = y + 0.5 - CROP_Y;
            const int in = bx >= PATCH_X0 && bx < PATCH_X1 && by >= PATCH_Y0 && by < PATCH_Y1;
            const double v = (in ? patch[c] : grey[c]) * NEUTRAL[c];
            cfa[(size_t)y * RAW_W + x] = (uint16_t)(512.0 + v * (16383.0 - 512.0) + 0.5);
        }
    return cfa;
}

typedef struct file {
    okp_ctx   *ctx;
    okp_image *img;
    uint8_t   *bytes;
} file;

static int open_dng(file *f, const lb_ops *ops)
{
    uint16_t *cfa = marker_cfa();
    bb_opts o = BB_DEFAULTS;
    o.has_crop = 1;
    o.crop[0] = CROP_X;
    o.crop[1] = CROP_Y;
    o.crop[2] = BASE_W;
    o.crop[3] = BASE_H;
    o.extra = lb_extra;
    o.extra_arg = (void *)(uintptr_t)ops;
    size_t len;
    memset(f, 0, sizeof *f);
    f->bytes = bb_dng(cfa, RAW_W, RAW_H, &o, &len);
    free(cfa);
    f->ctx = okp_ctx_new(NULL);
    okp_err err;
    int rc = okp_open_mem(f->ctx, f->bytes, len, &f->img, &err);
    if (rc != OKP_OK) fprintf(stderr, "open: %s\n", err.msg);
    return rc;
}

static void close_file(file *f)
{
    okp_close(f->img);
    okp_ctx_free(f->ctx);
    free(f->bytes);
    memset(f, 0, sizeof *f);
}

static int default_params(okp_image *img, okp_params *p)
{
    okp_buf buf = OKP_BUF_INIT;
    okp_err err;
    int rc = okp_params_default(img, &buf, &err);
    if (rc == OKP_OK) rc = okp_params_parse((const char *)buf.data, buf.len, p, &err);
    if (rc != OKP_OK) fprintf(stderr, "default params: %s\n", err.msg);
    okp_buf_free(&buf);
    return rc;
}

/* ---- default crops ---- */

/* DNG DefaultUserCrop (the Leica Q2's crop modes): top 1/8, left 1/10, bottom 7/8, right 4/5
 * of the default crop, in sensor orientation. As a rectangle of the sensor image: x 0.1,
 * y 0.125, w 0.7, h 0.75. */
static void test_default_crop_dng(void)
{
    static const struct {
        uint32_t orientation;
        double   x, y, w, h; /* the same rectangle in the upright image */
    } cases[] = {
        {1, 0.1, 0.125, 0.7, 0.75},
        {3, 0.2, 0.125, 0.7, 0.75},  /* turned 180: measured from the other corner */
        {6, 0.125, 0.1, 0.75, 0.7},  /* needs 90 clockwise: the sensor's bottom is the left */
        {8, 0.125, 0.2, 0.75, 0.7},  /* needs 270 clockwise */
        {2, 0.2, 0.125, 0.7, 0.75},  /* mirrored */
        {5, 0.125, 0.1, 0.75, 0.7},  /* transposed */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        ops.orientation = cases[i].orientation;
        ops.has_user_crop = 1;
        memcpy(ops.user_crop, (int32_t[]){1, 8, 1, 10, 7, 8, 4, 5}, sizeof ops.user_crop);
        file f;
        CHECK_EQ_INT(open_dng(&f, &ops), OKP_OK);
        if (!f.img) continue;
        okp_params p, generic;
        CHECK_EQ_INT(default_params(f.img, &p), OKP_OK);
        CHECK_EQ_INT(default_params(NULL, &generic), OKP_OK);
        CHECK_NEAR(p.crop_x, cases[i].x, 1e-6);
        CHECK_NEAR(p.crop_y, cases[i].y, 1e-6);
        CHECK_NEAR(p.crop_w, cases[i].w, 1e-6);
        CHECK_NEAR(p.crop_h, cases[i].h, 1e-6);
        CHECK(p.crop_angle == 0.0f && p.rotate == 0 && !p.flip_h);
        /* Image defaults differ from the generic ones in the crop and nowhere else. */
        okp_params q = p;
        q.crop_x = generic.crop_x;
        q.crop_y = generic.crop_y;
        q.crop_w = generic.crop_w;
        q.crop_h = generic.crop_h;
        CHECK(memcmp(&q, &generic, sizeof q) == 0);
        CHECK(generic.crop_x == 0.0f && generic.crop_w == 1.0f && generic.crop_h == 1.0f);
        /* The metadata JSON reports the same rectangle. */
        okp_buf meta = OKP_BUF_INIT;
        okp_err err;
        CHECK_EQ_INT(okp_meta_json(f.img, &meta, &err), OKP_OK);
        okp__json_doc *doc = NULL;
        okp__json *root = NULL;
        CHECK_EQ_INT(okp__json_parse((const char *)meta.data, meta.len, &doc, &root, &err), OKP_OK);
        if (root) {
            const okp__json *dc = okp__json_get(root, "default_crop");
            CHECK(dc && okp__json_get(dc, "x") && okp__json_get(dc, "h"));
            if (dc && okp__json_get(dc, "x") && okp__json_get(dc, "h")) {
                CHECK_NEAR(okp__json_get(dc, "x")->number, p.crop_x, 1e-6);
                CHECK_NEAR(okp__json_get(dc, "y")->number, p.crop_y, 1e-6);
                CHECK_NEAR(okp__json_get(dc, "w")->number, p.crop_w, 1e-6);
                CHECK_NEAR(okp__json_get(dc, "h")->number, p.crop_h, 1e-6);
            }
        }
        okp__json_free(doc);
        okp_buf_free(&meta);
        /* The base covers the whole picture: the default render is the crop, and the generic
         * params (what {"v":1} means: uncropped, on purpose) show all of it. */
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(f.img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
        if (base) {
            okp_base_info bi;
            okp_base_get_info(base, &bi, NULL);
            CHECK_EQ_INT(bi.width, BASE_W);
            CHECK_EQ_INT(bi.height, BASE_H);
            const int turned = cases[i].orientation >= 5;
            const uint32_t uw = turned ? BASE_H : BASE_W, uh = turned ? BASE_W : BASE_H;
            uint32_t w, h;
            CHECK_EQ_INT(okp_render_size(base, &p, 0, &w, &h, &err), OKP_OK);
            CHECK_EQ_INT(w, (uint32_t)floor(cases[i].w * uw + 0.5));
            CHECK_EQ_INT(h, (uint32_t)floor(cases[i].h * uh + 0.5));
            CHECK_EQ_INT(okp_render_size(base, &generic, 0, &w, &h, &err), OKP_OK);
            CHECK_EQ_INT(w, uw);
            CHECK_EQ_INT(h, uh);
            CHECK_EQ_INT(okp_render_size(base, &p, OKP_VIEW_NO_CROP, &w, &h, &err), OKP_OK);
            CHECK_EQ_INT(w, uw);
            okp_base_free(base);
        }
        close_file(&f);
    }
    /* A DefaultUserCrop of the whole picture, or none: the generic defaults. */
    for (int whole = 0; whole < 2; whole++) {
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        ops.has_user_crop = whole;
        memcpy(ops.user_crop, (int32_t[]){0, 1, 0, 1, 1, 1, 1, 1}, sizeof ops.user_crop);
        file f;
        CHECK_EQ_INT(open_dng(&f, &ops), OKP_OK);
        if (!f.img) continue;
        okp_buf a = OKP_BUF_INIT, b = OKP_BUF_INIT;
        okp_err err;
        CHECK_EQ_INT(okp_params_default(f.img, &a, &err), OKP_OK);
        CHECK_EQ_INT(okp_params_default(NULL, &b, &err), OKP_OK);
        CHECK(a.len == b.len && a.len > 0 && memcmp(a.data, b.data, a.len) == 0);
        okp_buf_free(&a);
        okp_buf_free(&b);
        close_file(&f);
    }
}

/* Sony: the in-camera crop of the raw IFD (SonyCropTopLeft / SonyCropSize) inside the default
 * crop, as on the A7 IV film scans: 6224 x 4672 at (404, 8) in a 7008 x 4672 picture at
 * (12, 8). Here: stored 448 x 288, picture 416 x 272 at (12, 8), crop 368 x 272 at (36, 8). */
static void test_default_crop_sony(void)
{
    const uint32_t W = 448, H = 288;
    uint8_t *strip = malloc((size_t)W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t bx = 0; bx < W / 16; bx++) {
            uint16_t codes[16];
            for (int i = 0; i < 16; i++) codes[i] = 600;
            db_arw2_block(strip + (size_t)y * W + bx * 16, codes, 0, 1);
        }
    const int16_t wb[4] = {2048, 1024, 1024, 1536};
    for (int kind = 0; kind < 3; kind++) {
        lb_sony s;
        memset(&s, 0, sizeof s);
        s.status_vignette = s.status_ca = s.status_distortion = -1;
        s.has_default_crop = 1;
        memcpy(s.default_crop, (uint32_t[]){12, 8, 416, 272}, sizeof s.default_crop);
        s.has_crop = kind != 2;
        if (kind == 0) memcpy(s.crop, (uint32_t[]){36, 8, 368, 272}, sizeof s.crop);
        else memcpy(s.crop, (uint32_t[]){12, 8, 416, 272}, sizeof s.crop); /* the whole picture, as on the other bodies */
        size_t len;
        uint8_t *bytes = lb_arw(strip, W, H, "ILCE-7M4", wb, &s, &len);
        okp_ctx *ctx = okp_ctx_new(NULL);
        okp_image *img = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_open_mem(ctx, bytes, len, &img, &err), OKP_OK);
        if (img) {
            okp_params p;
            CHECK_EQ_INT(default_params(img, &p), OKP_OK);
            if (kind == 0) {
                CHECK_NEAR(p.crop_x, 24.0 / 416, 1e-6);
                CHECK_NEAR(p.crop_y, 0, 0);
                CHECK_NEAR(p.crop_w, 368.0 / 416, 1e-6);
                CHECK_NEAR(p.crop_h, 1, 0);
                okp_base *base = NULL;
                CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
                if (base) {
                    uint32_t w, h;
                    CHECK_EQ_INT(okp_render_size(base, &p, 0, &w, &h, &err), OKP_OK);
                    CHECK_EQ_INT(w, 368); /* the camera's own size, to the pixel */
                    CHECK_EQ_INT(h, 272);
                    CHECK_EQ_INT(okp_render_size(base, &p, OKP_VIEW_NO_CROP, &w, &h, &err), OKP_OK);
                    CHECK_EQ_INT(w, 416);
                    okp_base_free(base);
                }
            } else {
                CHECK(p.crop_x == 0.0f && p.crop_y == 0.0f && p.crop_w == 1.0f && p.crop_h == 1.0f);
            }
        }
        okp_close(img);
        okp_ctx_free(ctx);
        free(bytes);
    }
    free(strip);
}

/* ---- okp_render_size against okp_render ---- */

/* Where the developed image shows the base point (bx, by): the output pixel whose centre maps
 * nearest to it, by the mapping render and export share. -1 when no pixel comes within one. */
static long find_dev_pixel(const okp__geom *g, uint32_t w, uint32_t h, double bx, double by)
{
    long best = -1;
    double best_d = 1e30;
    for (uint32_t oy = 0; oy < h; oy++)
        for (uint32_t ox = 0; ox < w; ox++) {
            double x, y;
            okp__geom_dev_to_base(g, (ox + 0.5) / w, (oy + 0.5) / h, &x, &y);
            const double d = hypot(x - bx, y - by);
            if (d < best_d) {
                best_d = d;
                best = (long)oy * w + ox;
            }
        }
    return best_d <= 1.0 ? best : -1;
}

static void test_render_size_matches_render(void)
{
    static const float crops[][5] = {
        /* x, y, w, h, angle */
        {0, 0, 1, 1, 0},
        {0.05f, 0.05f, 0.6f, 0.5f, 0},
        {0.02f, 0.03f, 0.9f, 0.8f, 7.5f},
        {0, 0, 1, 1, -12},
        {0.3f, 0.2f, 0.013f, 0.011f, 0}, /* a crop of two or three pixels */
    };
    static const int rotates[4] = {0, 90, 180, 270};
    int renders = 0, found = 0;
    for (uint32_t orientation = 1; orientation <= 8; orientation++) {
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        ops.orientation = orientation;
        file f;
        CHECK_EQ_INT(open_dng(&f, &ops), OKP_OK);
        if (!f.img) continue;
        for (int scale = 1; scale <= 2; scale++) {
            okp_base *base = NULL;
            okp_err err;
            CHECK_EQ_INT(okp_base_build(f.img, scale, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
            if (!base) continue;
            const uint32_t bw = BASE_W / (uint32_t)scale, bh = BASE_H / (uint32_t)scale;
            const uint32_t uw = orientation >= 5 ? bh : bw, uh = orientation >= 5 ? bw : bh;
            for (size_t ci = 0; ci < sizeof crops / sizeof crops[0]; ci++)
                for (int ri = 0; ri < 4; ri++)
                    for (int flip = 0; flip < 2; flip++)
                        for (uint32_t vf = 0; vf < 2; vf++) {
                            okp_params p;
                            okp_params_init(&p);
                            p.look = OKP_LOOK_LINEAR;
                            p.crop_x = crops[ci][0];
                            p.crop_y = crops[ci][1];
                            p.crop_w = crops[ci][2];
                            p.crop_h = crops[ci][3];
                            p.crop_angle = crops[ci][4];
                            p.rotate = rotates[ri];
                            p.flip_h = (uint8_t)flip;
                            const uint32_t flags = vf ? OKP_VIEW_NO_CROP : 0;
                            /* The size the contract states (docs/PIPELINE.md section 6) ... */
                            double cw = vf ? 1.0 : (double)p.crop_w, ch = vf ? 1.0 : (double)p.crop_h;
                            uint32_t want_w = (uint32_t)floor(cw * uw + 0.5), want_h = (uint32_t)floor(ch * uh + 0.5);
                            if (want_w < 1) want_w = 1;
                            if (want_h < 1) want_h = 1;
                            if (rotates[ri] == 90 || rotates[ri] == 270) {
                                const uint32_t t = want_w;
                                want_w = want_h;
                                want_h = t;
                            }
                            uint32_t w, h;
                            CHECK_EQ_INT(okp_render_size(base, &p, flags, &w, &h, &err), OKP_OK);
                            CHECK_EQ_INT(w, want_w);
                            CHECK_EQ_INT(h, want_h);
                            /* ... is the size okp_render fills, edge to edge ... */
                            const size_t stride = (size_t)w * 4;
                            uint8_t *px = okp_pixels_alloc(stride * h + 64);
                            memset(px, 0x5a, stride * h + 64);
                            okp_view view = {0, 0, 1, 1, w, h, flags, OKP_CS_SRGB};
                            CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, px, stride, NULL, &err), OKP_OK);
                            renders++;
                            int written = 1;
                            for (size_t k = 0; k < (size_t)w * h; k++) written &= px[k * 4 + 3] == 255;
                            CHECK(written);
                            CHECK(px[stride * h] == 0x5a); /* and not a byte more */
                            /* ... and it shows the picture where the geometry says: the warm
                             * patch (R > G > B, bright) at the pixel that maps to its middle,
                             * grey at the pixel that maps to the middle of the base. */
                            okp__geom g;
                            CHECK_EQ_INT(okp__geom_init(&g, bw, bh, orientation, &p, flags, &err), OKP_OK);
                            const long at = find_dev_pixel(&g, w, h, 0.5 * (PATCH_X0 + PATCH_X1) / scale, 0.5 * (PATCH_Y0 + PATCH_Y1) / scale);
                            if (at >= 0) {
                                const uint8_t *q = px + (size_t)at * 4;
                                CHECK(q[0] > q[1] + 8 && q[1] > q[2] + 8 && q[0] > 150);
                                found++;
                            }
                            const long mid = find_dev_pixel(&g, w, h, 0.5 * bw, 0.5 * bh);
                            if (mid >= 0) {
                                const uint8_t *q = px + (size_t)mid * 4;
                                CHECK(abs(q[0] - q[1]) <= 2 && abs(q[1] - q[2]) <= 2 && q[0] < 120);
                            }
                            okp_pixels_free(px);
                        }
            okp_base_free(base);
        }
        close_file(&f);
    }
    CHECK_EQ_INT(renders, 8 * 2 * 5 * 4 * 2 * 2);
    CHECK(found >= renders / 2); /* the patch is in view in most of them */
}

/* ---- the white-balance picker under geometry, on a lens-corrected base ---- */

static void test_wb_pick_under_geometry(void)
{
    static const double kr[3][4] = {{1.003, -0.05, -0.09, 0.052}, {0.999, -0.052, -0.088, 0.05}, {0.995, -0.053, -0.086, 0.049}};
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    ops.orientation = 6;
    lb_warp(&ops.list[2], 0, 3, kr, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, &ops), OKP_OK);
    if (!f.img) return;
    for (int scale = 1; scale <= 2; scale++) {
        okp_base *base = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_base_build(f.img, scale, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
        if (!base) continue;
        okp_base_info bi;
        okp_base_get_info(base, &bi, NULL);
        CHECK_EQ_INT(bi.lens, OKP_LENS_ALL);
        /* The patch in the corrected base: the warp of this file moves its middle (r = 0.6)
         * outwards by a few pixels; find it where the base has it, as its brightest pixels. */
        float *all = malloc((size_t)bi.width * bi.height * 3 * sizeof *all);
        CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, bi.width, bi.height, all, (size_t)bi.width * 3, 1, NULL, &err), OKP_OK);
        double sx = 0, sy = 0, sn = 0;
        for (uint32_t y = 0; y < bi.height; y++)
            for (uint32_t x = 0; x < bi.width; x++)
                if (all[((size_t)y * bi.width + x) * 3 + 1] > 0.3f) {
                    sx += x + 0.5;
                    sy += y + 0.5;
                    sn++;
                }
        free(all);
        CHECK(sn > 100);
        const double bx = sx / sn, by = sy / sn;
        /* outwards of where the sensor has it: the warp of this file is a barrel correction */
        CHECK(bx < 0.5 * (PATCH_X0 + PATCH_X1) / scale - 1.0 / scale);

        /* The reference: the patch and the background picked with no geometry in the way but
         * the orientation (6: the upright image is the base turned a quarter clockwise). */
        okp_params plain;
        okp_params_init(&plain);
        okp__geom g0;
        CHECK_EQ_INT(okp__geom_init(&g0, bi.width, bi.height, 6, &plain, 0, &err), OKP_OK);
        const long p0 = find_dev_pixel(&g0, g0.dev_w, g0.dev_h, bx, by);
        CHECK(p0 >= 0);
        okp_wb_pick ref, bg;
        CHECK_EQ_INT(okp_base_wb_pick(base, &plain, ((double)(p0 % g0.dev_w) + 0.5) / g0.dev_w, ((double)(p0 / g0.dev_w) + 0.5) / g0.dev_h, 0, &ref, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_wb_pick(base, &plain, 0.5, 0.5, 0, &bg, &err), OKP_OK);
        CHECK_EQ_INT(ref.status, OKP_WB_PICK_OK);
        CHECK_EQ_INT(bg.status, OKP_WB_PICK_OK);
        CHECK(fabs(ref.temp - bg.temp) > 300); /* a warm patch on grey: another light */

        static const struct {
            float x, y, w, h, angle;
            int   rotate, flip;
            uint32_t flags;
        } geoms[] = {
            {0, 0, 1, 1, 0, 90, 0, 0},
            {0, 0, 1, 1, 0, 180, 1, 0},
            {0.1f, 0.05f, 0.8f, 0.9f, 0, 270, 1, 0},
            {0.05f, 0.05f, 0.9f, 0.9f, 6, 0, 0, 0},
            {0.5f, 0.5f, 0.4f, 0.4f, 0, 90, 1, OKP_VIEW_NO_CROP}, /* the crop tool: the crop is ignored */
        };
        for (size_t i = 0; i < sizeof geoms / sizeof geoms[0]; i++) {
            okp_params p;
            okp_params_init(&p);
            p.crop_x = geoms[i].x;
            p.crop_y = geoms[i].y;
            p.crop_w = geoms[i].w;
            p.crop_h = geoms[i].h;
            p.crop_angle = geoms[i].angle;
            p.rotate = geoms[i].rotate;
            p.flip_h = (uint8_t)geoms[i].flip;
            okp__geom g;
            CHECK_EQ_INT(okp__geom_init(&g, bi.width, bi.height, 6, &p, geoms[i].flags, &err), OKP_OK);
            const long at = find_dev_pixel(&g, g.dev_w, g.dev_h, bx, by);
            CHECK(at >= 0);
            if (at < 0) continue;
            const double u = ((double)(at % g.dev_w) + 0.5) / g.dev_w, v = ((double)(at / g.dev_w) + 0.5) / g.dev_h;
            okp_wb_pick pk;
            CHECK_EQ_INT(okp_base_wb_pick(base, &p, u, v, geoms[i].flags, &pk, &err), OKP_OK);
            CHECK_EQ_INT(pk.status, OKP_WB_PICK_OK);
            /* The same patch, whatever the view: the same light (the 5 x 5 window sits inside
             * the patch, which is flat). */
            CHECK_NEAR(pk.temp, ref.temp, 1.0);
            CHECK_NEAR(pk.tint, ref.tint, 0.05);
            /* And the renderer shows the patch at that very point. */
            okp_params lin = p;
            lin.look = OKP_LOOK_LINEAR;
            uint32_t w, h;
            CHECK_EQ_INT(okp_render_size(base, &lin, geoms[i].flags, &w, &h, &err), OKP_OK);
            uint8_t *px = okp_pixels_alloc((size_t)w * h * 4);
            okp_view view = {0, 0, 1, 1, w, h, geoms[i].flags, OKP_CS_SRGB};
            CHECK_EQ_INT(okp_render(base, &lin, &view, OKP_PIX_RGBA8, px, (size_t)w * 4, NULL, &err), OKP_OK);
            const uint8_t *q = px + ((size_t)(v * h) * w + (size_t)(u * w)) * 4;
            CHECK(q[0] > q[1] + 8 && q[1] > q[2] + 8 && q[0] > 150);
            okp_pixels_free(px);
        }
        okp_base_free(base);
    }
    close_file(&f);
}

int main(void)
{
    RUN(test_default_crop_dng);
    RUN(test_default_crop_sony);
    RUN(test_render_size_matches_render);
    RUN(test_wb_pick_under_geometry);
    return okp_test_finish();
}
