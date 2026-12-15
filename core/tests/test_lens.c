/*
 * test_lens.c - lens corrections (WP-A7, core/src/geometry/lens.c): the DNG opcodes and Sony's
 * tables as a model, the stage 5 warp and gain, the GainMap of stage 3, the bad-pixel opcode
 * of stage 1, and what the opcode policy does with lists it cannot apply.
 *
 * Synthetic input only. The "lens" of a test is an independent double-precision statement of
 * the model in this file (scene_source below, written from the DNG specification and from the
 * description in lens.h, sharing no code with lens.c): a scene of straight lines is pushed
 * through it into a CFA, the file carries the opcode (or table) that corrects it, and the
 * developed picture must show the lines where the scene has them.
 */
#include "okp_test.h"

#include "lens_build.h"

#include "base/base.h"
#include "geometry/lens.h"
#include "geometry/export_gpu.h"
#include "profile/profile.h"

#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- the reference model ---- */

/* Geometry of the synthetic raw file: stored 512 x 352, active area 500 x 352 at the origin
 * (masked columns on the right, as on the Leica Q2), default crop 480 x 320 at (12, 16). The
 * centre of the active area (250, 176) is NOT the centre of the base (240 + 12, 160 + 16):
 * a test that normalised by the wrong rectangle would see it. */
#define RAW_W 512u
#define RAW_H 352u
#define ACT_W 500u
#define ACT_H 352u
#define CROP_X 12u
#define CROP_Y 16u
#define BASE_W 480u
#define BASE_H 320u

typedef struct lens_ref {
    int    kind;       /* 0 none, 1 DNG WarpRectilinear, 2 Sony tables */
    double kr[3][4];
    double kt[3][2];
    double cxn, cyn;   /* DNG: centre, relative to the active area */
    uint32_t nd, nc;   /* Sony: knots */
    double d[32], cr[32], cb[32];
    /* where the model lives: centre and normalising radius, in BASE pixels */
    double cx, cy, m;
} lens_ref;

static void ref_dng(lens_ref *L, const double kr[3][4], const double kt[3][2], double cxn, double cyn)
{
    memset(L, 0, sizeof *L);
    L->kind = 1;
    memcpy(L->kr, kr, sizeof L->kr);
    if (kt) memcpy(L->kt, kt, sizeof L->kt);
    L->cxn = cxn;
    L->cyn = cyn;
    /* DNG 1.4, WarpRectilinear: the centre is relative to the image the list applies to (the
     * active area), and radii are normalised by the largest distance from it to a corner. */
    const double ax = cxn * ACT_W, ay = cyn * ACT_H;
    double far = 0;
    for (int k = 0; k < 4; k++) {
        const double dx = (k & 1 ? ACT_W : 0) - ax, dy = (k & 2 ? ACT_H : 0) - ay;
        if (hypot(dx, dy) > far) far = hypot(dx, dy);
    }
    L->cx = ax - CROP_X;
    L->cy = ay - CROP_Y;
    L->m = far;
}

/* Sony: value i at the radius i / (n - 1) of the half diagonal of the base, joined by a
 * Catmull-Rom spline (written here on its own: uniform cubic Hermite with central slopes). */
static double ref_spline(const double *v, uint32_t n, double r)
{
    double t = r * (n - 1);
    if (t < 0) t = 0;
    if (t > n - 1) t = n - 1;
    int i = (int)floor(t);
    if (i > (int)n - 2) i = (int)n - 2;
    const double u = t - i;
    const double a = i > 0 ? v[i - 1] : 2 * v[i] - v[i + 1], b = v[i], c = v[i + 1];
    const double d = i + 2 < (int)n ? v[i + 2] : 2 * v[i + 1] - v[i];
    /* Catmull-Rom in its matrix form */
    return 0.5 * ((2 * b) + (-a + c) * u + (2 * a - 5 * b + 4 * c - d) * u * u + (-a + 3 * b - 3 * c + d) * u * u * u);
}

static void ref_sony(lens_ref *L, const int16_t *dist, uint32_t nd, const int16_t *ca, uint32_t nc, double W, double H)
{
    memset(L, 0, sizeof *L);
    L->kind = 2;
    L->nd = nd;
    L->nc = nc;
    for (uint32_t i = 0; i < nd; i++) L->d[i] = 1.0 + dist[i] / 16384.0;
    for (uint32_t i = 0; i < nc; i++) {
        L->cr[i] = 1.0 + ca[i] / 2097152.0;
        L->cb[i] = 1.0 + ca[nc + i] / 2097152.0;
    }
    L->cx = W / 2;
    L->cy = H / 2;
    L->m = hypot(W, H) / 2;
}

/* Where plane c of the sensor is read for the corrected base point (px, py): S_c of lens.h. */
static void ref_source(const lens_ref *L, int c, double px, double py, double *sx, double *sy)
{
    if (!L->kind) {
        *sx = px;
        *sy = py;
        return;
    }
    const double dx = (px - L->cx) / L->m, dy = (py - L->cy) / L->m, r2 = dx * dx + dy * dy, r = sqrt(r2);
    double f, tx = 0, ty = 0;
    if (L->kind == 1) {
        f = L->kr[c][0] + L->kr[c][1] * r2 + L->kr[c][2] * r2 * r2 + L->kr[c][3] * r2 * r2 * r2;
        tx = L->kt[c][0] * (2 * dx * dy) + L->kt[c][1] * (r2 + 2 * dx * dx);
        ty = L->kt[c][1] * (2 * dx * dy) + L->kt[c][0] * (r2 + 2 * dy * dy);
    } else {
        f = L->nd ? ref_spline(L->d, L->nd, r) : 1.0;
        if (L->nc && c == 0) f *= ref_spline(L->cr, L->nc, r);
        if (L->nc && c == 2) f *= ref_spline(L->cb, L->nc, r);
    }
    *sx = L->cx + L->m * (dx * f + tx);
    *sy = L->cy + L->m * (dy * f + ty);
}

/* The corrected base point whose plane c lands on the sensor point (qx, qy): the inverse of
 * ref_source, by fixed-point iteration (the maps of these tests are near the identity). */
static void ref_scene_point(const lens_ref *L, int c, double qx, double qy, double *px, double *py)
{
    double x = qx, y = qy;
    for (int i = 0; i < 80; i++) {
        double sx, sy;
        ref_source(L, c, x, y, &sx, &sy);
        x += qx - sx;
        y += qy - sy;
    }
    *px = x;
    *py = y;
}

/* ---- scenes: white-balanced camera values at a corrected base point ---- */

typedef double (*scene_fn)(double x, double y);

#define LINE_PITCH 48.0
#define LINE_FIRST 16.0
#define LINE_SIGMA 3.5

static double nearest_line(double v)
{
    return LINE_FIRST + LINE_PITCH * floor((v - LINE_FIRST) / LINE_PITCH + 0.5);
}

static double scene_grid(double x, double y)
{
    const double dx = (x - nearest_line(x)) / LINE_SIGMA, dy = (y - nearest_line(y)) / LINE_SIGMA;
    const double h = exp(-dy * dy), v = exp(-dx * dx);
    return 0.05 + 0.45 * (h > v ? h : v);
}

static double scene_smooth(double x, double y)
{
    return 0.3 + 0.2 * sin(2 * M_PI * x / 97.0) * cos(2 * M_PI * y / 131.0);
}

static double scene_flat(double x, double y)
{
    (void)x;
    (void)y;
    return 0.3;
}

/* AsShotNeutral of BB_DEFAULTS: the multipliers are 2, 1, 1.6. */
static const double NEUTRAL[3] = {0.5, 1.0, 0.625};

typedef double (*shade_fn)(double qx, double qy, int site); /* sensor falloff at a raw site */

/* The CFA (RGGB at the active area's origin) of a scene seen through a lens, times a falloff
 * of the sensor position (NULL: none). Values are rounded to codes; black 512, white 16383. */
static uint16_t *make_cfa(const lens_ref *L, scene_fn scene, shade_fn shade)
{
    uint16_t *cfa = malloc((size_t)RAW_W * RAW_H * sizeof *cfa);
    for (uint32_t y = 0; y < RAW_H; y++)
        for (uint32_t x = 0; x < RAW_W; x++) {
            static const int colour[4] = {0, 1, 1, 2};
            const int site = (int)((x & 1) + 2 * (y & 1)), c = colour[site];
            /* sensor point in base coordinates */
            const double qx = x + 0.5 - CROP_X, qy = y + 0.5 - CROP_Y;
            double px, py;
            ref_scene_point(L, c, qx, qy, &px, &py);
            double v = scene(px, py) * NEUTRAL[c];
            if (shade) v *= shade(qx, qy, site);
            double code = 512.0 + v * (16383.0 - 512.0);
            if (code < 0) code = 0;
            if (code > 65535) code = 65535;
            cfa[(size_t)y * RAW_W + x] = (uint16_t)(code + 0.5);
        }
    return cfa;
}

/* ---- files ---- */

typedef struct file {
    okp_ctx   *ctx;
    okp_image *img;
    uint8_t   *bytes;
} file;

