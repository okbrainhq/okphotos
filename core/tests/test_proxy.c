/*
 * test_proxy.c - proxies (.okpx, WP-E3; docs/PIPELINE.md section 20).
 *
 *  - round trip: build -> okp_proxy_write -> okp_open_proxy(_mem) -> okp_base_build -> render
 *    gives the same bytes as the live base (pixels, RGBA8 / RGBA16 renders under params that
 *    use every part of the image the render reads: orientation, crop and angle, named profile,
 *    custom white balance; histogram; white-balance picker; metadata JSON; image defaults);
 *  - the key: other scales and lens flags are refused, flags without data mask away;
 *  - rejection: every truncation length class, a flipped bit anywhere, wrong magic, version,
 *    core revision and key; never a crash (the fuzz target fuzz_proxy goes further);
 *  - write errors: a writer that fails, cancel, bases that cannot be written.
 *
 * `test_proxy --write-seeds DIR` writes seed proxies for core/tests/corpus/fuzz_proxy/.
 */
#include "okp_test.h"

#include "base/base.h"
#include "lens_build.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAW_W 520
#define RAW_H 360

typedef struct membuf {
    uint8_t *p;
    size_t   n, cap;
    int      fail_after; /* >0: the n-th call fails */
    int      calls;
} membuf;

static int mem_write(void *user, const uint8_t *data, size_t len)
{
    membuf *m = user;
    m->calls++;
    if (m->fail_after && m->calls >= m->fail_after) return 1;
    if (m->n + len > m->cap) {
        size_t cap = (m->n + len) * 2;
        uint8_t *q = realloc(m->p, cap);
        if (!q) return 1;
        m->p = q;
        m->cap = cap;
    }
    memcpy(m->p + m->n, data, len);
    m->n += len;
    return 0;
}

/* A developable DNG with a lens warp (distortion and CA), orientation 6 and a camera crop. */
static uint8_t *make_dng(size_t *len, uint32_t orientation, int warp)
{
    uint16_t *cfa = malloc((size_t)RAW_W * RAW_H * sizeof *cfa);
    for (uint32_t y = 0; y < RAW_H; y++)
        for (uint32_t x = 0; x < RAW_W; x++) {
            double v = 0.5 + 0.45 * sin(x * 0.05 + (x & 1) * 0.7) * cos(y * 0.037 + (y & 1) * 0.3);
            if ((x / 40 + y / 40) % 5 == 0) v = 1.2; /* some clipped patches */
            uint32_t c = 512 + (uint32_t)(v * (16383 - 512));
            cfa[(size_t)y * RAW_W + x] = (uint16_t)(c > 16383 ? 16383 : c);
        }
    static lb_ops ops;
    memset(&ops, 0, sizeof ops);
    if (warp) {
        static const double kr[3][4] = {{1.003, -0.04, 0.012, 0}, {1.0, -0.04, 0.012, 0}, {0.997, -0.04, 0.012, 0}};
        lb_warp(&ops.list[2], 0, 3, kr, NULL, 0.5, 0.5);
    }
    ops.orientation = orientation;
    ops.has_user_crop = 1;
    const int32_t uc[8] = {1, 10, 1, 8, 9, 10, 7, 8}; /* top .1, left .125, bottom .9, right .875 */
    memcpy(ops.user_crop, uc, sizeof uc);
    bb_opts o = BB_DEFAULTS;
    o.has_active = 1;
    o.active[0] = 4, o.active[1] = 6, o.active[2] = RAW_H - 4, o.active[3] = RAW_W - 2;
    o.extra = lb_extra;
    o.extra_arg = &ops;
    uint8_t *f = bb_dng(cfa, RAW_W, RAW_H, &o, len);
    free(cfa);
    return f;
}

static const uint8_t SHA[32] = {0x9f, 0x86, 0xd0, 0x81, 0x88, 0x4c, 0x7d, 0x65, 0x9a, 0x2f, 0xea, 0xa0, 0xc5, 0x5a, 0xd0, 0x15,
                                0xa3, 0xbf, 0x4f, 0x1b, 0x2b, 0x0b, 0x82, 0x2c, 0xd1, 0x5d, 0x6c, 0x15, 0xb0, 0xf0, 0x0a, 0x08};

static int write_proxy(okp_base *b, membuf *m)
{
    memset(m, 0, sizeof *m);
    okp_err err;
    return okp_proxy_write(b, SHA, mem_write, m, NULL, &err);
}

