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
#include "base/base_simd.h"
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

/*
 * OKP_TEST_NEON_EMUL (make core-neon-emul): this file is built on a machine that is not arm64
 * together with the *_neon.c kernels compiled against core/tests/neon_emul/arm_neon.h, a C
 * model of the intrinsics, and the kernel tests compare those NEON kernels with the scalar
 * ones. The tests that go through the library's own dispatch are left out there.
 */
#ifdef OKP_TEST_NEON_EMUL
static const okp__base_kernels neon_base = {okp__k_linearize_neon, okp__k_pregain_neon, okp__k_mhc_neon,
                                            okp__k_bin2_neon,      okp__k_box2_neon,    okp__k_cam_to_work_neon,
                                            okp__k_rcd_hpf_neon,   okp__k_rcd_dir_neon, okp__k_rcd_lpf_neon,
                                            okp__k_rcd_green_neon, okp__k_rcd_cross_neon, okp__k_rcd_rgb_neon};
static const okp__kernels *render_set(int isa)
{
    return isa == OKP__ISA_NEON ? &okp__kernels_neon : NULL;
}
static const okp__base_kernels *base_set(int isa)
{
    return isa == OKP__ISA_NEON ? &neon_base : NULL;
}
static const char *set_name(int isa)
{
    return isa == OKP__ISA_NEON ? "neon (emulated: core/tests/neon_emul)" : "?";
}
#else
static const okp__kernels *render_set(int isa)
{
    return okp__render_kernels_isa(isa);
}
static const okp__base_kernels *base_set(int isa)
{
    return okp__base_kernels_isa(isa);
}
static const char *set_name(int isa)
{
    return okp__simd_isa_name((okp__isa)isa);
}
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
    /* Colour: each part on its own sometimes, all together sometimes, including OKP__COLOUR_Q2_LOOK
       alone and combined with user HSL / vibrance / saturation. */
    const double which = rnd();
    const int q2_look = rnd() < 0.45;
    if (which < 0.20 || which >= 0.80)
        for (int k = 0; k < OKP_HSL_BANDS; k++) {
            if (rnd() < 0.6) p.hsl_h[k] = SL();
            if (rnd() < 0.6) p.hsl_s[k] = SL();
            if (rnd() < 0.6) p.hsl_l[k] = SL();
        }
    if ((which >= 0.20 && which < 0.40) || which >= 0.80) p.vibrance = SL();
    if ((which >= 0.40 && which < 0.60) || which >= 0.80 || (!q2_look && which >= 0.60 && which < 0.80))
        p.saturation = SL();
    if (okp__colour_build(&t->colour, &p)) {
        p.saturation = 25;
        okp__colour_build(&t->colour, &p);
        if (q2_look) {
            /* Test OKP__COLOUR_Q2_LOOK alone (zero user HSL/vibrance/saturation), with the
               Oklab matrices already populated above. */
            t->colour.flags = OKP__COLOUR_Q2_LOOK;
            t->colour.saturation = 1.0f;
            t->colour.vibrance = 0.0f;
        }
    } else if (q2_look) {
        t->colour.flags |= OKP__COLOUR_Q2_LOOK;
    }
    if (q2_look) (void)okp__q2_look();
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
        const okp__kernels *k = render_set(isa);
        if (!k) continue;
        sets++;
        printf("     %s\n", set_name(isa));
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
            if (!ok) fprintf(stderr, "  %s: %s differs from the scalar reference\n", set_name(isa), KNAME[id]);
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
        const okp__kernels *k = render_set(isa);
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
        if (!ok8) fprintf(stderr, "  %s: encode8 differs from the scalar reference\n", set_name(isa));
        if (!ok16) fprintf(stderr, "  %s: encode16 differs from the scalar reference\n", set_name(isa));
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
        CHECK(k->resample && k->matrix && k->tone && k->tone_local && k->curve && k->clamp01 && k->channel_curves && k->colour &&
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
/* Base kernels (stages 2, 3, 4, 6): bit for bit on every architecture (fp_exact.h)          */
/* ---------------------------------------------------------------------------------------- */

#define BMAX 700 /* sites or pixels per row */
#define BPAD 32  /* floats of margin on each side */

/* A row of floats with readable margins (the stencils read up to two sites outside). */
static float *brow(float *mem, size_t off)
{
    return mem + BPAD + off;
}

/* Linear CFA values that exercise the highlight rule: mostly below the knee, many between the
 * knee and the clip level, some clipped, some above, some negative (noise below black). */
static void fill_linear(float *v, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const double p = rnd();
        if (p < 0.4) v[i] = (float)(rnd() * 0.85);
        else if (p < 0.75) v[i] = (float)(0.85 + rnd() * 0.2);
        else if (p < 0.9) v[i] = (float)(0.9 + rnd() * 0.6);
        else if (p < 0.95) v[i] = (float)(-0.02 * rnd());
        else v[i] = EDGE[(size_t)(rnd() * 12) % 12]; /* zeros, denormals, 1, 0.5 */
    }
}

