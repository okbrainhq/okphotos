/*
 * test_render.c - base build, okp_render and okp_histogram on the synthetic chart, through the
 * public API only: chart values, geometry (crop, rotate, flip, views), pixel formats, argument
 * checks, cancellation, determinism and the histogram. The sliders are in test_sliders.c and the
 * maths of each stage in test_stages.c.
 */
#include "okp_test.h"
#include "okphoto.h"

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

/* The chart values of docs/PIPELINE.md section 9 are those of look "linear": scene-linear
 * straight into the output transform. */
#define LINEAR "\"look\":\"linear\""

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
    uint8_t *px = render("{" LINEAR "}", 1, &w, &h);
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
    px = render("{" LINEAR "}", 4, &w, &h);
    CHECK_EQ_INT(w, 240);
    CHECK_EQ_INT(h, 160);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.69, 0.15), 225, 0, 0, 1);
    okp_pixels_free(px);
}

/* The generic defaults use look "standard": an S-curve around middle grey with black, grey and
 * white as fixed points, applied so that hue is kept. */
static void test_default_look(void)
{
    uint32_t w, h;
    uint8_t *px = render(NULL, 1, &w, &h);
    /* Fixed points: the 18 % frame, black, clipped white, and the pure corner markers. */
    CHECK_RGB(at(px, w, h, 0.5, 0.0), 118, 118, 118, 1);
    CHECK_RGB(at(px, w, h, 0.93, 0.25), 0, 0, 0, 0);
    CHECK_RGB(at(px, w, h, 0.5, 0.46), 255, 255, 255, 0);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.97, 0.03), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.97), 0, 0, 255, 1);
    CHECK_RGB(at(px, w, h, 0.97, 0.97), 255, 255, 255, 1);
    /* Above grey the curve brightens, below it darkens: 75 % is 225 in look linear, the 50 %
     * ramp 188, the second grey step 17. Primaries keep their hue: the unlit channels stay 0. */
    CHECK_RGB(at(px, w, h, 0.06, 0.15), 234, 234, 234, 2);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 234, 234, 0, 2);
    CHECK_RGB(at(px, w, h, 0.44, 0.15), 0, 234, 0, 2);
    CHECK_RGB(at(px, w, h, 0.69, 0.15), 239, 0, 0, 2); /* the curve acts in the wider working space */
    CHECK_RGB(at(px, w, h, 0.81, 0.15), 0, 0, 234, 2);
    CHECK_RGB(at(px, w, h, 0.5, 0.36), 199, 199, 199, 2);
    CHECK_RGB(at(px, w, h, 1.5 / 16.0, 0.56), 6, 6, 6, 1);
    okp_pixels_free(px);
    /* Look neutral lies between linear and standard. */
    px = render("{\"look\":\"neutral\"}", 1, &w, &h);
    const uint8_t *bar = at(px, w, h, 0.06, 0.15);
    CHECK(bar[0] > 226 && bar[0] < 233);
    CHECK_RGB(at(px, w, h, 0.5, 0.0), 118, 118, 118, 1);
    okp_pixels_free(px);
}

