/*
 * test_simd.c - every SIMD kernel against its scalar reference (WP-A6), and the whole pipeline
 * with SIMD against the scalar pipeline.
 *
 * Kernels. For each instruction set this build and CPU have (AVX2 on x86-64, NEON on arm64),
 * each kernel runs over the same input as the scalar reference: random values over the range
 * the stage sees and far beyond it, edge values (zeros of both signs, denormals, the ends of
 * the tables, 1 +- 1 ulp, huge values, infinities, NaN), neutral pixels, every row width from
 * 0 to several vectors plus some long rows, and buffers that are not aligned to a vector. The
 * outputs must be the same bits (NaN of any payload counts as NaN; nothing else is excused),
 * and nothing before or after the row may change. Docs: pipeline/stages.h "SIMD kernel sets",
 * simd/okp_avx2.h.
 *
 * Pipeline. okp_render with SIMD and with OKP_CTX_NO_SIMD over random params, views and
 * formats, on bases held whole and on tile-based bases of a synthetic RAW file; the contract
 * (docs/PIPELINE.md section 7) allows one 8-bit code, these kernels give none.
 */
#include "okp_test.h"

#include "base_build.h"

#include "base/base.h"
#include "pipeline/stages.h"
#include "simd/okp_simd.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

/* The scalar reference of the pipeline/ files may be contracted into fused multiply-adds by a
 * compiler for arm64 (those files have no fp_exact.h); everywhere else it is plain IEEE and the
 * SIMD kernels must match it bit for bit. */
#if defined(__x86_64__) || defined(_M_X64)
#define PIPE_ULPS 0
#else
#define PIPE_ULPS 4
#endif

static unsigned seed = 20261210u;
static double rnd(void)
{
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) / 16777216.0;
}

/* ---- inputs ---- */

static const float EDGE[] = {
    0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 0.18f, 1e-45f, -1e-45f, 1e-40f, -1e-40f, FLT_MIN, -FLT_MIN, 1e-20f, 2e-20f,
    0.99999994f, 1.00000012f, 1e-7f, 15.999999f, 16.0f, 16.000002f, 1e30f, -1e30f, FLT_MAX, -FLT_MAX,
    1.0f / 0.0f, -1.0f / 0.0f, 0.0f / 0.0f, 2.0f, 4.0f, -0.25f, 0.0031308f, 0.04045f, 1.0f / 4096.0f,
    1.0f / 16777216.0f, 0.75f, 3.0f};
#define NEDGE (sizeof EDGE / sizeof EDGE[0])

/* Fills n values: mostly random over [lo, hi], with edge values and neutral pixels mixed in.
 * `kind` 0: anything; 1: finite only; 2: random only. */
static void fill3(float *r, float *g, float *b, size_t n, float lo, float hi, int kind)
{
    for (size_t i = 0; i < n; i++) {
        float v[3];
        for (int c = 0; c < 3; c++) v[c] = lo + (float)rnd() * (hi - lo);
        const double pick = rnd();
        if (kind != 2 && pick < 0.25) {
            for (int c = 0; c < 3; c++) {
                if (rnd() < 0.5) {
                    float e = EDGE[(size_t)(rnd() * NEDGE) % NEDGE];
                    if (kind == 1 && !(e - e == 0.0f)) e = 0.5f;
                    v[c] = e;
                }
            }
        } else if (pick < 0.35) {
            v[1] = v[2] = v[0]; /* neutral */
        }
        r[i] = v[0];
        g[i] = v[1];
        b[i] = v[2];
    }
}

/* ---- comparison ---- */

static uint32_t bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* Distance in units in the last place (0 for equal bits; NaN == NaN). */
static uint64_t ulps(float a, float b)
{
    if (a != a && b != b) return 0;
    if (bits(a) == bits(b)) return 0;
    if (a != a || b != b) return UINT64_MAX;
    int64_t ia = (int32_t)bits(a), ib = (int32_t)bits(b);
    if (ia < 0) ia = INT32_MIN - ia;
    if (ib < 0) ib = INT32_MIN - ib;
    return (uint64_t)(ia > ib ? ia - ib : ib - ia);
}

static int g_reported;