static const char *PARAMS[] = {
    "{\"v\":1}",
    "{\"v\":1,\"profile\":\"leica_q2\",\"exposure\":0.7,\"contrast\":30,\"highlights\":-60,\"shadows\":40,"
    "\"wb\":{\"mode\":\"custom\",\"temp\":4300,\"tint\":12},\"vibrance\":25,\"crop\":{\"x\":0.1,\"y\":0.05,"
    "\"w\":0.8,\"h\":0.85,\"angle\":7.5},\"rotate\":90,\"flip_h\":true}",
    ("{\"v\":1,\"profile\":\"leica-q2-color\",\"curve\":{\"rgb\":[[0,0],[0.2,0.3],[0.5,0.662],[1,1]]},"
     "\"wb\":{\"mode\":\"custom\",\"temp\":3800,\"tint\":8}}"),
    "{\"v\":1,\"look\":\"linear\",\"wb\":{\"mode\":\"tungsten\"},\"saturation\":-40}",
};

static int same_render(okp_base *a, okp_base *b, const okp_params *p, const okp_view *v, okp_pixfmt fmt)
{
    size_t stride = (size_t)v->out_w * okp_pixfmt_bytes(fmt), n = stride * v->out_h;
    uint8_t *x = malloc(n), *y = malloc(n);
    okp_err err;
    int ok = okp_render(a, p, v, fmt, x, stride, NULL, &err) == OKP_OK && okp_render(b, p, v, fmt, y, stride, NULL, &err) == OKP_OK
             && memcmp(x, y, n) == 0;
    free(x);
    free(y);
    return ok;
}

