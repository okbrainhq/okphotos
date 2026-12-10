/* test_render.c - base build, render and histogram on the synthetic chart. */
#include "okp_test.h"
#include "okphoto.h"

#include <stdlib.h>

static okp_ctx *ctx;

static const uint8_t *at(const uint8_t *px, uint32_t w, uint32_t h, double u, double v)
{
    uint32_t x = (uint32_t)(u * w), y = (uint32_t)(v * h);
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    return px + ((size_t)y * w + x) * 4;
}

#define CHECK_RGB(p, r, g, b, tol)                                                             \
    do {                                                                                       \
        const uint8_t *okp_p = (p);                                                            \
        okp_test_checks++;                                                                     \
        if (abs(okp_p[0] - (r)) > (tol) || abs(okp_p[1] - (g)) > (tol) || abs(okp_p[2] - (b)) > (tol)) { \
            okp_test_failures++;                                                               \
            fprintf(stderr, "%s:%d: pixel %s = (%d,%d,%d), want (%d,%d,%d) +-%d\n", __FILE__, __LINE__, #p, \
                    okp_p[0], okp_p[1], okp_p[2], (r), (g), (b), (tol));                       \
        }                                                                                      \
    } while (0)

/* Renders the whole developed image of a 960x640 chart at the given scale into RGBA8. */
static uint8_t *render(const char *params_json, int scale, uint32_t *w, uint32_t *h)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    okp_params_init(&p);
    if (params_json) CHECK_EQ_INT(okp_params_parse(params_json, strlen(params_json), &p, &err), OKP_OK);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 960, 640, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, scale, okp_params_lens_flags(&p), NULL, &base, &err), OKP_OK);
    CHECK_EQ_INT(okp_render_size(base, &p, 0, w, h, &err), OKP_OK);
    uint8_t *px = okp_pixels_alloc((size_t)*w * *h * 4);
    CHECK(px != NULL);
    CHECK(((uintptr_t)px & 63u) == 0);
    okp_view view = {0, 0, 1, 1, *w, *h, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, px, (size_t)*w * 4, NULL, &err), OKP_OK);
    okp_base_free(base);
    okp_close(img);
    return px;
}