/* Compares n floats of a kernel's output; reports the first few differences. */
static int same_floats(const char *what, const float *want, const float *got, size_t n, uint64_t tol)
{
    for (size_t i = 0; i < n; i++) {
        if (ulps(want[i], got[i]) > tol) {
            if (g_reported++ < 10)
                fprintf(stderr, "  %s: element %zu of %zu: scalar %.9g (0x%08x), simd %.9g (0x%08x)\n", what, i, n,
                        (double)want[i], bits(want[i]), (double)got[i], bits(got[i]));
            return 0;
        }
    }
    return 1;
}

/* ---- planar kernels ---- */

#define MAXN 2600
#define GUARD 24
#define SENTINEL 12345.678f

typedef struct rows3 {
    float *mem;
    float *r, *g, *b;
} rows3;

/* Three rows of n floats at `off` floats past a 64-byte boundary, guarded by sentinels. */
static void rows_alloc(rows3 *x, size_t off)
{
    const size_t len = MAXN + 2 * GUARD + 16;
    x->mem = okp__aligned_alloc(3 * len * sizeof(float));
    for (size_t i = 0; i < 3 * len; i++) x->mem[i] = SENTINEL;
    x->r = x->mem + GUARD + off;
    x->g = x->mem + len + GUARD + off;
    x->b = x->mem + 2 * len + GUARD + off;
}

static int guards_intact(const rows3 *x, size_t n)
{
    float *const ch[3] = {x->r, x->g, x->b};
    for (int c = 0; c < 3; c++) {
        for (size_t i = 1; i <= GUARD - 8; i++)
            if (bits(ch[c][-(ptrdiff_t)i]) != bits(SENTINEL)) return 0;
        for (size_t i = n; i < n + GUARD; i++)
            if (bits(ch[c][i]) != bits(SENTINEL)) return 0;
    }
    return 1;
}

typedef enum kid { K_MATRIX, K_TONE, K_CURVE, K_CLAMP, K_CHANNEL, K_COLOUR, K_DISPLAY } kid;
static const char *const KNAME[] = {"matrix", "tone", "curve", "clamp01", "channel_curves", "colour", "to_display"};

typedef struct tables {
    float               m[3][3];
    okp__tone           tone;
    okp__curve          curve;
    okp__channel_curves ch;
    okp__colour         colour;
} tables;

static void run_kernel(const okp__kernels *k, kid id, const tables *t, float *r, float *g, float *b, size_t n)
{
    switch (id) {
    case K_MATRIX: k->matrix(t->m, r, g, b, n); break;
    case K_TONE: k->tone(&t->tone, r, g, b, n); break;
    case K_CURVE: k->curve(&t->curve, r, g, b, n); break;
    case K_CLAMP: k->clamp01(r, g, b, n); break;
    case K_CHANNEL: k->channel_curves(&t->ch, r, g, b, n); break;
    case K_COLOUR: k->colour(&t->colour, r, g, b, n); break;
    case K_DISPLAY: k->to_display(r, g, b, n); break;
    }
}

/* Random params that switch the stage of `id` on (and everything about it). */
static void random_tables(tables *t, kid id)
{
#define SL() (float)(rnd() < 0.2 ? (rnd() < 0.5 ? -100 : 100) : rnd() * 200 - 100)
    okp_params p;
    okp_params_init(&p);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t->m[i][j] = (float)(rnd() * 3 - 1);
    double hs = SL(), sh = SL(), wh = SL(), bl = SL();
    okp__tone_build(&t->tone, hs, sh, wh, bl);
    p.look = (uint32_t)(rnd() * 2);
    p.contrast = SL();
    if (rnd() < 0.5) {
        uint32_t n = 2 + (uint32_t)(rnd() * 8);
        p.curve_rgb.n = n;
        for (uint32_t j = 0; j < n; j++) {
            p.curve_rgb.pt[j][0] = (float)((j + 0.1 + 0.8 * rnd()) / n);
            p.curve_rgb.pt[j][1] = (float)rnd();
        }
    }
    okp_curve *chans[3] = {&p.curve_r, &p.curve_g, &p.curve_b};
    for (int c = 0; c < 3; c++) {
        if (c > 0 && rnd() < 0.4) continue;
        uint32_t n = 2 + (uint32_t)(rnd() * 6);
        chans[c]->n = n;
        for (uint32_t j = 0; j < n; j++) {
            chans[c]->pt[j][0] = (float)((j + 0.1 + 0.8 * rnd()) / n);
            chans[c]->pt[j][1] = (float)rnd();
        }
    }
    okp__curve_build(&t->curve, &p);
    okp__channel_curves_build(&t->ch, &p);
    /* Colour: each part on its own sometimes, all together sometimes. */
    const double which = rnd();
    if (which < 0.25 || which >= 0.75)
        for (int k = 0; k < OKP_HSL_BANDS; k++) {
            if (rnd() < 0.6) p.hsl_h[k] = SL();
            if (rnd() < 0.6) p.hsl_s[k] = SL();
            if (rnd() < 0.6) p.hsl_l[k] = SL();
        }
    if ((which >= 0.25 && which < 0.5) || which >= 0.75) p.vibrance = SL();
    if ((which >= 0.5 && which < 0.75) || which >= 0.75 || p.vibrance == 0.0f) p.saturation = SL();
    if (okp__colour_build(&t->colour, &p)) {
        p.saturation = 25;
        okp__colour_build(&t->colour, &p);
    }
    (void)id;
#undef SL
}

