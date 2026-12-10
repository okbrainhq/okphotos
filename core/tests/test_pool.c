/*
 * test_pool.c - the worker pool of a context (util/pool.h, WP-A6): coverage of the pieces,
 * slots, errors, cancel, several callers on one pool, nested runs, shutdown, and the promise
 * that the thread count never changes a byte of a render or a base (1, 2, 7 and 24 threads).
 *
 * Runs under ASan + UBSan (make core-asan) and ThreadSanitizer (make core-tsan).
 */
#include "okp_test.h"

#include "base_build.h"

#include "base/base.h"
#include "decode/decode.h"
#include "pipeline/stages.h"
#include "util/pool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* ---------------------------------------------------------------------------------------- */
/* Mechanics                                                                                 */
/* ---------------------------------------------------------------------------------------- */

#define COVER_N 5000

typedef struct cover {
    atomic_int hits[COVER_N];
    atomic_int in_slot[64]; /* how many pieces run in each slot right now */
    atomic_int slot_clash;  /* a slot was used by two pieces at once      */
    atomic_int slot_high;   /* the highest slot seen                      */
    uint32_t   fail_at;     /* a piece holding this index fails           */
    int        spin;        /* busy work per item                         */
} cover;

static void cover_reset(cover *c)
{
    for (int i = 0; i < COVER_N; i++) atomic_init(&c->hits[i], 0);
    for (int i = 0; i < 64; i++) atomic_init(&c->in_slot[i], 0);
    atomic_init(&c->slot_clash, 0);
    atomic_init(&c->slot_high, 0);
    c->fail_at = UINT32_MAX;
    c->spin = 0;
}

static _Thread_local volatile double sink; /* per thread: the busy work must not race */

static int cover_fn(void *arg, uint32_t begin, uint32_t end, uint32_t slot)
{
    cover *c = arg;
    if (slot >= 64) {
        atomic_fetch_add(&c->slot_clash, 1);
        return OKP_E_INTERNAL;
    }
    if (atomic_fetch_add(&c->in_slot[slot], 1) != 0) atomic_fetch_add(&c->slot_clash, 1);
    int high = atomic_load(&c->slot_high);
    while ((int)slot > high && !atomic_compare_exchange_weak(&c->slot_high, &high, (int)slot)) {
    }
    int rc = OKP_OK;
    for (uint32_t i = begin; i < end; i++) {
        atomic_fetch_add(&c->hits[i], 1);
        double x = 0;
        for (int k = 0; k < c->spin; k++) x += k * 0.5;
        sink = x;
        if (i == c->fail_at) rc = OKP_E_FORMAT;
    }
    atomic_fetch_sub(&c->in_slot[slot], 1);
    return rc;
}

static void test_coverage(void)
{
    static const uint32_t ns[] = {1, 2, 7, 64, 999, COVER_N};
    static const uint32_t grains[] = {0, 1, 3, 32, 6000};
    static const uint32_t threads[] = {0, 1, 2, 7, 24, 200};
    static const uint32_t sizes[] = {1, 2, 24};
    static cover c;
    for (size_t p = 0; p < 4; p++) {
        /* p == 3: no pool (threads of the call's own, okp__parallel_ranges). */
        okp__pool *pool = p < 3 ? okp__pool_new(sizes[p]) : NULL;
        CHECK(p == 3 || pool != NULL);
        for (size_t a = 0; a < sizeof ns / sizeof ns[0]; a++)
            for (size_t g = 0; g < sizeof grains / sizeof grains[0]; g++)
                for (size_t t = 0; t < sizeof threads / sizeof threads[0]; t++) {
                    cover_reset(&c);
                    c.spin = 50;
                    CHECK_EQ_INT(okp__pool_run(pool, ns[a], grains[g], threads[t], cover_fn, &c, NULL), OKP_OK);
                    int bad = 0;
                    for (uint32_t i = 0; i < COVER_N; i++) bad += atomic_load(&c.hits[i]) != (i < ns[a] ? 1 : 0);
                    CHECK_EQ_INT(bad, 0);
                    CHECK_EQ_INT(atomic_load(&c.slot_clash), 0);
                    CHECK(atomic_load(&c.slot_high) < (int)okp__pool_slots(pool, ns[a], grains[g], threads[t]));
                }
        okp__pool_free(pool);
    }
    /* n == 0 is a no-op, or "cancelled" when the flag is up. */
    okp__pool *pool = okp__pool_new(4);
    okp_cancel *cn = okp_cancel_new();
    okp_cancel_request(cn);
    CHECK_EQ_INT(okp__pool_run(pool, 0, 1, 4, cover_fn, &c, NULL), OKP_OK);
    CHECK_EQ_INT(okp__pool_run(pool, 0, 1, 4, cover_fn, &c, cn), OKP_E_CANCELLED);
    okp_cancel_free(cn);
    okp__pool_free(pool);
    okp__pool_free(NULL);
    CHECK_EQ_INT(okp__pool_size(NULL), 1);
}