static void test_exposure(void)
{
    uint32_t w, h;
    /* One stop down: 75% linear becomes 37.5% = 165. */
    uint8_t *px = render("{" LINEAR ",\"exposure\":-1}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 165, 165, 0, 1);
    okp_pixels_free(px);
    /* One stop up the lit channels clip. An overexposed colour keeps its hue and starts to fade
     * towards white (in the working space the bar's blue is not zero), where a per-channel clip
     * in sRGB would leave it fully saturated. The grey bar is simply white. */
    px = render("{" LINEAR ",\"exposure\":1}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 255, 255, 67, 3);
    CHECK_RGB(at(px, w, h, 0.06, 0.15), 255, 255, 255, 0);
    okp_pixels_free(px);
    /* Five stops up everything that is not black is white: the path to white ends there. */
    px = render("{" LINEAR ",\"exposure\":5}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.19, 0.15), 255, 255, 255, 0);
    CHECK_RGB(at(px, w, h, 0.93, 0.25), 0, 0, 0, 0);
    okp_pixels_free(px);
}

static void test_geometry_params(void)
{
    uint32_t w, h;
    /* Rotate 90 clockwise: the red marker moves to the top-right, green to the bottom-right. */
    uint8_t *px = render("{" LINEAR ",\"rotate\":90}", 2, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_EQ_INT(h, 480);
    CHECK_RGB(at(px, w, h, 0.96, 0.02), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.96, 0.98), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.04, 0.02), 0, 0, 255, 1);
    okp_pixels_free(px);
    /* Flip: red and green swap sides. */
    px = render("{" LINEAR ",\"flip_h\":true}", 2, &w, &h);
    CHECK_RGB(at(px, w, h, 0.97, 0.03), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 0, 255, 0, 1);
    okp_pixels_free(px);
    /* Crop to the top-left quarter: half the size, the red marker stays, the others are gone. */
    px = render("{" LINEAR ",\"crop\":{\"x\":0,\"y\":0,\"w\":0.5,\"h\":0.5}}", 2, &w, &h);
    CHECK_EQ_INT(w, 240);
    CHECK_EQ_INT(h, 160);
    CHECK_RGB(at(px, w, h, 0.06, 0.06), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.9, 0.3), 0, 225, 0, 1); /* green bar, not the green marker */
    okp_pixels_free(px);

    /* Rotate 180: every marker moves to the opposite corner. */
    px = render("{" LINEAR ",\"rotate\":180}", 2, &w, &h);
    CHECK_EQ_INT(w, 480);
    CHECK_EQ_INT(h, 320);
    CHECK_RGB(at(px, w, h, 0.97, 0.97), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.97), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.97, 0.03), 0, 0, 255, 1);
    CHECK_RGB(at(px, w, h, 0.03, 0.03), 255, 255, 255, 1);
    okp_pixels_free(px);
    /* Rotate 270: red goes to the bottom-left, green to the top-left. */
    px = render("{" LINEAR ",\"rotate\":270}", 2, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_EQ_INT(h, 480);
    CHECK_RGB(at(px, w, h, 0.04, 0.98), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.04, 0.02), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.96, 0.98), 0, 0, 255, 1);
    okp_pixels_free(px);
    /* Flip is applied after rotate: rotate 90 puts red top-right, the flip moves it top-left. */
    px = render("{" LINEAR ",\"rotate\":90,\"flip_h\":true}", 2, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_RGB(at(px, w, h, 0.04, 0.02), 255, 0, 0, 1);
    CHECK_RGB(at(px, w, h, 0.04, 0.98), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.96, 0.02), 0, 0, 255, 1);
    okp_pixels_free(px);
    /* Crop then rotate: the crop rectangle is in the upright image. The right half holds the
     * green marker (top-right) and the white one; after 90 degrees green is on the right at the
     * bottom and white on the left at the bottom. */
    px = render("{" LINEAR ",\"crop\":{\"x\":0.5,\"y\":0,\"w\":0.5,\"h\":1},\"rotate\":90}", 2, &w, &h);
    CHECK_EQ_INT(w, 320);
    CHECK_EQ_INT(h, 240);
    CHECK_RGB(at(px, w, h, 0.96, 0.96), 0, 255, 0, 1);
    CHECK_RGB(at(px, w, h, 0.04, 0.96), 255, 255, 255, 1);
    okp_pixels_free(px);
}

/* crop.angle: the picture turns about the centre of the crop frame, clockwise for a positive
 * angle; what the turned frame does not cover is black. */