static int open_dng(file *f, const uint16_t *cfa, const lb_ops *ops, uint32_t threads)
{
    bb_opts o = BB_DEFAULTS;
    o.has_active = 1;
    o.active[0] = 0;
    o.active[1] = 0;
    o.active[2] = ACT_H;
    o.active[3] = ACT_W;
    o.has_crop = 1;
    o.crop[0] = CROP_X;
    o.crop[1] = CROP_Y;
    o.crop[2] = BASE_W;
    o.crop[3] = BASE_H;
    if (ops) {
        o.extra = lb_extra;
        o.extra_arg = (void *)(uintptr_t)ops;
    }
    size_t len;
    memset(f, 0, sizeof *f);
    f->bytes = bb_dng(cfa, RAW_W, RAW_H, &o, &len);
    okp_ctx_opts co;
    memset(&co, 0, sizeof co);
    co.threads = threads;
    f->ctx = okp_ctx_new(&co);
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

/* The whole base at a scale through okp__develop_rect: interleaved RGB, w * 3 floats per row. */
static float *develop(const file *f, uint32_t scale, uint32_t lens, uint32_t *w, uint32_t *h)
{
    okp__develop dv;
    okp_err err;
    if (okp__develop_init(&dv, f->img, lens, &err) != OKP_OK) {
        fprintf(stderr, "develop_init: %s\n", err.msg);
        okp__develop_free(&dv);
        return NULL;
    }
    okp__base_size(dv.rect[2], dv.rect[3], scale, w, h);
    float *px = malloc((size_t)*w * *h * 3 * sizeof *px);
    int rc = okp__develop_rect(&dv, scale, 0, 0, *w, *h, px, (size_t)*w * 3, NULL, &err);
    okp__develop_free(&dv);
    if (rc != OKP_OK) {
        fprintf(stderr, "develop_rect: %s\n", err.msg);
        free(px);
        return NULL;
    }
    return px;
}

/* The same up to stage 5: white-balanced camera RGB, the three planes as the sensor has them
 * (stage 6 would mix them, and a test of their registration wants them apart). */
static float *develop_cam(const file *f, uint32_t scale, uint32_t lens, uint32_t *w, uint32_t *h)
{
    okp__develop dv;
    okp_err err;
    if (okp__develop_init(&dv, f->img, lens, &err) != OKP_OK) {
        fprintf(stderr, "develop_init: %s\n", err.msg);
        okp__develop_free(&dv);
        return NULL;
    }
    okp__base_size(dv.rect[2], dv.rect[3], scale, w, h);
    float *px = malloc((size_t)*w * *h * 3 * sizeof *px);
    int rc = okp__lens_develop_rect(&dv, scale, 0, 0, *w, *h, px, (size_t)*w * 3, NULL, &err);
    okp__develop_free(&dv);
    if (rc != OKP_OK) {
        fprintf(stderr, "lens_develop_rect: %s\n", err.msg);
        free(px);
        return NULL;
    }
    return px;
}

/* ---- measuring lines ---- */

static double pixel(const float *px, uint32_t w, uint32_t h, int ch, int horizontal, int along, int k)
{
    const int x = horizontal ? along : k, y = horizontal ? k : along;
    if (x < 0 || y < 0 || x >= (int)w || y >= (int)h) return -1e9;
    return px[((size_t)y * w + (size_t)x) * 3 + (size_t)ch];
}

/*
 * Centres of the horizontal (or vertical) line nearest to `at`, measured across it at position
 * `along`, for the three channels. The brightest green pixel within `reach` of `at` finds the
 * line; the centre of a channel is the centroid of what stands above the background within
 * `half` pixels of it, so the window is the same for the three channels and symmetric about
 * the line wherever the line is.
 */
static void line_centres(const float *px, uint32_t w, uint32_t h, int horizontal, double along, double at, int reach,
                         int half, double c[3])
{
    const int a = (int)along, mid = (int)floor(at);
    int peak = mid;
    double best = -1e9;
    for (int k = mid - reach; k <= mid + reach; k++) {
        const double v = pixel(px, w, h, 1, horizontal, a, k);
        if (v > best) {
            best = v;
            peak = k;
        }
    }
    for (int ch = 0; ch < 3; ch++) {
        double lo = 1e9, sum = 0, mom = 0;
        for (int k = peak - half; k <= peak + half; k++) {
            const double v = pixel(px, w, h, ch, horizontal, a, k);
            if (v > -1e8 && v < lo) lo = v;
        }
        for (int k = peak - half; k <= peak + half; k++) {
            const double v = pixel(px, w, h, ch, horizontal, a, k);
            if (v < -1e8) continue;
            sum += v - lo;
            mom += (v - lo) * (k + 0.5);
        }
        c[ch] = sum > 0 ? mom / sum : -1e9;
    }
}

typedef struct line_stats {
    double worst;      /* largest distance of a green line centre from where the scene has it */
    double worst_ca;   /* largest distance between the red or blue centre and the green one    */
    int    n;
} line_stats;

/* Every line of scene_grid in a picture of bw x bh scale-1 pixels shown at `scale`, sampled
 * midway between the lines that cross it. */
static line_stats measure_lines(const float *px, uint32_t w, uint32_t h, uint32_t scale, double bw, double bh)
{
    line_stats st = {0, 0, 0};
    const double s = scale;
    const int reach = (int)(20 / s) + 1, half = (int)(3 * LINE_SIGMA / s) + 1;
    for (int horizontal = 0; horizontal < 2; horizontal++) {
        const double len = horizontal ? bw : bh, span = horizontal ? bh : bw;
        for (double line = LINE_FIRST + LINE_PITCH; line < span - LINE_PITCH / 2; line += LINE_PITCH)
            for (double along = LINE_FIRST + LINE_PITCH / 2; along < len - 8; along += LINE_PITCH) {
                double c[3];
                line_centres(px, w, h, horizontal, along / s, line / s, reach, half, c);
                const double off = fabs(c[1] - line / s), ca = fmax(fabs(c[0] - c[1]), fabs(c[2] - c[1]));
                if (off > st.worst) st.worst = off;
                if (ca > st.worst_ca) st.worst_ca = ca;
                st.n++;
            }
    }
    return st;
}

static line_stats measure_grid(const float *px, uint32_t w, uint32_t h, uint32_t scale)
{
    return measure_lines(px, w, h, scale, BASE_W, BASE_H);
}

/* ---- the lenses of the tests ---- */

/* A barrel-distorting lens with lateral CA, of the size of the Leica Q2's (the coefficients
 * are made up; the red and blue planes are 0.4 % off green at the centre). */
static const double WARP_KR[3][4] = {
    {1.0030, -0.050, -0.090, 0.052},
    {0.9990, -0.052, -0.088, 0.050},
    {0.9950, -0.053, -0.086, 0.049},
};

/* ---- tests ---- */

#define RCD_CA_TOL 0.20 /* test_warp_straightens: red / blue against green at scale 1, in pixels */

/* A straight-line target through a known distortion, corrected back: the lines are straight
 * and where the scene has them, at scale 1 (tiles) and at the preview scales; each of the
 * three switches does its own part. */
static void test_warp_straightens(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_grid, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    CHECK_EQ_INT(info.width, BASE_W);
    CHECK_EQ_INT(info.height, BASE_H);
    CHECK((info.flags & OKP_IMG_LENS_DISTORTION) && (info.flags & OKP_IMG_LENS_CA) && !(info.flags & OKP_IMG_LENS_VIGNETTE));

    /* A file of the same scene with no lens in front of it says how well the measurement
     * itself places a line and registers the planes after demosaicing or binning. */
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *plain_cfa = make_cfa(&none, scene_grid, NULL);
    file plain;
    CHECK_EQ_INT(open_dng(&plain, plain_cfa, NULL, 0), OKP_OK);
    free(plain_cfa);

    for (uint32_t s = 1; s <= 4; s *= 2) {
        uint32_t w, h;
        float *px = develop_cam(&plain, s, 0, &w, &h);
        const line_stats ideal = measure_grid(px, w, h, s);
        free(px);
        CHECK(ideal.worst <= 0.08);

        /* Everything on: straight, in place, the three planes on top of each other, as well
         * as a picture that never was distorted. (At scale 2 red and blue sit half a photosite
         * off green by the binning rule of stage 4, docs/PIPELINE.md decision 28, with or
         * without a lens: that is `ideal.worst_ca`.) */
        px = develop_cam(&f, s, OKP_LENS_ALL, &w, &h);
        CHECK(px != NULL);
        if (!px) continue;
        const line_stats on = measure_grid(px, w, h, s);
        free(px);
        CHECK(on.n >= 60);
        CHECK(on.worst <= ideal.worst + 0.05);
        /* Scale 1, wave 5: the demosaic runs BEFORE the warp, on a mosaic whose red and blue
         * are still up to 1.1 photosites off green. Malvar-He-Cutler is linear and leaves each
         * plane where it was (within 0.08 of a pixel after the warp); RCD interpolates red and
         * blue as differences to green along the direction green suggests, which pulls a thin
         * line's red and blue towards its green before the warp moves them: 0.16 of a pixel
         * remains on these 0.9-pixel lines (the preview scales carry 0.25 by binning alone).
         * Both are measured: RCD_CA_TOL is the price of demosaicing before stage 5, written
         * down so that it cannot grow unseen. */
        CHECK(on.worst_ca <= ideal.worst_ca + (s == 1 ? RCD_CA_TOL : 0.08));
        if (s == 1) {
            okp__demosaic_set_default(OKP__DEMOSAIC_MHC);
            float *mp = develop_cam(&plain, s, 0, &w, &h);
            const line_stats mideal = measure_grid(mp, w, h, s);
            free(mp);
            mp = develop_cam(&f, s, OKP_LENS_ALL, &w, &h);
            const line_stats mon = measure_grid(mp, w, h, s);
            free(mp);
            okp__demosaic_set_default(OKP__DEMOSAIC_RCD);
            CHECK(mon.worst <= mideal.worst + 0.05);
            CHECK(mon.worst_ca <= mideal.worst_ca + 0.08);
            printf("     scale 1 with Malvar-He-Cutler: lines within %.3f px, planes %.3f px apart (without a lens: %.3f)\n",
                   mon.worst, mon.worst_ca, mideal.worst_ca);
        }

        /* Nothing on: the lines bend by many pixels. The same measurement sees it, which is
         * what makes the checks above mean something. */
        float *none_px = develop_cam(&f, s, 0, &w, &h);
        const line_stats off = measure_grid(none_px, w, h, s);
        CHECK(off.worst >= 6.0 / s);

        /* Distortion without CA: green is straight, red and blue are not registered to it. */
        px = develop_cam(&f, s, OKP_LENS_DISTORTION, &w, &h);
        const line_stats d = measure_grid(px, w, h, s);
        free(px);
        CHECK(d.worst <= ideal.worst + 0.05);
        CHECK(d.worst_ca >= ideal.worst_ca + 0.5 / s);

        /* CA without distortion: the planes are registered, and the picture keeps its
         * distortion: green is not resampled at all, bit for bit. */
        px = develop_cam(&f, s, OKP_LENS_CA, &w, &h);
        const line_stats c = measure_grid(px, w, h, s);
        /* (The lines are bent here, and a line of 0.9 pixels' width that crosses the columns
         * at a slant is placed less well at scale 4: 0.15 there, against 0.46 with CA off.) */
        CHECK(c.worst_ca <= ideal.worst_ca + (s == 4 ? 0.15 : s == 1 ? RCD_CA_TOL : 0.08));
        int green_same = 1;
        for (size_t i = 0; i < (size_t)w * h; i++) green_same &= px[i * 3 + 1] == none_px[i * 3 + 1];
        CHECK(green_same);
        free(px);
        free(none_px);
        printf("     scale %u: lines within %.3f px (a picture without a lens: %.3f), %.1f px uncorrected; planes %.3f px apart"
               " (without a lens: %.3f), %.2f px with CA off\n",
               s, on.worst, ideal.worst, off.worst, on.worst_ca, ideal.worst_ca, d.worst_ca);
    }
    close_file(&plain);
    close_file(&f);
}

/* Tangential terms and a centre off the middle: the model as the DNG specification writes it. */
static void test_warp_tangential(void)
{
    static const double kr[3][4] = {{1.002, -0.03, 0.01, 0}, {1.0, -0.03, 0.01, 0}, {0.998, -0.03, 0.01, 0}};
    static const double kt[3][2] = {{0.004, -0.003}, {0.004, -0.003}, {0.004, -0.003}};
    lens_ref L;
    ref_dng(&L, kr, kt, 0.47, 0.54);
    uint16_t *cfa = make_cfa(&L, scene_grid, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, kr, kt, 0.47, 0.54);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    uint32_t w, h;
    float *px = develop_cam(&f, 1, OKP_LENS_ALL, &w, &h);
    const line_stats on = measure_grid(px, w, h, 1);
    free(px);
    px = develop_cam(&f, 1, 0, &w, &h);
    const line_stats off = measure_grid(px, w, h, 1);
    free(px);
    CHECK(on.worst <= 0.10);
    CHECK(on.worst_ca <= 0.12);
    CHECK(off.worst >= 2.0);
    CHECK(off.worst_ca >= 0.4);
    close_file(&f);
}

/* One coefficient set for all planes: distortion data, no CA data, and the CA switch alone
 * does nothing at all. */
static void test_warp_one_plane(void)
{
    double kr[3][4];
    for (int p = 0; p < 3; p++) memcpy(kr[p], WARP_KR[1], sizeof kr[p]);
    lens_ref L;
    ref_dng(&L, kr, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_grid, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 1, kr, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    CHECK((info.flags & OKP_IMG_LENS_DISTORTION) && !(info.flags & OKP_IMG_LENS_CA));
    uint32_t w, h;
    float *on = develop_cam(&f, 1, OKP_LENS_DISTORTION, &w, &h);
    const line_stats st = measure_grid(on, w, h, 1);
    CHECK(st.worst <= 0.10);
    float *ca = develop(&f, 1, OKP_LENS_CA, &w, &h), *none = develop(&f, 1, 0, &w, &h);
    CHECK(memcmp(ca, none, (size_t)w * h * 3 * sizeof(float)) == 0);
    free(on);
    free(ca);
    free(none);
    close_file(&f);
}

/* The no-op path: without lens data, or with the switches off, the base is bit for bit what
 * it was before stage 5 existed; and a warp that moves nothing changes nothing either. */
static void test_noop_is_exact(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_smooth, NULL);
    lb_ops warp, identity;
    memset(&warp, 0, sizeof warp);
    memset(&identity, 0, sizeof identity);
    lb_warp(&warp.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    static const double one[3][4] = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
    lb_warp(&identity.list[2], 0, 3, one, NULL, 0.5, 0.5);
    file plain, with, ident;
    CHECK_EQ_INT(open_dng(&plain, cfa, NULL, 0), OKP_OK);
    CHECK_EQ_INT(open_dng(&with, cfa, &warp, 0), OKP_OK);
    CHECK_EQ_INT(open_dng(&ident, cfa, &identity, 0), OKP_OK);
    free(cfa);
    okp_image_info info;
    okp_image_get_info(plain.img, &info, NULL);
    CHECK_EQ_INT(info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA), 0);
    for (uint32_t s = 1; s <= 8; s *= 2) {
        uint32_t w, h;
        float *ref = develop(&plain, s, 0, &w, &h);
        const size_t bytes = (size_t)w * h * 3 * sizeof(float);
        /* no data, every switch on */
        float *a = develop(&plain, s, OKP_LENS_ALL, &w, &h);
        CHECK(memcmp(ref, a, bytes) == 0);
        free(a);
        /* data, every switch off; and the vignette switch, for which this file has no data */
        a = develop(&with, s, 0, &w, &h);
        CHECK(memcmp(ref, a, bytes) == 0);
        free(a);
        a = develop(&with, s, OKP_LENS_VIGNETTE, &w, &h);
        CHECK(memcmp(ref, a, bytes) == 0);
        free(a);
        /* the warp itself is NOT a no-op: the check above could fail */
        a = develop(&with, s, OKP_LENS_ALL, &w, &h);
        CHECK(memcmp(ref, a, bytes) != 0);
        free(a);
        /* an identity warp through the kernel: every source position is a pixel centre */
        a = develop(&ident, s, OKP_LENS_ALL, &w, &h);
        CHECK(memcmp(ref, a, bytes) == 0);
        free(a);
        /* and the same through the public entry points (the preview builder, the tile cache) */
        okp_base *b0 = NULL, *b1 = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_base_build(plain.img, (int)s, 0, NULL, &b0, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(with.img, (int)s, 0, NULL, &b1, &err), OKP_OK);
        if (b0 && b1) {
            float *p0 = malloc(bytes), *p1 = malloc(bytes);
            CHECK_EQ_INT(okp__base_read_rect(b0, 0, 0, w, h, p0, (size_t)w * 3, 2, NULL, &err), OKP_OK);
            CHECK_EQ_INT(okp__base_read_rect(b1, 0, 0, w, h, p1, (size_t)w * 3, 2, NULL, &err), OKP_OK);
            CHECK(memcmp(p0, p1, bytes) == 0);
            CHECK(memcmp(p0, ref, bytes) == 0);
            free(p0);
            free(p1);
        }
        okp_base_free(b0);
        okp_base_free(b1);
        free(ref);
    }
    close_file(&plain);
    close_file(&with);
    close_file(&ident);
}

static uint32_t rnd(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

/* Tiles equal the whole image, bit for bit: any rectangle of a warped base, at every scale,
 * through okp__develop_rect, the preview builder and the tile cache, for any thread count. */
static void test_tiles_equal_whole(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_smooth, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    static const double vig[5] = {0.4, 0.2, 0, 0, 0};
    lb_vignette(&ops.list[2], 0, vig, 0.5, 0.5); /* before the warp: a function of the sensor position */
    lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    static const uint32_t flag_sets[] = {OKP_LENS_ALL, OKP_LENS_DISTORTION, OKP_LENS_CA, OKP_LENS_VIGNETTE,
                                         OKP_LENS_DISTORTION | OKP_LENS_VIGNETTE};
    for (uint32_t threads = 1; threads <= 5; threads += 4) {
        file f;
        CHECK_EQ_INT(open_dng(&f, cfa, &ops, threads), OKP_OK);
        if (!f.img) continue;
        for (size_t fi = 0; fi < sizeof flag_sets / sizeof flag_sets[0]; fi++) {
            const uint32_t flags = flag_sets[fi];
            for (uint32_t s = 1; s <= 8; s *= 2) {
                uint32_t w, h;
                float *whole = develop(&f, s, flags, &w, &h);
                CHECK(whole != NULL);
                if (!whole) continue;
                okp__develop dv;
                okp_err err;
                CHECK_EQ_INT(okp__develop_init(&dv, f.img, flags, &err), OKP_OK);
                uint32_t seed = 12345u + s + (uint32_t)fi;
                int same = 1;
                for (int k = 0; k < 24; k++) {
                    uint32_t rw = 1 + rnd(&seed) % (w < 70 ? w : 70), rh = 1 + rnd(&seed) % (h < 70 ? h : 70);
                    if (k == 0) rw = w, rh = 1;          /* one full row */
                    if (k == 1) rw = 1, rh = h;          /* one full column */
                    const uint32_t rx = rnd(&seed) % (w - rw + 1), ry = rnd(&seed) % (h - rh + 1);
                    float *part = malloc((size_t)rw * rh * 3 * sizeof *part);
                    CHECK_EQ_INT(okp__develop_rect(&dv, s, rx, ry, rw, rh, part, (size_t)rw * 3, NULL, &err), OKP_OK);
                    for (uint32_t j = 0; j < rh; j++)
                        same &= memcmp(part + (size_t)j * rw * 3, whole + ((size_t)(ry + j) * w + rx) * 3, (size_t)rw * 3 * sizeof(float)) == 0;
                    free(part);
                }
                CHECK(same);
                okp__develop_free(&dv);
                /* The public builders: scale 1 reads through the tile cache, 2, 4, 8 are built
                 * whole (for a warped picture by okp__lens_preview_build). */
                okp_base *base = NULL;
                CHECK_EQ_INT(okp_base_build(f.img, (int)s, flags, NULL, &base, &err), OKP_OK);
                if (base) {
                    float *got = malloc((size_t)w * h * 3 * sizeof *got);
                    CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, w, h, got, (size_t)w * 3, threads, NULL, &err), OKP_OK);
                    CHECK(memcmp(got, whole, (size_t)w * h * 3 * sizeof(float)) == 0);
                    free(got);
                    okp_base_free(base);
                }
                free(whole);
            }
        }
        close_file(&f);
    }
    free(cfa);
}