static void test_base(void)
{
    okp_err err;
    okp_image *img = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 961, 643, &img, &err), OKP_OK);
    static const int scales[] = {1, 2, 4, 8};
    for (int i = 0; i < 4; i++) {
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(img, scales[i], OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
        okp_base_info info;
        CHECK_EQ_INT(okp_base_get_info(base, &info, &err), OKP_OK);
        CHECK_EQ_INT(info.scale, scales[i]);
        CHECK_EQ_INT(info.width, 961 / scales[i]);
        CHECK_EQ_INT(info.height, 643 / scales[i]);
        CHECK_EQ_INT(info.full_width, 961);
        CHECK_EQ_INT(info.full_height, 643);
        CHECK_EQ_INT(info.orientation, 1);
        CHECK_EQ_INT(info.lens, OKP_LENS_ALL);
        okp_base_free(base);
    }
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_base_build(img, 3, 0, NULL, &base, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_build(img, 0, 0, NULL, &base, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_build(NULL, 1, 0, NULL, &base, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_base_build(img, 1, 0x8, NULL, &base, &err), OKP_E_INVALID);
    /* The lens flags of a base follow the params it is built for. */
    okp_params lp;
    okp_params_init(&lp);
    CHECK_EQ_INT(okp_params_lens_flags(&lp), OKP_LENS_ALL);
    lp.lens_vignette = 0;
    CHECK_EQ_INT(okp_params_lens_flags(&lp), OKP_LENS_DISTORTION | OKP_LENS_CA);
    CHECK_EQ_INT(okp_params_lens_flags(NULL), 0);
    CHECK_EQ_INT(okp_base_build(img, 8, okp_params_lens_flags(&lp), NULL, &base, &err), OKP_OK);
    okp_base_info linfo;
    CHECK_EQ_INT(okp_base_get_info(base, &linfo, &err), OKP_OK);
    CHECK_EQ_INT(linfo.lens, OKP_LENS_DISTORTION | OKP_LENS_CA);
    okp_base_free(base);
    base = NULL;
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    CHECK_EQ_INT(okp_base_build(img, 1, 0, c, &base, &err), OKP_E_CANCELLED);
    CHECK(base == NULL);
    okp_cancel_free(c);
    okp_base_free(NULL);
    okp_close(img);
}

static void test_chart_pixels(void)
{
    uint32_t w, h;
    uint8_t *px = render(NULL, 1, &w, &h);
    CHECK_EQ_INT(w, 960);
    CHECK_EQ_INT(h, 640);
    /* Corner markers. */
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.97, 0.03), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.97), 0, 0, 255, 1);
    CHECK_RGB(at(px, w, h, 0.97, 0.97), 255, 255, 255, 1);
    /* Colour bars at 75% linear = 225 in sRGB code values. */
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 225, 225, 0, 1);   /* yellow  */
    CHECK_RGB(at(px, w, h, 0.31, 0.15), 0, 225, 225, 1);   /* cyan    */
    CHECK_RGB(at(px, w, h, 0.44, 0.15), 0, 225, 0, 1);     /* green   */
    CHECK_RGB(at(px, w, h, 0.56, 0.15), 225, 0, 225, 1);   /* magenta */
    CHECK_RGB(at(px, w, h, 0.69, 0.15), 225, 0, 0, 1);     /* red     */
    CHECK_RGB(at(px, w, h, 0.81, 0.15), 0, 0, 225, 1);     /* blue    */
    CHECK_RGB(at(px, w, h, 0.93, 0.25), 0, 0, 0, 1);       /* black   */
    /* Grey steps are evenly spaced code values: step i is 17 * i. */
    for (int i = 0; i < 16; i++) CHECK_RGB(at(px, w, h, (i + 0.5) / 16.0, 0.56), 17 * i, 17 * i, 17 * i, 1);
    /* Linear ramp at 50% is 188 in sRGB; the highlight ramp clips to white from a quarter on. */
    CHECK_RGB(at(px, w, h, 0.5, 0.36), 188, 188, 188, 2);
    CHECK_RGB(at(px, w, h, 0.5, 0.46), 255, 255, 255, 0);
    /* Frame is 18% grey = 118. Alpha is opaque everywhere. */
    CHECK_RGB(at(px, w, h, 0.5, 0.0), 118, 118, 118, 1);
    int opaque = 1;
    for (size_t i = 0; i < (size_t)w * h; i++) opaque &= px[i * 4 + 3] == 255;
    CHECK(opaque);
    okp_pixels_free(px);

    /* Lower scales show the same picture. */
    px = render(NULL, 4, &w, &h);
    CHECK_EQ_INT(w, 240);
    CHECK_EQ_INT(h, 160);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.69, 0.15), 225, 0, 0, 1);
    okp_pixels_free(px);
}

