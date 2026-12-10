/*
 * fuzz_lens.c - libFuzzer target for the lens corrections (WP-A7, PLAN.md 7.6): the DNG opcode
 * parsers and their policy, Sony's lens tables, and the warp, gain and bad-pixel code that acts
 * on them. Run with `make fuzz`.
 *
 * fuzz_container and fuzz_base mutate whole files and reach an opcode list only by luck. This
 * target is built around the lists: the input is turned into a small file that is valid in
 * every other respect, so each mutation lands in a list or a table.
 *
 *   byte 0   bits 0-2: the lens switches (OKP_LENS_*); bit 3: a Sony ARW with lens tables
 *            instead of a DNG with opcode lists
 *   DNG      byte 1: length of OpcodeList1 in units of 4 bytes, byte 2: of OpcodeList2; then
 *            the bytes of OpcodeList1, OpcodeList2 and, to the end of the input, OpcodeList3,
 *            verbatim
 *   ARW      bytes 1-3: the vignetting, CA and distortion status tags; bytes 4-6: the counts
 *            of the three tables; then their values, two bytes each
 *
 * Seeds in core/tests/corpus/fuzz_lens/ are written by `build/core-tests/test_lens
 * --write-seeds DIR`.
 *
 * The file always opens. Then:
 *   - not developable: the reason is "unsupported_opcode" and okp_base_build refuses;
 *   - developable: a base is built at scales 8, 4 and 2 and every float in it is finite; at
 *     scale 1 a rectangle read through a two-tile cache equals the same rectangle developed
 *     on its own, bit for bit (tiles == whole, with the fuzzed warp); a render with a crop
 *     angle and a histogram run.
 * The opcode parsers are also called on the raw bytes directly, as every opcode id.
 * Always: no crash, no sanitizer report, nothing read or written outside its buffers.
 */
#include "lens_build.h"

#include "base/base.h"
#include "geometry/lens.h"

#include <math.h>

#define RAW_W 96u
#define RAW_H 64u

static okp_ctx *ctx;
static uint16_t cfa[RAW_W * RAW_H];
static uint8_t  strip[RAW_W * RAW_H];

static void check_finite(const float *px, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isfinite(px[i])) abort();
}

static void setup(void)
{
    okp_ctx_opts o = {0};
    o.threads = 1; /* no thread is started: more inputs per second */
    o.max_pixels = 1u << 16;
    o.tile_cache_bytes = 2 * 256 * 256 * 3 * sizeof(float);
    ctx = okp_ctx_new(&o);
    if (!ctx) abort();
    /* A picture with gradients, a blown corner and a scatter of zeros (bad-pixel constants). */
    for (uint32_t y = 0; y < RAW_H; y++)
        for (uint32_t x = 0; x < RAW_W; x++) {
            uint32_t v = 600 + x * 150 + y * 90;
            if (x > 80 && y < 12) v = 16383;
            if ((x * 7 + y * 13) % 41 == 0) v = 0;
            cfa[y * RAW_W + x] = (uint16_t)(v > 16383 ? 16383 : v);
        }
    for (uint32_t y = 0; y < RAW_H; y++)
        for (uint32_t bx = 0; bx < RAW_W / 16; bx++) {
            uint16_t codes[16];
            for (int i = 0; i < 16; i++) codes[i] = (uint16_t)(300 + 40 * ((bx * 5 + y) % 19));
            db_arw2_block(strip + (size_t)y * RAW_W + bx * 16, codes, 0, 1);
        }
}