static double scene_broad(double x, double y)
{
    return 0.3 + 0.2 * sin(2 * M_PI * x / 390.0) * cos(2 * M_PI * y / 310.0);
}

/* How far scale 2^i is from the 2 x 2 box reduction of the scale below it, worst and mean. */
static void scale_gaps(const file *f, uint32_t lens, double worst[4], double mean[4])
{
    uint32_t w[4], h[4];
    float *px[4];
    for (int i = 0; i < 4; i++) px[i] = develop(f, 1u << i, lens, &w[i], &h[i]);
    for (int i = 1; i < 4; i++) {
        size_t n = 0;
        worst[i] = mean[i] = 0;
        /* Leave the outermost pixel out: the edge of the base repeats there. */
        for (uint32_t y = 1; y + 1 < h[i]; y++)
            for (uint32_t x = 1; x + 1 < w[i]; x++)
                for (int c = 0; c < 3; c++) {
                    const float *a = px[i - 1];
                    const size_t W1 = w[i - 1];
                    const double box = 0.25 * ((double)a[((size_t)(2 * y) * W1 + 2 * x) * 3 + (size_t)c] + a[((size_t)(2 * y) * W1 + 2 * x + 1) * 3 + (size_t)c] +
                                               a[((size_t)(2 * y + 1) * W1 + 2 * x) * 3 + (size_t)c] + a[((size_t)(2 * y + 1) * W1 + 2 * x + 1) * 3 + (size_t)c]);
                    const double d = fabs(box - (double)px[i][((size_t)y * w[i] + x) * 3 + (size_t)c]);
                    if (d > worst[i]) worst[i] = d;
                    mean[i] += d;
                    n++;
                }
        mean[i] /= (double)n;
    }
    for (int i = 0; i < 4; i++) free(px[i]);
}

/* The scales show the same picture: each scale of a warped base against the 2 x 2 box
 * reduction of the scale below, on a smooth scene. Without a warp the gap between scales 1
 * and 2 is the binning rule's (docs/PIPELINE.md 17.7) and scales 4 and 8 are exact; a warp
 * may add the interpolation error of a smooth scene to that, no more. */
static void test_scales_agree(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_broad, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    double w0[4], m0[4], w1[4], m1[4];
    scale_gaps(&f, 0, w0, m0);
    scale_gaps(&f, OKP_LENS_ALL, w1, m1);
    for (int i = 1; i < 4; i++) {
        printf("     scale %u against the reduction of scale %u: worst %.5f, mean %.5f (unwarped %.5f, %.5f)\n", 1u << i,
               1u << (i - 1), w1[i], m1[i], w0[i], m0[i]);
        CHECK(w1[i] <= w0[i] + 0.0015);
        CHECK(m1[i] <= m0[i] + 0.0003);
    }
    CHECK(w0[2] < 1e-5 && w0[3] < 1e-5);
    close_file(&f);
}

/* ---- vignetting and gain maps ---- */

static const double VIG_K[5] = {0.9, -0.2, 0.3, 0, 0};

static double vig_gain_at(double ax, double ay) /* active-area coordinates */
{
    const double cx = 0.5 * ACT_W, cy = 0.5 * ACT_H, m = hypot(cx, cy);
    const double dx = (ax - cx) / m, dy = (ay - cy) / m, r2 = dx * dx + dy * dy;
    return 1 + r2 * (VIG_K[0] + r2 * (VIG_K[1] + r2 * VIG_K[2]));
}

static double shade_radial(double qx, double qy, int site)
{
    (void)site;
    return 1.0 / vig_gain_at(qx + CROP_X, qy + CROP_Y);
}

static void flat_range(const float *px, size_t n, double *lo, double *hi)
{
    *lo = 1e9;
    *hi = -1e9;
    for (size_t i = 0; i < n; i++) {
        if (px[i] < *lo) *lo = px[i];
        if (px[i] > *hi) *hi = px[i];
    }
}

/* A flat field behind a lens that darkens towards the corners comes back flat, with the
 * opcode in OpcodeList3 (stage 5) and in OpcodeList2 (stage 3); the switch turns it off. */
static void test_vignette_flat_field(void)
{
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *cfa = make_cfa(&none, scene_flat, shade_radial);
    for (int list = 1; list <= 2; list++) {
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        lb_vignette(&ops.list[list], 0, VIG_K, 0.5, 0.5);
        file f;
        CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
        if (!f.img) continue;
        okp_image_info info;
        okp_image_get_info(f.img, &info, NULL);
        CHECK_EQ_INT(info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA), OKP_IMG_LENS_VIGNETTE);
        for (uint32_t s = 1; s <= 8; s *= 2) {
            uint32_t w, h;
            double lo, hi;
            float *px = develop(&f, s, OKP_LENS_VIGNETTE, &w, &h);
            flat_range(px, (size_t)w * h * 3, &lo, &hi);
            free(px);
            /* 0.3 everywhere, to the rounding of the 14-bit codes. A gain of OpcodeList3 is
             * applied per base pixel, and at the preview scales the red and blue of a pixel
             * come from half a photosite beside its centre (the binning rule), where the
             * falloff of this lens differs by up to 0.4 %. */
            const double tol = list == 2 && s > 1 ? 0.0015 : 0.0006;
            CHECK(lo >= 0.3 - tol && hi <= 0.3 + tol);
            px = develop(&f, s, OKP_LENS_DISTORTION | OKP_LENS_CA, &w, &h);
            flat_range(px, (size_t)w * h * 3, &lo, &hi);
            free(px);
            CHECK(lo < 0.3 / 1.8 && hi > 0.29); /* the corners are down by a factor of two */
        }
        close_file(&f);
    }
    free(cfa);
}

/* The order of OpcodeList3 is respected: a vignette correction that precedes the warp is a
 * function of the sensor position, one that follows it of the corrected position. */
static void test_vignette_order(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    for (int after = 0; after < 2; after++) {
        uint16_t *cfa = malloc((size_t)RAW_W * RAW_H * sizeof *cfa);
        for (uint32_t y = 0; y < RAW_H; y++)
            for (uint32_t x = 0; x < RAW_W; x++) {
                static const int colour[4] = {0, 1, 1, 2};
                const int c = colour[(x & 1) + 2 * (y & 1)];
                const double qx = x + 0.5 - CROP_X, qy = y + 0.5 - CROP_Y;
                double px = qx, py = qy;
                /* "after": the falloff belongs to the corrected point this photosite shows */
                if (after) ref_scene_point(&L, c, qx, qy, &px, &py);
                const double v = 0.3 * NEUTRAL[c] / vig_gain_at(px + CROP_X, py + CROP_Y);
                cfa[(size_t)y * RAW_W + x] = (uint16_t)(512.0 + v * (16383.0 - 512.0) + 0.5);
            }
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        if (!after) lb_vignette(&ops.list[2], 0, VIG_K, 0.5, 0.5);
        lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
        if (after) lb_vignette(&ops.list[2], 0, VIG_K, 0.5, 0.5);
        file f;
        CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
        free(cfa);
        if (!f.img) continue;
        uint32_t w, h;
        double lo, hi;
        float *px = develop(&f, 1, OKP_LENS_ALL, &w, &h);
        flat_range(px, (size_t)w * h * 3, &lo, &hi);
        free(px);
        /* Flat to the rounding of the codes: before the warp each plane takes the gain of
         * the sensor position it is read from, which differs between the planes by the CA. */
        CHECK(lo >= 0.3 - 0.0006 && hi <= 0.3 + 0.0006);
        close_file(&f);
    }
}

/* A blown area stays one white under the vignetting gain: the base never holds more than
 * white_out, whatever the gain of the corner. */
static void test_vignette_keeps_white(void)
{
    uint16_t *cfa = malloc((size_t)RAW_W * RAW_H * sizeof *cfa);
    for (size_t i = 0; i < (size_t)RAW_W * RAW_H; i++) cfa[i] = 16383;
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_vignette(&ops.list[2], 0, VIG_K, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    uint32_t w, h;
    double lo, hi;
    float *px = develop(&f, 1, OKP_LENS_ALL, &w, &h);
    flat_range(px, (size_t)w * h * 3, &lo, &hi);
    free(px);
    CHECK(lo == hi);
    CHECK(lo > 1.5); /* white_out: 2.0 for these multipliers */
    close_file(&f);
}

static const float GM[4][4] = {
    {1.00f, 1.30f, 1.20f, 1.60f}, /* the four Bayer sites, 2 x 2 points each: tl, tr, bl, br */
    {1.10f, 1.00f, 1.40f, 1.25f},
    {1.05f, 1.35f, 1.00f, 1.50f},
    {1.45f, 1.15f, 1.20f, 1.00f},
};

static double shade_gainmap(double qx, double qy, int site)
{
    /* Relative coordinates of the photosite centre in the active area; the map's two points
     * per axis sit at 0 and 1. */
    const double u = (qx + CROP_X) / ACT_W, v = (qy + CROP_Y) / ACT_H;
    const float *g = GM[site];
    const double top = g[0] + u * (g[1] - g[0]), bottom = g[2] + u * (g[3] - g[2]);
    return 1.0 / (top + v * (bottom - top));
}

/* GainMap (OpcodeList2): one map per Bayer site, as cameras write them, applied to the linear
 * CFA before white balance. The flat field comes back flat at every scale. */
static void test_gainmap(void)
{
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *cfa = make_cfa(&none, scene_flat, shade_gainmap);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    for (uint32_t site = 0; site < 4; site++) {
        const uint32_t area[4] = {site / 2, site % 2, ACT_H, ACT_W};
        lb_gainmap(&ops.list[1], 0, area, 2, 2, 2, 2, 1.0, 1.0, 0.0, 0.0, GM[site]);
    }
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    CHECK(info.flags & OKP_IMG_LENS_VIGNETTE);
    for (uint32_t s = 1; s <= 8; s *= 2) {
        uint32_t w, h;
        double lo, hi;
        float *px = develop(&f, s, OKP_LENS_VIGNETTE, &w, &h);
        flat_range(px, (size_t)w * h * 3, &lo, &hi);
        free(px);
        CHECK(lo >= 0.3 - 0.0006 && hi <= 0.3 + 0.0006);
        px = develop(&f, s, 0, &w, &h);
        flat_range(px, (size_t)w * h * 3, &lo, &hi);
        free(px);
        CHECK(hi - lo > 0.05);
    }
    close_file(&f);
}

/* ---- FixBadPixelsConstant ---- */

static void test_bad_pixels(void)
{
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *clean = make_cfa(&none, scene_smooth, NULL);
    uint16_t *bad = malloc((size_t)RAW_W * RAW_H * sizeof *bad);
    memcpy(bad, clean, (size_t)RAW_W * RAW_H * sizeof *bad);
    /* Single dead photosites all over, including the corners and edges of the valid area, the
     * row and column where the tiles of the base meet, and a few pairs of neighbours. */
    uint32_t seed = 7, count = 0;
    for (int k = 0; k < 600; k++) {
        const uint32_t x = rnd(&seed) % ACT_W, y = rnd(&seed) % ACT_H;
        bad[(size_t)y * RAW_W + x] = 0;
        count++;
    }
    static const uint32_t fixed[][2] = {{0, 0}, {ACT_W - 1, 0}, {0, ACT_H - 1}, {ACT_W - 1, ACT_H - 1}, {CROP_X + 255, CROP_Y + 255},
                                        {CROP_X + 256, CROP_Y + 256}, {CROP_X + 255, 100}, {CROP_X + 256, 101}, {300, 200}, {301, 201},
                                        {302, 200}, {120, 80}, {122, 80}};
    for (size_t k = 0; k < sizeof fixed / sizeof fixed[0]; k++) bad[(size_t)fixed[k][1] * RAW_W + fixed[k][0]] = 0;
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_bad_constant(&ops.list[0], 0, 0, 0);
    file ref, fixed_f, raw_f;
    CHECK_EQ_INT(open_dng(&ref, clean, NULL, 0), OKP_OK);
    CHECK_EQ_INT(open_dng(&fixed_f, bad, &ops, 0), OKP_OK);
    CHECK_EQ_INT(open_dng(&raw_f, bad, NULL, 0), OKP_OK);
    /* Sensor repair is not a lens correction: no lens data, and it runs with every switch off. */
    okp_image_info info;
    okp_image_get_info(fixed_f.img, &info, NULL);
    CHECK_EQ_INT(info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA), 0);
    for (uint32_t s = 1; s <= 4; s *= 2) {
        uint32_t w, h;
        float *a = develop(&ref, s, 0, &w, &h), *b = develop(&fixed_f, s, 0, &w, &h), *c = develop(&raw_f, s, 0, &w, &h);
        double worst_fixed = 0, worst_raw = 0;
        for (size_t i = 0; i < (size_t)w * h * 3; i++) {
            if (fabs((double)a[i] - b[i]) > worst_fixed) worst_fixed = fabs((double)a[i] - b[i]);
            if (fabs((double)a[i] - c[i]) > worst_raw) worst_raw = fabs((double)a[i] - c[i]);
        }
        /* Rebuilt from the neighbours of a smooth scene: within one percent of white (the
         * demosaic filter spreads what is left of an estimate's error). A dead photosite left
         * alone is a black (or, after demosaicing, a coloured) speck. */
        CHECK(worst_fixed <= 0.01);
        CHECK(worst_raw >= 0.05);
        /* Tiles equal the whole image: the estimate reads past the rectangle when it has to. */
        okp__develop dv;
        okp_err err;
        CHECK_EQ_INT(okp__develop_init(&dv, fixed_f.img, 0, &err), OKP_OK);
        int same = 1;
        uint32_t rs = 99 + s;
        for (int k = 0; k < 40; k++) {
            const uint32_t rw = 1 + rnd(&rs) % 40, rh = 1 + rnd(&rs) % 40;
            const uint32_t rx = rnd(&rs) % (w - rw + 1), ry = rnd(&rs) % (h - rh + 1);
            float *part = malloc((size_t)rw * rh * 3 * sizeof *part);
            CHECK_EQ_INT(okp__develop_rect(&dv, s, rx, ry, rw, rh, part, (size_t)rw * 3, NULL, &err), OKP_OK);
            for (uint32_t j = 0; j < rh; j++)
                same &= memcmp(part + (size_t)j * rw * 3, b + ((size_t)(ry + j) * w + rx) * 3, (size_t)rw * 3 * sizeof(float)) == 0;
            free(part);
        }
        CHECK(same);
        okp__develop_free(&dv);
        free(a);
        free(b);
        free(c);
    }
    CHECK(count > 0);
    close_file(&ref);
    close_file(&fixed_f);
    close_file(&raw_f);
    free(clean);
    free(bad);
}