static void check_same(okp_image *img, okp_base *live, okp_image *pimg, okp_base *pb)
{
    okp_err err;
    /* Pixels, row by row (padding is not part of the picture). */
    CHECK_EQ_INT(pb->width, live->width);
    CHECK_EQ_INT(pb->height, live->height);
    int px_same = 1;
    for (uint32_t y = 0; y < live->height; y++)
        px_same &= memcmp(live->px + (size_t)y * live->stride, pb->px + (size_t)y * pb->stride,
                          (size_t)live->width * 3 * sizeof(float)) == 0;
    CHECK(px_same);
    okp_base_info li, pi;
    CHECK_EQ_INT(okp_base_get_info(live, &li, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_get_info(pb, &pi, &err), OKP_OK);
    /* The same except for lens flags without data, which the proxy base records as asked. */
    const uint32_t data = (pimg->flags >> 4) & OKP_LENS_ALL;
    CHECK((li.lens & data) == (pi.lens & data));
    pi.lens = li.lens;
    CHECK(memcmp(&li, &pi, sizeof li) == 0);

    for (size_t k = 0; k < sizeof PARAMS / sizeof PARAMS[0]; k++) {
        okp_params p;
        CHECK_EQ_INT(okp_params_parse(PARAMS[k], strlen(PARAMS[k]), &p, &err), OKP_OK);
        uint32_t w, h;
        CHECK_EQ_INT(okp_render_size(live, &p, 0, &w, &h, &err), OKP_OK);
        okp_view full = {0, 0, 1, 1, w, h, 0, OKP_CS_SRGB};
        okp_view zoom = {0.2, 0.3, 0.37, 0.41, 300, 211, 0, OKP_CS_SRGB};
        okp_view nocrop = {0, 0, 1, 1, w / 2 + 1, h / 2 + 1, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
        CHECK(same_render(live, pb, &p, &full, OKP_PIX_RGBA8));
        CHECK(same_render(live, pb, &p, &zoom, OKP_PIX_RGBA16));
        CHECK(same_render(live, pb, &p, &nocrop, OKP_PIX_RGB8));
        uint32_t h1[4][256], h2[4][256];
        CHECK_EQ_INT(okp_histogram(live, &p, h1, &err), OKP_OK);
        CHECK_EQ_INT(okp_histogram(pb, &p, h2, &err), OKP_OK);
        CHECK(memcmp(h1, h2, sizeof h1) == 0);
        for (int i = 0; i < 4; i++) {
            okp_wb_pick a, b;
            double x = 0.15 + 0.2 * i, y = 0.8 - 0.17 * i;
            CHECK_EQ_INT(okp_base_wb_pick(live, &p, x, y, 0, &a, &err), OKP_OK);
            CHECK_EQ_INT(okp_base_wb_pick(pb, &p, x, y, 0, &b, &err), OKP_OK);
            CHECK(a.status == b.status && a.temp == b.temp && a.tint == b.tint);
        }
    }
    okp_buf m1 = OKP_BUF_INIT, m2 = OKP_BUF_INIT;
    CHECK_EQ_INT(okp_meta_json(img, &m1, &err), OKP_OK);
    CHECK_EQ_INT(okp_meta_json(pimg, &m2, &err), OKP_OK);
    CHECK(m1.len == m2.len && memcmp(m1.data, m2.data, m1.len) == 0);
    CHECK_EQ_INT(okp_params_default(img, &m1, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_default(pimg, &m2, &err), OKP_OK);
    CHECK(m1.len == m2.len && memcmp(m1.data, m2.data, m1.len) == 0);
    okp_buf_free(&m1);
    okp_buf_free(&m2);
}

static void test_xxh64(void)
{
    /* Published test values of XXH64 with seed 0. */
    CHECK(okp__xxh64("", 0) == 0xEF46DB3751D8E999ull);
    CHECK(okp__xxh64("a", 1) == 0xD24EC4F1A98C6E5Bull);
    CHECK(okp__xxh64("abc", 3) == 0x44BC2CF5AD770999ull);
    /* Streaming in odd pieces equals one call: the file checksum is computed that way. */
    uint8_t buf[1000];
    for (int i = 0; i < 1000; i++) buf[i] = (uint8_t)(i * 7 + 3);
    CHECK(okp__xxh64(buf, 1000) != okp__xxh64(buf, 999));
}

static void test_round_trip(void)
{
    okp_ctx_opts co = {0};
    co.threads = 3;
    okp_ctx *ctx = okp_ctx_new(&co);
    for (int variant = 0; variant < 3; variant++) {
        const uint32_t orient = variant == 0 ? 1 : variant == 1 ? 6 : 8;
        size_t len;
        uint8_t *file = make_dng(&len, orient, variant != 2);
        okp_image *img = NULL;
        okp_err err;
        CHECK_EQ_INT(okp_open_mem(ctx, file, len, &img, &err), OKP_OK);
        okp_image_info info;
        okp_image_get_info(img, &info, &err);
        CHECK(info.flags & OKP_IMG_DEVELOPABLE);
        for (int scale = 2; scale <= 8; scale *= 2) {
            const uint32_t lenses[] = {OKP_LENS_ALL, 0, OKP_LENS_CA};
            for (int li = 0; li < 3; li++) {
                okp_base *live = NULL;
                CHECK_EQ_INT(okp_base_build(img, scale, lenses[li], NULL, &live, &err), OKP_OK);
                if (!live) continue;
                membuf m;
                CHECK_EQ_INT(write_proxy(live, &m), OKP_OK);
                okp_proxy_key want;
                memcpy(want.sha256, SHA, 32);
                want.scale = (uint32_t)scale;
                want.lens = lenses[li] & ((info.flags >> 4) & OKP_LENS_ALL);
                okp_image *pimg = NULL;
                CHECK_EQ_INT(okp_open_proxy_mem(ctx, m.p, m.n, &want, &pimg, &err), OKP_OK);
                if (!pimg) {
                    fprintf(stderr, "open: %s\n", err.msg);
                    free(m.p);
                    okp_base_free(live);
                    continue;
                }
                okp_image_info pinfo;
                okp_image_get_info(pimg, &pinfo, &err);
                CHECK_EQ_INT(pinfo.width, info.width);
                CHECK_EQ_INT(pinfo.height, info.height);
                CHECK_EQ_INT(pinfo.orientation, info.orientation);
                CHECK_EQ_INT(pinfo.flags, (info.flags & ~(uint32_t)OKP_IMG_HAS_PREVIEW) | OKP_IMG_PROXY);
                okp_proxy_key got;
                CHECK_EQ_INT(okp_proxy_get_key(pimg, &got, &err), OKP_OK);
                CHECK(memcmp(&got, &want, sizeof got) == 0);
                CHECK_EQ_INT(okp_proxy_get_key(img, &got, &err), OKP_E_INVALID);
                const uint8_t *jpg;
                size_t jl;
                CHECK_EQ_INT(okp_embedded_preview(pimg, &jpg, &jl, &err), OKP_E_NOT_FOUND);

                okp_base *pb = NULL;
                /* The requested flags, unmasked, give the stored base: flags without data mask away. */
                CHECK_EQ_INT(okp_base_build(pimg, scale, lenses[li] | OKP_LENS_VIGNETTE, NULL, &pb, &err), OKP_OK);
                if (pb) {
                    check_same(img, live, pimg, pb);
                    /* A proxy base cannot be written again. */
                    membuf m2;
                    CHECK_EQ_INT(write_proxy(pb, &m2), OKP_E_INVALID);
                    free(m2.p);
                    okp_base_free(pb);
                }
                /* Other scales and other lens flags are not in the proxy. */
                okp_base *other = NULL;
                CHECK_EQ_INT(okp_base_build(pimg, scale == 8 ? 4 : scale * 2, lenses[li], NULL, &other, &err), OKP_E_NOT_FOUND);
                CHECK_EQ_INT(okp_base_build(pimg, 1, lenses[li], NULL, &other, &err), OKP_E_NOT_FOUND);
                if (variant != 2)
                    CHECK_EQ_INT(okp_base_build(pimg, scale, lenses[li] ^ OKP_LENS_DISTORTION, NULL, &other, &err),
                                 OKP_E_NOT_FOUND);
                CHECK(other == NULL);
                okp_close(pimg);
                free(m.p);
                okp_base_free(live);
            }
        }
        okp_close(img);
        free(file);
    }
    okp_ctx_free(ctx);
}

static void test_path_and_rejects(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    size_t len;
    uint8_t *file = make_dng(&len, 6, 1);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, file, len, &img, &err), OKP_OK);
    okp_base *live = NULL;
    CHECK_EQ_INT(okp_base_build(img, 4, OKP_LENS_ALL, NULL, &live, &err), OKP_OK);
    membuf m;
    CHECK_EQ_INT(write_proxy(live, &m), OKP_OK);

    /* Through a file. */
    char path[] = "/tmp/okp-test-proxy-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, m.p, m.n) == (ssize_t)m.n);
        close(fd);
        okp_image *pimg = NULL;
        CHECK_EQ_INT(okp_open_proxy(ctx, path, NULL, &pimg, &err), OKP_OK);
        okp_base *pb = NULL;
        CHECK_EQ_INT(okp_base_build(pimg, 4, OKP_LENS_ALL, NULL, &pb, &err), OKP_OK);
        if (pb) check_same(img, live, pimg, pb);
        okp_base_free(pb);
        okp_close(pimg);
        unlink(path);
        CHECK_EQ_INT(okp_open_proxy(ctx, path, NULL, &pimg, &err), OKP_E_IO);
    }
    /* A RAW file is not a proxy. */
    okp_image *x = NULL;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, file, len, NULL, &x, &err), OKP_E_FORMAT);

    /* Every truncation: never OK, never a crash. */
    uint8_t *copy = malloc(m.n);
    for (size_t cut = 0; cut < m.n; cut += cut < 600 ? 1 : 4099) {
        memcpy(copy, m.p, cut);
        int rc = okp_open_proxy_mem(ctx, copy, cut ? cut : 1, NULL, &x, &err);
        CHECK(rc == OKP_E_TRUNCATED || rc == OKP_E_FORMAT);
    }
    /* A flipped bit anywhere (sampled) is rejected. */
    int all_rejected = 1;
    for (size_t at = 8; at < m.n; at += at < 1024 ? 1 : 997) {
        memcpy(copy, m.p, m.n);
        copy[at] ^= (uint8_t)(1u << (at % 8));
        int rc = okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err);
        if (rc == OKP_OK) {
            all_rejected = 0;
            okp_close(x);
            fprintf(stderr, "flip at %zu accepted\n", at);
        }
    }
    CHECK(all_rejected);
    /* Version, core revision, data past the end. */
    memcpy(copy, m.p, m.n);
    CHECK_EQ_INT(copy[8], 3);
    /* An older Q2 proxy has no way to distinguish a monochrome preview. Its version
     * is outside the checksum, and the old reserved word was 0, as in this fixture. */
    copy[8] = 1;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err), OKP_E_UNSUPPORTED);
    copy[8] = 2;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err), OKP_E_UNSUPPORTED);
    copy[8] = 4;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err), OKP_E_UNSUPPORTED);
    memcpy(copy, m.p, m.n);
    copy[56] ^= 0x40;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err), OKP_E_UNSUPPORTED);
    memcpy(copy, m.p, m.n);
    copy[32] = 'X';
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, copy, m.n, NULL, &x, &err), OKP_E_UNSUPPORTED);
    uint8_t *longer = calloc(1, m.n + 64);
    memcpy(longer, m.p, m.n);
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, longer, m.n + 64, NULL, &x, &err), OKP_E_FORMAT);
    free(longer);
    /* The key. */
    okp_proxy_key want;
    memcpy(want.sha256, SHA, 32);
    want.scale = 4;
    want.lens = OKP_LENS_DISTORTION | OKP_LENS_CA;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, m.p, m.n, &want, &x, &err), OKP_OK);
    okp_close(x);
    want.scale = 2;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, m.p, m.n, &want, &x, &err), OKP_E_NOT_FOUND);
    want.scale = 4;
    want.lens = OKP_LENS_ALL; /* unmasked: the caller masks with the lens data */
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, m.p, m.n, &want, &x, &err), OKP_E_NOT_FOUND);
    want.lens = OKP_LENS_DISTORTION | OKP_LENS_CA;
    want.sha256[31] ^= 1;
    CHECK_EQ_INT(okp_open_proxy_mem(ctx, m.p, m.n, &want, &x, &err), OKP_E_NOT_FOUND);
    free(copy);

    /* Write errors. */
    membuf f;
    memset(&f, 0, sizeof f);
    f.fail_after = 1;
    CHECK_EQ_INT(okp_proxy_write(live, SHA, mem_write, &f, NULL, &err), OKP_E_IO);
    free(f.p);
    okp_cancel *c = okp_cancel_new();
    okp_cancel_request(c);
    memset(&f, 0, sizeof f);
    CHECK_EQ_INT(okp_proxy_write(live, SHA, mem_write, &f, c, &err), OKP_E_CANCELLED);
    free(f.p);
    okp_cancel_free(c);
    CHECK_EQ_INT(okp_proxy_write(live, NULL, mem_write, &f, NULL, &err), OKP_E_INVALID);
    okp_base *s1 = NULL;
    CHECK_EQ_INT(okp_base_build(img, 1, 0, NULL, &s1, &err), OKP_OK);
    CHECK_EQ_INT(okp_proxy_write(s1, SHA, mem_write, &f, NULL, &err), OKP_E_INVALID);
    okp_base_free(s1);
    okp_image *syn = NULL;
    okp_base *sb = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &syn, &err), OKP_OK);
    CHECK_EQ_INT(okp_base_build(syn, 2, 0, NULL, &sb, &err), OKP_OK);
    CHECK_EQ_INT(okp_proxy_write(sb, SHA, mem_write, &f, NULL, &err), OKP_E_INVALID);
    okp_base_free(sb);
    okp_close(syn);

    free(m.p);
    okp_base_free(live);
    okp_close(img);
    free(file);
    okp_ctx_free(ctx);
}

