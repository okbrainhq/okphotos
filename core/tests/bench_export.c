/*
 * bench_export.c - okp_export at full resolution (WP-A8b): PLAN 7.7 "full-resolution 47 MP
 * export to JPEG <= 1.5 s", the line `export.full_47mp` of tests/bench/budgets.txt.
 *
 *   bench_export            a synthetic 47 MP Leica Q2 DNG (8424 x 5632, packed 14-bit, the
 *                           Q2's layout and default crop: an 8368 x 5584 export), photo-like
 *                           content (smooth shading, edges, fine texture, sensor noise, a blown
 *                           sky band); default params, so stage 14 sharpens (amount 40)
 *   bench_export FILE...    real files as well (named by index only: sample names stay private)
 *   bench_export --check-gpu [FILE...]   require GPU use and byte-identical JPEGs
 *   bench_export --rss N FILE   one export of FILE with N threads (0 = every CPU), then the
 *                           process's peak resident memory (VmHWM: the mapped file included)
 *
 * Per source: the whole export (decode, stages 1-14, JPEG q90 4:2:0, the API's defaults)
 * into a sink that only counts bytes, best of 3, with all threads and with one; then the
 * breakdown of the best run (okp__export_ex), and the same export to 16-bit TIFF. Then the
 * same synthetic file with the lens data a real Q2 file carries (a WarpRectilinear of three
 * planes, WP-A7's bench_base values; "47 MP Q2 DNG + warp"): every real Q2 export pays stage 5.
 * The harness (tests/harness/bench.go) reads the lines "export 47 MP Q2 DNG[ + warp] ...".
 */
#include "base_build.h"
#include "lens_build.h"

#include "encode/okp_export.h"

#include <math.h>
#include <stdio.h>
#include <sys/resource.h>

static int count_bytes(void *user, const uint8_t *data, size_t len)
{
    (void)data;
    *(size_t *)user += len;
    return 0;
}

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint32_t rnd32(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)seed;
}

static void line(const char *label, const char *what, const okp__export_times *t, size_t bytes)
{
    printf("export  %-44s %-26s %5ux%-5u %8.1f ms  %6.2f bits/px\n", label, what, (unsigned)t->width,
           (unsigned)t->height, t->total * 1e3, bytes * 8.0 / ((double)t->width * t->height));
}

static void breakdown(const okp__export_times *t)
{
    if (t->gpu_tiles) printf("        GPU warp: %u tiles\n", (unsigned)t->gpu_tiles);
    printf("        setup %.0f, render %.0f, convert %.0f, resize %.0f, sharpen %.0f, output %.0f, encode %.0f ms (%u threads)\n",
           t->setup * 1e3, t->render * 1e3, t->convert * 1e3, t->resize * 1e3, t->sharpen * 1e3, t->output * 1e3,
           t->encode * 1e3, (unsigned)t->threads);
}

static int bench(const char *label, okp_image *img, uint32_t format)
{
    okp_params p;
    okp_params_init(&p);
    int rc = OKP_OK;
    for (int threads = 0; threads <= 1 && rc == OKP_OK; threads++) {
        if (format != OKP_EXPORT_JPEG && threads == 1) break;
        okp_ctx_opts o = {0};
        o.threads = (uint32_t)threads; /* 0: every CPU */
        okp_ctx *c = okp_ctx_new(&o);
        okp_ctx *saved = img->ctx; /* the bench swaps the thread count of an open image */
        img->ctx = c;
        okp__export_times best = {0};
        size_t bytes = 0;
        best.total = 1e30;
        for (int r = 0; r < (threads == 1 ? 1 : 3) && rc == OKP_OK; r++) {
            okp_export_opts eo = {0};
            eo.format = format;
            eo.jpeg_quality = 90;
            eo.jpeg_subsampling = OKP_SS_420;
            okp__export_times t;
            okp_err err;
            size_t n = 0;
            rc = okp__export_ex(img, &p, &eo, count_bytes, &n, &t, &err);
            if (rc != OKP_OK) printf("%s: error %s: %s\n", label, okp_status_name(rc), err.msg);
            else if (t.total < best.total) {
                best = t;
                bytes = n;
            }
        }
        img->ctx = saved;
        okp_ctx_free(c);
        if (rc != OKP_OK) break;
        const char *what = format == OKP_EXPORT_JPEG ? (threads ? "q90 4:2:0, 1 thread" : "q90 4:2:0, auto threads")
                                                     : "tiff16, auto threads";
        line(label, what, &best, bytes);
        breakdown(&best);
    }
    return rc != OKP_OK;
}