/* ---- the opcode parser and the policy ---- */

static okp__opcode op_of(uint32_t id, uint32_t flags, const uint8_t *p, uint32_t len)
{
    okp__opcode op;
    op.id = id;
    op.version = 0x01030000u;
    op.flags = flags;
    op.len = len;
    op.params = p;
    return op;
}

static void test_opcode_parsers(void)
{
    uint8_t b[512];
    okp__op_warp w;
    okp__op_radial r;
    okp__op_gainmap g;
    uint32_t constant, phase;

    /* WarpRectilinear: 4 + 48 n + 16 bytes, n = 1 or 3, finite numbers, a centre in the image. */
    memset(b, 0, sizeof b);
    tb_be32(b, 3);
    for (int p = 0; p < 3; p++) tb_be_double(b + 4 + 48 * p, 1.0 + p);
    tb_be_double(b + 4 + 144, 0.25);
    tb_be_double(b + 4 + 152, 0.75);
    okp__opcode op = op_of(1, 0, b, 164);
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), 0);
    CHECK(w.planes == 3 && w.kr[0][0] == 1.0 && w.kr[2][0] == 3.0 && w.cx == 0.25 && w.cy == 0.75);
    for (uint32_t len = 0; len < 164; len++) { /* every truncation */
        op.len = len;
        CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    }
    op.len = 165;
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    op.len = 164;
    tb_be32(b, 2); /* two planes: not a thing */
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    tb_be32(b, 0xffffffffu); /* a count that would overflow the length */
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    tb_be32(b, 3);
    tb_be_double(b + 4 + 16, NAN);
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    tb_be_double(b + 4 + 16, INFINITY);
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    tb_be_double(b + 4 + 16, 0.0);
    tb_be_double(b + 4 + 144, 1.5); /* a centre outside the image */
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);
    /* one plane fills all three */
    memset(b, 0, sizeof b);
    tb_be32(b, 1);
    tb_be_double(b + 4, 0.9);
    tb_be_double(b + 4 + 48, 0.5);
    tb_be_double(b + 4 + 56, 0.5);
    op = op_of(1, 0, b, 68);
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), 0);
    CHECK(w.planes == 1 && w.kr[1][0] == 0.9 && w.kr[2][0] == 0.9);
    op.params = NULL;
    CHECK_EQ_INT(okp__op_parse_warp(&op, &w), -1);

    /* FixVignetteRadial: exactly 56 bytes. */
    memset(b, 0, sizeof b);
    tb_be_double(b, 0.5);
    tb_be_double(b + 40, 0.5);
    tb_be_double(b + 48, 0.5);
    op = op_of(3, 0, b, 56);
    CHECK_EQ_INT(okp__op_parse_radial(&op, &r), 0);
    CHECK(r.k[0] == 0.5 && r.cx == 0.5);
    op.len = 55;
    CHECK_EQ_INT(okp__op_parse_radial(&op, &r), -1);
    op.len = 64;
    CHECK_EQ_INT(okp__op_parse_radial(&op, &r), -1);
    op.len = 56;
    tb_be_double(b + 8, NAN);
    CHECK_EQ_INT(okp__op_parse_radial(&op, &r), -1);

    /* FixBadPixelsConstant: 8 bytes, a Bayer phase of 0..3. */
    memset(b, 0, sizeof b);
    tb_be32(b, 7);
    tb_be32(b + 4, 2);
    op = op_of(4, 0, b, 8);
    CHECK_EQ_INT(okp__op_parse_bad_constant(&op, &constant, &phase), 0);
    CHECK(constant == 7 && phase == 2);
    tb_be32(b + 4, 4);
    CHECK_EQ_INT(okp__op_parse_bad_constant(&op, &constant, &phase), -1);
    op.len = 4;
    CHECK_EQ_INT(okp__op_parse_bad_constant(&op, &constant, &phase), -1);

    /* GainMap: a 76-byte header and exactly points_v * points_h * map_planes floats. */
    lb_list l;
    memset(&l, 0, sizeof l);
    const uint32_t area[4] = {0, 0, 100, 200};
    const float gains[6] = {1, 1.5f, 2, 1.25f, 1, 3};
    lb_gainmap(&l, 0, area, 2, 2, 2, 3, 1.0, 0.5, 0.0, 0.0, gains);
    uint8_t *q = l.b + 4 + 16;
    const uint32_t glen = 76 + 24;
    op = op_of(9, 0, q, glen);
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), 0);
    CHECK(g.bottom == 100 && g.right == 200 && g.points_v == 2 && g.points_h == 3 && g.row_pitch == 2 && g.spacing_h == 0.5);
    for (uint32_t len = 0; len < glen; len++) {
        op.len = len;
        CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    }
    op.len = glen + 4;
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    op.len = glen;
    /* Hostile headers: a point count whose product overflows 32 bits must not pass for the
     * 24 bytes that are there. */
    tb_be32(q + 32, 0x10000u);
    tb_be32(q + 36, 0x10000u);
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    tb_be32(q + 32, 0x80000002u);
    tb_be32(q + 36, 3);
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    tb_be32(q + 32, 2);
    tb_be32(q + 24, 0); /* a pitch of zero would divide by it */
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    tb_be32(q + 24, 2);
    tb_be32(q + 8, 0); /* bottom above top */
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    tb_be32(q + 8, 100);
    tb_be_double(q + 40, 0.0); /* two points, no spacing */
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    tb_be_double(q + 40, 1.0);
    lb_be_float(q + 76 + 8, -1.0f); /* a negative gain */
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    lb_be_float(q + 76 + 8, NAN);
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), -1);
    lb_be_float(q + 76 + 8, 2.0f);
    CHECK_EQ_INT(okp__op_parse_gainmap(&op, &g), 0);
}

/* What a file with the given lists is to the core: developable or not, and its lens data. */
static void expect_policy(const lb_ops *ops, int developable, uint32_t lens_flags, const char *what)
{
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *cfa = make_cfa(&none, scene_flat, NULL);
    file f;
    int rc = open_dng(&f, cfa, ops, 0);
    free(cfa);
    CHECK_EQ_INT(rc, OKP_OK); /* the file always opens: its metadata and preview are usable */
    if (!f.img) return;
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    const int got = (info.flags & OKP_IMG_DEVELOPABLE) != 0;
    const uint32_t lens = info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA);
    if (got != developable || lens != lens_flags) {
        okp_test_failures++;
        fprintf(stderr, "policy \"%s\": developable %d (want %d), lens flags 0x%x (want 0x%x)\n", what, got, developable,
                (unsigned)lens, (unsigned)lens_flags);
    }
    okp_test_checks++;
    const okp__container *ct = okp__image_container(f.img);
    okp_base *base = NULL;
    okp_err err;
    rc = okp_base_build(f.img, 2, OKP_LENS_ALL, NULL, &base, &err);
    if (developable) {
        CHECK(ct->reason == NULL);
        CHECK_EQ_INT(rc, OKP_OK);
    } else {
        CHECK_STR(ct->reason, "unsupported_opcode");
        CHECK_EQ_INT(rc, OKP_E_UNSUPPORTED);
        okp_buf meta = OKP_BUF_INIT;
        CHECK_EQ_INT(okp_meta_json(f.img, &meta, &err), OKP_OK);
        CHECK(meta.data && strstr((const char *)meta.data, "\"developable\":false,\"reason\":\"unsupported_opcode\""));
        okp_buf_free(&meta);
        /* and the lens state says which opcode, for the log */
        okp__lens *L = NULL;
        CHECK_EQ_INT(okp__lens_new(&L, ct, OKP_LENS_ALL, 2.0f, &err), OKP_E_UNSUPPORTED);
        CHECK(strstr(err.msg, "OpcodeList") != NULL);
        okp__lens_free(L);
    }
    okp_base_free(base);
    close_file(&f);
}

static void test_opcode_policy(void)
{
    const uint32_t D = OKP_IMG_LENS_DISTORTION, V = OKP_IMG_LENS_VIGNETTE, C = OKP_IMG_LENS_CA;
    lb_ops o;
#define FRESH memset(&o, 0, sizeof o)
    /* The lists of a Leica Q2: a bad-pixel constant and a three-plane warp, both mandatory. */
    FRESH;
    lb_bad_constant(&o.list[0], 0, 0, 2);
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    expect_policy(&o, 1, D | C, "Q2 lists");

    /* Every opcode id of DNG 1.4 and 1.6 that is not applied, in every list: skipped when
     * optional, not developable when mandatory. Also ids nobody has defined. */
    static const uint32_t ids[] = {2, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 99, 0, 0xffffffffu};
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++)
        for (int list = 0; list < 3; list++) {
            FRESH;
            lb_op(&o.list[list], ids[i], 1, 12);
            expect_policy(&o, 1, 0, "unknown, optional");
            FRESH;
            lb_op(&o.list[list], ids[i], 0, 12);
            expect_policy(&o, 0, 0, "unknown, mandatory");
            FRESH; /* bit 1 ("may be skipped for preview") alone does not make it optional */
            lb_op(&o.list[list], ids[i], 2, 12);
            expect_policy(&o, 0, 0, "unknown, preview-skippable only");
        }
    /* A known opcode in a list where it is not applied. */
    FRESH;
    lb_warp(&o.list[0], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    expect_policy(&o, 0, 0, "warp in list 1");
    FRESH;
    lb_warp(&o.list[1], 1, 3, WARP_KR, NULL, 0.5, 0.5);
    expect_policy(&o, 1, 0, "optional warp in list 2");
    FRESH;
    lb_bad_constant(&o.list[2], 0, 0, 0);
    expect_policy(&o, 0, 0, "bad pixels in list 3");
    FRESH;
    const uint32_t area[4] = {0, 0, ACT_H, ACT_W};
    const float one[4] = {1, 1, 1, 1};
    lb_gainmap(&o.list[2], 0, area, 1, 1, 2, 2, 1, 1, 0, 0, one);
    expect_policy(&o, 0, 0, "gain map in list 3");
    FRESH;
    lb_gainmap(&o.list[1], 0, area, 1, 1, 2, 2, 1, 1, 0, 0, one);
    expect_policy(&o, 1, V, "gain map in list 2");
    FRESH;
    lb_vignette(&o.list[0], 0, VIG_K, 0.5, 0.5);
    expect_policy(&o, 0, 0, "vignette in list 1");

    /* Parameters that do not parse or make no picture: the same rule. */
    static const double fold[3][4] = {{1, -3, 0, 0}, {1, -3, 0, 0}, {1, -3, 0, 0}};   /* r F(r) turns back */
    static const double tiny[3][4] = {{0.1, 0, 0, 0}, {0.1, 0, 0, 0}, {0.1, 0, 0, 0}}; /* a tenfold zoom    */
    static const double huge_kt[3][2] = {{5, 0}, {5, 0}, {5, 0}};
    FRESH;
    lb_warp(&o.list[2], 0, 3, fold, NULL, 0.5, 0.5);
    expect_policy(&o, 0, 0, "folding warp");
    FRESH;
    lb_warp(&o.list[2], 1, 3, fold, NULL, 0.5, 0.5);
    expect_policy(&o, 1, 0, "folding warp, optional");
    FRESH;
    lb_warp(&o.list[2], 0, 3, tiny, NULL, 0.5, 0.5);
    expect_policy(&o, 0, 0, "tenfold warp");
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, huge_kt, 0.5, 0.5);
    expect_policy(&o, 0, 0, "huge tangential terms");
    FRESH;
    lb_warp(&o.list[2], 0, 2, WARP_KR, NULL, 0.5, 0.5);
    expect_policy(&o, 0, 0, "two planes");
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    expect_policy(&o, 0, 0, "two warps");
    FRESH;
    static const double dark[5] = {-5, 0, 0, 0, 0}; /* a gain that goes through zero */
    lb_vignette(&o.list[2], 0, dark, 0.5, 0.5);
    expect_policy(&o, 0, 0, "vignette through zero");
    FRESH;
    lb_bad_constant(&o.list[0], 0, 0, 0);
    lb_bad_constant(&o.list[0], 0, 5, 0);
    expect_policy(&o, 0, 0, "two bad-pixel constants");
    FRESH;
    lb_bad_constant(&o.list[0], 0, 0, 0);
    lb_bad_constant(&o.list[0], 0, 0, 1);
    expect_policy(&o, 1, 0, "the same constant twice");

    /* A list that does not parse to its end: the count promises more than is there. */
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    o.list[2].count_override = 2;
    tb_be32(o.list[2].b, 2);
    expect_policy(&o, 0, 0, "truncated list");
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    tb_be32(o.list[2].b + 4 + 12, 0x7fffffffu); /* a parameter length past the end of the tag */
    expect_policy(&o, 0, 0, "opcode longer than the list");
    FRESH;
    o.list[0].len = 4; /* a list with no opcodes is fine */
    expect_policy(&o, 1, 0, "empty list");
    FRESH;
    o.list[0].len = 3; /* not even a count */
    expect_policy(&o, 0, 0, "three-byte list");

    /* A mandatory opcode that cannot be applied takes the supported ones down with it:
     * nothing is applied half. */
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    lb_op(&o.list[2], 8, 0, 12);
    expect_policy(&o, 0, 0, "warp plus mandatory MapPolynomial");
    FRESH;
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    lb_op(&o.list[2], 8, 1, 12);
    expect_policy(&o, 1, D | C, "warp plus optional MapPolynomial");