/* The range each kernel sees in a render and the one it must survive. */
static void input_range(kid id, float *lo, float *hi)
{
    switch (id) {
    case K_COLOUR:
    case K_CHANNEL: *lo = -0.1f, *hi = 1.1f; break;
    case K_TONE: *lo = -1.0f, *hi = 20.0f; break;
    default: *lo = -1.5f, *hi = 3.0f; break;
    }
}

static void test_planar_kernels(void)
{
    int sets = 0;
    for (int isa = 1; isa <= 2; isa++) {
        const okp__kernels *k = okp__render_kernels_isa(isa);
        if (!k) continue;
        sets++;
        printf("     %s\n", okp__simd_isa_name((okp__isa)isa));
        tables *t = okp__aligned_alloc(sizeof *t);
        rows3 in, ref, got;
        rows_alloc(&in, 0);
        rows_alloc(&ref, 0);
        for (int id = K_MATRIX; id <= K_DISPLAY; id++) {
            int ok = 1;
            for (int trial = 0; trial < 60 && ok; trial++) {
                random_tables(t, (kid)id);
                size_t n = trial < 54 ? (size_t)trial : (trial == 54 ? 1000 : (trial == 55 ? 2051 : 7 + (size_t)(rnd() * 200)));
                const size_t off = (size_t)trial % 8;
                rows_alloc(&got, off);
                float lo, hi;
                input_range((kid)id, &lo, &hi);
                fill3(in.r, in.g, in.b, n, lo, hi, (id == K_COLOUR) ? 1 : 0);
                memcpy(ref.r, in.r, n * 4), memcpy(ref.g, in.g, n * 4), memcpy(ref.b, in.b, n * 4);
                memcpy(got.r, in.r, n * 4), memcpy(got.g, in.g, n * 4), memcpy(got.b, in.b, n * 4);
                run_kernel(&okp__kernels_scalar, (kid)id, t, ref.r, ref.g, ref.b, n);
                run_kernel(k, (kid)id, t, got.r, got.g, got.b, n);
                const uint64_t tol = PIPE_ULPS;
                ok &= same_floats(KNAME[id], ref.r, got.r, n, tol) && same_floats(KNAME[id], ref.g, got.g, n, tol) &&
                      same_floats(KNAME[id], ref.b, got.b, n, tol);
                ok &= guards_intact(&got, n);
                okp__aligned_free(got.mem);
            }
            if (!ok) fprintf(stderr, "  %s: %s differs from the scalar reference\n", okp__simd_isa_name((okp__isa)isa), KNAME[id]);
            CHECK(ok);
        }
        okp__aligned_free(in.mem);
        okp__aligned_free(ref.mem);
        okp__aligned_free(t);
    }
    if (!sets) printf("     no SIMD set on this machine: nothing to compare\n");
}

/* ---- encoders ---- */