/* Store one reference JPEG in memory only. Comparing the entire byte stream
 * includes metadata, final partial blocks and any mixed CPU/GPU edge tiles. */
typedef struct {
    uint8_t *data;
    size_t len, capacity;
} jpeg_buffer;

static int collect(void *user, const uint8_t *data, size_t len)
{
    jpeg_buffer *b = user;
    if (len > SIZE_MAX - b->len) return 1;
    if (len + b->len > b->capacity) {
        size_t size = len + b->len;
        if (size < SIZE_MAX / 2) size *= 2;
        uint8_t *next = realloc(b->data, size);
        if (!next) return 1;
        b->data = next;
        b->capacity = size;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static int check_gpu(const char *label, okp_image *img)
{
    okp_export_opts eo = {0};
    eo.format = OKP_EXPORT_JPEG;
    eo.jpeg_quality = 90;
    eo.jpeg_subsampling = OKP_SS_420;
    okp_params p;
    okp_params_init(&p);
    jpeg_buffer ref = {0}, out = {0};
    int failed = 0;
    for (int i = 0; i < 6; i++) {
        okp_err err;
        okp__export_times t;
        jpeg_buffer *b = i ? &out : &ref;
        b->len = 0;
        eo.flags = i ? 0 : OKP_EXPORT_NO_GPU;
        if (okp__export_ex(img, &p, &eo, collect, b, &t, &err) != OKP_OK) {
            failed = 1;
            break;
        }
        printf("%s: %s %.1f ms, %u GPU tiles\n", label, i ? "GPU" : "CPU", t.total * 1e3, (unsigned)t.gpu_tiles);
        if (!b->len || (!!i != !!t.gpu_tiles) || b->len != ref.len || memcmp(b->data, ref.data, ref.len)) {
            failed = 1;
            break;
        }
    }
    printf("%s: %s\n", label, failed ? "FAILED: check GPU availability and parity" : "JPEG bytes identical");
    free(ref.data);
    free(out.data);
    return failed;
}

static long vm_hwm_kb(void)
{
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage)) return -1;
#ifdef __APPLE__
    return usage.ru_maxrss / 1024; /* Darwin reports bytes, Linux KiB. */
#else
    return usage.ru_maxrss;
#endif
}