#undef FRESH
}

/* ---- Sony ---- */

/* Made-up tables of the shape the cameras write: 11 distortion knots from +5 % at the centre
 * to -12 % at the corner, 2 x 11 CA knots. */
static const int16_t SONY_DIST[11] = {900, 840, 700, 480, 200, -120, -480, -860, -1250, -1620, -1950};
static const int16_t SONY_CA[22] = {0, 900, 1000, 1100, 1150, 1200, 1300, 1500, 1800, 2200, 2700,
                                    0, -700, -800, -900, -950, -1000, -1100, -1200, -1300, -1500, -1700};

#define SONY_W 448u
#define SONY_H 288u

/* An ARW whose strip is flat blocks (ARW2 holds those exactly); the picture is not the point,
 * the tables are. Stored 448 x 288, default crop 416 x 272 at (12, 8). */
static int open_sony(file *f, const lb_sony *s)
{
    uint8_t *strip = malloc((size_t)SONY_W * SONY_H);
    for (uint32_t y = 0; y < SONY_H; y++)
        for (uint32_t bx = 0; bx < SONY_W / 16; bx++) {
            uint16_t codes[16];
            const uint16_t code = (uint16_t)(300 + 37 * ((bx * 7 + (y / 2) * 3) % 23));
            for (int i = 0; i < 16; i++) codes[i] = code;
            db_arw2_block(strip + (size_t)y * SONY_W + bx * 16, codes, 0, 1);
        }
    const int16_t wb[4] = {2048, 1024, 1024, 1536};
    lb_sony with = *s;
    with.has_default_crop = 1;
    with.default_crop[0] = 12;
    with.default_crop[1] = 8;
    with.default_crop[2] = 416;
    with.default_crop[3] = 272;
    size_t len;
    memset(f, 0, sizeof *f);
    f->bytes = lb_arw(strip, SONY_W, SONY_H, "DSC-RX100M7", wb, &with, &len);
    free(strip);
    f->ctx = okp_ctx_new(NULL);
    okp_err err;
    int rc = okp_open_mem(f->ctx, f->bytes, len, &f->img, &err);
    if (rc != OKP_OK) fprintf(stderr, "open: %s\n", err.msg);
    return rc;
}

static lb_sony sony_tables(int st_v, int st_c, int st_d)
{
    lb_sony s;
    memset(&s, 0, sizeof s);
    s.status_vignette = st_v;
    s.status_ca = st_c;
    s.status_distortion = st_d;
    s.n_distortion = 11;
    memcpy(s.distortion, SONY_DIST, sizeof SONY_DIST);
    s.n_ca = 22;
    memcpy(s.ca, SONY_CA, sizeof SONY_CA);
    s.n_vignette = 16;
    for (int i = 0; i < 16; i++) s.vignette[i] = (int16_t)(i * 400);
    return s;
}

static uint32_t lens_bits(const file *f)
{
    okp_image_info info;
    okp_image_get_info(f->img, &info, NULL);
    return info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA);
}

/* The status tags decide what is applied (lens.h): 0 = the camera did not correct, 255 = no
 * table; the vignetting table is never applied. */
static void test_sony_status(void)
{
    const uint32_t D = OKP_IMG_LENS_DISTORTION, C = OKP_IMG_LENS_CA;
    static const struct {
        int      v, c, d;
        uint32_t want;
    } cases[] = {
        {257, 1, 17, 0x50}, /* RX100 VII: D | C */
        {272, 1, 0, 0x40},  /* A7C II with distortion compensation off: CA only */
        {257, 0, 17, 0x10}, /* CA off in the camera */
        {511, 255, 255, 0}, /* adapted manual lens */
        {256, 1, 1, 0x50},  /* vignetting off in the camera: still never applied by the core */
        {-1, -1, -1, 0},    /* no status tags: nothing is known about the tables */
    };
    CHECK_EQ_INT(D | C, 0x50);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        lb_sony s = sony_tables(cases[i].v, cases[i].c, cases[i].d);
        file f;
        CHECK_EQ_INT(open_sony(&f, &s), OKP_OK);
        if (!f.img) continue;
        CHECK_EQ_INT(lens_bits(&f), cases[i].want);
        CHECK(okp__image_container(f.img)->reason == NULL);
        close_file(&f);
    }
    /* Tables that are all zero, too short, of odd length, or that fold the picture: no data. */
    lb_sony s = sony_tables(257, 1, 17);
    memset(s.distortion, 0, sizeof s.distortion);
    memset(s.ca, 0, sizeof s.ca);
    file f;
    CHECK_EQ_INT(open_sony(&f, &s), OKP_OK);
    CHECK_EQ_INT(lens_bits(&f), 0);
    close_file(&f);
    s = sony_tables(257, 1, 17);
    s.n_distortion = 1;
    s.n_ca = 21;
    CHECK_EQ_INT(open_sony(&f, &s), OKP_OK);
    CHECK_EQ_INT(lens_bits(&f), 0);
    close_file(&f);
    s = sony_tables(257, 255, 17);
    for (int i = 0; i < 11; i++) s.distortion[i] = (int16_t)(i < 5 ? 16000 : -16000); /* factor 1.98, then 0.02 */
    CHECK_EQ_INT(open_sony(&f, &s), OKP_OK);
    CHECK_EQ_INT(lens_bits(&f), 0);
    close_file(&f);
}

/* The Sony model through the kernels: a camera image (float RGB, no CFA in the way) of the
 * line scene seen through the tables, corrected by the lens state of a file that carries them.
 * Also: tiles equal the whole image for a Sony file, end to end. */
static void test_sony_model(void)
{
    lb_sony s = sony_tables(257, 1, 17);
    file f;
    CHECK_EQ_INT(open_sony(&f, &s), OKP_OK);
    if (!f.img) return;
    const okp__container *ct = okp__image_container(f.img);
    const uint32_t W = ct->img_rect[2], H = ct->img_rect[3];
    CHECK_EQ_INT(W, 416);
    CHECK_EQ_INT(H, 272);
    lens_ref L;
    ref_sony(&L, SONY_DIST, 11, SONY_CA, 11, W, H);
    /* The camera image: plane c at sensor pixel q shows the scene at the corrected point. */
    float *cam = malloc((size_t)W * H * 3 * sizeof *cam);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) {
                double px, py;
                ref_scene_point(&L, c, x + 0.5, y + 0.5, &px, &py);
                cam[((size_t)y * W + x) * 3 + (size_t)c] = (float)scene_grid(px, py);
            }
    static const struct {
        uint32_t flags;
        int      straight, registered;
    } cases[] = {{OKP_LENS_ALL, 1, 1}, {OKP_LENS_DISTORTION, 1, 0}, {OKP_LENS_CA, 0, 1}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp__lens *lens = NULL;
        okp_err err;
        CHECK_EQ_INT(okp__lens_new(&lens, ct, cases[i].flags, 2.0f, &err), OKP_OK);
        if (!lens) continue;
        CHECK_EQ_INT(lens->active, cases[i].flags & (OKP_LENS_DISTORTION | OKP_LENS_CA));
        float *out = malloc((size_t)W * H * 3 * sizeof *out), *scratch = malloc(okp__lens_scratch_floats(lens, W) * sizeof *scratch);
        const int32_t win[4] = {0, 0, (int32_t)W, (int32_t)H};
        okp__lens_rows(lens, 1, W, H, cam, (size_t)W * 3, win, 0, 0, W, H, out, (size_t)W * 3, scratch);
        const line_stats st = measure_lines(out, W, H, 1, W, H);
        CHECK(st.n >= 40);
        if (cases[i].straight) CHECK(st.worst <= 0.05);
        else CHECK(st.worst >= 4.0);
        if (cases[i].registered) CHECK(st.worst_ca <= 0.03);
        else CHECK(st.worst_ca >= 0.10); /* the tables put red and blue up to 0.3 px from green */
        if (cases[i].flags == OKP_LENS_CA) { /* green is not resampled */
            int same = 1;
            for (size_t k = 0; k < (size_t)W * H; k++) same &= out[k * 3 + 1] == cam[k * 3 + 1];
            CHECK(same);
        }
        if (i == 0) printf("     Sony tables: line error %.3f px, planes %.3f px apart\n", st.worst, st.worst_ca);
        free(out);
        free(scratch);
        okp__lens_free(lens);
    }
    free(cam);

    /* End to end on the file: any rectangle equals the whole image, at every scale. */
    for (uint32_t sc = 1; sc <= 8; sc *= 2) {
        uint32_t w, h;
        float *whole = develop(&f, sc, OKP_LENS_ALL, &w, &h), *plain = develop(&f, sc, 0, &w, &h);
        CHECK(whole && plain && memcmp(whole, plain, (size_t)w * h * 3 * sizeof(float)) != 0);
        okp__develop dv;
        okp_err err;
        CHECK_EQ_INT(okp__develop_init(&dv, f.img, OKP_LENS_ALL, &err), OKP_OK);
        uint32_t seed = 31 + sc;
        int same = 1;
        for (int k = 0; k < 20; k++) {
            const uint32_t rw = 1 + rnd(&seed) % (w < 60 ? w : 60), rh = 1 + rnd(&seed) % (h < 60 ? h : 60);
            const uint32_t rx = rnd(&seed) % (w - rw + 1), ry = rnd(&seed) % (h - rh + 1);
            float *part = malloc((size_t)rw * rh * 3 * sizeof *part);
            CHECK_EQ_INT(okp__develop_rect(&dv, sc, rx, ry, rw, rh, part, (size_t)rw * 3, NULL, &err), OKP_OK);
            for (uint32_t j = 0; j < rh; j++)
                same &= memcmp(part + (size_t)j * rw * 3, whole + ((size_t)(ry + j) * w + rx) * 3, (size_t)rw * 3 * sizeof(float)) == 0;
            free(part);
        }
        CHECK(same);
        okp__develop_free(&dv);
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(f.img, (int)sc, OKP_LENS_ALL, NULL, &base, &err), OKP_OK);
        if (base) {
            float *got = malloc((size_t)w * h * 3 * sizeof *got);
            CHECK_EQ_INT(okp__base_read_rect(base, 0, 0, w, h, got, (size_t)w * 3, 3, NULL, &err), OKP_OK);
            CHECK(memcmp(got, whole, (size_t)w * h * 3 * sizeof(float)) == 0);
            free(got);
            okp_base_free(base);
        }
        free(whole);
        free(plain);
    }
    close_file(&f);
}

/* ---- regression tests for lens edge cases, independent switches and leica-original ---- */

static const double NEG_VIG_K[5] = {1.0, 0.0, 0.0, 0.0, -0.5}; /* strictly in [1.0, 1.5] on r in [0, 1] */

static double shade_radial_neg_k4(double qx, double qy, int site)
{
    (void)site;
    const double cx = 0.5 * ACT_W, cy = 0.5 * ACT_H, m = hypot(cx, cy);
    const double dx = (qx + CROP_X - cx) / m, dy = (qy + CROP_Y - cy) / m, r2 = dx * dx + dy * dy;
    const double gain = 1.0 + r2 * (NEG_VIG_K[0] + r2 * r2 * r2 * r2 * NEG_VIG_K[4]);
    return 1.0 / gain;
}

/*
 * Regression: OpcodeList3 FixVignetteRadial BEFORE a pincushion WarpRectilinear.
 * When the warp reads past the base edge, okp__k_warp_row repeats the edge pixel (whose sensor
 * shading belongs to the edge, inside the active area). lens_row_gain must evaluate the pre-warp
 * radial gain at the clamped source coordinate rather than extrapolating past the active area
 * (where a valid polynomial can overshoot wildly or even go negative).
 */
