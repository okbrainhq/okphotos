/*
 * bench_base.c - building the base image, stages 1-6 (WP-A4). Always exits 0; `make
 * bench-gate` compares its lines with tests/bench/budgets.txt (base.*, WP-A6). The row to watch is "Open a cached 47 MP photo in Develop
 * (preview base) <= 300 ms": the Develop view's 2048 px preview renders from the scale-4 base
 * of a 47 MP file (docs/PIPELINE.md section 13), so that is the scale-4 line of the Q2 file.
 * Since WP-A6 every case runs four times: the scalar reference kernels on one thread and on
 * the context's worker pool, then the SIMD kernels (the CPU's best set, the same bits) on one
 * thread and on the pool; the kernel set is named on each line. `make bench-gate` reads the
 * SIMD lines on the pool (tests/bench/budgets.txt: base.*).
 *
 *   bench_base            synthetic files of the v1 sizes: a 47 MP packed 14-bit DNG
 *                         (8424 x 5632, Leica Q2 layout: GBRG, masked columns, default crop)
 *                         and a 33 MP ARW2 (7040 x 4688, A7C II)
 *                         and the Q2 file again with a WarpRectilinear of three planes, all
 *                         lens corrections on (WP-A7; lines "scale N (lens)")
 *   bench_base FILE...    real files as well (named by index only: sample names stay private),
 *                         built without lens corrections
 *
 * Per file, with 1 thread and with one thread per CPU, best of a few runs:
 *   scale 8 / 4 / 2       okp_base_build (decode included), in ms and megapixels of base rect
 *                         per second
 *   scale 1, viewport     the tiles under a 2048 x 1366 window in the middle of the image,
 *                         from an empty cache (what a first 1:1 view costs)
 *   scale 1, whole image  every tile, through okp__base_read_rect in strips, with the default
 *                         cache bound; prints the cache's peak against its bound (the whole
 *                         float image of a 47 MP file does not fit, and is never resident)
 */
#include "base_build.h"
#include "lens_build.h"

#include "base/base.h"
#include "simd/okp_simd.h"

#include <stdio.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t seed = 0x2545F4914F6CDD1Dull;
static uint32_t rnd32(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)seed;
}

static const char *g_kernels; /* the kernel set of the lines being printed */

static void line(const char *label, const char *what, uint32_t w, uint32_t h, uint32_t threads, double sec, double mp)
{
    printf("base    %-26s %-22s %5ux%-5u %2u thread%s %-6s %8.1f ms %8.1f MP/s\n", label, what, w, h, threads,
           threads == 1 ? " " : "s", g_kernels, sec * 1e3, mp / sec);
}

/* The lens flags the bases are built with: 0, or OKP_LENS_ALL for the file that carries a
 * WarpRectilinear (WP-A7). Its lines say "lens" where the others say "whole" / "viewport", so
 * they are not taken for the lines of the budgets. */
static uint32_t g_lens;

static int proxy_write_fd(void *user, const uint8_t *data, size_t len)
{
    return fwrite(data, 1, len, (FILE *)user) == len ? 0 : 1;
}

static int bench_proxy(const char *label, okp_image *img, uint32_t nt)
{
    okp_err err;
    okp_base *base = NULL;
    int rc = okp_base_build(img, 4, g_lens, NULL, &base, &err);
    if (rc != OKP_OK) return rc;
    const char *tmp = getenv("TMPDIR");
    char path[4096];
    snprintf(path, sizeof path, "%s/okp-bench-proxy-%d.okpx", tmp && *tmp ? tmp : "/tmp", (int)getpid());
    static const uint8_t sha[32] = {1, 2, 3};
    double best_w = 1e30, best_o = 1e30;
    uint32_t w = base->width, h = base->height;
    for (int r = 0; r < 3 && rc == OKP_OK; r++) {
        FILE *f = fopen(path, "wb");
        if (!f) return OKP_E_IO;
        double t0 = now();
        rc = okp_proxy_write(base, sha, proxy_write_fd, f, NULL, &err);
        if (fclose(f) != 0 && rc == OKP_OK) rc = OKP_E_IO;
        double t = now() - t0;
        if (t < best_w) best_w = t;
    }
    for (int r = 0; r < 5 && rc == OKP_OK; r++) {
        double t0 = now();
        okp_image *pimg = NULL;
        okp_base *pb = NULL;
        rc = okp_open_proxy(img->ctx, path, NULL, &pimg, &err);
        if (rc == OKP_OK) rc = okp_base_build(pimg, 4, g_lens, NULL, &pb, &err);
        double t = now() - t0;
        okp_base_free(pb);
        okp_close(pimg);
        if (t < best_o) best_o = t;
    }
    remove(path);
    okp_base_free(base);
    if (rc == OKP_OK) {
        const double mp = (double)img->width * img->height / 1e6;
        line(label, "scale 4 (proxy write)", w, h, nt, best_w, mp);
        line(label, "scale 4 (proxy open)", w, h, nt, best_o, mp);
    } else {
        printf("%s: proxy: %s: %s\n", label, okp_status_name(rc), err.msg);
    }
    return rc;
}

