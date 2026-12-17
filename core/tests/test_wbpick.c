/*
 * test_wbpick.c - okp_base_wb_pick, the white-balance picker (docs/PIPELINE.md 16.10).
 *
 *   - the round trip: rendering with the returned "custom" temp / tint makes the sampled patch
 *     neutral, through okp_render, for the synthetic chart (no camera) and for a camera image
 *     with profile "auto" and with a named profile;
 *   - the chart's grey patches give its as-shot light (5500 K, tint 0);
 *   - clipped and too dark samples, NaN and infinite base values;
 *   - the 5 x 5 window at the edges of the base;
 *   - non-identity geometry (EXIF orientation, crop rectangle and angle, rotate, flip, no_crop):
 *     the picked point is the pixel okp_render shows there;
 *   - argument checks.
 *
 * Camera images use the synthetic DNG of tiff_build.h and a hand-made base: the real base
 * builder (WP-A4) is not needed, only the base layout of okp_internal.h that stage 7 reads.
 */
#include "okp_test.h"
#include "tiff_build.h"
#include "profile/profile.h"

#include <math.h>
#include <stdlib.h>

static okp_ctx *ctx;

/* |R - G|, |B - G| of a rendered patch, relative to G, after the round trip. The picked light
   is held as float32 (temp to ~5e-4 K) and the render's planar path is float32: far below one
   16-bit code, let alone an 8-bit one. */
#define NEUTRAL_REL 2e-4

/* ---- helpers ---- */

/* A base of w x h pixels over `img`, filled by the caller (okp_base_free releases it). */
static okp_base *fake_base(okp_image *img, uint32_t w, uint32_t h)
{
    okp_base *b = calloc(1, sizeof *b);
    b->img = img;
    b->scale = 1;
    b->width = w;
    b->height = h;
    b->stride = ((size_t)w * 3 + 15u) & ~(size_t)15u;
    b->px = okp__aligned_calloc(b->stride * h * sizeof(float));
    return b;
}

static void set_px(okp_base *b, uint32_t x, uint32_t y, const double rgb[3])
{
    float *p = b->px + (size_t)y * b->stride + (size_t)x * 3;
    for (int c = 0; c < 3; c++) p[c] = (float)rgb[c];
}

static void fill(okp_base *b, const double rgb[3])
{
    for (uint32_t y = 0; y < b->height; y++)
        for (uint32_t x = 0; x < b->width; x++) set_px(b, x, y, rgb);
}

/* Renders the developed point (x, y) as one RGB16 pixel, linear look, with params p. */
static int render_point(okp_base *b, const okp_params *p, uint32_t flags, double x, double y, double out[3])
{
    const double e = 1e-7;
    okp_view v = {x - e, y - e, 2 * e, 2 * e, 1, 1, flags, OKP_CS_SRGB};
    if (v.x < 0) v.x = 0;
    if (v.y < 0) v.y = 0;
    if (v.x + v.w > 1) v.x = 1 - v.w;
    if (v.y + v.h > 1) v.y = 1 - v.h;
    uint16_t px[3];
    okp_err err;
    int rc = okp_render(b, p, &v, OKP_PIX_RGB16, (uint8_t *)px, sizeof px, NULL, &err);
    CHECK_EQ_INT(rc, OKP_OK);
    for (int c = 0; c < 3; c++) out[c] = px[c] / 65535.0;
    return rc;
}

static void linear_params(okp_params *p)
{
    okp_params_init(p);
    p->look = OKP_LOOK_LINEAR;
}

/* sRGB-encoded -> linear, so the neutrality check is on light, not on code values. */
static double lin(double e)
{
    return e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4);
}

static double neutral_error(const double rgb[3])
{
    double r = lin(rgb[0]), g = lin(rgb[1]), b = lin(rgb[2]);
    if (!(g > 0)) return 1e9;
    double a = fabs(r - g) / g, c = fabs(b - g) / g;
    return a > c ? a : c;
}