static void test_vignette_before_pincushion_edge(void)
{
    static const double pin_mild[3][4] = {{1.0, 0.25, 0, 0}, {1.0, 0.25, 0, 0}, {1.0, 0.25, 0, 0}};
    static const double pin_strong[3][4] = {{1.0, 0.35, 0, 0}, {1.0, 0.35, 0, 0}, {1.0, 0.35, 0, 0}};
    lens_ref none;
    memset(&none, 0, sizeof none);

    /* Case 1: standard positive radial vignette before pincushion warp -> flat field stays flat. */
    uint16_t *cfa = make_cfa(&none, scene_flat, shade_radial);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_vignette(&ops.list[2], 0, VIG_K, 0.5, 0.5);
    lb_warp(&ops.list[2], 0, 3, pin_mild, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (f.img) {
        for (uint32_t s = 1; s <= 4; s *= 2) {
            uint32_t w, h;
            double lo, hi;
            float *px = develop(&f, s, OKP_LENS_ALL, &w, &h);
            flat_range(px, (size_t)w * h * 3, &lo, &hi);
            free(px);
            const double tol = s > 1 ? 0.0025 : 0.0008;
            if (lo < 0.3 - tol || hi > 0.3 + tol)
                fprintf(stderr, "     vignette+pincushion scale %u: range [%.5f, %.5f], want 0.3 +- %.4f\n", s, lo, hi, tol);
            CHECK(lo >= 0.3 - tol && hi <= 0.3 + tol);
        }
        close_file(&f);
    }

    /* Case 2: valid vignette with negative r^10 term before stronger pincushion warp -> must
     * stay flat at 0.3 and never evaluate negative gains outside the active area. */
    cfa = make_cfa(&none, scene_flat, shade_radial_neg_k4);
    memset(&ops, 0, sizeof ops);
    lb_vignette(&ops.list[2], 0, NEG_VIG_K, 0.5, 0.5);
    lb_warp(&ops.list[2], 0, 3, pin_strong, NULL, 0.5, 0.5);
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (f.img) {
        uint32_t w, h;
        double lo, hi;
        float *px = develop(&f, 1, OKP_LENS_ALL, &w, &h);
        flat_range(px, (size_t)w * h * 3, &lo, &hi);
        free(px);
        if (lo < 0.3 - 0.0008 || hi > 0.3 + 0.0008)
            fprintf(stderr, "     neg-k4 vignette+pincushion: range [%.5f, %.5f], want 0.3 +- 0.0008\n", lo, hi);
        CHECK(lo >= 0.3 - 0.0008 && hi <= 0.3 + 0.0008);
        close_file(&f);
    }
}

/*
 * Regression: CA-only (want_c && !want_d) on a plausible 3-plane DNG WarpRectilinear whose
 * green plane remains monotonic past r_max while red/blue polynomials diverge outside r_max.
 * Extending r_hi must check all three planes so red/blue factors never turn negative or fold.
 */
static void test_ca_only_r_hi_bounds(void)
{
    static const double kr[3][4] = {
        {0.60, 0.0, 0.0, -0.08}, /* on [0, 1]: f in [0.52, 0.60], h'(r) >= 0.04 > 0 */
        {0.60, 0.0, 0.0,  0.00}, /* constant 0.60, monotonic everywhere */
        {0.60, 0.0, 0.0,  0.08}, /* on [0, 1]: f in [0.60, 0.68], h'(r) >= 0.60 > 0 */
    };
    lens_ref none;
    memset(&none, 0, sizeof none);
    uint16_t *cfa = make_cfa(&none, scene_smooth, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, kr, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    okp_image_info info;
    okp_image_get_info(f.img, &info, NULL);
    CHECK((info.flags & OKP_IMG_DEVELOPABLE) && (info.flags & OKP_IMG_LENS_DISTORTION) && (info.flags & OKP_IMG_LENS_CA));
    okp__lens *lens = NULL;
    okp_err err;
    CHECK_EQ_INT(okp__lens_new(&lens, okp__image_container(f.img), OKP_LENS_CA, 2.0f, &err), OKP_OK);
    if (lens) {
        double min_r = 1e9, max_r = -1e9, min_b = 1e9, max_b = -1e9;
        for (size_t i = 0; i <= OKP__LENS_LUT_N; i++) {
            if (lens->fac[0][i] < min_r) min_r = lens->fac[0][i];
            if (lens->fac[0][i] > max_r) max_r = lens->fac[0][i];
            if (lens->fac[2][i] < min_b) min_b = lens->fac[2][i];
            if (lens->fac[2][i] > max_b) max_b = lens->fac[2][i];
            CHECK(lens->fac[1][i] == 1.0);
        }
        if (min_r <= 0.0 || max_b > 4.0)
            fprintf(stderr, "     CA-only LUT bounds: red [%.4f, %.4f], blue [%.4f, %.4f]\n", min_r, max_r, min_b, max_b);
        /* Every plane stays strictly positive and bounded; red never flips sign. */
        CHECK(min_r >= 0.25 && max_r <= 4.0);
        CHECK(min_b >= 0.25 && max_b <= 4.0);
        /* Top-left corner's red source coordinate must remain in the top-left quadrant, not flipped. */
        float xy[6];
        okp__lens_row_coords(lens, 1, 0, 0, 1, xy);
        CHECK(xy[0] < (float)(BASE_W / 2) && xy[1] < (float)(BASE_H / 2));
        CHECK(xy[2] == 0.0f && xy[3] == 0.0f); /* green untouched */
        okp__lens_free(lens);
    }
    close_file(&f);
}

/*
 * Independent lens switches across all 8 (D, V, C) combinations on a DNG with per-channel
 * radial + tangential CA and vignette, plus Sony CA-only / distortion-only no-data isolation
 * and nonzero ActiveArea origin alignment.
 */
static void test_independent_switches_and_active_origin(void)
{
    /* 1. DNG with radial + per-channel tangential CA (kt differs per plane) + List-2 vignette. */
    static const double kr[3][4] = {
        {1.003, -0.045, -0.050, 0.02},
        {0.999, -0.047, -0.048, 0.02},
        {0.995, -0.049, -0.046, 0.02},
    };
    static const double kt[3][2] = {
        {0.0055, -0.0040},
        {0.0035, -0.0025},
        {0.0015, -0.0010},
    };
    lens_ref L;
    ref_dng(&L, kr, kt, 0.48, 0.53);
    uint16_t *cfa = make_cfa(&L, scene_grid, shade_radial);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_vignette(&ops.list[1], 0, VIG_K, 0.5, 0.5);
    lb_warp(&ops.list[2], 0, 3, kr, kt, 0.48, 0.53);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (f.img) {
        okp_image_info info;
        okp_image_get_info(f.img, &info, NULL);
        CHECK_EQ_INT(info.flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA),
                     OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA);
        uint32_t w, h;
        float *px[8];
        for (uint32_t mask = 0; mask < 8; mask++) {
            px[mask] = develop_cam(&f, 1, mask, &w, &h);
            CHECK(px[mask] != NULL);
        }
        /* All 8 switch combinations are pairwise distinct. */
        const size_t bytes = (size_t)w * h * 3 * sizeof(float);
        for (uint32_t a = 0; a < 8; a++)
            for (uint32_t b = a + 1; b < 8; b++) CHECK(memcmp(px[a], px[b], bytes) != 0);

        /* CA alone (no D, no V) leaves green bit-identical to 0 while registering R/B to green. */
        int green_same = 1;
        for (size_t i = 0; i < (size_t)w * h; i++) green_same &= px[OKP_LENS_CA][i * 3 + 1] == px[0][i * 3 + 1];
        CHECK(green_same);
        /* CA + V (no D) leaves green bit-identical to V alone. */
        green_same = 1;
        for (size_t i = 0; i < (size_t)w * h; i++)
            green_same &= px[OKP_LENS_CA | OKP_LENS_VIGNETTE][i * 3 + 1] == px[OKP_LENS_VIGNETTE][i * 3 + 1];
        CHECK(green_same);

        const line_stats st_none = measure_grid(px[0], w, h, 1);
        const line_stats st_d = measure_grid(px[OKP_LENS_DISTORTION], w, h, 1);
        const line_stats st_c = measure_grid(px[OKP_LENS_CA], w, h, 1);
        const line_stats st_v = measure_grid(px[OKP_LENS_VIGNETTE], w, h, 1);
        const line_stats st_dc = measure_grid(px[OKP_LENS_DISTORTION | OKP_LENS_CA], w, h, 1);
        const line_stats st_all = measure_grid(px[OKP_LENS_ALL], w, h, 1);
        /* D straightens green; without D lines stay bent; C registers R/B (incl. tangential CA). */
        CHECK(st_none.worst >= 4.0 && st_v.worst >= 4.0 && st_c.worst >= 4.0);
        CHECK(st_d.worst <= 0.10 && st_dc.worst <= 0.10 && st_all.worst <= 0.10);
        CHECK(st_d.worst_ca >= 0.40);
        CHECK(st_c.worst_ca <= 0.25 && st_dc.worst_ca <= 0.20 && st_all.worst_ca <= 0.20);
        /* Vignette brightens corners independently of D/C. */
        const size_t corner = 0, centre = ((size_t)(h / 2) * w + w / 2) * 3;
        CHECK(px[OKP_LENS_VIGNETTE][corner + 1] > px[0][corner + 1] * 1.4f);
        CHECK(px[OKP_LENS_ALL][corner + 1] > px[OKP_LENS_DISTORTION | OKP_LENS_CA][corner + 1] * 1.4f);
        CHECK(fabsf(px[OKP_LENS_VIGNETTE][centre + 1] - px[0][centre + 1]) < 0.01f);

        for (uint32_t mask = 0; mask < 8; mask++) free(px[mask]);
        close_file(&f);
    }

    /* 2. Sony ARW with CA-only (status_distortion = 0, status_ca = 1): D and V flags are exact no-ops. */
    {
        lb_sony s = sony_tables(272, 1, 0);
        file sf;
        CHECK_EQ_INT(open_sony(&sf, &s), OKP_OK);
        if (sf.img) {
            CHECK_EQ_INT(lens_bits(&sf), OKP_IMG_LENS_CA);
            uint32_t w, h;
            float *p0 = develop(&sf, 2, 0, &w, &h);
            float *pd = develop(&sf, 2, OKP_LENS_DISTORTION, &w, &h);
            float *pv = develop(&sf, 2, OKP_LENS_VIGNETTE, &w, &h);
            float *pc = develop(&sf, 2, OKP_LENS_CA, &w, &h);
            float *pa = develop(&sf, 2, OKP_LENS_ALL, &w, &h);
            const size_t bytes = (size_t)w * h * 3 * sizeof(float);
            CHECK(memcmp(p0, pd, bytes) == 0);
            CHECK(memcmp(p0, pv, bytes) == 0);
            CHECK(memcmp(pc, pa, bytes) == 0);
            CHECK(memcmp(p0, pc, bytes) != 0);
            free(p0);
            free(pd);
            free(pv);
            free(pc);
            free(pa);
            close_file(&sf);
        }
    }

    /* 3. Sony ARW with distortion-only (status_distortion = 17, status_ca = 0): C and V are exact no-ops. */
    {
        lb_sony s = sony_tables(257, 0, 17);
        file sf;
        CHECK_EQ_INT(open_sony(&sf, &s), OKP_OK);
        if (sf.img) {
            CHECK_EQ_INT(lens_bits(&sf), OKP_IMG_LENS_DISTORTION);
            uint32_t w, h;
            float *p0 = develop(&sf, 2, 0, &w, &h);
            float *pc = develop(&sf, 2, OKP_LENS_CA, &w, &h);
            float *pv = develop(&sf, 2, OKP_LENS_VIGNETTE, &w, &h);
            float *pd = develop(&sf, 2, OKP_LENS_DISTORTION, &w, &h);
            float *pa = develop(&sf, 2, OKP_LENS_ALL, &w, &h);
            const size_t bytes = (size_t)w * h * 3 * sizeof(float);
            CHECK(memcmp(p0, pc, bytes) == 0);
            CHECK(memcmp(p0, pv, bytes) == 0);
            CHECK(memcmp(pd, pa, bytes) == 0);
            CHECK(memcmp(p0, pd, bytes) != 0);
            free(p0);
            free(pc);
            free(pv);
            free(pd);
            free(pa);
            close_file(&sf);
        }
    }

    /* 4. Nonzero ActiveArea origin (top=12, left=16) + asymmetric DefaultCrop inside it:
     * FixVignetteRadial (List 2 and List 3) and WarpRectilinear align to the active area. */
    {
        const uint32_t ax0 = 16, ay0 = 12, aw = 480, ah = 328, cx0 = 10, cy0 = 8, bw = 448, bh = 304;
        uint16_t *ncfa = malloc((size_t)RAW_W * RAW_H * sizeof *ncfa);
        const double vcx = 0.5 * aw, vcy = 0.5 * ah, vm = hypot(vcx, vcy);
        for (uint32_t y = 0; y < RAW_H; y++)
            for (uint32_t x = 0; x < RAW_W; x++) {
                static const int colour[4] = {0, 1, 1, 2};
                const int c = colour[(x & 1) + 2 * (y & 1)];
                const double ax = (double)x - (double)ax0 + 0.5, ay = (double)y - (double)ay0 + 0.5;
                const double dx = (ax - vcx) / vm, dy = (ay - vcy) / vm, r2 = dx * dx + dy * dy;
                const double g = 1.0 + r2 * (VIG_K[0] + r2 * (VIG_K[1] + r2 * VIG_K[2]));
                const double v = (0.3 / g) * NEUTRAL[c];
                ncfa[(size_t)y * RAW_W + x] = (uint16_t)(512.0 + v * (16383.0 - 512.0) + 0.5);
            }
        for (int list = 1; list <= 2; list++) {
            lb_ops nops;
            memset(&nops, 0, sizeof nops);
            lb_vignette(&nops.list[list], 0, VIG_K, 0.5, 0.5);
            bb_opts o = BB_DEFAULTS;
            o.has_active = 1;
            o.active[0] = ay0;
            o.active[1] = ax0;
            o.active[2] = ay0 + ah;
            o.active[3] = ax0 + aw;
            o.has_crop = 1;
            o.crop[0] = cx0;
            o.crop[1] = cy0;
            o.crop[2] = bw;
            o.crop[3] = bh;
            o.extra = lb_extra;
            o.extra_arg = &nops;
            size_t len;
            file nf;
            memset(&nf, 0, sizeof nf);
            nf.bytes = bb_dng(ncfa, RAW_W, RAW_H, &o, &len);
            nf.ctx = okp_ctx_new(NULL);
            okp_err err;
            CHECK_EQ_INT(okp_open_mem(nf.ctx, nf.bytes, len, &nf.img, &err), OKP_OK);
            if (nf.img) {
                uint32_t w, h;
                double lo, hi;
                float *p = develop(&nf, 1, OKP_LENS_VIGNETTE, &w, &h);
                CHECK_EQ_INT(w, bw);
                CHECK_EQ_INT(h, bh);
                flat_range(p, (size_t)w * h * 3, &lo, &hi);
                free(p);
                CHECK(lo >= 0.3 - 0.0008 && hi <= 0.3 + 0.0008);
            }
            close_file(&nf);
        }
        free(ncfa);
    }
}

typedef struct q2_jpeg_extra {
    lb_ops         ops;
    const uint8_t *jpeg;
    size_t         jpeg_len;
    uint32_t       jpeg_w, jpeg_h;
} q2_jpeg_extra;

static void q2_extra_fn(tb_file *f, int ifd0, void *arg)
{
    const q2_jpeg_extra *ex = arg;
    lb_extra(f, ifd0, (void *)(uintptr_t)&ex->ops);
    if (ex->jpeg && ex->jpeg_len) {
        int sub = tb_ifd(f);
        int jblob = tb_blob(f, ex->jpeg, ex->jpeg_len);
        uint32_t jlen = (uint32_t)ex->jpeg_len;
        tb_u32(f, sub, 0x00FE, 1, (uint32_t[]){1}); /* reduced/preview subfile */
        tb_u32(f, sub, 0x0100, 1, &ex->jpeg_w);
        tb_u32(f, sub, 0x0101, 1, &ex->jpeg_h);
        tb_u16(f, sub, 0x0103, 1, (uint16_t[]){7}); /* JPEG */
        tb_ref(f, sub, 0x0201, TB_BLOB, jblob);
        tb_u32(f, sub, 0x0202, 1, &jlen);
        tb_ref(f, ifd0, 0x014A, TB_IFD, sub); /* SubIFDs */
    }
}

static int vec_write(void *user, const uint8_t *data, size_t len)
{
    okp_buf *b = user;
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 16384;
        while (cap < b->len + len) cap *= 2;
        uint8_t *p = realloc(b->data, cap);
        if (!p) return 1;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

/*
 * Leica Original JPEG: okp_params_lens_flags ignores RAW lens switches for profile
 * "leica-original" (always returning OKP_BASE_CAMERA_JPEG), okp_base_build rejects mixed
 * OKP_BASE_CAMERA_JPEG | OKP_LENS_*, and rendering a Q2 with a full-frame embedded JPEG is
 * invariant to lens.distortion/vignette/ca toggles while switching to RAW ("auto") respects them.
 */
static void test_leica_original_ignores_raw_lens_flags(void)
{
    /* 1. okp_params_lens_flags: all 8 RAW switch combinations collapse to OKP_BASE_CAMERA_JPEG. */
    for (uint32_t mask = 0; mask < 8; mask++) {
        okp_params p;
        okp_params_init(&p);
        p.lens_distortion = (uint8_t)((mask & OKP_LENS_DISTORTION) != 0);
        p.lens_vignette = (uint8_t)((mask & OKP_LENS_VIGNETTE) != 0);
        p.lens_ca = (uint8_t)((mask & OKP_LENS_CA) != 0);
        CHECK_EQ_INT(okp_params_lens_flags(&p), mask);
        strcpy(p.profile, "leica-original");
        CHECK_EQ_INT(okp_params_lens_flags(&p), OKP_BASE_CAMERA_JPEG);
    }

    /* 2. Synthetic LEICA Q2 DNG with BOTH a strong WarpRectilinear and a full-frame JPEG. */
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_grid, NULL);

    /* Encode a distinct full-frame BASE_W x BASE_H RGB8 JPEG (solid warm colour). */
    uint8_t *jrgb = malloc((size_t)BASE_W * BASE_H * 3);
    for (size_t i = 0; i < (size_t)BASE_W * BASE_H; i++) {
        jrgb[i * 3 + 0] = 200;
        jrgb[i * 3 + 1] = 120;
        jrgb[i * 3 + 2] = 60;
    }
    okp_pixels jpx = {jrgb, BASE_W, BASE_H, (size_t)BASE_W * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_buf jbuf = OKP_BUF_INIT;
    okp_err err;
    CHECK_EQ_INT(okp_jpeg_encode(&jpx, NULL, vec_write, &jbuf, &err), OKP_OK);
    free(jrgb);

    q2_jpeg_extra ex;
    memset(&ex, 0, sizeof ex);
    lb_warp(&ex.ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    ex.jpeg = jbuf.data;
    ex.jpeg_len = jbuf.len;
    ex.jpeg_w = BASE_W;
    ex.jpeg_h = BASE_H;

    bb_opts o = BB_DEFAULTS;
    o.has_active = 1;
    o.active[0] = 0;
    o.active[1] = 0;
    o.active[2] = ACT_H;
    o.active[3] = ACT_W;
    o.has_crop = 1;
    o.crop[0] = CROP_X;
    o.crop[1] = CROP_Y;
    o.crop[2] = BASE_W;
    o.crop[3] = BASE_H;
    o.extra = q2_extra_fn;
    o.extra_arg = &ex;
    size_t len;
    file f;
    memset(&f, 0, sizeof f);
    f.bytes = bb_dng(cfa, RAW_W, RAW_H, &o, &len);
    f.ctx = okp_ctx_new(NULL);
    CHECK_EQ_INT(okp_open_mem(f.ctx, f.bytes, len, &f.img, &err), OKP_OK);

    if (f.img) {
        /* Default params for a Q2 with a full-frame JPEG select leica-original. */
        okp_buf def = OKP_BUF_INIT;
        CHECK_EQ_INT(okp_params_default(f.img, &def, &err), OKP_OK);
        CHECK(def.data && strstr((const char *)def.data, "\"profile\":\"leica-original\"") != NULL);
        okp_params p_on, p_off, p_raw_on, p_raw_off;
        CHECK_EQ_INT(okp_params_parse((const char *)def.data, def.len, &p_on, &err), OKP_OK);
        okp_buf_free(&def);

        p_off = p_on;
        p_off.lens_distortion = p_off.lens_vignette = p_off.lens_ca = 0;
        CHECK_EQ_INT(okp_params_lens_flags(&p_on), OKP_BASE_CAMERA_JPEG);
        CHECK_EQ_INT(okp_params_lens_flags(&p_off), OKP_BASE_CAMERA_JPEG);

        /* Mixing OKP_BASE_CAMERA_JPEG with any RAW lens flag is rejected. */
        okp_base *bad_base = NULL;
        CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_BASE_CAMERA_JPEG | OKP_LENS_DISTORTION, NULL, &bad_base, &err),
                     OKP_E_INVALID);
        CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_BASE_CAMERA_JPEG | OKP_LENS_CA, NULL, &bad_base, &err), OKP_E_INVALID);
        CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_BASE_CAMERA_JPEG | OKP_LENS_VIGNETTE, NULL, &bad_base, &err),
                     OKP_E_INVALID);

        /* Leica Original bases with RAW flags all-on vs all-off render bit-identical JPEG pixels. */
        okp_base *b_on = NULL, *b_off = NULL, *b_raw_on = NULL, *b_raw_off = NULL;
        CHECK_EQ_INT(okp_base_build(f.img, 2, okp_params_lens_flags(&p_on), NULL, &b_on, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(f.img, 2, okp_params_lens_flags(&p_off), NULL, &b_off, &err), OKP_OK);
        okp_params_init(&p_raw_on);
        p_raw_on.look = OKP_LOOK_LINEAR;
        p_raw_off = p_raw_on;
        p_raw_off.lens_distortion = p_raw_off.lens_vignette = p_raw_off.lens_ca = 0;
        CHECK_EQ_INT(okp_base_build(f.img, 2, okp_params_lens_flags(&p_raw_on), NULL, &b_raw_on, &err), OKP_OK);
        CHECK_EQ_INT(okp_base_build(f.img, 2, okp_params_lens_flags(&p_raw_off), NULL, &b_raw_off, &err), OKP_OK);
        if (b_on && b_off && b_raw_on && b_raw_off) {
            const uint32_t ow = 120, oh = 80;
            const size_t nbytes = (size_t)ow * oh * 3;
            uint8_t *r_on = malloc(nbytes), *r_off = malloc(nbytes);
            uint8_t *r_ron = malloc(nbytes), *r_roff = malloc(nbytes);
            okp_view v = {0, 0, 1, 1, ow, oh, 0, OKP_CS_SRGB};
            CHECK_EQ_INT(okp_render(b_on, &p_on, &v, OKP_PIX_RGB8, r_on, ow * 3, NULL, &err), OKP_OK);
            CHECK_EQ_INT(okp_render(b_off, &p_off, &v, OKP_PIX_RGB8, r_off, ow * 3, NULL, &err), OKP_OK);
            CHECK_EQ_INT(okp_render(b_raw_on, &p_raw_on, &v, OKP_PIX_RGB8, r_ron, ow * 3, NULL, &err), OKP_OK);
            CHECK_EQ_INT(okp_render(b_raw_off, &p_raw_off, &v, OKP_PIX_RGB8, r_roff, ow * 3, NULL, &err), OKP_OK);
            /* Leica Original: identical pixels regardless of RAW lens flags, matching the warm JPEG. */
            CHECK(memcmp(r_on, r_off, nbytes) == 0);
            CHECK(abs((int)r_on[(oh / 2 * ow + ow / 2) * 3 + 0] - 200) <= 3);
            CHECK(abs((int)r_on[(oh / 2 * ow + ow / 2) * 3 + 1] - 120) <= 3);
            CHECK(abs((int)r_on[(oh / 2 * ow + ow / 2) * 3 + 2] - 60) <= 3);
            /* RAW path: distinct from Leica Original, and lens flags DO change the rendered image. */
            CHECK(memcmp(r_on, r_ron, nbytes) != 0);
            CHECK(memcmp(r_ron, r_roff, nbytes) != 0);
            free(r_on);
            free(r_off);
            free(r_ron);
            free(r_roff);
        }
        okp_base_free(b_on);
        okp_base_free(b_off);
        okp_base_free(b_raw_on);
        okp_base_free(b_raw_off);
    }
    close_file(&f);
    free(jbuf.data);

    /* 3. A Q2 DNG without a full-frame JPEG rejects OKP_BASE_CAMERA_JPEG. */
    file no_jpeg;
    lb_ops plain_ops;
    memset(&plain_ops, 0, sizeof plain_ops);
    lb_warp(&plain_ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    CHECK_EQ_INT(open_dng(&no_jpeg, cfa, &plain_ops, 0), OKP_OK);
    free(cfa);
    if (no_jpeg.img) {
        okp_base *b = NULL;
        CHECK_EQ_INT(okp_base_build(no_jpeg.img, 2, OKP_BASE_CAMERA_JPEG, NULL, &b, &err), OKP_E_UNSUPPORTED);
        CHECK(b == NULL);
        close_file(&no_jpeg);
    }
}