static void test_crop_angle(void)
{
    uint32_t w, h;
    /* A small centred crop turned by 20 degrees stays inside the image: no black anywhere, and
     * the centre still shows the centre of the chart (the grey steps row, step 8 of 16 = 119..136). */
    uint8_t *px = render("{" LINEAR ",\"crop\":{\"x\":0.3,\"y\":0.3,\"w\":0.4,\"h\":0.4,\"angle\":20}}", 1, &w, &h);
    CHECK_EQ_INT(w, 384);
    CHECK_EQ_INT(h, 256);
    int black = 0;
    for (size_t i = 0; i < (size_t)w * h; i++) black += px[i * 4] == 0 && px[i * 4 + 1] == 0 && px[i * 4 + 2] == 0;
    CHECK_EQ_INT(black, 0);
    const uint8_t *c = at(px, w, h, 0.5, 0.5 + 0.06 / 0.4);
    CHECK(c[0] == c[1] && c[1] == c[2] && c[0] >= 100 && c[0] <= 140);
    okp_pixels_free(px);
    /* The whole image turned by 10 degrees: the four corners of the frame fall outside (black)
     * and the centre is unchanged. */
    px = render("{" LINEAR ",\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":10}}", 1, &w, &h);
    CHECK_EQ_INT(w, 960);
    CHECK_RGB(at(px, w, h, 0.002, 0.002), 0, 0, 0, 0);
    CHECK_RGB(at(px, w, h, 0.998, 0.002), 0, 0, 0, 0);
    CHECK_RGB(at(px, w, h, 0.002, 0.998), 0, 0, 0, 0);
    CHECK_RGB(at(px, w, h, 0.998, 0.998), 0, 0, 0, 0);
    /* Clockwise: the right side of the picture goes down, the left side up. On the line
     * v = 0.30, where the colour bars end, the frame therefore still shows a bar on the right
     * (chart point (0.871, 0.199): blue) and already the ramp on the left (chart point
     * (0.083, 0.407): linear 0.083, code 81). */
    CHECK_RGB(at(px, w, h, 0.9, 0.30), 0, 0, 225, 1);
    CHECK_RGB(at(px, w, h, 0.1, 0.30), 81, 81, 81, 3);
    uint8_t *straight = render("{" LINEAR "}", 1, &w, &h);
    const uint8_t *a = at(px, w, h, 0.5, 0.56), *b = at(straight, w, h, 0.5, 0.56);
    CHECK(abs(a[0] - b[0]) <= 1);
    okp_pixels_free(straight);
    okp_pixels_free(px);
    /* The limits of the slider render; one step beyond is a params error (test_params.c). */
    px = render("{\"crop\":{\"x\":0.1,\"y\":0.1,\"w\":0.8,\"h\":0.8,\"angle\":45}}", 4, &w, &h);
    okp_pixels_free(px);
    px = render("{\"crop\":{\"x\":0.1,\"y\":0.1,\"w\":0.8,\"h\":0.8,\"angle\":-45}}", 4, &w, &h);
    okp_pixels_free(px);
}