/* Picks at (x, y), and checks that a render with the result is neutral there. Returns the pick. */
static okp_wb_pick pick_and_check(okp_base *b, const okp_params *geom, uint32_t flags, double x, double y,
                                  const char *what)
{
    okp_wb_pick pk = {99, -1, -1};
    okp_err err;
    CHECK_EQ_INT(okp_base_wb_pick(b, geom, x, y, flags, &pk, &err), OKP_OK);
    CHECK_EQ_INT(pk.status, OKP_WB_PICK_OK);
    if (pk.status != OKP_WB_PICK_OK) {
        fprintf(stderr, "  (%s at %.4f, %.4f)\n", what, x, y);
        return pk;
    }
    okp_params p = *geom;
    p.wb_mode = OKP_WB_CUSTOM;
    p.wb_temp = pk.temp;
    p.wb_tint = pk.tint;
    double rgb[3];
    if (render_point(b, &p, flags, x, y, rgb) == OKP_OK) {
        double e = neutral_error(rgb);
        if (!(e <= NEUTRAL_REL))
            fprintf(stderr, "  %s at (%.4f, %.4f): temp %.2f tint %.3f renders %.5f %.5f %.5f\n", what, x, y,
                    pk.temp, pk.tint, rgb[0], rgb[1], rgb[2]);
        CHECK(e <= NEUTRAL_REL);
    }
    return pk;
}

static int pick_status(okp_base *b, const okp_params *p, uint32_t flags, double x, double y)
{
    okp_wb_pick pk = {99, -1, -1};
    okp_err err;
    int rc = okp_base_wb_pick(b, p, x, y, flags, &pk, &err);
    CHECK_EQ_INT(rc, OKP_OK);
    if (pk.status != OKP_WB_PICK_OK) {
        CHECK(pk.temp == 0.0f && pk.tint == 0.0f);
    }
    return rc == OKP_OK ? (int)pk.status : -1;
}

/* ---- the synthetic chart (no camera) ---- */

