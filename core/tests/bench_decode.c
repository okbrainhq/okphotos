/*
 * bench_decode.c - stage-1 decode throughput (WP-A2). Reports only; the PLAN 7.7 pass/fail
 * budgets are WP-A6's. A decode is part of "open a 47 MP photo in Develop" (<= 300 ms) and of
 * the full-resolution export (<= 1.5 s).
 *
 *   bench_decode            synthetic files of the v1 sizes: a 47 MP packed 14-bit DNG
 *                           (8424 x 5632, Leica Q2) and a 33 MP ARW2 (7040 x 4688, A7C II / A7 IV);
 *                           since WP-A2b also a 47 MP lossless JPEG DNG (256 x 256 tiles of two
 *                           components, as the Adobe converter writes) and a 33 MP Sony lossless
 *                           ARW (512 x 512 tiles). Report only, no budget.
 *   bench_decode FILE...    real files as well (named by index only: sample names stay private)
 *
 * Each case: okp__decode_cfa (allocation included) with 1 thread and with one thread per CPU,
 * best of a few runs, in megapixels of stored raw image per second.
 */
#include "decode_build.h"
#include "lj92_build.h"
#include "decode/decode.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int bench(const char *label, okp_image *img, uint32_t threads, int reps)
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    okp_ctx *c = okp_ctx_new(&o);
    if (!c) return 1;
    okp_ctx *saved = img->ctx; /* the bench swaps the thread count of an open image */
    img->ctx = c;
    double best = 1e30;
    uint32_t w = 0, h = 0;
    int rc = OKP_OK;
    for (int r = 0; r < reps && rc == OKP_OK; r++) {
        okp__cfa cfa;
        okp_err err;
        double t0 = now();
        rc = okp__decode_cfa(img, NULL, &cfa, &err);
        double t = now() - t0;
        if (rc != OKP_OK) {
            printf("%s: %s: %s\n", label, okp_status_name(rc), err.msg);
            break;
        }
        w = cfa.width;
        h = cfa.height;
        okp__cfa_free(&cfa);
        if (t < best) best = t;
    }
    img->ctx = saved;
    uint32_t nt = c->opts.threads;
    okp_ctx_free(c);
    if (rc != OKP_OK) return 1;
    double mp = (double)w * h / 1e6;
    printf("decode  %-34s %5ux%-5u %2u thread%s %8.1f ms %8.1f MP/s\n", label, w, h, nt, nt == 1 ? " " : "s",
           best * 1e3, mp / best);
    return 0;
}

/* The lossless JPEG formats keep decoded chunks in the image's cache, so every run opens the
   file again: open (which validates every chunk header) + decode. */
static int bench_reopen(const char *label, const uint8_t *p, size_t n, uint32_t threads, int reps)
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    okp_ctx *c = okp_ctx_new(&o);
    if (!c) return 1;
    double best = 1e30;
    uint32_t w = 0, h = 0;
    int rc = OKP_OK;
    for (int r = 0; r < reps && rc == OKP_OK; r++) {
        okp_image *img = NULL;
        okp__cfa cfa;
        okp_err err;
        double t0 = now();
        rc = okp_open_mem(c, p, n, &img, &err);
        if (rc == OKP_OK) rc = okp__decode_cfa(img, NULL, &cfa, &err);
        double t = now() - t0;
        if (rc != OKP_OK) {
            printf("%s: %s: %s\n", label, okp_status_name(rc), err.msg);
            okp_close(img);
            break;
        }
        w = cfa.width;
        h = cfa.height;
        okp__cfa_free(&cfa);
        okp_close(img);
        if (t < best) best = t;
    }
    uint32_t nt = c->opts.threads;
    okp_ctx_free(c);
    if (rc != OKP_OK) return 1;
    double mp = (double)w * h / 1e6;
    printf("decode  %-34s %5ux%-5u %2u thread%s %8.1f ms %8.1f MP/s\n", label, w, h, nt, nt == 1 ? " " : "s",
           best * 1e3, mp / best);
    return 0;
}

static int bench_mem(const char *label, okp_ctx *ctx, const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, p, n, &img, &err) != OKP_OK) {
        printf("%s: open: %s\n", label, err.msg);
        return 1;
    }
    int rc = bench(label, img, 1, 3);
    rc |= bench(label, img, 0, 10);
    okp_close(img);
    return rc;
}