static void test_encoders(void)
{
    for (int isa = 1; isa <= 2; isa++) {
        const okp__kernels *k = okp__render_kernels_isa(isa);
        if (!k) continue;
        rows3 in;
        rows_alloc(&in, 3);
        uint8_t *want = malloc(MAXN * 8 + 64), *mem = malloc(MAXN * 8 + 64);
        int ok8 = 1, ok16 = 1;
        for (int trial = 0; trial < 200; trial++) {
            const size_t n = trial < 60 ? (size_t)trial : (trial < 62 ? 2048 + (size_t)trial : 1 + (size_t)(rnd() * 300));
            const int channels = trial & 1 ? 3 : 4;
            const size_t off = (size_t)(trial / 2) % 5;
            /* Display-linear input in 0..1 as the kernels get it, edge values included. */
            fill3(in.r, in.g, in.b, n, -0.05f, 1.05f, trial % 3 ? 0 : 2);
            const uint32_t ox = trial % 4 ? (uint32_t)(rnd() * 5000) : 0xfffffff0u + (uint32_t)trial % 16;
            const uint32_t oy = trial % 5 ? (uint32_t)(rnd() * 5000) : 0xffffffffu - (uint32_t)trial;
            const size_t bytes8 = n * (size_t)channels, bytes16 = 2 * bytes8;
            uint8_t *got = mem + off;
            memset(want, 0xA5, bytes16 + 32);
            memset(mem, 0xA5, bytes16 + 64);
            okp__kernels_scalar.encode8(in.r, in.g, in.b, n, ox, oy, channels, want);
            k->encode8(in.r, in.g, in.b, n, ox, oy, channels, got);
            if (memcmp(want, got, bytes8) != 0 || got[bytes8] != 0xA5 || (off && got[-1] != 0xA5)) {
                if (ok8 && g_reported++ < 10) {
                    for (size_t i = 0; i < bytes8; i++)
                        if (want[i] != got[i]) {
                            fprintf(stderr, "  encode8 %d ch, n %zu: byte %zu: scalar %u, simd %u\n", channels, n, i, want[i], got[i]);
                            break;
                        }
                }
                ok8 = 0;
            }
            memset(want, 0xA5, bytes16 + 32);
            memset(mem, 0xA5, bytes16 + 64);
            okp__kernels_scalar.encode16(in.r, in.g, in.b, n, channels, want);
            k->encode16(in.r, in.g, in.b, n, channels, got);
            if (memcmp(want, got, bytes16) != 0 || got[bytes16] != 0xA5 || (off && got[-1] != 0xA5)) {
                if (ok16 && g_reported++ < 10) fprintf(stderr, "  encode16 %d ch, n %zu differs\n", channels, n);
                ok16 = 0;
            }
        }
        if (!ok8) fprintf(stderr, "  %s: encode8 differs from the scalar reference\n", okp__simd_isa_name((okp__isa)isa));
        if (!ok16) fprintf(stderr, "  %s: encode16 differs from the scalar reference\n", okp__simd_isa_name((okp__isa)isa));
        CHECK(ok8);
        CHECK(ok16);
        free(want);
        free(mem);
        okp__aligned_free(in.mem);
    }
}

/* The dispatcher: a context without OKP_CTX_NO_SIMD gets the CPU's set, one with it the
 * scalar reference; the sets name every kernel. */
static void test_dispatch(void)
{
    okp_ctx_opts o = {0};
    okp_ctx *simd = okp_ctx_new(&o);
    o.flags = OKP_CTX_NO_SIMD;
    okp_ctx *scalar = okp_ctx_new(&o);
    CHECK(simd && scalar);
    CHECK(okp__render_kernels(scalar) == &okp__kernels_scalar);
    CHECK(okp__render_kernels(NULL) != NULL);
    const okp__kernels *best = okp__render_kernels_isa(okp__simd_isa());
    CHECK(best != NULL);
    CHECK(okp__render_kernels(simd) == best);
    CHECK(okp__render_kernels_isa(OKP__ISA_SCALAR) == &okp__kernels_scalar);
    CHECK(okp__render_kernels_isa(99) == NULL);
    for (int isa = 0; isa <= 2; isa++) {
        const okp__kernels *k = okp__render_kernels_isa(isa);
        if (!k) continue;
        CHECK(k->resample && k->matrix && k->tone && k->curve && k->clamp01 && k->channel_curves && k->colour &&
              k->to_display && k->encode8 && k->encode16);
    }
#if defined(__x86_64__) || defined(_M_X64)
    if (okp__simd_isa_available(OKP__ISA_AVX2)) CHECK(okp__render_kernels_isa(OKP__ISA_AVX2) == &okp__kernels_avx2);
#endif
    CHECK((okp_capabilities() & OKP_CAP_SIMD) != 0);
    okp_ctx_free(simd);
    okp_ctx_free(scalar);
}