static void test_chart(void)
{
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 800, 600, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);
    if (!base) {
        okp_close(img);
        return;
    }
    okp_params p;
    linear_params(&p);

    /* Grey: the 16 grey steps (bar 1..14; 0 is black, 15 is white), the dark grey memory
       patch, the 18% frame and the linear ramp give the light the chart counts as shot at. */
    for (int i = 1; i <= 14; i++) {
        okp_wb_pick pk = pick_and_check(base, &p, 0, (i + 0.5) / 16.0, 0.56, "grey step");
        CHECK_NEAR(pk.temp, 5500.0, 0.05);
        CHECK_NEAR(pk.tint, 0.0, 1e-3);
    }
    double greys[][2] = {{0.5 + 5.5 / 12.0, 0.91}, {0.001, 0.5}, {0.3, 0.36}};
    for (size_t i = 0; i < sizeof greys / sizeof greys[0]; i++) {
        okp_wb_pick pk = pick_and_check(base, &p, 0, greys[i][0], greys[i][1], "grey");
        CHECK_NEAR(pk.temp, 5500.0, 0.05);
        CHECK_NEAR(pk.tint, 0.0, 1e-3);
    }
    /* A named profile means nothing without a camera. */
    okp_params named = p;
    snprintf(named.profile, sizeof named.profile, "%s", "leica_q2");
    pick_and_check(base, &named, 0, (7 + 0.5) / 16.0, 0.56, "grey, named profile");

    /* Coloured patches: the returned light makes them neutral. Skin, sky, foliage, sand. */
    double warm_temp = 0, sky_temp = 0;
    for (int i = 0; i < 5; i++) {
        okp_wb_pick pk = pick_and_check(base, &p, 0, 0.5 + (i + 0.5) / 12.0, 0.91, "memory colour");
        if (i == 1) warm_temp = pk.temp;
        if (i == 2) sky_temp = pk.temp;
        CHECK(pk.temp > 2000.0f && pk.temp < 50000.0f);
        CHECK(fabs(pk.tint) < 150.0f);
    }
    CHECK(warm_temp < 4500.0); /* an orange patch means warm light */
    CHECK(sky_temp > 7000.0);  /* a blue one, cool light */
    /* The hue sweeps (the chart's colours on a uniform patch: the sweep itself changes hue
       within 5 pixels): where the light is within the parameter ranges the round trip holds;
       otherwise the result is clamped into them, or the colour is too dark in a channel. */
    {
        okp_base *patch = fake_base(img, 9, 9);
        int round_trips = 0;
        for (double v = 0.67; v < 0.8; v += 0.1) {
            for (double u = 0.01; u < 1.0; u += 0.03125) {
                float c[3];
                okp__chart_rgb(u, v, c);
                double rgb[3] = {c[0], c[1], c[2]};
                fill(patch, rgb);
                okp_wb_pick pk = {0};
                CHECK_EQ_INT(okp_base_wb_pick(patch, &p, 0.5, 0.5, 0, &pk, &err), OKP_OK);
                if (pk.status != OKP_WB_PICK_OK) {
                    CHECK_EQ_INT(pk.status, OKP_WB_PICK_TOO_DARK);
                    CHECK(v < 0.72); /* only a saturated colour lacks a channel */
                    continue;
                }
                CHECK(pk.temp >= 2000.0f && pk.temp <= 50000.0f);
                CHECK(pk.tint >= -150.0f && pk.tint <= 150.0f);
                if (pk.temp > 2000.0f && pk.temp < 50000.0f && fabs(pk.tint) < 140.0f && pk.temp > 5800.0f) {
                    pick_and_check(patch, &p, 0, 0.5, 0.5, "hue sweep");
                    round_trips++;
                }
            }
        }
        CHECK(round_trips >= 5);
        okp_base_free(patch);
    }

    /* Clipped: the white corner marker, the white grey step, the highlight ramp above 1. */
    CHECK_EQ_INT(pick_status(base, &p, 0, 0.97, 0.97), OKP_WB_PICK_CLIPPED);
    CHECK_EQ_INT(pick_status(base, &p, 0, 15.5 / 16.0, 0.56), OKP_WB_PICK_CLIPPED);
    CHECK_EQ_INT(pick_status(base, &p, 0, 0.5, 0.46), OKP_WB_PICK_CLIPPED);
    CHECK_EQ_INT(pick_status(base, &p, 0, 0.2, 0.46), OKP_WB_PICK_OK); /* 0.8: not yet */
    /* Too dark: the black bar, grey step 0. */
    CHECK_EQ_INT(pick_status(base, &p, 0, 7.5 / 8.0, 0.15), OKP_WB_PICK_TOO_DARK);
    CHECK_EQ_INT(pick_status(base, &p, 0, 0.5 / 16.0, 0.56), OKP_WB_PICK_TOO_DARK);
    /* The params' own white balance and sliders play no part. */
    okp_params busy = p;
    busy.wb_mode = OKP_WB_CUSTOM;
    busy.wb_temp = 3000;
    busy.wb_tint = 40;
    busy.exposure = 3;
    busy.saturation = -100;
    okp_wb_pick a, b;
    CHECK_EQ_INT(okp_base_wb_pick(base, &p, 0.5 + 1.5 / 12.0, 0.91, 0, &a, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_wb_pick(base, &busy, 0.5 + 1.5 / 12.0, 0.91, 0, &b, &err), OKP_OK);
    CHECK(a.status == b.status && a.temp == b.temp && a.tint == b.tint);

    okp_base_free(base);
    okp_close(img);
}

/* ---- edges of the base ---- */