static void test_exposure(void)
{
    uint32_t w, h;
    /* One stop down: 75% linear becomes 37.5% = 165; one stop up clips to 255. */
    uint8_t *px = render("{\"exposure\":-1}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 165, 165, 0, 1);
    okp_pixels_free(px);
    px = render("{\"exposure\":1}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 255, 255, 0, 0);
    okp_pixels_free(px);
}

static void test_geometry_params(void)
{
    uint32_t w, h;
    /* Rotate 90 clockwise: the red marker moves to the top-right, green to the bottom-right. */
    uint8_t *px = render("{\"rotate\":90}", 2, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_EQ_INT(h, 480);
    CHECK_RGB(at(px, w, h, 0.96, 0.02), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.96, 0.98), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.04, 0.02), 0, 0, 255, 1);
    okp_pixels_free(px);
    /* Flip: red and green swap sides. */
    px = render("{\"flip_h\":true}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.97, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 0, 255, 0, 1);
    okp_pixels_free(px);
    /* Crop to the top-left quarter: half the size, the red marker stays, the others are gone. */
    px = render("{\"crop\":{\"x\":0,\"y\":0,\"w\":0.5,\"h\":0.5}}", 2, &w, &h);
    CHECK_EQ_INT(w, 240);
    CHECK_EQ_INT(h, 160);
    CHECK_RGB(at(px, w, h, 0.06, 0.06), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.9, 0.3), 0, 225, 0, 1); /* green bar, not the green marker */
    okp_pixels_free(px);
}

static void test_views_and_formats(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    okp_params_init(&p);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 960, 640, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 2, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);

    /* A view of the bottom-right corner, upscaled: all white marker. */
    uint8_t buf[16 * 16 * 8];
    okp_view view = {0.96, 0.96, 0.03, 0.03, 16, 16, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, buf, 16 * 4, NULL, &err), OKP_OK);
    CHECK_RGB(buf + (8 * 16 + 8) * 4, 255, 255, 255, 0);

    /* RGB8 with a padded stride: padding bytes are left alone. */
    memset(buf, 0xAA, sizeof buf);
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGB8, buf, 16 * 3 + 5, NULL, &err), OKP_OK);
    CHECK_EQ_INT(buf[0], 255);
    CHECK_EQ_INT(buf[16 * 3], 0xAA);
    CHECK_EQ_INT(buf[16 * 3 + 4], 0xAA);

    /* 16-bit formats. */
    uint16_t px16[4];
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA16, buf, 16 * 8, NULL, &err), OKP_OK);
    memcpy(px16, buf, sizeof px16);
    CHECK_EQ_INT(px16[0], 65535);
    CHECK_EQ_INT(px16[3], 65535);
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGB16, buf, 16 * 6, NULL, &err), OKP_OK);

    /* Argument checking. */
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, buf, 16 * 4 - 1, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_render(base, &p, &view, (okp_pixfmt)9, buf, 64, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_render(NULL, &p, &view, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, NULL, 64, NULL, &err), OKP_E_INVALID);
    okp_view bad = view;
    bad.w = 0.5; /* runs past the right edge */
    CHECK_EQ_INT(okp_render(base, &p, &bad, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_INVALID);
    bad = view;
    bad.out_w = 0;
    CHECK_EQ_INT(okp_render(base, &p, &bad, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_INVALID);
    bad = view;
    bad.out_h = OKP_MAX_OUT_DIM + 1;
    CHECK_EQ_INT(okp_render(base, &p, &bad, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_INVALID);
    bad = view;
    bad.flags = 0x40;
    CHECK_EQ_INT(okp_render(base, &p, &bad, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_INVALID);
    bad = view;
    bad.colorspace = OKP_CS_DISPLAY_P3;
    CHECK_EQ_INT(okp_render(base, &p, &bad, OKP_PIX_RGBA8, buf, 64, NULL, &err), OKP_E_UNSUPPORTED);

    /* Cancellation. */
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, buf, 64, c, &err), OKP_E_CANCELLED);
    CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
    okp_cancel_free(c);

    /* OKP_VIEW_NO_CROP changes the reported size. */
    okp_params cropped;
    okp_params_init(&cropped);
    cropped.crop_w = 0.5f;
    uint32_t w, h;
    CHECK_EQ_INT(okp_render_size(base, &cropped, 0, &w, &h, &err), OKP_OK);
    CHECK_EQ_INT(w, 240);
    CHECK_EQ_INT(okp_render_size(base, &cropped, OKP_VIEW_NO_CROP, &w, &h, &err), OKP_OK);
    CHECK_EQ_INT(w, 480);

    okp_base_free(base);
    okp_close(img);
}

static void test_histogram(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    okp_params_init(&p);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 960, 640, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 2, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
    static uint32_t hist[4][256];
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    for (int c = 0; c < 4; c++) {
        uint64_t sum = 0;
        for (int i = 0; i < 256; i++) sum += hist[c][i];
        CHECK_EQ_INT(sum, 480 * 320);
    }
    CHECK(hist[0][255] > 0); /* the white marker and the clipped ramp */
    CHECK(hist[0][0] > 0);

    /* Four stops down nothing is near white any more. */
    p.exposure = -4.0f;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    uint64_t bright = 0;
    for (int i = 200; i < 256; i++) bright += hist[3][i];
    CHECK_EQ_INT(bright, 0);
    CHECK_EQ_INT(okp_histogram(NULL, &p, hist, &err), OKP_E_INVALID);
    okp_base_free(base);
    okp_close(img);
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    RUN(test_base);
    RUN(test_chart_pixels);
    RUN(test_exposure);
    RUN(test_geometry_params);
    RUN(test_views_and_formats);
    RUN(test_histogram);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