static void test_views_and_formats(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    okp_params_init(&p);
    p.look = OKP_LOOK_LINEAR;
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
    memcpy(px16, buf, 3 * sizeof px16[0]);
    CHECK(px16[0] == 65535 && px16[1] == 65535 && px16[2] == 65535);

    /* The four formats show the same picture: 8 bit is the 16-bit value dithered, so it is
     * within one code of it; the three-channel formats equal the four-channel ones. */
    {
        enum { W = 96, H = 64 };
        static uint8_t rgba8[W * H * 4], rgb8[W * H * 3], rgba16[W * H * 8], rgb16[W * H * 6];
        okp_view whole = {0, 0, 1, 1, W, H, 0, OKP_CS_SRGB};
        okp_params q;
        okp_params_init(&q);
        q.saturation = 20;
        CHECK_EQ_INT(okp_render(base, &q, &whole, OKP_PIX_RGBA8, rgba8, W * 4, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp_render(base, &q, &whole, OKP_PIX_RGB8, rgb8, W * 3, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp_render(base, &q, &whole, OKP_PIX_RGBA16, rgba16, W * 8, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp_render(base, &q, &whole, OKP_PIX_RGB16, rgb16, W * 6, NULL, &err), OKP_OK);
        int same8 = 1, same16 = 1, close = 1, opaque = 1;
        for (int i = 0; i < W * H; i++) {
            uint16_t a[4], b[3];
            memcpy(a, rgba16 + i * 8, sizeof a);
            memcpy(b, rgb16 + i * 6, sizeof b);
            for (int c = 0; c < 3; c++) {
                same8 &= rgba8[i * 4 + c] == rgb8[i * 3 + c];
                same16 &= a[c] == b[c];
                close &= fabs(a[c] / 257.0 - rgba8[i * 4 + c]) < 1.0;
            }
            opaque &= rgba8[i * 4 + 3] == 255 && a[3] == 65535;
        }
        CHECK(same8);
        CHECK(same16);
        CHECK(close);
        CHECK(opaque);
        /* Deterministic: the same call gives the same bytes. */
        static uint8_t again[W * H * 4];
        CHECK_EQ_INT(okp_render(base, &q, &whole, OKP_PIX_RGBA8, again, W * 4, NULL, &err), OKP_OK);
        CHECK(memcmp(again, rgba8, sizeof again) == 0);

        /* Views tile: the four quadrants rendered separately are the whole image (16 bit, which
         * has no dither phase), to within rounding of the coordinates. */
        static uint8_t quad[(W / 2) * (H / 2) * 6];
        int tiles = 1;
        for (int qy = 0; qy < 2; qy++) {
            for (int qx = 0; qx < 2; qx++) {
                okp_view v = {qx * 0.5, qy * 0.5, 0.5, 0.5, W / 2, H / 2, 0, OKP_CS_SRGB};
                CHECK_EQ_INT(okp_render(base, &q, &v, OKP_PIX_RGB16, quad, (W / 2) * 6, NULL, &err), OKP_OK);
                for (int y = 0; y < H / 2; y++) {
                    for (int x = 0; x < (W / 2) * 3; x++) {
                        uint16_t a, b;
                        memcpy(&a, quad + (y * (W / 2) * 3 + x) * 2, 2);
                        memcpy(&b, rgb16 + (((qy * (H / 2) + y) * W + qx * (W / 2)) * 3 + x) * 2, 2);
                        tiles &= abs((int)a - (int)b) <= 2;
                    }
                }
            }
        }
        CHECK(tiles);
    }
    /* The tolerance on the view rectangle (1e-6) is accepted and clamped. */
    {
        okp_view edge = {-5e-7, 0.5, 1.0 + 1e-6, 0.5 + 5e-7, 8, 4, 0, OKP_CS_SRGB};
        CHECK_EQ_INT(okp_render(base, &p, &edge, OKP_PIX_RGBA8, buf, 8 * 4, NULL, &err), OKP_OK);
        edge.x = -1e-3;
        CHECK_EQ_INT(okp_render(base, &p, &edge, OKP_PIX_RGBA8, buf, 8 * 4, NULL, &err), OKP_E_INVALID);
    }
    /* OKP_VIEW_NO_CROP shows the whole upright image whatever the crop says. */
    {
        okp_params cr;
        okp_params_init(&cr);
        cr.look = OKP_LOOK_LINEAR;
        cr.crop_x = 0.25f, cr.crop_y = 0.25f, cr.crop_w = 0.5f, cr.crop_h = 0.5f, cr.crop_angle = 30;
        okp_view corner = {0.0, 0.0, 0.06, 0.06, 4, 4, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
        CHECK_EQ_INT(okp_render(base, &cr, &corner, OKP_PIX_RGBA8, buf, 4 * 4, NULL, &err), OKP_OK);
        CHECK_RGB(buf + (2 * 4 + 2) * 4, 255, 0, 0, 1);
    }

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
    okp_cancel_reset(c);
    CHECK_EQ_INT(okp_render(base, &p, &view, OKP_PIX_RGBA8, buf, 64, c, &err), OKP_OK);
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

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void *cancel_soon(void *arg)
{
    struct timespec ts = {0, 5 * 1000 * 1000};
    nanosleep(&ts, NULL);
    okp_cancel_request(arg);
    return NULL;
}

/* A flag raised from another thread stops a long render promptly (target: 10 ms). */
static void test_cancel_midway(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    const char *heavy = "{\"saturation\":30,\"highlights\":-40,\"hsl\":{\"h\":[10,0,0,0,0,0,0,0],"
                        "\"s\":[0,0,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,0]},\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":3}}";
    CHECK_EQ_INT(okp_params_parse(heavy, strlen(heavy), &p, &err), OKP_OK);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 960, 640, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
    /* 6000 x 4000 from a 960 x 640 base: seconds of work if nothing stops it. */
    okp_view view = {0, 0, 1, 1, 6000, 4000, 0, OKP_CS_SRGB};
    uint8_t *px = okp_pixels_alloc((size_t)6000 * 4000 * 4);
    okp_cancel *c = okp_cancel_new();
    CHECK(px != NULL && c != NULL);
    if (px && c) {
        pthread_t th;
        double t0 = now_ms();
        CHECK_EQ_INT(pthread_create(&th, NULL, cancel_soon, c), 0);
        int rc = okp_render(base, &p, &view, OKP_PIX_RGBA8, px, (size_t)6000 * 4, c, &err);
        double waited = now_ms() - t0;
        pthread_join(th, NULL);
        CHECK_EQ_INT(rc, OKP_E_CANCELLED);
        CHECK_EQ_INT(err.status, OKP_E_CANCELLED);
        /* 5 ms until the flag is raised, then at most a row or two. The bound is loose so that
         * a loaded machine or a sanitizer build does not make the test flaky. */
        CHECK(waited < 250.0);
        printf("     cancel honoured %.1f ms after the call started (flag raised at 5 ms)\n", waited);
    }
    okp_cancel_free(c);
    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
}

/* Counts a rendered RGBA8 frame the way okp_histogram is specified to. */
static void count(const uint8_t *px, size_t n, uint32_t hist[4][256])
{
    memset(hist, 0, 4 * 256 * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = px + i * 4;
        hist[0][p[0]]++;
        hist[1][p[1]]++;
        hist[2][p[2]]++;
        /* round(0.2126 R + 0.7152 G + 0.0722 B), evaluated exactly. */
        hist[3][(2126 * p[0] + 7152 * p[1] + 722 * p[2] + 5000) / 10000]++;
    }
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
    static uint32_t hist[4][256], want[4][256];
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    for (int c = 0; c < 4; c++) {
        uint64_t sum = 0;
        for (int i = 0; i < 256; i++) sum += hist[c][i];
        CHECK_EQ_INT(sum, 480 * 320);
    }
    CHECK(hist[0][255] > 0); /* the white marker and the clipped ramp */
    CHECK(hist[0][0] > 0);

    /* It is the count of the 8-bit sRGB render of the whole developed image, with luma
     * round(0.2126 R + 0.7152 G + 0.0722 B). */
    static uint8_t frame[480 * 320 * 4];
    okp_view whole = {0, 0, 1, 1, 480, 320, 0, OKP_CS_SRGB};
    CHECK_EQ_INT(okp_render(base, &p, &whole, OKP_PIX_RGBA8, frame, 480 * 4, NULL, &err), OKP_OK);
    count(frame, 480 * 320, want);
    CHECK(memcmp(hist, want, sizeof hist) == 0);
    /* The chart's bars put clear peaks where the params say: with look linear the 75 % bars
     * are code 225 (dither can only move a value that sits between two codes). */
    p.look = OKP_LOOK_LINEAR;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    CHECK(hist[0][224] + hist[0][225] > 480 * 320 / 12); /* white, yellow, magenta, red bars: 4/8 of 30 % */
    CHECK(hist[1][224] + hist[1][225] > 480 * 320 / 12);
    CHECK(hist[2][224] + hist[2][225] > 480 * 320 / 12);
    CHECK(hist[0][210] < 600);

    /* Four stops down nothing is near white any more. */
    p.exposure = -4.0f;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    uint64_t bright = 0;
    for (int i = 200; i < 256; i++) bright += hist[3][i];
    CHECK_EQ_INT(bright, 0);
    /* Five stops up nearly everything clips: bin 255 shows it. */
    p.exposure = 5.0f;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    CHECK(hist[3][255] > 480 * 320 / 2);
    /* A monochrome render has four identical rows. */
    okp_params_init(&p);
    p.saturation = -100;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    CHECK(memcmp(hist[0], hist[1], sizeof hist[0]) == 0 && memcmp(hist[1], hist[2], sizeof hist[0]) == 0 &&
          memcmp(hist[2], hist[3], sizeof hist[0]) == 0);
    /* The crop applies, rotation does not change the counts' total, and the size follows the
     * developed image: half the width here. */
    okp_params_init(&p);
    p.crop_w = 0.5f;
    p.rotate = 90;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    uint64_t sum = 0;
    for (int i = 0; i < 256; i++) sum += hist[3][i];
    CHECK_EQ_INT(sum, 240 * 320);
    CHECK_EQ_INT(hist[1][255] > 0, 0 == 0); /* the left half keeps the white ramp end */
    CHECK_EQ_INT(okp_histogram(NULL, &p, hist, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_histogram(base, NULL, hist, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_histogram(base, &p, NULL, &err), OKP_E_INVALID);
    okp_base_free(base);
    okp_close(img);

    /* A developed image larger than 1024 pixels is reduced so that its long edge is 1024. */
    okp_params_init(&p);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 2400, 1600, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    sum = 0;
    for (int i = 0; i < 256; i++) sum += hist[0][i];
    CHECK_EQ_INT(sum, 1024 * 682);
    p.rotate = 90;
    CHECK_EQ_INT(okp_histogram(base, &p, hist, &err), OKP_OK);
    sum = 0;
    for (int i = 0; i < 256; i++) sum += hist[2][i];
    CHECK_EQ_INT(sum, 682 * 1024);
    okp_base_free(base);
    okp_close(img);
}

/* Any params the parser accepts render, at any view: a randomised sweep over the whole space. */
static void test_random_params(void)
{
    okp_err err;
    okp_image *img = NULL;
    okp_base *base = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 320, 200, &img, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
    unsigned seed = 20261210u;
#define RND() ((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0
#define SLIDER() (float)(RND() < 0.2 ? (RND() < 0.5 ? -100 : 100) : RND() * 200 - 100)
    static uint8_t out[80 * 60 * 8];
    int ok = 1;
    for (int i = 0; i < 400; i++) {
        okp_params p, back;
        okp_params_init(&p);
        p.look = (uint32_t)(RND() * 3);
        p.wb_mode = (uint32_t)(RND() * 9);
        if (p.wb_mode == OKP_WB_CUSTOM) {
            p.wb_temp = (float)(2000 + RND() * 48000);
            p.wb_tint = (float)(RND() * 300 - 150);
        }
        p.exposure = (float)(RND() * 10 - 5);
        p.contrast = SLIDER(), p.highlights = SLIDER(), p.shadows = SLIDER(), p.whites = SLIDER(), p.blacks = SLIDER();
        p.vibrance = SLIDER(), p.saturation = SLIDER();
        for (int k = 0; k < OKP_HSL_BANDS; k++) {
            if (RND() < 0.5) p.hsl_h[k] = SLIDER();
            if (RND() < 0.5) p.hsl_s[k] = SLIDER();
            if (RND() < 0.5) p.hsl_l[k] = SLIDER();
        }
        okp_curve *curves[4] = {&p.curve_rgb, &p.curve_r, &p.curve_g, &p.curve_b};
        for (int k = 0; k < 4; k++) {
            if (RND() < 0.6) continue;
            uint32_t n = 2 + (uint32_t)(RND() * 15);
            curves[k]->n = n;
            for (uint32_t j = 0; j < n; j++) {
                curves[k]->pt[j][0] = (float)((j + 0.1 + 0.8 * RND()) / n);
                curves[k]->pt[j][1] = (float)RND();
            }
        }
        p.crop_w = (float)(0.01 + RND() * 0.99);
        p.crop_h = (float)(0.01 + RND() * 0.99);
        p.crop_x = (float)(RND() * (1.0 - p.crop_w));
        p.crop_y = (float)(RND() * (1.0 - p.crop_h));
        if (RND() < 0.5) p.crop_angle = (float)(RND() * 90 - 45);
        p.rotate = 90 * (int32_t)(RND() * 4);
        p.flip_h = RND() < 0.5;
        /* The struct is one the parser would produce: it survives the JSON round trip. */
        okp_buf json = OKP_BUF_INIT;
        if (okp_params_json(&p, 0, &json, &err) != OKP_OK ||
            okp_params_parse((const char *)json.data, json.len, &back, &err) != OKP_OK) {
            ok = 0;
            fprintf(stderr, "random params %d do not round-trip: %s (%s)\n", i, err.msg, err.field);
            okp_buf_free(&json);
            continue;
        }
        okp_buf_free(&json);
        uint32_t out_w = 1 + (uint32_t)(RND() * 80);
        uint32_t out_h = 1 + (uint32_t)(RND() * 60);
        okp_view view = {0, 0, 1, 1, out_w, out_h, 0, OKP_CS_SRGB};
        if (RND() < 0.5) {
            view.w = 0.05 + RND() * 0.95;
            view.h = 0.05 + RND() * 0.95;
            view.x = RND() * (1.0 - view.w);
            view.y = RND() * (1.0 - view.h);
        }
        okp_pixfmt fmt = (okp_pixfmt)(1 + (int)(RND() * 4));
        if (okp_render(base, &back, &view, fmt, out, (size_t)view.out_w * okp_pixfmt_bytes(fmt), NULL, &err) != OKP_OK) {
            ok = 0;
            fprintf(stderr, "random params %d do not render: %s\n", i, err.msg);
        }
        uint32_t hist[4][256];
        if (i % 8 == 0 && okp_histogram(base, &back, hist, &err) != OKP_OK) ok = 0;
    }
#undef RND
#undef SLIDER
    CHECK(ok);
    okp_base_free(base);
    okp_close(img);
}

int main(void)
{
    ctx = okp_ctx_new(NULL);
    RUN(test_base);
    RUN(test_chart_pixels);
    RUN(test_default_look);
    RUN(test_exposure);
    RUN(test_geometry_params);
    RUN(test_crop_angle);
    RUN(test_views_and_formats);
    RUN(test_cancel_midway);
    RUN(test_histogram);
    RUN(test_random_params);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
