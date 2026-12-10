/* test_geometry.c - the developed <-> base mapping (docs/PIPELINE.md, "Geometry"). */
#include "okp_test.h"
#include "okp_internal.h"

static void map(const okp__geom *g, double u, double v, double *x, double *y)
{
    okp__geom_dev_to_base(g, u, v, x, y);
}

static void test_identity(void)
{
    okp_params p;
    okp_params_init(&p);
    okp__geom g;
    okp_err err;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 600);
    CHECK_EQ_INT(g.dev_h, 400);
    double x, y;
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 0, 1e-9);
    CHECK_NEAR(y, 0, 1e-9);
    map(&g, 1, 1, &x, &y);
    CHECK_NEAR(x, 600, 1e-9);
    CHECK_NEAR(y, 400, 1e-9);
    map(&g, 0.25, 0.5, &x, &y);
    CHECK_NEAR(x, 150, 1e-9);
    CHECK_NEAR(y, 200, 1e-9);
}

/* Where the developed top-left and top-right corners come from in the base, per orientation. */
static void test_exif_orientations(void)
{
    static const struct {
        uint32_t orientation;
        uint32_t dev_w, dev_h;
        double tl[2], tr[2];
    } cases[] = {
        {1, 600, 400, {0, 0}, {600, 0}},
        {2, 600, 400, {600, 0}, {0, 0}},
        {3, 600, 400, {600, 400}, {0, 400}},
        {4, 600, 400, {0, 400}, {600, 400}},
        {5, 400, 600, {0, 0}, {0, 400}},
        {6, 400, 600, {0, 400}, {0, 0}},
        {7, 400, 600, {600, 400}, {600, 0}},
        {8, 400, 600, {600, 0}, {600, 400}},
    };
    okp_params p;
    okp_params_init(&p);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp__geom g;
        okp_err err;
        CHECK_EQ_INT(okp__geom_init(&g, 600, 400, cases[i].orientation, &p, 0, &err), OKP_OK);
        CHECK_EQ_INT(g.dev_w, cases[i].dev_w);
        CHECK_EQ_INT(g.dev_h, cases[i].dev_h);
        double x, y;
        map(&g, 0, 0, &x, &y);
        CHECK_NEAR(x, cases[i].tl[0], 1e-9);
        CHECK_NEAR(y, cases[i].tl[1], 1e-9);
        map(&g, 1, 0, &x, &y);
        CHECK_NEAR(x, cases[i].tr[0], 1e-9);
        CHECK_NEAR(y, cases[i].tr[1], 1e-9);
    }
    okp__geom g;
    okp_err err;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 0, &p, 0, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 9, &p, 0, &err), OKP_E_INVALID);
}

static void test_rotate_and_flip(void)
{
    okp_params p;
    okp__geom g;
    okp_err err;
    double x, y;

    okp_params_init(&p);
    p.rotate = 90; /* clockwise: the developed top-left is the base bottom-left */
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 400);
    CHECK_EQ_INT(g.dev_h, 600);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 0, 1e-9);
    CHECK_NEAR(y, 400, 1e-9);
    map(&g, 1, 0, &x, &y);
    CHECK_NEAR(x, 0, 1e-9);
    CHECK_NEAR(y, 0, 1e-9);

    p.rotate = 180;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 600, 1e-9);
    CHECK_NEAR(y, 400, 1e-9);

    p.rotate = 270;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 400);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 600, 1e-9);
    CHECK_NEAR(y, 0, 1e-9);

    p.rotate = 0;
    p.flip_h = 1;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 600, 1e-9);
    CHECK_NEAR(y, 0, 1e-9);

    /* Rotate, then flip: flip acts on the rotated picture. */
    p.rotate = 90;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 0, 1e-9);
    CHECK_NEAR(y, 0, 1e-9);

    p.rotate = 45;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_E_INVALID);
}

static void test_crop(void)
{
    okp_params p;
    okp__geom g;
    okp_err err;
    double x, y;

    okp_params_init(&p);
    p.crop_x = 0.25f;
    p.crop_y = 0.5f;
    p.crop_w = 0.5f;
    p.crop_h = 0.25f;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 300);
    CHECK_EQ_INT(g.dev_h, 100);
    map(&g, 0, 0, &x, &y);
    CHECK_NEAR(x, 150, 1e-6);
    CHECK_NEAR(y, 200, 1e-6);
    map(&g, 1, 1, &x, &y);
    CHECK_NEAR(x, 450, 1e-6);
    CHECK_NEAR(y, 300, 1e-6);

    /* OKP_VIEW_NO_CROP ignores the rectangle and the angle. */
    p.crop_angle = 10.0f;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, OKP_VIEW_NO_CROP, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 600);
    CHECK_EQ_INT(g.dev_h, 400);
    map(&g, 1, 1, &x, &y);
    CHECK_NEAR(x, 600, 1e-9);
    CHECK_NEAR(y, 400, 1e-9);

    /* A positive angle turns the picture clockwise: walking right along the top edge of the crop
     * moves up in the image, and the centre stays put. */
    okp_params_init(&p);
    p.crop_x = 0.25f;
    p.crop_y = 0.25f;
    p.crop_w = 0.5f;
    p.crop_h = 0.5f;
    p.crop_angle = 30.0f;
    CHECK_EQ_INT(okp__geom_init(&g, 600, 400, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 300);
    CHECK_EQ_INT(g.dev_h, 200);
    map(&g, 0.5, 0.5, &x, &y);
    CHECK_NEAR(x, 300, 1e-6);
    CHECK_NEAR(y, 200, 1e-6);
    double x0, y0, x1, y1;
    map(&g, 0, 0.5, &x0, &y0);
    map(&g, 1, 0.5, &x1, &y1);
    CHECK(y1 < y0);
    CHECK_NEAR(x1 - x0, 300 * cos(30 * 3.14159265358979323846 / 180), 1e-4);
    CHECK_NEAR(y0 - y1, 300 * sin(30 * 3.14159265358979323846 / 180), 1e-4);

    /* The size never collapses to zero. */
    okp_params_init(&p);
    p.crop_w = 0.01f;
    p.crop_h = 0.01f;
    CHECK_EQ_INT(okp__geom_init(&g, 20, 20, 1, &p, 0, &err), OKP_OK);
    CHECK_EQ_INT(g.dev_w, 1);
    CHECK_EQ_INT(g.dev_h, 1);

    p.crop_w = 0.0f;
    CHECK_EQ_INT(okp__geom_init(&g, 20, 20, 1, &p, 0, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp__geom_init(&g, 20, 20, 1, &p, 0x10, &err), OKP_E_INVALID);
}

int main(void)
{
    RUN(test_identity);
    RUN(test_exif_orientations);
    RUN(test_rotate_and_flip);
    RUN(test_crop);
    return okp_test_finish();
}