static void test_edges(void)
{
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    if (!img) return;
    const uint32_t W = 40, H = 30;
    okp_base *b = fake_base(img, W, H);
    const double warm[3] = {0.5, 0.35, 0.25}, hot[3] = {2.0, 2.0, 2.0};
    fill(b, warm);
    okp_params p;
    linear_params(&p);

    /* Every corner and edge midpoint: the window is clipped to the base. */
    const double pts[][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}, {0.5, 0}, {0.5, 1}, {0, 0.5}, {1, 0.5}};
    okp_wb_pick centre;
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0, &centre, &err), OKP_OK);
    CHECK_EQ_INT(centre.status, OKP_WB_PICK_OK);
    for (size_t i = 0; i < sizeof pts / sizeof pts[0]; i++) {
        okp_wb_pick pk = pick_and_check(b, &p, 0, pts[i][0], pts[i][1], "edge");
        CHECK(pk.temp == centre.temp && pk.tint == centre.tint);
    }
    /* The window is 5 x 5 around the pixel under the point: a clipped pixel two away is in it,
       three away is not. At the top-left corner the window is pixels 0..2. */
    set_px(b, 3, 0, hot);
    CHECK_EQ_INT(pick_status(b, &p, 0, 0, 0), OKP_WB_PICK_OK);
    CHECK_EQ_INT(pick_status(b, &p, 0, 1.5 / W, 0.5 / H), OKP_WB_PICK_CLIPPED);  /* pixel 1: 0..3 */
    CHECK_EQ_INT(pick_status(b, &p, 0, 5.5 / W, 2.5 / H), OKP_WB_PICK_CLIPPED);  /* pixel 5: 3..7 */
    CHECK_EQ_INT(pick_status(b, &p, 0, 6.5 / W, 2.5 / H), OKP_WB_PICK_OK);       /* pixel 6: 4..8 */
    CHECK_EQ_INT(pick_status(b, &p, 0, 5.5 / W, 3.5 / H), OKP_WB_PICK_OK);       /* rows 1..5     */
    fill(b, warm);
    /* At the bottom-right corner (x = 1 is the far edge of the last pixel): pixels W-3..W-1. */
    set_px(b, W - 4, H - 1, hot);
    CHECK_EQ_INT(pick_status(b, &p, 0, 1, 1), OKP_WB_PICK_OK);
    set_px(b, W - 3, H - 3, hot);
    CHECK_EQ_INT(pick_status(b, &p, 0, 1, 1), OKP_WB_PICK_CLIPPED);
    fill(b, warm);

    /* The mean is of the pixels inside the base only: a corner window of 3 x 3 pixels. */
    const double cool[3] = {0.25, 0.3, 0.5};
    for (uint32_t y = 0; y < 3; y++)
        for (uint32_t x = 0; x < 3; x++) set_px(b, x, y, cool);
    okp_wb_pick c1, c2;
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0, 0, 0, &c1, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0, &c2, &err), OKP_OK);
    CHECK_EQ_INT(c1.status, OKP_WB_PICK_OK);
    CHECK(c1.temp > c2.temp + 1000.0f); /* all cool: nothing warm averaged in */

    /* A base of one pixel. */
    okp_base *one = fake_base(img, 1, 1);
    fill(one, warm);
    pick_and_check(one, &p, 0, 0, 0, "1x1");
    pick_and_check(one, &p, 0, 1, 1, "1x1");
    okp_base_free(one);

    okp_base_free(b);
    okp_close(img);
}

/* ---- geometry ---- */

/* A base of 8 x 8 blocks, each a different colour, so the picked block is identifiable. */
static void blocks(okp_base *b)
{
    for (uint32_t y = 0; y < b->height; y++)
        for (uint32_t x = 0; x < b->width; x++) {
            uint32_t k = (x / 8) * 7 + (y / 8) * 3;
            double rgb[3] = {0.2 + 0.05 * (k % 5), 0.25 + 0.04 * ((k / 5) % 4), 0.2 + 0.06 * ((k / 3) % 5)};
            set_px(b, x, y, rgb);
        }
}

/* Picks at points of the developed image whose base pixel lies well inside a block, and checks
   the render is neutral there; also that the block found is the one the geometry names. */