/*
 * Combined lens + colour adjustments: lens switches and colour sliders (saturation -100 + HSL
 * lightness B&W mixer, exposure) interact consistently across the full okp_render pipeline.
 */
static void test_lens_and_colour_combined(void)
{
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_grid, NULL);
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;

    okp_base *b_all = NULL, *b_dist = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_LENS_ALL, NULL, &b_all, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(f.img, 2, OKP_LENS_DISTORTION, NULL, &b_dist, &err), OKP_OK);
    if (b_all && b_dist) {
        const uint32_t ow = BASE_W / 2, oh = BASE_H / 2;
        okp_view v = {0, 0, 1, 1, ow, oh, 0, OKP_CS_SRGB};
        uint16_t *px_all = malloc((size_t)ow * oh * 3 * sizeof *px_all);
        uint16_t *px_dist = malloc((size_t)ow * oh * 3 * sizeof *px_dist);
        okp_params p;
        okp_params_init(&p);
        p.look = OKP_LOOK_LINEAR;
        p.exposure = 0.5f;
        /* With colour saturation boost, CA-off shows stronger colour fringing than CA-on. */
        p.saturation = 60.0f;
        CHECK_EQ_INT(okp_render(b_all, &p, &v, OKP_PIX_RGB16, (uint8_t *)px_all, (size_t)ow * 6, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp_render(b_dist, &p, &v, OKP_PIX_RGB16, (uint8_t *)px_dist, (size_t)ow * 6, NULL, &err), OKP_OK);
        double max_chroma_all = 0, max_chroma_dist = 0;
        for (size_t i = 0; i < (size_t)ow * oh; i++) {
            const double ca = fabs((double)px_all[i * 3 + 0] - (double)px_all[i * 3 + 2]);
            const double cd = fabs((double)px_dist[i * 3 + 0] - (double)px_dist[i * 3 + 2]);
            if (ca > max_chroma_all) max_chroma_all = ca;
            if (cd > max_chroma_dist) max_chroma_dist = cd;
        }
        CHECK(max_chroma_dist > max_chroma_all * 1.5);

        /* With saturation = -100 and aggressive HSL lightness B&W mixer, BOTH bases render
         * strictly neutral (R == G == B) in every single pixel, even over CA fringes. */
        p.saturation = -100.0f;
        p.hsl_l[0] = 100.0f;
        p.hsl_l[5] = -100.0f;
        p.hsl_h[0] = 80.0f;
        p.hsl_s[5] = 80.0f;
        CHECK_EQ_INT(okp_render(b_all, &p, &v, OKP_PIX_RGB16, (uint8_t *)px_all, (size_t)ow * 6, NULL, &err), OKP_OK);
        CHECK_EQ_INT(okp_render(b_dist, &p, &v, OKP_PIX_RGB16, (uint8_t *)px_dist, (size_t)ow * 6, NULL, &err), OKP_OK);
        int all_mono = 1, dist_mono = 1;
        for (size_t i = 0; i < (size_t)ow * oh; i++) {
            all_mono &= px_all[i * 3 + 0] == px_all[i * 3 + 1] && px_all[i * 3 + 1] == px_all[i * 3 + 2];
            dist_mono &= px_dist[i * 3 + 0] == px_dist[i * 3 + 1] && px_dist[i * 3 + 1] == px_dist[i * 3 + 2];
        }
        CHECK(all_mono);
        CHECK(dist_mono);
        free(px_all);
        free(px_dist);
    }
    okp_base_free(b_all);
    okp_base_free(b_dist);
    close_file(&f);
}

/* ---- the kernels on their own ---- */