/* ---------------------------------------------------------------------------------------- */
/* The whole pipeline                                                                        */
/* ---------------------------------------------------------------------------------------- */

static void random_params(okp_params *p)
{
#define SL() (float)(rnd() < 0.2 ? (rnd() < 0.5 ? -100 : 100) : rnd() * 200 - 100)
    okp_params_init(p);
    p->look = (uint32_t)(rnd() * 3);
    p->wb_mode = (uint32_t)(rnd() * 9);
    if (p->wb_mode == OKP_WB_CUSTOM) {
        p->wb_temp = (float)(2000 + rnd() * 48000);
        p->wb_tint = (float)(rnd() * 300 - 150);
    }
    p->exposure = (float)(rnd() * 10 - 5);
    p->contrast = SL(), p->highlights = SL(), p->shadows = SL(), p->whites = SL(), p->blacks = SL();
    p->vibrance = SL(), p->saturation = SL();
    for (int k = 0; k < OKP_HSL_BANDS; k++) {
        if (rnd() < 0.5) p->hsl_h[k] = SL();
        if (rnd() < 0.5) p->hsl_s[k] = SL();
        if (rnd() < 0.5) p->hsl_l[k] = SL();
    }
    okp_curve *curves[4] = {&p->curve_rgb, &p->curve_r, &p->curve_g, &p->curve_b};
    for (int k = 0; k < 4; k++) {
        if (rnd() < 0.6) continue;
        uint32_t n = 2 + (uint32_t)(rnd() * 15);
        curves[k]->n = n;
        for (uint32_t j = 0; j < n; j++) {
            curves[k]->pt[j][0] = (float)((j + 0.1 + 0.8 * rnd()) / n);
            curves[k]->pt[j][1] = (float)rnd();
        }
    }
    if (rnd() < 0.3) {
        p->crop_w = (float)(0.3 + rnd() * 0.7);
        p->crop_h = (float)(0.3 + rnd() * 0.7);
        p->crop_x = (float)(rnd() * (1.0 - p->crop_w));
        p->crop_y = (float)(rnd() * (1.0 - p->crop_h));
        if (rnd() < 0.5) p->crop_angle = (float)(rnd() * 20 - 10);
    }
    p->rotate = 90 * (int32_t)(rnd() * 4);
    p->flip_h = rnd() < 0.5;
#undef SL
}

typedef struct pair {
    okp_ctx   *ctx[2]; /* [0] scalar, [1] SIMD */
    okp_image *img[2];
    okp_base  *base[2];
} pair;

static int pair_open(pair *p, const uint8_t *file, size_t len, int scale)
{
    memset(p, 0, sizeof *p);
    for (int k = 0; k < 2; k++) {
        okp_ctx_opts o = {0};
        o.flags = k ? 0 : OKP_CTX_NO_SIMD;
        p->ctx[k] = okp_ctx_new(&o);
        okp_err err;
        int rc = file ? okp_open_mem(p->ctx[k], file, len, &p->img[k], &err)
                      : okp_open_synthetic(p->ctx[k], 1500, 1000, &p->img[k], &err);
        if (rc != OKP_OK || okp_base_build(p->img[k], scale, 0, NULL, &p->base[k], &err) != OKP_OK) return 0;
    }
    return 1;
}

static void pair_close(pair *p)
{
    for (int k = 0; k < 2; k++) {
        okp_base_free(p->base[k]);
        okp_close(p->img[k]);
        okp_ctx_free(p->ctx[k]);
    }
}

/* Renders random params and views with both contexts: returns the largest difference of an
 * output value (8- or 16-bit codes) and counts the values that differ. */