static void test_base_kernels(void)
{
    float *mem[8], *ref = okp__aligned_alloc((3 * BMAX + 2 * BPAD) * sizeof(float));
    for (int k = 0; k < 8; k++) mem[k] = okp__aligned_alloc((3 * BMAX + 2 * BPAD + 8) * sizeof(float));
    uint16_t *raw = malloc((BMAX + 16) * sizeof *raw);
    float *dh = malloc((BMAX + 16) * sizeof *dh);
    uint16_t table[300];
    for (int i = 0; i < 300; i++) table[i] = (uint16_t)(i * i / 6);
    int sets = 0;
    for (int isa = 1; isa <= 2; isa++) {
        const okp__base_kernels *K = base_set(isa), *S = &okp__base_kernels_scalar;
        if (!K) continue;
        sets++;
        int ok[6] = {1, 1, 1, 1, 1, 1};
        static const char *const names[6] = {"linearize", "pregain", "mhc", "bin2", "box2", "cam_to_work"};
        for (int trial = 0; trial < 400; trial++) {
            const size_t n = trial < 70 ? (size_t)trial : 1 + (size_t)(rnd() * (BMAX - 1));
            const size_t off = (size_t)trial % 8;
            const int first_is_g = (trial >> 1) & 1, colour = (trial >> 2) & 1 ? OKP__CFA_B : OKP__CFA_R;
            float *r[5];
            for (int k = 0; k < 5; k++) {
                r[k] = brow(mem[k], off);
                fill_linear(r[k] - BPAD + (BPAD > 8 ? 8 : 0), n + 2 * BPAD - 16);
            }

            /* Stage 2. */
            okp__lin_row lr;
            memset(&lr, 0, sizeof lr);
            lr.black[0] = 512.0f + (float)(rnd() * 10), lr.black[1] = 511.0f;
            lr.scale[0] = 1.0f / (16383.0f - lr.black[0]), lr.scale[1] = 1.0f / 15871.5f;
            lr.delta_v = trial % 3 ? 0.0f : (float)(rnd() * 3 - 1);
            lr.x0 = (uint32_t)(rnd() * 1000);
            if (trial % 11 == 0) lr.table = table, lr.table_n = 300;
            if (trial % 13 == 0) lr.delta_h = dh;
            for (size_t i = 0; i < n + 16; i++) {
                raw[i] = (uint16_t)(rnd() < 0.05 ? (rnd() < 0.5 ? 0 : 65535) : rnd() * 16400);
                dh[i] = (float)(rnd() * 4 - 2);
            }
            float *out = brow(mem[5], off);
            for (size_t i = 0; i < n + 8; i++) out[i] = SENTINEL;
            S->linearize(raw, ref, n, &lr);
            K->linearize(raw, out, n, &lr);
            ok[0] &= same_floats("linearize", ref, out, n, 0) && bits(out[n]) == bits(SENTINEL);

            /* Stage 3: multipliers of a daylight shot, the Sony clip level for green. */
            okp__pregain pg;
            pg.wb[0] = 2.1f, pg.wb[1] = 1.0f, pg.wb[2] = 1.55f;
            pg.clip[0] = 1.0f, pg.clip[1] = 15360.0f / 16383.0f, pg.clip[2] = 0.97f;
            pg.white_out = 0.0f;
            for (int c = 0; c < 3; c++) {
                pg.knee[c] = OKP__HL_KNEE * pg.clip[c];
                pg.knee_inv[c] = 1.0f / (pg.clip[c] - pg.knee[c]);
                if (pg.clip[c] * pg.wb[c] > pg.white_out) pg.white_out = pg.clip[c] * pg.wb[c];
            }
            for (size_t i = 0; i < n + 8; i++) out[i] = SENTINEL;
            S->pregain(r[1], r[2], r[3], ref, n, first_is_g, colour, &pg);
            K->pregain(r[1], r[2], r[3], out, n, first_is_g, colour, &pg);
            ok[1] &= same_floats("pregain", ref, out, n, 0) && bits(out[n]) == bits(SENTINEL);

            /* Stage 4, scale 1. */
            for (size_t i = 0; i < 3 * n + 8; i++) out[i] = SENTINEL;
            S->mhc(r[0], r[1], r[2], r[3], r[4], ref, n, first_is_g, colour);
            K->mhc(r[0], r[1], r[2], r[3], r[4], out, n, first_is_g, colour);
            ok[2] &= same_floats("mhc", ref, out, 3 * n, 0) && bits(out[3 * n]) == bits(SENTINEL);

            /* Stage 4, scale 2: n quads from rows of 2 n sites. */
            const size_t q = n / 2;
            for (size_t i = 0; i < 3 * q + 8; i++) out[i] = SENTINEL;
            S->bin2(r[1], r[2], ref, q, first_is_g, colour);
            K->bin2(r[1], r[2], out, q, first_is_g, colour);
            ok[3] &= same_floats("bin2", ref, out, 3 * q, 0) && bits(out[3 * q]) == bits(SENTINEL);

            /* Stage 4, scales 4 and 8: n / 6 pixels from rows of n / 3 pixels. */
            const size_t h = n / 6;
            for (size_t i = 0; i < 3 * h + 8; i++) out[i] = SENTINEL;
            S->box2(r[1], r[2], ref, h);
            K->box2(r[1], r[2], out, h);
            ok[4] &= same_floats("box2", ref, out, 3 * h, 0) && bits(out[3 * h]) == bits(SENTINEL);

            /* Stage 6, in place. Rows sum to 1 as in the profiles. */
            float m[3][2];
            for (int i = 0; i < 3; i++) m[i][0] = (float)(rnd() * 2 - 0.5), m[i][1] = (float)(rnd() * 2 - 0.5);
            const size_t px = n / 3;
            float *in = brow(mem[6], off);
            fill3(in, in + BMAX, in + 2 * BMAX, px, -0.2f, 2.5f, 1);
            for (size_t i = 0; i < px; i++) {
                ref[3 * i] = in[i], ref[3 * i + 1] = in[BMAX + i], ref[3 * i + 2] = in[2 * BMAX + i];
                out[3 * i] = in[i], out[3 * i + 1] = in[BMAX + i], out[3 * i + 2] = in[2 * BMAX + i];
            }
            out[3 * px] = SENTINEL;
            S->cam_to_work(ref, px, (const float(*)[2])m);
            K->cam_to_work(out, px, (const float(*)[2])m);
            ok[5] &= same_floats("cam_to_work", ref, out, 3 * px, 0) && bits(out[3 * px]) == bits(SENTINEL);
        }
        for (int k = 0; k < 6; k++) {
            if (!ok[k]) fprintf(stderr, "  %s: %s differs from the scalar reference\n", set_name(isa), names[k]);
            CHECK(ok[k]);
        }
    }
    if (!sets) printf("     no SIMD set on this machine: nothing to compare\n");
    for (int k = 0; k < 8; k++) okp__aligned_free(mem[k]);
    okp__aligned_free(ref);
    free(raw);
    free(dh);
}