static void geometry_case(okp_base *b, const okp_params *p, uint32_t flags, const char *what)
{
    okp__geom g;
    okp_err err;
    CHECK_EQ_INT(okp__geom_init(&g, b->width, b->height, b->img->orientation, p, flags, &err), OKP_OK);
    int tested = 0;
    for (double v = 0.03; v < 1.0; v += 0.071) {
        for (double u = 0.02; u < 1.0; u += 0.053) {
            double bx, by;
            okp__geom_dev_to_base(&g, u, v, &bx, &by);
            if (bx < 0 || by < 0 || bx >= b->width || by >= b->height) {
                if (bx < -1 || by < -1 || bx > b->width + 1 || by > b->height + 1)
                    CHECK_EQ_INT(pick_status(b, p, flags, u, v), OKP_WB_PICK_TOO_DARK); /* black */
                continue;
            }
            double fx = fmod(bx, 8.0), fy = fmod(by, 8.0);
            /* the 5 x 5 window (pixels floor - 2 .. floor + 2) and the render's bilinear tap
               (bx +- 0.5) both inside one block */
            if (fx < 2.0 || fx >= 6.0 || fy < 2.0 || fy >= 6.0) continue;
            pick_and_check(b, p, flags, u, v, what);
            /* and it is that block's colour */
            const float *px = b->px + (size_t)floor(by) * b->stride + (size_t)floor(bx) * 3;
            okp_base *solo = fake_base(b->img, 1, 1);
            double rgb[3] = {px[0], px[1], px[2]};
            fill(solo, rgb);
            okp_wb_pick want, got;
            okp_params plain; /* same profile, no geometry */
            linear_params(&plain);
            memcpy(plain.profile, p->profile, sizeof plain.profile);
            CHECK_EQ_INT(okp_base_wb_pick(solo, &plain, 0.5, 0.5, 0, &want, &err), OKP_OK);
            CHECK_EQ_INT(okp_base_wb_pick(b, p, u, v, flags, &got, &err), OKP_OK);
            CHECK(want.temp == got.temp && want.tint == got.tint);
            okp_base_free(solo);
            tested++;
        }
    }
    CHECK(tested >= 4);
}

static void test_geometry(void)
{
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    if (!img) return;
    okp_base *b = fake_base(img, 72, 48);
    blocks(b);
    okp_params p;
    for (uint32_t orient = 1; orient <= 8; orient++) {
        img->orientation = orient; /* the synthetic image is upright; try every EXIF case */
        linear_params(&p);
        geometry_case(b, &p, 0, "orientation");
        p.flip_h = 1;
        geometry_case(b, &p, 0, "flip");
        for (int r = 90; r <= 270; r += 90) {
            p.rotate = r;
            geometry_case(b, &p, 0, "rotate + flip");
        }
        p.crop_x = 0.1f;
        p.crop_y = 0.2f;
        p.crop_w = 0.6f;
        p.crop_h = 0.7f;
        geometry_case(b, &p, 0, "crop");
        geometry_case(b, &p, OKP_VIEW_NO_CROP, "no_crop");
        p.crop_angle = 12.5f;
        geometry_case(b, &p, 0, "crop angle");
        p.crop_angle = -40.0f;
        p.crop_x = 0;
        p.crop_y = 0;
        p.crop_w = 1;
        p.crop_h = 1;
        geometry_case(b, &p, 0, "crop angle, corners outside");
    }
    img->orientation = 1;
    /* no_crop vs crop on one point: different pixels */
    linear_params(&p);
    p.crop_x = 0.5f;
    p.crop_w = 0.5f;
    okp_wb_pick a, c;
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.1, 0.5, 0, &a, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.1, 0.5, OKP_VIEW_NO_CROP, &c, &err), OKP_OK);
    CHECK(a.temp != c.temp || a.tint != c.tint);
    okp_base_free(b);
    okp_close(img);
}

/* ---- a camera image: profile "auto" and a named profile ---- */

/* The base colour of a grey shot under (temp, tint) as profile `id` sees the camera: stage 6
   of the automatic profile applied to that camera neutral times the as-shot multipliers. */
static int camera_grey(okp_image *img, const char *id, double temp, double tint, double level, double out[3])
{
    okp__img_color base, named;
    okp_err err;
    if (okp__img_color_init(&base, img, NULL, &err) != OKP_OK) return -1;
    if (okp__img_color_init(&named, img, id, &err) != OKP_OK) return -1;
    double xy[2], n[3], bal[3];
    if (okp__cam_white(&named.cam, temp, tint, xy, n, NULL) != 0) return -1;
    for (int c = 0; c < 3; c++) bal[c] = level * n[c] * base.wb_mul[c];
    okp__m3_vec(base.cam_to_work, bal, out);
    return 0;
}