static uint64_t seed = 0x2545F4914F6CDD1Dull;
static uint32_t rnd32(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)seed;
}

int main(int argc, char **argv)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    if (!ctx) return 1;
    printf("bench_decode: %u CPUs\n", ctx->opts.threads);
    int rc = 0;

    /* 47 MP packed 14-bit DNG, values around a mid grey with noise. */
    {
        const uint32_t W = 8424, H = 5632;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        for (size_t i = 0; i < (size_t)W * H; i++) cfa[i] = (uint16_t)(2048 + (rnd32() & 1023));
        db_dng_opts o = DB_DNG_DEFAULTS;
        size_t n;
        uint8_t *p = db_dng(cfa, W, H, &o, &n);
        free(cfa);
        rc |= p ? bench_mem("synthetic Q2 DNG, packed 14-bit", ctx, p, n) : 1;
        free(p);
    }
    /* 33 MP ARW2: random bytes are valid blocks. */
    {
        const uint32_t W = 7040, H = 4688;
        uint8_t *strip = malloc((size_t)W * H);
        for (size_t i = 0; i < (size_t)W * H; i++) strip[i] = (uint8_t)rnd32();
        size_t n;
        uint8_t *p = db_arw(strip, W, H, db_sony_knots, 0, &n);
        free(strip);
        rc |= p ? bench_mem("synthetic A7C II ARW2", ctx, p, n) : 1;
        free(p);
    }
    /* 47 MP lossless JPEG DNG and 33 MP Sony lossless ARW, smooth values with noise. */
    {
        const uint32_t W = 8424, H = 5632;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        for (size_t i = 0; i < (size_t)W * H; i++)
            cfa[i] = (uint16_t)(1024 + (i % W) / 4 + (i / W) / 4 + (rnd32() & 255));
        lb_opts o = LB_DNG_DEFAULTS;
        o.enc.ncomp = 2;
        o.tile_w = 256;
        o.tile_h = 256;
        size_t n;
        uint8_t *p = lb_dng(cfa, W, H, &o, &n);
        free(cfa);
        if (p) {
            rc |= bench_reopen("synthetic 47 MP DNG, lossless JPEG", p, n, 1, 3);
            rc |= bench_reopen("synthetic 47 MP DNG, lossless JPEG", p, n, 0, 5);
        } else {
            rc = 1;
        }
        free(p);
    }
    {
        const uint32_t W = 7040, H = 4688;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        for (size_t i = 0; i < (size_t)W * H; i++)
            cfa[i] = (uint16_t)(1024 + (i % W) / 4 + (i / W) / 4 + (rnd32() & 255));
        lb_opts o = LB_ARW_DEFAULTS;
        size_t n;
        uint8_t *p = lb_arw(cfa, W, H, &o, &n);
        free(cfa);
        if (p) {
            rc |= bench_reopen("synthetic 33 MP ARW, Sony lossless", p, n, 1, 3);
            rc |= bench_reopen("synthetic 33 MP ARW, Sony lossless", p, n, 0, 5);
        } else {
            rc = 1;
        }
        free(p);
    }
    for (int i = 1; i < argc; i++) {
        okp_image *img = NULL;
        okp_err err;
        char label[64];
        snprintf(label, sizeof label, "file %d", i);
        if (okp_open_path(ctx, argv[i], &img, &err) != OKP_OK) {
            printf("%s: open: %s\n", label, err.msg);
            rc = 1;
            continue;
        }
        const okp__container *ct = okp__image_container(img);
        snprintf(label, sizeof label, "file %d (%s)", i, okp__codec_name(ct->raw.codec) ? okp__codec_name(ct->raw.codec) : "?");
        if (ct->chunk_cache) { /* a lossless JPEG file: decoded chunks stay cached, reopen per run */
            rc |= bench_reopen(label, img->map, img->map_len, 1, 3);
            rc |= bench_reopen(label, img->map, img->map_len, 0, 5);
        } else {
            rc |= bench(label, img, 1, 3);
            rc |= bench(label, img, 0, 10);
        }
        okp_close(img);
    }
    okp_ctx_free(ctx);
    return rc;
}