static void test_errors(void)
{
    static cover c;
    okp__pool *pool = okp__pool_new(8);
    cover_reset(&c);
    c.fail_at = 500;
    CHECK_EQ_INT(okp__pool_run(pool, 1000, 10, 8, cover_fn, &c, NULL), OKP_E_FORMAT);
    /* The piece that failed ran; pieces claimed after the failure was seen did not. */
    CHECK_EQ_INT(atomic_load(&c.hits[500]), 1);
    cover_reset(&c);
    c.fail_at = 0;
    c.spin = 2000;
    CHECK_EQ_INT(okp__pool_run(pool, COVER_N, 1, 1, cover_fn, &c, NULL), OKP_E_FORMAT);
    int ran = 0;
    for (int i = 0; i < COVER_N; i++) ran += atomic_load(&c.hits[i]);
    CHECK_EQ_INT(ran, 1); /* one thread: nothing after the first piece */
    /* The legacy entry point keeps its contract on top of the pool code. */
    CHECK_EQ_INT(okp__parallel_ranges(0, 10, 8, NULL, NULL, NULL), OKP_OK);
    okp__pool_free(pool);
}

typedef struct canceller {
    okp_cancel *c;
    int         after_ms;
} canceller;

static void *cancel_main(void *arg)
{
    const canceller *k = arg;
    struct timespec ts = {0, (long)k->after_ms * 1000000L};
    nanosleep(&ts, NULL);
    okp_cancel_request(k->c);
    return NULL;
}

static int slow_fn(void *arg, uint32_t begin, uint32_t end, uint32_t slot)
{
    (void)arg;
    (void)slot;
    for (uint32_t i = begin; i < end; i++) {
        struct timespec ts = {0, 200000}; /* 0.2 ms per item */
        nanosleep(&ts, NULL);
    }
    return OKP_OK;
}

/* A raised flag stops the run within about one piece per thread. */
static void test_cancel(void)
{
    okp__pool *pool = okp__pool_new(8);
    okp_cancel *c = okp_cancel_new();
    canceller k = {c, 5};
    pthread_t th;
    double t0 = now_ms();
    CHECK_EQ_INT(pthread_create(&th, NULL, cancel_main, &k), 0);
    /* 100,000 items of 0.2 ms on 8 threads: 2.5 s if nothing stops it. */
    int rc = okp__pool_run(pool, 100000, 4, 8, slow_fn, NULL, c);
    double dt = now_ms() - t0;
    pthread_join(th, NULL);
    CHECK_EQ_INT(rc, OKP_E_CANCELLED);
    CHECK(dt < 250.0);
    printf("     cancelled after %.1f ms (flag raised at 5 ms)\n", dt);
    okp_cancel_free(c);
    okp__pool_free(pool);
}

/* ---- nesting ---- */

typedef struct nest {
    okp__pool *pool;
    int        depth;
    uint32_t   fan;
    uint32_t   threads;
    atomic_int leaves;
} nest;

typedef struct nest_arg {
    nest *n;
    int   level;
} nest_arg;

static int nest_fn(void *arg, uint32_t begin, uint32_t end, uint32_t slot)
{
    (void)slot;
    const nest_arg *a = arg;
    for (uint32_t i = begin; i < end; i++) {
        if (a->level + 1 >= a->n->depth) {
            atomic_fetch_add(&a->n->leaves, 1);
            double x = 0;
            for (int k = 0; k < 200; k++) x += k;
            sink = x;
            continue;
        }
        nest_arg inner = {a->n, a->level + 1};
        int rc = okp__pool_run(a->n->pool, a->n->fan, 1, a->n->threads, nest_fn, &inner, NULL);
        if (rc != OKP_OK) return rc;
    }
    return OKP_OK;
}