/*
 * The RCD demosaic of scale 1 (base/rcd.c, wave 5): each of its six kernels on planes of
 * random CFA-like values (clipped, negative, zero and denormal ones among them; every tenth
 * trial a field that is constant per colour, where every difference is exactly zero and the
 * direction statistics sit on their floor), every row length from 0 up, every alignment, both
 * Bayer phases of a row and both row colours. Bits must be equal, and nothing may be written
 * past the n-th value.
 */
#define RROWS 11 /* rows of a plane: the kernels read up to four rows around the middle one */
static void test_rcd_kernels(void)
{
    enum { STRIDE = BMAX + 2 * BPAD + 16, MID = RROWS / 2 };
    float *pl[5], *outs[2][4], *rgb[2];
    for (int k = 0; k < 5; k++) pl[k] = okp__aligned_alloc((size_t)STRIDE * RROWS * sizeof(float));
    for (int a = 0; a < 2; a++) {
        for (int k = 0; k < 4; k++) outs[a][k] = okp__aligned_alloc((size_t)STRIDE * sizeof(float));
        rgb[a] = okp__aligned_alloc((size_t)(3 * STRIDE) * sizeof(float));
    }
    int sets = 0;
    for (int isa = 1; isa <= 2; isa++) {
        const okp__base_kernels *K = base_set(isa), *S = &okp__base_kernels_scalar;
        if (!K) continue;
        sets++;
        int ok[6] = {1, 1, 1, 1, 1, 1};
        static const char *const names[6] = {"rcd_hpf", "rcd_dir", "rcd_lpf", "rcd_green", "rcd_cross", "rcd_rgb"};
        for (int trial = 0; trial < 400; trial++) {
            const size_t n = trial < 70 ? (size_t)trial : 1 + (size_t)(rnd() * (BMAX - 1));
            const size_t off = BPAD + (size_t)trial % 8;
            const int first_is_g = (trial >> 1) & 1, colour = (trial >> 2) & 1 ? OKP__CFA_B : OKP__CFA_R;
            const ptrdiff_t s = STRIDE;
            /* pl[0] the CFA, pl[1] / pl[2] stand in for the low-pass and the green plane, pl[3]
             * for a direction map (0 .. 1), pl[4] for the plane of step 5. */
            for (int k = 0; k < 5; k++) fill_linear(pl[k], (size_t)STRIDE * RROWS);
            for (size_t i = 0; i < (size_t)STRIDE * RROWS; i++) pl[3][i] = (float)rnd();
            if (trial % 10 == 0) {
                const float level[3] = {0.31f, 0.52f, 1.37f};
                for (int y = 0; y < RROWS; y++)
                    for (size_t i = 0; i < (size_t)STRIDE; i++) {
                        const int g = ((int)(i - off) + (y - MID) + (first_is_g ? 0 : 1)) % 2 == 0;
                        const int row_is_x = (y - MID) % 2 == 0;
                        pl[0][(size_t)y * STRIDE + i] = g ? level[1] : (row_is_x ? level[0] : level[2]);
                    }
            }
            const float *c0 = pl[0] + (size_t)MID * STRIDE + off, *lp = pl[1] + (size_t)MID * STRIDE + off;
            const float *gr = pl[2] + (size_t)MID * STRIDE + off, *dr = pl[3] + (size_t)MID * STRIDE + off;
            const float *xr = pl[4] + (size_t)MID * STRIDE + off;
            for (int a = 0; a < 2; a++) {
                for (int k = 0; k < 4; k++)
                    for (size_t i = 0; i < n + 8; i++) outs[a][k][i] = SENTINEL;
                for (size_t i = 0; i < 3 * n + 8; i++) rgb[a][i] = SENTINEL;
            }
#define RCD_SAME(idx, what, count) \
    ok[idx] &= same_floats(what, outs[0][0], outs[1][0], (count), 0) && bits(outs[1][0][(count)]) == bits(SENTINEL)
            S->rcd_hpf(c0, s, outs[0][0], outs[0][1], outs[0][2], outs[0][3], n);
            K->rcd_hpf(c0, s, outs[1][0], outs[1][1], outs[1][2], outs[1][3], n);
            for (int k = 0; k < 4; k++)
                ok[0] &= same_floats("rcd_hpf", outs[0][k], outs[1][k], n, 0) && bits(outs[1][k][n]) == bits(SENTINEL);
            if (trial % 10 == 0)
                for (size_t i = 0; i < n; i++) ok[0] &= outs[0][0][i] == 0.0f && outs[0][1][i] == 0.0f && outs[0][2][i] == 0.0f && outs[0][3][i] == 0.0f;

            for (size_t i = 0; i < n + 8; i++) outs[0][0][i] = outs[1][0][i] = SENTINEL;
            /* Squares as the real inputs are; every third trial tiny ones (the floor). */
            float *sq = pl[1];
            if (trial % 3 == 0)
                for (size_t i = 0; i < (size_t)STRIDE * RROWS; i++) sq[i] = (float)(rnd() * 4e-10);
            S->rcd_dir(lp - s - 1, lp, lp + s + 1, lp - 1, lp + s, lp + 1, outs[0][0], n);
            K->rcd_dir(lp - s - 1, lp, lp + s + 1, lp - 1, lp + s, lp + 1, outs[1][0], n);
            RCD_SAME(1, "rcd_dir", n);

            for (size_t i = 0; i < n + 8; i++) outs[0][0][i] = outs[1][0][i] = SENTINEL;
            S->rcd_lpf(c0, s, outs[0][0], n);
            K->rcd_lpf(c0, s, outs[1][0], n);
            RCD_SAME(2, "rcd_lpf", n);

            for (size_t i = 0; i < n + 8; i++) outs[0][0][i] = outs[1][0][i] = SENTINEL;
            S->rcd_green(c0, lp, dr, s, outs[0][0], n, first_is_g);
            K->rcd_green(c0, lp, dr, s, outs[1][0], n, first_is_g);
            RCD_SAME(3, "rcd_green", n);

            for (size_t i = 0; i < n + 8; i++) outs[0][0][i] = outs[1][0][i] = SENTINEL;
            S->rcd_cross(c0, gr, dr, s, outs[0][0], n, first_is_g);
            K->rcd_cross(c0, gr, dr, s, outs[1][0], n, first_is_g);
            RCD_SAME(4, "rcd_cross", n);
#undef RCD_SAME

            S->rcd_rgb(c0, gr, xr, dr, s, rgb[0], n, first_is_g, colour);
            K->rcd_rgb(c0, gr, xr, dr, s, rgb[1], n, first_is_g, colour);
            ok[5] &= same_floats("rcd_rgb", rgb[0], rgb[1], 3 * n, 0) && bits(rgb[1][3 * n]) == bits(SENTINEL);
        }
        for (int k = 0; k < 6; k++) {
            if (!ok[k]) fprintf(stderr, "  %s: %s differs from the scalar reference\n", set_name(isa), names[k]);
            CHECK(ok[k]);
        }
    }
    if (!sets) printf("     no SIMD set on this machine: nothing to compare\n");
    for (int k = 0; k < 5; k++) okp__aligned_free(pl[k]);
    for (int a = 0; a < 2; a++) {
        for (int k = 0; k < 4; k++) okp__aligned_free(outs[a][k]);
        okp__aligned_free(rgb[a]);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* The whole pipeline                                                                        */
/* ---------------------------------------------------------------------------------------- */

static void random_params(okp_params *p)
{
#define SL() (float)(rnd() < 0.2 ? (rnd() < 0.5 ? -100 : 100) : rnd() * 200 - 100)
    okp_params_init(p);
    if (rnd() < 0.35) snprintf(p->profile, sizeof p->profile, "%s", "leica-q2-color");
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

/* The base of a synthetic RAW file is the same bits with the SIMD and the scalar kernels, at
 * every scale (preview scales whole, scale 1 through tiles). */
static void test_base_same_bits(void)
{
    const uint32_t W = 1203, H = 803; /* odd sizes: rows end inside a vector */
    bb_opts o = BB_DEFAULTS;
    o.has_active = 1;
    o.active[0] = 3, o.active[1] = 5, o.active[2] = H - 2, o.active[3] = W - 4; /* odd origin: other phase */
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            double v = 512 + (16383 - 512) * (0.1 + 1.2 * x / W) * (0.7 + 0.3 * rnd());
            cfa[(size_t)y * W + x] = (uint16_t)(v > 16383 ? 16383 : v);
        }
    size_t len = 0;
    uint8_t *file = bb_dng(cfa, W, H, &o, &len);
    pair p[4];
    for (int k = 0; k < 4; k++) {
        CHECK(pair_open(&p[k], file, len, 1 << k));
        okp_base *a = p[k].base[0], *b = p[k].base[1];
        if (!a || !b) continue;
        const size_t row = (size_t)a->width * 3;
        float *x = malloc(row * sizeof(float)), *y = malloc(row * sizeof(float));
        int same = 1;
        okp_err err;
        for (uint32_t j = 0; j < a->height && same; j++) {
            CHECK_EQ_INT(okp__base_read_rect(a, 0, j, a->width, 1, x, row, 1, NULL, &err), OKP_OK);
            CHECK_EQ_INT(okp__base_read_rect(b, 0, j, b->width, 1, y, row, 1, NULL, &err), OKP_OK);
            same = memcmp(x, y, row * sizeof(float)) == 0;
        }
        if (!same) fprintf(stderr, "  scale %d: the SIMD base differs from the scalar one\n", 1 << k);
        CHECK(same);
        free(x);
        free(y);
        pair_close(&p[k]);
    }
    free(file);
    free(cfa);
}

/* Stage 9's locally adaptive kernel (pipeline/tone_local.c): a table and a coefficient grid of
 * random values, rows at random grid positions (inside, outside, slanted), any input. */
static void test_tone_local_kernel(void)
{
    enum { GW = 37, GH = 23, N = 300 };
    okp__tone_local *t = okp__aligned_alloc(sizeof *t);
    float *ab = okp__aligned_alloc((size_t)(GH + 1) * 2 * (GW + 1) * sizeof(float));
    static float in[3][N], ref[3][N], got[3][N];
    for (int isa = 1; isa <= 2; isa++) {
        const okp__kernels *k = render_set(isa);
        if (!k) continue;
        int ok = 1;
        for (int trial = 0; trial < 300 && ok; trial++) {
            for (int i = 0; i < (GH + 1) * (GW + 1); i++) {
                ab[2 * i] = (float)rnd();
                ab[2 * i + 1] = (float)(rnd() * 8 - 6);
            }
            t->ab = ab;
            t->row = 2 * (GW + 1);
            t->gx_max = GW - 1, t->gy_max = GH - 1;
            t->log2y = okp__tone_log2_table();
            const double hs = rnd() * 200 - 100, sh = rnd() * 200 - 100;
            for (int i = 0; i <= OKP__TONE_LOCAL_LUT_N + 1; i++)
                t->lut[i] = (float)okp__tone_eval(exp2(-10.5 + 14.5 * i / (OKP__TONE_LOCAL_LUT_N + 1)), hs, sh, 0, 0, NULL);
            const size_t n = trial < 280 ? (size_t)trial : N;
            fill3(in[0], in[1], in[2], n, -1.0f, 20.0f, 0);
            const float pos[4] = {(float)(rnd() * 60 - 10), (float)(rnd() * 0.6 - 0.3), (float)(rnd() * 40 - 8),
                                  trial % 3 ? 0.0f : (float)(rnd() * 0.4 - 0.2)};
            memcpy(ref, in, sizeof in), memcpy(got, in, sizeof in);
            okp__kernels_scalar.tone_local(t, pos, ref[0], ref[1], ref[2], n);
            k->tone_local(t, pos, got[0], got[1], got[2], n);
            for (int c = 0; c < 3; c++) ok &= same_floats("tone_local", ref[c], got[c], n, PIPE_ULPS);
        }
        CHECK(ok);
    }
    okp__aligned_free(ab);
    okp__aligned_free(t);
}

/* ---- the JPEG decoder's kernels (simd/idct*.c): scaled IDCT and Y'CbCr rows ---- */

/* The two passes of okp_simd.h written straight from the definition, for every size: the
 * scalar reference has a short path for 2 x 2, and must still be this. */
static void idct_by_definition(const int16_t coef[64], uint8_t *out, size_t stride, int nh, int nv)
{
    const int lh = nh == 8 ? 3 : nh == 4 ? 2 : nh == 2 ? 1 : 0, lv = nv == 8 ? 3 : nv == 4 ? 2 : nv == 2 ? 1 : 0;
    int32_t   t[8][8];
    for (int v = 0; v < nv; v++)
        for (int x = 0; x < nh; x++) {
            int64_t s = 0;
            for (int u = 0; u < nh; u++) s += (int64_t)coef[v * 8 + u] * okp__idct_basis[lh][u][x];
            s = (s + 1024) >> 11;
            t[v][x] = (int32_t)(s < -32768 ? -32768 : s > 32767 ? 32767 : s);
        }
    for (int y = 0; y < nv; y++)
        for (int x = 0; x < nh; x++) {
            int64_t s = 0;
            for (int v = 0; v < nv; v++) s += (int64_t)t[v][x] * okp__idct_basis[lv][v][y];
            s = ((s + 65536) >> 17) + 128;
            out[(size_t)y * stride + (size_t)x] = (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
        }
}

static void test_jpeg_decoder_kernels(void)
{
    for (int isa = OKP__ISA_AVX2; isa <= OKP__ISA_NEON; isa++) {
#ifdef OKP_TEST_NEON_EMUL
        if (isa != OKP__ISA_NEON) continue;
        const okp__idct_fn    idct = okp__idct_neon;
        const okp__ycc_rgb_fn ycc = okp__ycc_rgb_neon;
#else
        if (!okp__simd_isa_available((okp__isa)isa)) continue;
        const okp__idct_fn    idct = okp__idct_get((okp__isa)isa);
        const okp__ycc_rgb_fn ycc = okp__ycc_rgb_get((okp__isa)isa);
#endif
        long blocks = 0, bad = 0;
        static const int N[4] = {1, 2, 4, 8};
        for (int round = 0; round < 6000; round++) {
            int16_t coef[64];
            /* Kinds of blocks: photo-like (decaying), full range noise, the extremes that
             * saturate both narrowing steps, sparse. */
            for (int i = 0; i < 64; i++) {
                const double r = rnd();
                switch (round % 5) {
                case 0: coef[i] = (int16_t)((r - 0.5) * 2040.0 / (1 + (i >> 3) + (i & 7))); break;
                case 1: coef[i] = (int16_t)((r - 0.5) * 65535.0); break;
                case 2: coef[i] = r < 0.34 ? 32767 : r < 0.67 ? -32768 : 0; break;
                case 3: coef[i] = (int16_t)(r < 0.9 ? 0 : (rnd() - 0.5) * 4000.0); break;
                default: coef[i] = (int16_t)((i & 1 ? -1 : 1) * (round & 2 ? 32767 : -32768)); break;
                }
            }
            for (int a = 0; a < 4; a++)
                for (int b = 0; b < 4; b++) {
                    const int nh = N[a], nv = N[b];
                    uint8_t   want[12 * 16], got[12 * 16];
                    memset(want, 0x3C, sizeof want);
                    memset(got, 0x3C, sizeof got);
                    okp__idct_scalar(coef, want + 16 + 2, 16, nh, nv);
                    idct(coef, got + 16 + 2, 16, nh, nv);
                    uint8_t def[12 * 16];
                    memset(def, 0x3C, sizeof def);
                    idct_by_definition(coef, def + 16 + 2, 16, nh, nv);
                    if (memcmp(want, def, sizeof want) != 0) bad++;
                    blocks++;
                    /* the same samples, and nothing written outside nh x nv */
                    if (memcmp(want, got, sizeof want) != 0) bad++;
                    for (int y = 0; y < 12; y++)
                        for (int x = 0; x < 16; x++)
                            if ((y < 1 || y >= 1 + nv || x < 2 || x >= 2 + nh) && got[y * 16 + x] != 0x3C) bad++;
                }
            /* A block with only a DC coefficient is that one sample everywhere. */
            int16_t dc[64] = {0};
            dc[0] = coef[0];
            uint8_t flat[64];
            idct(dc, flat, 8, 8, 8);
            for (int i = 0; i < 64; i++)
                if (flat[i] != okp__idct_dc(dc[0])) bad++;
        }
        CHECK_EQ_INT(bad, 0);

        long rows = 0, badrows = 0;
        for (int round = 0; round < 400; round++) {
            const size_t n = (size_t)(round % 67);
            uint8_t      y[80], cb[80], cr[80], want[80 * 4 + 8], got[80 * 4 + 8];
            for (size_t i = 0; i < 80; i++) {
                y[i] = (uint8_t)(rnd() * 256.0);
                cb[i] = round % 3 ? (uint8_t)(rnd() * 256.0) : (uint8_t)(i & 1 ? 255 : 0);
                cr[i] = round % 3 ? (uint8_t)(rnd() * 256.0) : (uint8_t)(i & 2 ? 255 : 0);
            }
            for (int bpp = 3; bpp <= 4; bpp++) {
                memset(want, 0x77, sizeof want);
                memset(got, 0x77, sizeof got);
                okp__ycc_rgb_scalar(y, cb, cr, want, n, bpp);
                ycc(y, cb, cr, got, n, bpp);
                rows++;
                if (memcmp(want, got, sizeof want) != 0) badrows++;
            }
        }
        CHECK_EQ_INT(badrows, 0);
        printf("     %s: %ld scaled IDCT blocks and %ld colour rows equal the scalar reference\n", set_name(isa), blocks,
               rows);
    }
}

int main(void)
{
#ifdef OKP_TEST_NEON_EMUL
    printf("     NEON kernels through the C model of the intrinsics (not an arm64 CPU)\n");
    RUN(test_planar_kernels);
    RUN(test_tone_local_kernel);
    RUN(test_encoders);
    RUN(test_base_kernels);
    RUN(test_rcd_kernels);
    RUN(test_jpeg_decoder_kernels);
    /* Built but not run here: they go through the library's own dispatch. */
    (void)test_dispatch, (void)test_pipeline_chart, (void)test_pipeline_raw, (void)test_base_same_bits;
#else
    printf("     instruction set in use: %s\n", okp__simd_isa_name(okp__simd_isa()));
    RUN(test_dispatch);
    RUN(test_planar_kernels);
    RUN(test_tone_local_kernel);
    RUN(test_encoders);
    RUN(test_base_kernels);
    RUN(test_rcd_kernels);
    RUN(test_jpeg_decoder_kernels);
    RUN(test_pipeline_chart);
    RUN(test_pipeline_raw);
    RUN(test_base_same_bits);
#endif
    return okp_test_finish();
}