static int compare_renders(pair *p, int rounds, long *differing, long *values)
{
    int worst = 0;
    const size_t cap = (size_t)900 * 700 * 8;
    uint8_t *a = okp_pixels_alloc(cap), *b = okp_pixels_alloc(cap);
    for (int i = 0; i < rounds && a && b; i++) {
        okp_params prm;
        random_params(&prm);
        okp_view v = {0, 0, 1, 1, 64 + (uint32_t)(rnd() * 836), 48 + (uint32_t)(rnd() * 652), 0, OKP_CS_SRGB};
        if (rnd() < 0.5) {
            v.w = 0.1 + rnd() * 0.9;
            v.h = 0.1 + rnd() * 0.9;
            v.x = rnd() * (1.0 - v.w);
            v.y = rnd() * (1.0 - v.h);
        }
        const okp_pixfmt fmt = (okp_pixfmt)(1 + (int)(rnd() * 4));
        const size_t stride = (size_t)v.out_w * okp_pixfmt_bytes(fmt), bytes = stride * v.out_h;
        okp_err err;
        int ra = okp_render(p->base[0], &prm, &v, fmt, a, stride, NULL, &err);
        int rb = okp_render(p->base[1], &prm, &v, fmt, b, stride, NULL, &err);
        CHECK_EQ_INT(ra, OKP_OK);
        CHECK_EQ_INT(rb, OKP_OK);
        const int sixteen = fmt == OKP_PIX_RGBA16 || fmt == OKP_PIX_RGB16;
        for (size_t j = 0; j < bytes; j += sixteen ? 2 : 1) {
            int va, vb;
            if (sixteen) {
                uint16_t x, y;
                memcpy(&x, a + j, 2);
                memcpy(&y, b + j, 2);
                va = x, vb = y;
            } else {
                va = a[j], vb = b[j];
            }
            int d = va > vb ? va - vb : vb - va;
            if (d) (*differing)++;
            if (d > worst) worst = d;
            (*values)++;
        }
        if (i % 5 == 0) {
            uint32_t ha[4][256], hb[4][256];
            CHECK_EQ_INT(okp_histogram(p->base[0], &prm, ha, &err), OKP_OK);
            CHECK_EQ_INT(okp_histogram(p->base[1], &prm, hb, &err), OKP_OK);
            if (PIPE_ULPS == 0) CHECK(memcmp(ha, hb, sizeof ha) == 0);
        }
    }
    okp_pixels_free(a);
    okp_pixels_free(b);
    return worst;
}

static void test_pipeline_chart(void)
{
    if (okp__render_kernels(NULL) == &okp__kernels_scalar) {
        printf("     the scalar set is in use (no SIMD, or OKPHOTOS_SIMD=scalar): nothing to compare\n");
        return;
    }
    pair p;
    CHECK(pair_open(&p, NULL, 0, 1));
    long differing = 0, values = 0;
    int worst = compare_renders(&p, 120, &differing, &values);
    printf("     chart: %ld of %ld output values differ, by at most %d\n", differing, values, worst);
    if (PIPE_ULPS == 0) CHECK_EQ_INT(differing, 0);
    CHECK(worst <= 1 || values == 0); /* 8-bit; 16-bit values are compared by the same bound */
    pair_close(&p);
}

/* A synthetic RAW file: preview bases (scale 4) and tile-based scale 1. */
static void test_pipeline_raw(void)
{
    if (okp__render_kernels(NULL) == &okp__kernels_scalar) return;
    const uint32_t W = 1300, H = 900;
    bb_opts o = BB_DEFAULTS;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            double v = 512 + (16383 - 512) * (0.05 + 1.2 * (x + 0.3 * y) / (W + 0.3 * H)) * (0.8 + 0.2 * rnd());
            cfa[(size_t)y * W + x] = (uint16_t)(v > 16383 ? 16383 : v);
        }
    size_t len = 0;
    uint8_t *file = bb_dng(cfa, W, H, &o, &len);
    for (int scale = 1; scale <= 4; scale *= 4) {
        pair p;
        CHECK(pair_open(&p, file, len, scale));
        long differing = 0, values = 0;
        int worst = compare_renders(&p, scale == 1 ? 20 : 40, &differing, &values);
        printf("     RAW scale %d: %ld of %ld output values differ, by at most %d\n", scale, differing, values, worst);
        if (PIPE_ULPS == 0) CHECK_EQ_INT(differing, 0);
        pair_close(&p);
    }
    free(file);
    free(cfa);
}

int main(void)
{
    printf("     instruction set in use: %s\n", okp__simd_isa_name(okp__simd_isa()));
    RUN(test_dispatch);
    RUN(test_planar_kernels);
    RUN(test_encoders);
    RUN(test_pipeline_chart);
    RUN(test_pipeline_raw);
    return okp_test_finish();
}