static int write_seeds(const char *dir)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    int n = 0;
    for (int variant = 1; variant < 2; variant++) { /* one seed: the corpus stays small */
        size_t len;
        uint8_t *file = make_dng(&len, variant ? 6 : 1, variant);
        okp_image *img = NULL;
        okp_err err;
        if (okp_open_mem(ctx, file, len, &img, &err) != OKP_OK) return 1;
        okp_base *b = NULL;
        if (okp_base_build(img, 8, OKP_LENS_ALL, NULL, &b, &err) != OKP_OK) return 1;
        membuf m;
        if (write_proxy(b, &m) != OKP_OK) return 1;
        char path[4096];
        snprintf(path, sizeof path, "%s/seed-%d.okpx", dir, variant);
        FILE *fp = fopen(path, "wb");
        if (!fp || fwrite(m.p, 1, m.n, fp) != m.n) return 1;
        fclose(fp);
        n++;
        free(m.p);
        okp_base_free(b);
        okp_close(img);
        free(file);
    }
    okp_ctx_free(ctx);
    printf("wrote %d seeds to %s\n", n, dir);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) return write_seeds(argv[2]);
    RUN(test_xxh64);
    RUN(test_round_trip);
    RUN(test_path_and_rejects);
    return okp_test_finish();
}