/* A piece that runs a job on the same pool: every level completes, whatever the pool size. */
static void test_nested(void)
{
    static const uint32_t sizes[] = {1, 2, 3, 24};
    for (size_t s = 0; s < 4; s++) {
        nest n;
        n.pool = okp__pool_new(sizes[s]);
        n.depth = 4;
        n.fan = 6;
        n.threads = 24;
        atomic_init(&n.leaves, 0);
        nest_arg top = {&n, 0};
        CHECK_EQ_INT(okp__pool_run(n.pool, n.fan, 1, n.threads, nest_fn, &top, NULL), OKP_OK);
        CHECK_EQ_INT(atomic_load(&n.leaves), 6 * 6 * 6 * 6);
        okp__pool_free(n.pool);
    }
}

typedef struct caller {
    okp__pool *pool;
    int        rounds;
    int        nested;
    int        failures;
} caller;

static void *caller_main(void *arg)
{
    caller *c = arg;
    static _Thread_local cover cv;
    for (int r = 0; r < c->rounds; r++) {
        if (c->nested) {
            nest n;
            n.pool = c->pool;
            n.depth = 3;
            n.fan = 5;
            n.threads = 24;
            atomic_init(&n.leaves, 0);
            nest_arg top = {&n, 0};
            if (okp__pool_run(c->pool, n.fan, 1, n.threads, nest_fn, &top, NULL) != OKP_OK || atomic_load(&n.leaves) != 125)
                c->failures++;
            continue;
        }
        cover_reset(&cv);
        cv.spin = 20;
        const uint32_t n = 100 + (uint32_t)r * 37 % 900;
        if (okp__pool_run(c->pool, n, 1 + (uint32_t)r % 7, 24, cover_fn, &cv, NULL) != OKP_OK) c->failures++;
        for (uint32_t i = 0; i < COVER_N; i++)
            if (atomic_load(&cv.hits[i]) != (i < n ? 1 : 0)) {
                c->failures++;
                break;
            }
        if (atomic_load(&cv.slot_clash)) c->failures++;
    }
    return NULL;
}

/* Twelve threads use one pool at once (as the daemon does: a render per base, base builds),
 * half of them with nested runs. */
static void test_many_callers(void)
{
    okp__pool *pool = okp__pool_new(6);
    enum { NC = 12 };
    pthread_t tid[NC];
    caller c[NC];
    for (int i = 0; i < NC; i++) {
        c[i].pool = pool;
        c[i].rounds = 40;
        c[i].nested = i & 1;
        c[i].failures = 0;
        CHECK_EQ_INT(pthread_create(&tid[i], NULL, caller_main, &c[i]), 0);
    }
    int failures = 0;
    for (int i = 0; i < NC; i++) {
        pthread_join(tid[i], NULL);
        failures += c[i].failures;
    }
    CHECK_EQ_INT(failures, 0);
    okp__pool_free(pool);
}

/* Contexts come and go: workers start on first use and are joined by okp_ctx_free (ASan and
 * TSan report a thread or a block that outlives its context). */
static void test_lifecycle(void)
{
    static cover c;
    for (int i = 0; i < 50; i++) {
        okp_ctx_opts o = {0};
        o.threads = (uint32_t)(1 + i % 9);
        okp_ctx *ctx = okp_ctx_new(&o);
        CHECK(ctx != NULL);
        if (!ctx) continue;
        CHECK_EQ_INT(okp__ctx_threads(ctx), o.threads);
        CHECK_EQ_INT(okp__pool_size(okp__ctx_pool(ctx)), o.threads);
        if (i % 3) {
            cover_reset(&c);
            CHECK_EQ_INT(okp__pool_run(okp__ctx_pool(ctx), 300, 2, o.threads, cover_fn, &c, NULL), OKP_OK);
            CHECK_EQ_INT(atomic_load(&c.hits[299]), 1);
        }
        okp_ctx_free(ctx);
    }
    okp_ctx *ctx = okp_ctx_new(NULL);
    CHECK(ctx && okp__ctx_threads(ctx) >= 1 && okp__ctx_threads(ctx) <= 64);
    okp_ctx_free(ctx);
    CHECK_EQ_INT(okp__ctx_threads(NULL), 1);
    CHECK(okp__ctx_pool(NULL) == NULL);
}

/* ---------------------------------------------------------------------------------------- */
/* The thread count changes no byte                                                          */
/* ---------------------------------------------------------------------------------------- */

static const uint32_t THREADS[] = {1, 2, 7, 24};
#define NT (sizeof THREADS / sizeof THREADS[0])