static int bench_image(const char *label, okp_image *img, uint32_t threads, uint32_t flags)
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    o.flags = flags;
    g_kernels = flags & OKP_CTX_NO_SIMD ? "scalar" : okp__simd_isa_name(okp__simd_isa());
    okp_ctx *c = okp_ctx_new(&o);
    if (!c) return 1;
    okp_ctx *saved = img->ctx; /* the bench swaps the thread count of an open image */
    img->ctx = c;
    const uint32_t nt = c->opts.threads;
    const double full_mp = (double)img->width * img->height / 1e6;
    okp_err err;
    int rc = OKP_OK;

    for (int scale = 8; scale >= 2 && rc == OKP_OK; scale /= 2) {
        double best = 1e30;
        uint32_t w = 0, h = 0;
        for (int r = 0; r < (nt == 1 ? 2 : 5) && rc == OKP_OK; r++) {
            okp_base *base = NULL;
            double t0 = now();
            rc = okp_base_build(img, scale, g_lens, NULL, &base, &err);
            double t = now() - t0;
            if (rc != OKP_OK) break;
            w = base->width;
            h = base->height;
            okp_base_free(base);
            if (t < best) best = t;
        }
        if (rc == OKP_OK) {
            char what[32];
            snprintf(what, sizeof what, g_lens ? "scale %d (lens)" : "scale %d (whole)", scale);
            line(label, what, w, h, nt, best, full_mp);
        }
    }

    /* WP-E3: the proxy of the scale-4 base, written to a file and opened again (open, check
     * the whole file, copy the base): what a Develop open from a proxy costs on a warm page
     * cache. Only for the warped Q2 file (the default preview of a Q2 photo), with the pool. */
    if (rc == OKP_OK && g_lens && nt > 1) rc = bench_proxy(label, img, nt);

    /* Scale 1: a first 1:1 viewport, then the whole image through the bounded cache. */
    for (int whole = 0; whole < 2 && rc == OKP_OK; whole++) {
        double best = 1e30;
        uint32_t vw = img->width < 2048 ? img->width : 2048, vh = img->height < 1366 ? img->height : 1366;
        if (whole) {
            vw = img->width;
            vh = img->height;
        }
        const uint32_t vx = (img->width - vw) / 2, vy = (img->height - vh) / 2;
        const uint32_t strip = whole ? 256 : vh;
        float *buf = okp__aligned_alloc((size_t)vw * 3 * strip * sizeof(float));
        okp__tile_stats st = {0};
        for (int r = 0; r < (whole ? 1 : 3) && rc == OKP_OK && buf; r++) {
            okp_base *base = NULL;
            rc = okp_base_build(img, 1, g_lens, NULL, &base, &err);
            if (rc != OKP_OK) break;
            double t0 = now();
            for (uint32_t y = 0; y < vh && rc == OKP_OK; y += strip)
                rc = okp__base_read_rect(base, vx, vy + y, vw, vh - y < strip ? vh - y : strip, buf, (size_t)vw * 3, nt, NULL, &err);
            double t = now() - t0;
            okp__tiles_stats(base->tiles, &st);
            okp_base_free(base);
            if (t < best) best = t;
        }
        okp__aligned_free(buf);
        if (rc == OKP_OK) {
            line(label,
                 g_lens ? (whole ? "scale 1 (lens, all)" : "scale 1 (lens, 1:1)")
                        : (whole ? "scale 1 (all tiles)" : "scale 1 (1:1 viewport)"),
                 vw, vh, nt, best, (double)vw * vh / 1e6);
            if (whole) {
                const double image = (double)img->width * img->height * 12.0;
                printf("        tile cache: bound %.0f MiB, peak %.0f MiB, the whole float image would be %.0f MiB; %llu tiles built, %llu evicted%s\n",
                       (double)st.limit / 1048576.0, (double)st.peak / 1048576.0, image / 1048576.0, (unsigned long long)st.builds,
                       (unsigned long long)st.evictions, st.peak <= st.limit ? "" : "  ** OVER THE BOUND **");
                if (st.peak > st.limit) rc = OKP_E_INTERNAL;
            }
        }
    }
    if (rc != OKP_OK) printf("%s: %s: %s\n", label, okp_status_name(rc), err.msg);
    img->ctx = saved;
    okp_ctx_free(c);
    return rc != OKP_OK;
}