static void test_camera(void)
{
    tb_fixture *x = calloc(1, sizeof *x);
    size_t len = 0;
    uint8_t *buf = tb_make_dng(x, 0, &len);
    free(x);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, buf, len, &img, &err), OKP_OK);
    if (!img) {
        free(buf);
        return;
    }
    okp__img_color ic;
    CHECK_EQ_INT(okp__img_color_init(&ic, img, NULL, &err), OKP_OK);
    CHECK_EQ_INT(ic.generic, 0);
    okp_base *b = fake_base(img, 48, 32);
    okp_params p;
    const char *ids[] = {"auto", "sony_ilce-7m4", "leica_q2", "leica-q2-color", "no_such_profile"};
    for (size_t k = 0; k < sizeof ids / sizeof ids[0]; k++) {
        linear_params(&p);
        snprintf(p.profile, sizeof p.profile, "%s", ids[k]);
        const char *id = strcmp(ids[k], "no_such_profile") == 0 ? "auto" : ids[k];
        for (double temp = 2600.0; temp <= 14000.0; temp *= 1.4) {
            for (double tint = -30.0; tint <= 30.0; tint += 30.0) {
                double rgb[3];
                CHECK_EQ_INT(camera_grey(img, id, temp, tint, 0.3, rgb), 0);
                fill(b, rgb);
                okp_wb_pick pk = pick_and_check(b, &p, 0, 0.5, 0.5, ids[k]);
                /* the light the grey was shot under, found again */
                CHECK_NEAR(pk.temp, temp, temp * 1e-5);
                CHECK_NEAR(pk.tint, tint, 1e-3);
            }
        }
        /* the as-shot grey (1, 1, 1) in the base: the as-shot light, for the automatic profile */
        double one[3] = {0.4, 0.4, 0.4};
        fill(b, one);
        okp_wb_pick pk = pick_and_check(b, &p, 0, 0.25, 0.75, ids[k]);
        if (strcmp(id, "auto") == 0 || strcmp(id, "leica_q2") == 0 || strcmp(id, "leica-q2-color") == 0) {
            CHECK_NEAR(pk.temp, ic.temp, ic.temp * 1e-6);
            CHECK_NEAR(pk.tint, ic.tint, 1e-3);
        }
        /* a coloured patch */
        double warm[3] = {0.45, 0.3, 0.2};
        fill(b, warm);
        pick_and_check(b, &p, 0, 0.6, 0.3, "camera, coloured");
    }
    /* Geometry with the file's EXIF orientation (6) and a named profile. */
    blocks(b);
    linear_params(&p);
    snprintf(p.profile, sizeof p.profile, "%s", "sony_ilce-7m4");
    p.rotate = 90;
    p.crop_x = 0.05f;
    p.crop_w = 0.9f;
    p.crop_angle = 5.0f;
    geometry_case(b, &p, 0, "camera geometry");

    /* Clipped: a camera channel at the knee of the highlight rule (OKP__HL_KNEE of the sensor's
       clip level, where stage 3 starts to replace measured values), in the base after stages
       3 and 6. A channel just under the knee is fine; one between the knee and the clip level
       is refused like one at the clip level. */
    linear_params(&p);
    double black = 0;
    for (int i = 0; i < 4; i++) black = ic.levels.black[i] > black ? ic.levels.black[i] : black;
    double clip = (ic.levels.linear_max - black) / (ic.levels.white - black);
    for (int ch = 0; ch < 3; ch++) {
        static const double level[4] = {0.89, 0.91, 0.95, 1.0}; /* of the clip level; knee: 0.9 */
        for (int at = 0; at < 4; at++) {
            double cam[3] = {0.3, 0.3, 0.3}, bal[3], rgb[3];
            cam[ch] = level[at] * clip;
            for (int c = 0; c < 3; c++) bal[c] = cam[c] * ic.wb_mul[c];
            okp__m3_vec(ic.cam_to_work, bal, rgb);
            fill(b, (double[3]){0.3, 0.3, 0.3});
            /* One pixel of the window: the file is EXIF orientation 6, so the centre of the
               developed image (upright 32 x 48) is base pixel (24, 16). */
            set_px(b, 24, 16, rgb);
            CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), at ? OKP_WB_PICK_CLIPPED : OKP_WB_PICK_OK); /* 0.89: ok */
        }
    }
    /* Too dark: a channel of the camera RGB below 1/1024 of the white level. */
    {
        double cam[3] = {0.0005, 0.01, 0.01}, bal[3], rgb[3];
        for (int c = 0; c < 3; c++) bal[c] = cam[c] * ic.wb_mul[c];
        okp__m3_vec(ic.cam_to_work, bal, rgb);
        fill(b, rgb);
        CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_TOO_DARK);
        cam[0] = 0.002;
        for (int c = 0; c < 3; c++) bal[c] = cam[c] * ic.wb_mul[c];
        okp__m3_vec(ic.cam_to_work, bal, rgb);
        fill(b, rgb);
        CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_OK);
    }
    okp_base_free(b);
    okp_close(img);
    free(buf);
}