static const char *EVERYTHING =
    "{\"exposure\":0.7,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":10},\"highlights\":-50,\"shadows\":40,"
    "\"whites\":10,\"blacks\":-10,\"contrast\":30,\"curve\":{\"rgb\":[[0,0],[0.3,0.25],[0.7,0.78],[1,1]],"
    "\"r\":[[0,0],[1,0.95]],\"g\":null,\"b\":null},\"vibrance\":30,\"saturation\":15,"
    "\"hsl\":{\"h\":[10,0,0,-20,0,0,0,0],\"s\":[0,20,0,0,0,30,0,0],\"l\":[0,0,0,10,0,-20,0,0]}}";
static const char *ROTATED = "{\"saturation\":20,\"crop\":{\"x\":0.05,\"y\":0.1,\"w\":0.9,\"h\":0.8,\"angle\":4},"
                             "\"rotate\":90,\"flip_h\":true}";

/* Renders `json` from a base of the synthetic chart built in a context with `threads`. */
static uint8_t *render_chart(uint32_t threads, const char *json, uint32_t ow, uint32_t oh, okp_pixfmt fmt,
                             uint32_t (*hist_out)[256])
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    okp_ctx *ctx = okp_ctx_new(&o);
    okp_image *img = NULL;
    okp_base *base = NULL;
    okp_params p;
    okp_err err;
    uint8_t *px = NULL;
    if (ctx && okp_open_synthetic(ctx, 2400, 1600, &img, &err) == OKP_OK &&
        okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, &err) == OKP_OK &&
        okp_params_parse(json, strlen(json), &p, &err) == OKP_OK) {
        const size_t stride = (size_t)ow * okp_pixfmt_bytes(fmt);
        px = okp_pixels_alloc(stride * oh);
        okp_view v = {0.0, 0.0, 1.0, 1.0, ow, oh, 0, OKP_CS_SRGB};
        if (px && okp_render(base, &p, &v, fmt, px, stride, NULL, &err) != OKP_OK) {
            okp_pixels_free(px);
            px = NULL;
        }
        if (px && hist_out) {
            if (okp_histogram(base, &p, hist_out, &err) != OKP_OK) memset(hist_out, 0, 4 * 256 * sizeof(uint32_t));
        }
    }
    okp_base_free(base);
    okp_close(img);
    okp_ctx_free(ctx);
    return px;
}

static void test_render_threads(void)
{
    static const struct {
        const char *json;
        uint32_t    w, h;
        okp_pixfmt  fmt;
    } cases[] = {
        {"{}", 2048, 1365, OKP_PIX_RGBA8},
        {NULL, 2048, 1365, OKP_PIX_RGBA8}, /* EVERYTHING */
        {NULL, 1100, 1500, OKP_PIX_RGB8},  /* ROTATED (crop angle: the affine sampler) */
        {NULL, 2400, 1600, OKP_PIX_RGBA16},
        {NULL, 3000, 2000, OKP_PIX_RGB16}, /* enlarging */
        {"{}", 77, 3, OKP_PIX_RGBA8},      /* below the size that goes on the pool */
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const char *json = cases[c].json ? cases[c].json : (c == 2 ? ROTATED : EVERYTHING);
        const size_t bytes = (size_t)cases[c].w * cases[c].h * okp_pixfmt_bytes(cases[c].fmt);
        uint8_t *ref = NULL;
        uint32_t ref_hist[4][256], hist[4][256];
        for (size_t t = 0; t < NT; t++) {
            uint8_t *px = render_chart(THREADS[t], json, cases[c].w, cases[c].h, cases[c].fmt, t ? hist : ref_hist);
            CHECK(px != NULL);
            if (!px) continue;
            if (!ref) {
                ref = px;
                continue;
            }
            CHECK(memcmp(ref, px, bytes) == 0);
            CHECK(memcmp(ref_hist, hist, sizeof hist) == 0);
            okp_pixels_free(px);
        }
        okp_pixels_free(ref);
    }
}

/* A synthetic DNG: preview bases and renders from scale-1 tiles are the same for 1, 2, 7 and
 * 24 threads. */
static uint16_t *noise_cfa(uint32_t W, uint32_t H)
{
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    if (!cfa) return NULL;
    uint32_t s = 12345;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            s = s * 1664525u + 1013904223u;
            /* A gradient into clipping, with noise: every branch of the highlight rule. */
            double v = 512.0 + (16383.0 - 512.0) * (0.2 + 1.1 * x / W) + (double)(s >> 22) - 512.0;
            if (v > 16383.0) v = 16383.0;
            if (v < 0.0) v = 0.0;
            cfa[(size_t)y * W + x] = (uint16_t)v;
        }
    return cfa;
}