static void parsers(const uint8_t *data, size_t size)
{
    okp__opcode op;
    op.version = 0;
    op.flags = 0;
    op.len = (uint32_t)size;
    op.params = data;
    okp__op_warp w;
    okp__op_radial r;
    okp__op_gainmap g;
    uint32_t a, b;
    for (uint32_t id = 0; id < 16; id++) {
        op.id = id;
        (void)okp__op_parse_warp(&op, &w);
        (void)okp__op_parse_radial(&op, &r);
        (void)okp__op_parse_bad_constant(&op, &a, &b);
        if (okp__op_parse_gainmap(&op, &g) == 0) {
            /* A map that parses has all its gains inside the parameters. */
            const uint64_t count = (uint64_t)g.points_v * g.points_h * g.map_planes;
            if (76 + 4 * count != size) abort();
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!ctx) setup();
    if (size < 8) return 0;
    parsers(data + 1, size - 1);
    const uint32_t flags = data[0] & OKP_LENS_ALL;
    const int sony = (data[0] >> 3) & 1;
    uint8_t *file = NULL;
    size_t len = 0;
    if (sony) {
        lb_sony s;
        memset(&s, 0, sizeof s);
        s.status_vignette = 256 + data[1];
        s.status_ca = data[2];
        s.status_distortion = data[3];
        s.n_vignette = data[4] % 33u;
        s.n_ca = data[5] % 65u;
        s.n_distortion = data[6] % 33u;
        const uint8_t *q = data + 7, *end = data + size;
        int16_t *const tables[3] = {s.distortion, s.ca, s.vignette};
        const uint32_t counts[3] = {s.n_distortion, s.n_ca, s.n_vignette};
        for (int t = 0; t < 3; t++)
            for (uint32_t i = 0; i < counts[t]; i++) {
                tables[t][i] = end - q >= 2 ? (int16_t)(q[0] | q[1] << 8) : 0; /* short input: zeros */
                if (end - q >= 2) q += 2;
            }
        s.has_default_crop = 1;
        memcpy(s.default_crop, (uint32_t[]){8, 4, 80, 56}, sizeof s.default_crop);
        const int16_t wb[4] = {2100, 1024, 1024, 1700};
        file = lb_arw(strip, RAW_W, RAW_H, "DSC-RX100M7", wb, &s, &len);
    } else {
        lb_ops ops;
        memset(&ops, 0, sizeof ops);
        const uint8_t *q = data + 3;
        size_t left = size - 3;
        for (int l = 0; l < 3; l++) {
            size_t n = l < 2 ? (size_t)data[1 + l] * 4 : left;
            if (n > left) n = left;
            if (n > LB_LIST_MAX) n = LB_LIST_MAX;
            memcpy(ops.list[l].b, q, n);
            ops.list[l].len = (uint32_t)n;
            q += n;
            left -= n;
        }
        bb_opts o = BB_DEFAULTS;
        o.has_active = 1;
        memcpy(o.active, (uint32_t[]){0, 0, RAW_H, RAW_W - 4}, sizeof o.active);
        o.has_crop = 1;
        memcpy(o.crop, (uint32_t[]){6, 4, 80, 56}, sizeof o.crop);
        o.extra = lb_extra;
        o.extra_arg = &ops;
        file = bb_dng(cfa, RAW_W, RAW_H, &o, &len);
    }
    if (!file) abort();
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, file, len, &img, &err) != OKP_OK) abort(); /* the file is valid but for its lists */
    okp_image_info info;
    if (okp_image_get_info(img, &info, &err) != OKP_OK) abort();
    const okp__container *ct = okp__image_container(img);
    if (!(info.flags & OKP_IMG_DEVELOPABLE)) {
        okp_base *base = NULL;
        if (!ct->reason || strcmp(ct->reason, "unsupported_opcode") != 0) abort();
        if (okp_base_build(img, 2, flags, NULL, &base, &err) != OKP_E_UNSUPPORTED || base) abort();
        okp_close(img);
        free(file);
        return 0;
    }
    for (int scale = 8; scale >= 1; scale /= 2) {
        okp_base *base = NULL;
        if (okp_base_build(img, scale, flags, NULL, &base, &err) != OKP_OK) abort(); /* lens data never fails a build */
        okp_base_info bi;
        if (okp_base_get_info(base, &bi, &err) != OKP_OK || bi.width == 0 || bi.height == 0) abort();
        const size_t stride = (size_t)bi.width * 3;
        if (scale > 1) {
            float *px = malloc(stride * bi.height * sizeof(float));
            if (!px) abort();
            if (okp__base_read_rect(base, 0, 0, bi.width, bi.height, px, stride, 1, NULL, &err) != OKP_OK) abort();
            check_finite(px, stride * bi.height);
            /* The preview builder and the rectangle driver agree, bit for bit. */
            const uint32_t x = data[1] % bi.width, y = data[2] % bi.height;
            const uint32_t w = 1 + data[3] % (bi.width - x), h = 1 + data[4] % (bi.height - y);
            okp__develop dv;
            float *part = malloc((size_t)w * 3 * h * sizeof(float));
            if (!part || okp__develop_init(&dv, img, flags, &err) != OKP_OK) abort();
            if (okp__develop_rect(&dv, (uint32_t)scale, x, y, w, h, part, (size_t)w * 3, NULL, &err) != OKP_OK) abort();
            for (uint32_t j = 0; j < h; j++)
                if (memcmp(part + (size_t)j * w * 3, px + (size_t)(y + j) * stride + (size_t)x * 3, (size_t)w * 3 * sizeof(float)) != 0) abort();
            okp__develop_free(&dv);
            free(part);
            free(px);
        } else {
            const uint32_t x = data[1] * 7u % bi.width, y = data[size / 2] * 5u % bi.height;
            const uint32_t w = 1 + data[size / 3] * 3u % (bi.width - x), h = 1 + data[size - 1] * 3u % (bi.height - y);
            float *p = malloc((size_t)w * 3 * h * sizeof(float)), *q = malloc((size_t)w * 3 * h * sizeof(float));
            if (!p || !q) abort();
            if (okp__base_read_rect(base, x, y, w, h, p, (size_t)w * 3, 2, NULL, &err) != OKP_OK) abort();
            check_finite(p, (size_t)w * 3 * h);
            if (okp__develop_rect(okp__base_develop(base), 1, x, y, w, h, q, (size_t)w * 3, NULL, &err) != OKP_OK) abort();
            if (memcmp(p, q, (size_t)w * 3 * h * sizeof(float)) != 0) abort();
            free(p);
            free(q);
            okp_params params;
            okp_params_init(&params);
            params.crop_x = 0.1f;
            params.crop_w = 0.8f;
            params.crop_angle = -9.0f;
            params.rotate = 270;
            uint8_t out[24 * 20 * 4];
            okp_view view = {0, 0, 1, 1, 24, 20, 0, OKP_CS_SRGB};
            if (okp_render(base, &params, &view, OKP_PIX_RGBA8, out, 24 * 4, NULL, &err) != OKP_OK) abort();
            uint32_t hist[4][256];
            if (okp_histogram(base, &params, hist, &err) != OKP_OK) abort();
        }
        okp_base_free(base);
    }
    okp_close(img);
    free(file);
    return 0;
}