/* ---- odd values and arguments ---- */

static void test_robustness(void)
{
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    if (!img) return;
    okp_base *b = fake_base(img, 20, 20);
    const double grey[3] = {0.3, 0.3, 0.3};
    fill(b, grey);
    okp_params p;
    linear_params(&p);
    okp_wb_pick pk = {77, 1, 1}, before;

    /* NaN in the window reads as no light, +Inf as clipped, -Inf as no light. */
    set_px(b, 10, 10, (double[3]){NAN, 0.3, 0.3});
    CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_TOO_DARK);
    set_px(b, 10, 10, (double[3]){0.3, INFINITY, 0.3});
    CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_CLIPPED);
    set_px(b, 10, 10, (double[3]){0.3, 0.3, -INFINITY});
    CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_TOO_DARK);
    set_px(b, 10, 10, (double[3]){-0.2, 0.3, 0.3}); /* a negative value is averaged in */
    CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_OK);
    fill(b, grey);
    /* huge but finite values */
    set_px(b, 10, 10, (double[3]){3e38, 3e38, 3e38});
    CHECK_EQ_INT(pick_status(b, &p, 0, 0.5, 0.5), OKP_WB_PICK_CLIPPED);
    fill(b, grey);

    /* Arguments: the out struct is untouched on failure. */
    before = pk;
    const double bad[][2] = {{NAN, 0.5}, {0.5, NAN}, {INFINITY, 0.5}, {0.5, -INFINITY}, {-0.01, 0.5},
                             {0.5, 1.01}, {1.0001, 0.5}, {-1e-5, 0}};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK_EQ_INT(okp_base_wb_pick(b, &p, bad[i][0], bad[i][1], 0, &pk, &err), OKP_E_INVALID);
        CHECK_EQ_INT(err.status, OKP_E_INVALID);
        CHECK(pk.status == before.status && pk.temp == before.temp);
    }
    /* within the 1e-6 tolerance: clamped */
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, -1e-7, 1.0 + 1e-7, 0, &pk, &err), OKP_OK);
    CHECK_EQ_INT(err.status, OKP_OK);
    CHECK_EQ_INT(pk.status, OKP_WB_PICK_OK);
    CHECK_EQ_INT(okp_base_wb_pick(NULL, &p, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_wb_pick(b, NULL, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0, NULL, NULL), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0x10, &pk, &err), OKP_E_INVALID);
    okp_params q = p;
    q.rotate = 45;
    CHECK_EQ_INT(okp_base_wb_pick(b, &q, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);
    q = p;
    q.crop_w = 0;
    CHECK_EQ_INT(okp_base_wb_pick(b, &q, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_wb_pick(b, &q, 0.5, 0.5, OKP_VIEW_NO_CROP, &pk, &err), OKP_OK); /* ignored */
    q = p;
    q.crop_angle = NAN;
    CHECK_EQ_INT(okp_base_wb_pick(b, &q, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);

    /* A base without pixels and without tiles is refused, not dereferenced. (The tile-based
     * scale-1 base of a file is picked from in test_base.c, WP-A4.) */
    float *px = b->px;
    b->px = NULL;
    CHECK_EQ_INT(okp_base_wb_pick(b, &p, 0.5, 0.5, 0, &pk, &err), OKP_E_INVALID);
    b->px = px;

    okp_base_free(b);
    okp_close(img);
}

int main(void)
{
    (void)tb_make_arw; /* tiff_build.h builders this file does not need */
    (void)tb_make_tiff;
    ctx = okp_ctx_new(NULL);
    RUN(test_chart);
    RUN(test_edges);
    RUN(test_geometry);
    RUN(test_camera);
    RUN(test_robustness);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