static void test_kernels(void)
{
    /* A 12 x 9 image of a plane v = 3 x + 5 y + channel: cubic interpolation reproduces a
     * plane exactly, wherever the position falls, and the limit to the four neighbours does
     * not bite on one. */
    enum { W = 12, H = 9 };
    float src[W * H * 3];
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) src[(y * W + x) * 3 + c] = (float)(3 * x + 5 * y + c);
    const int32_t win[4] = {0, 0, W, H};
    float xy[6], out[3];
    /* an interior position, the three channels together */
    xy[0] = 4.25f;
    xy[1] = 3.75f;
    okp__k_warp_row(src, W * 3, win, W, H, xy, 1, out, 1);
    for (int c = 0; c < 3; c++) CHECK_NEAR(out[c], 3 * 4.25 + 5 * 3.75 + c, 1e-4);
    /* a position per plane */
    const float pos[3][2] = {{2.5f, 2.0f}, {7.0f, 5.5f}, {9.125f, 1.875f}};
    memcpy(xy, pos, sizeof pos);
    okp__k_warp_row(src, W * 3, win, W, H, xy, 3, out, 1);
    for (int c = 0; c < 3; c++) CHECK_NEAR(out[c], 3 * pos[c][0] + 5 * pos[c][1] + c, 1e-4);
    /* a pixel centre is that pixel, bit for bit */
    xy[0] = 6.0f;
    xy[1] = 4.0f;
    okp__k_warp_row(src, W * 3, win, W, H, xy, 1, out, 1);
    CHECK(memcmp(out, src + (4 * W + 6) * 3, sizeof out) == 0);
    /* outside the image, however far, and NaN: the edge pixel (never a read out of bounds) */
    static const float wild[][2] = {{-1e30f, -5.0f}, {1e30f, 1e30f}, {-0.5f, 100.0f}, {NAN, NAN}, {INFINITY, -INFINITY}};
    for (size_t i = 0; i < sizeof wild / sizeof wild[0]; i++) {
        xy[0] = wild[i][0];
        xy[1] = wild[i][1];
        okp__k_warp_row(src, W * 3, win, W, H, xy, 1, out, 1);
        CHECK(isfinite(out[0]) && out[0] >= 0.0f && out[0] <= src[(H * W - 1) * 3]);
    }
    /* Limited overshoot: across a step from 0.1 to 2.0 (a blown highlight beside a shadow) the
     * result leaves the two values by an eighth at most. Plain Catmull-Rom dips to -0.04, a
     * black line; the limit keeps it at 0.0875, 0.2 stops under the shadow. */
    float step[W * 3 * 4];
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) step[(y * W + x) * 3 + c] = x < 6 ? 0.1f : 2.0f;
    const int32_t swin[4] = {0, 0, W, 4};
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i <= 80; i++) {
        xy[0] = 3.0f + (float)i * 0.075f;
        xy[1] = 1.5f;
        okp__k_warp_row(step, W * 3, swin, W, 4, xy, 1, out, 1);
        if (out[0] < lo) lo = out[0];
        if (out[0] > hi) hi = out[0];
    }
    CHECK_NEAR(lo, 0.1 * (1 - OKP__LENS_OVERSHOOT), 1e-6);
    CHECK(hi > 2.05f && hi <= 2.0f * (1 + OKP__LENS_OVERSHOOT)); /* 7 % above, as the cubic has it: inside the limit */
    /* A peak between two pixels is rebuilt: samples of a narrow bump at -1.5, -0.5, 0.5, 1.5
     * from its top; the value at the top is above both of its neighbours. */
    float bump[W * 3 * 4];
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) bump[(y * W + x) * 3 + c] = (float)(0.2 + 0.6 * exp(-(x - 5.5) * (x - 5.5) / 4.0));
    xy[0] = 5.5f;
    xy[1] = 1.5f;
    okp__k_warp_row(bump, W * 3, swin, W, 4, xy, 1, out, 1);
    CHECK(out[0] > bump[5 * 3] + 0.01f && out[0] < 0.8f);
    /* the gain kernel: a product, capped, and a NaN becomes the cap */
    float rgb[9] = {0.1f, 0.2f, 0.3f, 1.0f, 2.0f, 3.0f, NAN, -1.0f, 0.5f};
    const float gain[9] = {2.0f, 2.0f, 2.0f, 1.5f, 1.5f, 1.5f, 1.0f, 1.0f, 3.0f};
    okp__k_gain_row(rgb, gain, 3, 2.5f);
    CHECK(rgb[0] == 0.2f && rgb[1] == 0.4f && rgb[2] == 0.6f && rgb[3] == 1.5f && rgb[4] == 2.5f && rgb[5] == 2.5f);
    CHECK(rgb[6] == 2.5f && rgb[7] == -1.0f && rgb[8] == 1.5f);
}

/* The window okp__lens_window reports is exact: warping from a copy of the camera image that
 * holds nothing but the window (poison around it) gives the same pixels. */
static void test_window_is_exact(void)
{
    lb_ops ops;
    memset(&ops, 0, sizeof ops);
    lb_warp(&ops.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    lens_ref L;
    ref_dng(&L, WARP_KR, NULL, 0.5, 0.5);
    uint16_t *cfa = make_cfa(&L, scene_smooth, NULL);
    file f;
    CHECK_EQ_INT(open_dng(&f, cfa, &ops, 0), OKP_OK);
    free(cfa);
    if (!f.img) return;
    okp__lens *lens = NULL;
    okp_err err;
    CHECK_EQ_INT(okp__lens_new(&lens, okp__image_container(f.img), OKP_LENS_ALL, 2.0f, &err), OKP_OK);
    const uint32_t W = BASE_W, H = BASE_H;
    float *cam = malloc((size_t)W * H * 3 * sizeof *cam), *poison = malloc((size_t)W * H * 3 * sizeof *poison);
    uint32_t seed = 5;
    /* Scene-linear data can be negative or much brighter than display white. */
    for (size_t i = 0; i < (size_t)W * H * 3; i++) cam[i] = ((float)(rnd(&seed) % 6000) - 1000.0f) / 1000.0f;
    float *scratch = malloc(okp__lens_scratch_floats(lens, W) * sizeof *scratch);
    okp__export_gpu *gpu = okp__gpu_new(lens, 2);
    if (getenv("OKPHOTOS_TEST_REQUIRE_GPU")) CHECK(gpu != NULL);
    const char *mode = getenv("OKPHOTOS_EXPORT_GPU");
    if (mode && !strcmp(mode, "0")) CHECK(!gpu && !okp_export_gpu_available());
    const int32_t all[4] = {0, 0, (int32_t)W, (int32_t)H};
    for (int k = 0; k < 34; k++) {
        const uint32_t rw = 1 + rnd(&seed) % 90, rh = 1 + rnd(&seed) % 90;
        uint32_t rx = rnd(&seed) % (W - rw + 1), ry = rnd(&seed) % (H - rh + 1);
        if (k >= 30) { /* All four corners, including clamped footprints. */
            rx = k & 1 ? W - rw : 0;
            ry = k & 2 ? H - rh : 0;
        }
        int32_t win[4];
        okp__lens_window(lens, 1, W, H, rx, ry, rw, rh, scratch, win);
        CHECK(win[0] >= 0 && win[1] >= 0 && win[2] >= 1 && win[3] >= 1 && win[0] + win[2] <= (int32_t)W && win[1] + win[3] <= (int32_t)H);
        /* everything outside the window: NaN */
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) {
                const int in = (int32_t)x >= win[0] && (int32_t)y >= win[1] && (int32_t)x < win[0] + win[2] && (int32_t)y < win[1] + win[3];
                for (int c = 0; c < 3; c++) poison[((size_t)y * W + x) * 3 + (size_t)c] = in ? cam[((size_t)y * W + x) * 3 + (size_t)c] : NAN;
            }
        float *a = malloc((size_t)rw * rh * 3 * sizeof *a), *b = malloc((size_t)rw * rh * 3 * sizeof *b);
        okp__lens_rows(lens, 1, W, H, cam, (size_t)W * 3, all, rx, ry, rw, rh, a, (size_t)rw * 3, scratch);
        okp__lens_rows(lens, 1, W, H, poison, (size_t)W * 3, all, rx, ry, rw, rh, b, (size_t)rw * 3, scratch);
        CHECK(memcmp(a, b, (size_t)rw * rh * 3 * sizeof(float)) == 0);
        if (gpu) {
            /* Compact tile against the CPU whole-image reference, including
             * odd sizes, nonzero window offsets and partial thread groups. */
            lens->gpu = gpu;
            const size_t stride = (size_t)win[2] * 3;
            for (int32_t j = 0; j < win[3]; j++)
                memcpy(poison + j * stride, cam + ((size_t)(win[1] + j) * W + win[0]) * 3, stride * sizeof(float));
            memset(b, 0, (size_t)rw * rh * 3 * sizeof(float));
            okp__lens_rows(lens, 1, W, H, poison, stride, win, rx, ry, rw, rh, b, (size_t)rw * 3, scratch);
            CHECK_EQ_INT(okp__gpu_tiles(gpu), k + 1);
            /* A padded subrectangle cannot publish partial results or count as GPU. */
            CHECK(!okp__gpu_warp(lens, W, H, poison, stride, win, rx, ry, rw, rh, b, (size_t)rw * 3 + 1));
            CHECK_EQ_INT(okp__gpu_tiles(gpu), k + 1);
            CHECK(memcmp(a, b, (size_t)rw * rh * 3 * sizeof(float)) == 0);
            lens->gpu = NULL;
        }
        free(a);
        free(b);
    }
    okp__gpu_free(gpu);
    free(scratch);
    free(cam);
    free(poison);
    okp__lens_free(lens);
    close_file(&f);
}

/*
 * test_lens --write-seeds DIR: the seed corpus of core/tests/fuzz_lens.c, in that target's
 * input format (a byte of switches, then the opcode lists or the Sony tables). Synthetic, so
 * the seeds can be committed.
 */
static int write_seed(const char *dir, const char *name, const uint8_t *p, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fp = fopen(path, "wb");
    if (!fp) return 1;
    const int bad = fwrite(p, 1, n, fp) != n;
    return (fclose(fp) != 0) | bad;
}

static int dng_seed(const char *dir, const char *name, const lb_ops *ops)
{
    uint8_t b[3 + 3 * LB_LIST_MAX];
    size_t n = 3;
    if (ops->list[0].len % 4 || ops->list[1].len % 4) return 1; /* lengths travel in units of 4 */
    b[0] = OKP_LENS_ALL;
    b[1] = (uint8_t)(ops->list[0].len / 4);
    b[2] = (uint8_t)(ops->list[1].len / 4);
    for (int l = 0; l < 3; l++) {
        memcpy(b + n, ops->list[l].b, ops->list[l].len);
        n += ops->list[l].len;
    }
    return write_seed(dir, name, b, n);
}

static int write_seeds(const char *dir)
{
    int rc = 0;
    lb_ops o;
    /* the lists of a Leica Q2 */
    memset(&o, 0, sizeof o);
    lb_bad_constant(&o.list[0], 0, 0, 2);
    lb_warp(&o.list[2], 0, 3, WARP_KR, NULL, 0.5, 0.5);
    rc |= dng_seed(dir, "dng-bad-warp3.bin", &o);
    /* one plane, tangential terms, a vignette before and after the warp */
    static const double kt[3][2] = {{0.004, -0.003}, {0.004, -0.003}, {0.004, -0.003}};
    memset(&o, 0, sizeof o);
    lb_vignette(&o.list[2], 0, VIG_K, 0.5, 0.5);
    lb_warp(&o.list[2], 0, 1, WARP_KR + 1, kt, 0.47, 0.54);
    lb_vignette(&o.list[2], 1, VIG_K, 0.4, 0.6);
    rc |= dng_seed(dir, "dng-vignette-warp1.bin", &o);
    /* gain maps and a radial gain on the CFA */
    memset(&o, 0, sizeof o);
    for (uint32_t site = 0; site < 2; site++) {
        const uint32_t area[4] = {site, site, 60, 90};
        lb_gainmap(&o.list[1], 0, area, 2, 2, 2, 2, 1.0, 1.0, 0.0, 0.0, GM[site]);
    }
    lb_vignette(&o.list[1], 0, VIG_K, 0.5, 0.5);
    rc |= dng_seed(dir, "dng-gainmaps.bin", &o);
    /* opcodes that are skipped, and one that is not */
    memset(&o, 0, sizeof o);
    lb_op(&o.list[0], 5, 1, 12);
    lb_op(&o.list[1], 8, 1, 20);
    lb_op(&o.list[2], 14, 1, 40);
    rc |= dng_seed(dir, "dng-optional-unknown.bin", &o);
    memset(&o, 0, sizeof o);
    lb_op(&o.list[2], 2, 0, 20);
    rc |= dng_seed(dir, "dng-mandatory-fisheye.bin", &o);
    /* Sony: the tables of the model test, with the switches of byte 0 and bit 3 set */
    uint8_t s[7 + 2 * (11 + 22 + 16)];
    s[0] = OKP_LENS_ALL | 8;
    s[1] = 1;  /* 257 */
    s[2] = 1;
    s[3] = 17;
    s[4] = 16;
    s[5] = 22;
    s[6] = 11;
    size_t n = 7;
    for (int i = 0; i < 11; i++, n += 2) {
        s[n] = (uint8_t)SONY_DIST[i];
        s[n + 1] = (uint8_t)((uint16_t)SONY_DIST[i] >> 8);
    }
    for (int i = 0; i < 22; i++, n += 2) {
        s[n] = (uint8_t)SONY_CA[i];
        s[n + 1] = (uint8_t)((uint16_t)SONY_CA[i] >> 8);
    }
    for (int i = 0; i < 16; i++, n += 2) {
        s[n] = (uint8_t)(i * 144);
        s[n + 1] = (uint8_t)((i * 400) >> 8);
    }
    rc |= write_seed(dir, "sony-tables.bin", s, n);
    s[3] = 0; /* distortion off in the camera: CA alone */
    rc |= write_seed(dir, "sony-ca-only.bin", s, n);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) return write_seeds(argv[2]);
    RUN(test_kernels);
    RUN(test_opcode_parsers);
    RUN(test_opcode_policy);
    RUN(test_warp_straightens);
    RUN(test_warp_tangential);
    RUN(test_warp_one_plane);
    RUN(test_noop_is_exact);
    RUN(test_tiles_equal_whole);
    RUN(test_window_is_exact);
    RUN(test_scales_agree);
    RUN(test_vignette_flat_field);
    RUN(test_vignette_order);
    RUN(test_vignette_keeps_white);
    RUN(test_gainmap);
    RUN(test_bad_pixels);
    RUN(test_sony_status);
    RUN(test_sony_model);
    RUN(test_vignette_before_pincushion_edge);
    RUN(test_ca_only_r_hi_bounds);
    RUN(test_independent_switches_and_active_origin);
    RUN(test_leica_original_ignores_raw_lens_flags);
    RUN(test_lens_and_colour_combined);
    return okp_test_finish();
}