static void test_base_threads(void)
{
    const uint32_t W = 1700, H = 1100;
    bb_opts o = BB_DEFAULTS;
    uint16_t *cfa = noise_cfa(W, H);
    size_t len = 0;
    uint8_t *file = cfa ? bb_dng(cfa, W, H, &o, &len) : NULL;
    CHECK(file != NULL);
    if (!file) {
        free(cfa);
        return;
    }
    float *ref[3] = {NULL, NULL, NULL};
    uint8_t *ref_px = NULL;
    size_t sizes[3] = {0, 0, 0};
    const uint32_t ow = 1300, oh = 900;
    for (size_t t = 0; t < NT; t++) {
        okp_ctx_opts co = {0};
        co.threads = THREADS[t];
        co.tile_cache_bytes = 8u << 20; /* small: tiles are evicted and developed again */
        okp_ctx *ctx = okp_ctx_new(&co);
        okp_image *img = NULL;
        okp_err err;
        CHECK(ctx && okp_open_mem(ctx, file, len, &img, &err) == OKP_OK);
        if (!img) {
            okp_ctx_free(ctx);
            continue;
        }
        /* Preview scales: the whole picture, bands on the pool. */
        for (int k = 0; k < 3; k++) {
            okp_base *base = NULL;
            CHECK_EQ_INT(okp_base_build(img, 2 << k, 0, NULL, &base, &err), OKP_OK);
            if (!base) continue;
            const size_t bytes = base->stride * base->height * sizeof(float);
            float *px = malloc(bytes);
            for (uint32_t y = 0; y < base->height && px; y++) {
                memset(px + (size_t)y * base->stride, 0, base->stride * sizeof(float));
                memcpy(px + (size_t)y * base->stride, base->px + (size_t)y * base->stride, (size_t)base->width * 3 * sizeof(float));
            }
            if (!ref[k]) {
                ref[k] = px;
                sizes[k] = bytes;
            } else {
                CHECK(px && sizes[k] == bytes && memcmp(px, ref[k], bytes) == 0);
                free(px);
            }
            okp_base_free(base);
        }
        /* Scale 1: tiles developed on the pool while the strips render on it. */
        okp_base *base = NULL;
        CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &base, &err), OKP_OK);
        okp_params p;
        CHECK_EQ_INT(okp_params_parse(EVERYTHING, strlen(EVERYTHING), &p, &err), OKP_OK);
        uint8_t *px = okp_pixels_alloc((size_t)ow * oh * 4);
        okp_view v = {0.05, 0.1, 0.8, 0.85, ow, oh, 0, OKP_CS_SRGB};
        CHECK(base && px && okp_render(base, &p, &v, OKP_PIX_RGBA8, px, (size_t)ow * 4, NULL, &err) == OKP_OK);
        if (!ref_px) {
            ref_px = px;
        } else {
            CHECK(px && memcmp(px, ref_px, (size_t)ow * oh * 4) == 0);
            okp_pixels_free(px);
        }
        okp_base_free(base);
        okp_close(img);
        okp_ctx_free(ctx);
    }
    for (int k = 0; k < 3; k++) free(ref[k]);
    okp_pixels_free(ref_px);
    free(file);
    free(cfa);
}

/* ---------------------------------------------------------------------------------------- */
/* Several API calls on one context at once (the daemon: a render per base, base builds)     */
/* ---------------------------------------------------------------------------------------- */

typedef struct api_worker {
    int        kind;  /* 0: render a chart base, 1: build preview bases of the DNG, 2: read scale-1 tiles */
    okp_image *img;
    okp_base  *base;  /* kind 0 and 2: this thread's own base (one render per base) */
    const uint8_t *want;
    size_t     bytes;
    int        rounds;
    int        failures;
} api_worker;