/* One export in a fresh process, for its peak memory. */
static int rss_once(uint32_t threads, const char *path)
{
    okp_ctx_opts o = {0};
    o.threads = threads;
    okp_ctx *c = okp_ctx_new(&o);
    okp_image *img = NULL;
    okp_err err;
    if (!c || okp_open_path(c, path, &img, &err) != OKP_OK) return 1;
    okp_params p;
    okp_params_init(&p);
    okp_export_opts eo = {0};
    eo.format = OKP_EXPORT_JPEG;
    eo.jpeg_quality = 90;
    eo.jpeg_subsampling = OKP_SS_420;
    okp__export_times t;
    size_t n = 0;
    int rc = okp__export_ex(img, &p, &eo, count_bytes, &n, &t, &err);
    if (rc == OKP_OK)
        printf("export  one file, %u thread%s: %.1f ms, peak resident memory %.0f MiB (the mapped file included)\n",
               (unsigned)t.threads, t.threads == 1 ? "" : "s", t.total * 1e3, vm_hwm_kb() / 1024.0);
    else
        printf("error %s: %s\n", okp_status_name(rc), err.msg);
    okp_close(img);
    okp_ctx_free(c);
    return rc != OKP_OK;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--rss") == 0) return rss_once((uint32_t)atoi(argv[2]), argv[3]);
    okp_ctx *ctx = okp_ctx_new(NULL);
    if (!ctx) return 1;
    const int check = argc > 1 && !strcmp(argv[1], "--check-gpu");
    printf("bench_export: %u CPUs\n", ctx->opts.threads);
    int rc = 0;
    if (!check || argc == 2) {
        const uint32_t W = 8424, H = 5632;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        if (!cfa) return 1;
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) {
                double v;
                if (y < H / 10) {
                    v = 16383; /* blown sky */
                } else {
                    double u = (double)x / W, w = (double)y / H;
                    v = 1400 + 2600 * (0.5 + 0.5 * sin(6.0 * u + 2.0 * w)) * (0.6 + 0.4 * cos(3.0 * w));
                    if (((x / 600) + (y / 600)) & 1) v *= 1.35;                        /* edges          */
                    v += 180 * sin((double)x * 0.21) * sin((double)y * 0.17) * (u > 0.5); /* fine texture */
                    v += (double)(rnd32() & 63) - 32.0;                                 /* sensor noise   */
                }
                cfa[(size_t)y * W + x] = (uint16_t)(v < 0 ? 0 : v > 16383 ? 16383 : v);
            }
        bb_opts o = BB_DEFAULTS;
        memcpy(o.cfa, (uint8_t[4])BB_GBRG, 4);
        o.bps = 14;
        o.has_active = 1;
        o.active[2] = 5632;
        o.active[3] = 8392;
        o.has_crop = 1;
        o.crop[0] = 12;
        o.crop[1] = 24;
        o.crop[2] = 8368;
        o.crop[3] = 5584;
        o.neutral[0] = 4780;
        o.neutral[2] = 5640;
        /* The second pass adds the lens data of a real Q2 file (the coefficients of a sample
         * file rounded, as core/tests/bench_base.c): the difference is the cost of stage 5. */
        static const double kr[3][4] = {{0.99968, -0.04821, -0.09764, 0.05515},
                                        {0.99925, -0.04721, -0.09856, 0.05532},
                                        {0.99913, -0.04582, -0.09974, 0.05549}};
        static const double kt[3][2] = {{0, 0}, {0, 0}, {0, 0}};
        static lb_ops ops;
        for (int warp = check; warp <= 1; warp++) {
            if (warp) {
                lb_warp(&ops.list[2], 0, 3, kr, kt, 0.5, 0.5);
                o.extra = lb_extra;
                o.extra_arg = &ops;
            }
            size_t n;
            uint8_t *p = bb_dng(cfa, W, H, &o, &n);
            okp_image *img = NULL;
            okp_err err;
            if (!p || okp_open_mem(ctx, p, n, &img, &err) != OKP_OK) {
                printf("synthetic Q2 DNG: cannot open\n");
                rc = 1;
            } else if (check) {
                rc |= check_gpu("47 MP Q2 DNG + warp", img);
            } else if (!warp) {
                rc |= bench("47 MP Q2 DNG", img, OKP_EXPORT_JPEG);
                rc |= bench("47 MP Q2 DNG", img, OKP_EXPORT_TIFF16);
            } else {
                rc |= bench("47 MP Q2 DNG + warp", img, OKP_EXPORT_JPEG);
            }
            okp_close(img);
            free(p);
        }
        free(cfa);
    }
    for (int i = 1 + check; i < argc; i++) {
        okp_image *img = NULL;
        okp_err err;
        char label[64];
        snprintf(label, sizeof label, "file %d", i - check);
        if (okp_open_path(ctx, argv[i], &img, &err) != OKP_OK) {
            printf("%s: open: %s\n", label, err.msg);
            rc = 1;
            continue;
        }
        rc |= check ? check_gpu(label, img) : bench(label, img, OKP_EXPORT_JPEG);
        okp_close(img);
    }
    okp_ctx_free(ctx);
    return rc;
}