/* Scalar on one thread and on the pool, then SIMD on one thread and on the pool. */
static int bench_all(const char *label, okp_image *img)
{
    int rc = 0;
    for (int simd = 0; simd < 2; simd++) {
        const uint32_t flags = simd ? 0 : OKP_CTX_NO_SIMD;
        if (simd && okp__simd_isa() == OKP__ISA_SCALAR) break; /* no SIMD set here: nothing more to show */
        rc |= bench_image(label, img, 1, flags);
        rc |= bench_image(label, img, 0, flags);
    }
    return rc;
}

static int bench_mem(const char *label, okp_ctx *ctx, const uint8_t *p, size_t n)
{
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, p, n, &img, &err) != OKP_OK) {
        printf("%s: open: %s\n", label, err.msg);
        return 1;
    }
    int rc = bench_all(label, img);
    okp_close(img);
    return rc;
}

int main(int argc, char **argv)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    if (!ctx) return 1;
    printf("bench_base: %u CPUs; kernels: scalar reference, then %s; one thread, then the worker pool\n", ctx->opts.threads,
           okp__simd_isa_name(okp__simd_isa()));
    int rc = 0;

    /* 47 MP packed 14-bit DNG in the Q2's layout: mid tones with noise, a blown band at the
     * top (a sky) so the highlight rule has work to do in a tenth of the frame. */
    {
        const uint32_t W = 8424, H = 5632;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        for (size_t i = 0; i < (size_t)W * H; i++) cfa[i] = i < (size_t)W * (H / 10) ? 16383 : (uint16_t)(2048 + (rnd32() & 1023));
        bb_opts o = BB_DEFAULTS;
        memcpy(o.cfa, (uint8_t[4])BB_GBRG, 4);
        o.bps = 14;
        o.has_active = 1;
        o.active[0] = 0;
        o.active[1] = 0;
        o.active[2] = 5632;
        o.active[3] = 8392;
        o.has_crop = 1;
        o.crop[0] = 12;
        o.crop[1] = 24;
        o.crop[2] = 8368;
        o.crop[3] = 5584;
        o.neutral[0] = 4780;
        o.neutral[2] = 5640;
        size_t n;
        uint8_t *p = bb_dng(cfa, W, H, &o, &n);
        rc |= p ? bench_mem("synthetic Q2 DNG 47 MP", ctx, p, n) : 1;
        free(p);

        /* The same file with the lens data a real Q2 file carries (WP-A7): a WarpRectilinear
         * of three planes in OpcodeList3, the coefficients of a sample file rounded (barrel
         * distortion of 9 % at the corners, lateral CA of a pixel), all corrections on. The
         * difference to the lines above is the cost of stage 5. */
        static const double kr[3][4] = {{0.99968, -0.04821, -0.09764, 0.05515},
                                        {0.99925, -0.04721, -0.09856, 0.05532},
                                        {0.99913, -0.04582, -0.09974, 0.05549}};
        static const double kt[3][2] = {{0, 0}, {0, 0}, {0, 0}};
        static lb_ops ops;
        lb_warp(&ops.list[2], 0, 3, kr, kt, 0.5, 0.5);
        o.extra = lb_extra;
        o.extra_arg = &ops;
        p = bb_dng(cfa, W, H, &o, &n);
        free(cfa);
        g_lens = OKP_LENS_ALL;
        rc |= p ? bench_mem("synthetic Q2 47 MP + warp", ctx, p, n) : 1;
        g_lens = 0;
        free(p);
    }
    /* 33 MP ARW2: random bytes are valid blocks (and a noisy picture: about a quarter of the
     * photosites are above the highlight knee, far more than in a photograph). */
    {
        const uint32_t W = 7040, H = 4688;
        uint8_t *strip = malloc((size_t)W * H);
        for (size_t i = 0; i < (size_t)W * H; i++) strip[i] = (uint8_t)rnd32();
        const int16_t wb[4] = {2560, 1024, 1024, 1600};
        size_t n;
        uint8_t *p = bb_arw(strip, W, H, "ILCE-7CM2", wb, &n);
        free(strip);
        rc |= p ? bench_mem("synthetic A7C II ARW2 33 MP", ctx, p, n) : 1;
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
        rc |= bench_all(label, img);
        okp_close(img);
    }
    okp_ctx_free(ctx);
    return rc;
}