static void *api_main(void *arg)
{
    api_worker *w = arg;
    okp_err err;
    okp_params p;
    okp_params_parse(EVERYTHING, strlen(EVERYTHING), &p, &err);
    uint8_t *px = okp_pixels_alloc(w->bytes ? w->bytes : 1);
    for (int r = 0; r < w->rounds && px; r++) {
        if (w->kind == 0) {
            okp_view v = {0, 0, 1, 1, 640, 420, 0, OKP_CS_SRGB};
            if (okp_render(w->base, &p, &v, OKP_PIX_RGBA8, px, 640 * 4, NULL, &err) != OKP_OK ||
                memcmp(px, w->want, w->bytes) != 0)
                w->failures++;
            uint32_t hist[4][256];
            if (okp_histogram(w->base, &p, hist, &err) != OKP_OK) w->failures++;
        } else if (w->kind == 1) {
            okp_base *b = NULL;
            if (okp_base_build(w->img, 4 << (r % 2), 0, NULL, &b, &err) != OKP_OK) w->failures++;
            okp_base_free(b);
        } else {
            okp_view v = {0.1, 0.1, 0.5, 0.5, 600, 400, 0, OKP_CS_SRGB};
            if (okp_render(w->base, &p, &v, OKP_PIX_RGBA8, px, 600 * 4, NULL, &err) != OKP_OK ||
                memcmp(px, w->want, w->bytes) != 0)
                w->failures++;
        }
    }
    okp_pixels_free(px);
    return NULL;
}

static void test_concurrent_api(void)
{
    okp_ctx_opts co = {0};
    co.threads = 6;
    co.tile_cache_bytes = 16u << 20;
    okp_ctx *ctx = okp_ctx_new(&co);
    okp_err err;
    okp_params p;
    okp_params_parse(EVERYTHING, strlen(EVERYTHING), &p, &err);
    /* Two chart images, a synthetic DNG with a scale-1 base per reader. */
    okp_image *chart[2] = {NULL, NULL};
    for (int i = 0; i < 2; i++) CHECK_EQ_INT(okp_open_synthetic(ctx, 1800 + 200 * (uint32_t)i, 1200, &chart[i], &err), OKP_OK);
    const uint32_t W = 1200, H = 800;
    bb_opts o = BB_DEFAULTS;
    uint16_t *cfa = noise_cfa(W, H);
    size_t len = 0;
    uint8_t *file = cfa ? bb_dng(cfa, W, H, &o, &len) : NULL;
    okp_image *dng = NULL;
    CHECK(file && okp_open_mem(ctx, file, len, &dng, &err) == OKP_OK);

    enum { NW = 7 };
    api_worker w[NW];
    uint8_t *want[NW];
    memset(w, 0, sizeof w);
    for (int i = 0; i < NW; i++) {
        want[i] = NULL;
        w[i].kind = i < 4 ? 0 : (i < 5 ? 1 : 2);
        w[i].rounds = w[i].kind == 1 ? 6 : 12;
        w[i].img = w[i].kind == 0 ? chart[i % 2] : dng;
        if (w[i].kind == 1 || !w[i].img) continue;
        CHECK_EQ_INT(okp_base_build(w[i].img, w[i].kind == 0 ? 2 : 1, 0, NULL, &w[i].base, &err), OKP_OK);
        /* The reference: the same render alone, before the threads start. */
        const uint32_t ow = w[i].kind == 0 ? 640 : 600, oh = w[i].kind == 0 ? 420 : 400;
        okp_view v = w[i].kind == 0 ? (okp_view){0, 0, 1, 1, ow, oh, 0, OKP_CS_SRGB}
                                    : (okp_view){0.1, 0.1, 0.5, 0.5, ow, oh, 0, OKP_CS_SRGB};
        w[i].bytes = (size_t)ow * oh * 4;
        want[i] = okp_pixels_alloc(w[i].bytes);
        CHECK(w[i].base && want[i] &&
              okp_render(w[i].base, &p, &v, OKP_PIX_RGBA8, want[i], (size_t)ow * 4, NULL, &err) == OKP_OK);
        w[i].want = want[i];
    }
    pthread_t tid[NW];
    for (int i = 0; i < NW; i++) CHECK_EQ_INT(pthread_create(&tid[i], NULL, api_main, &w[i]), 0);
    int failures = 0;
    for (int i = 0; i < NW; i++) {
        pthread_join(tid[i], NULL);
        failures += w[i].failures;
    }
    CHECK_EQ_INT(failures, 0);
    for (int i = 0; i < NW; i++) {
        okp_base_free(w[i].base);
        okp_pixels_free(want[i]);
    }
    okp_close(dng);
    for (int i = 0; i < 2; i++) okp_close(chart[i]);
    okp_ctx_free(ctx);
    free(file);
    free(cfa);
}

int main(void)
{
    RUN(test_coverage);
    RUN(test_errors);
    RUN(test_cancel);
    RUN(test_nested);
    RUN(test_many_callers);
    RUN(test_lifecycle);
    RUN(test_render_threads);
    RUN(test_base_threads);
    RUN(test_concurrent_api);
    return okp_test_finish();
}
