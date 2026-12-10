/*
 * fuzz_decode.c - libFuzzer target for the stage-1 decoders (WP-A2, PLAN.md 7.6). Run with
 * `make fuzz`. Seeds in core/tests/corpus/fuzz_decode/ are synthetic: dng*.bin and arw2*.bin are
 * mode bytes as parsed below followed by random data; file-*.bin are the fuzz_container seeds
 * (tiff_build.h fixtures) behind a 0 byte.
 *
 * The first input byte picks a mode:
 *   0 mod 4  the rest is a whole file: open it and decode whatever it holds (mutated real
 *            structure: strip tables, tags, truncation).
 *   1 mod 4  a small synthetic packed DNG built by decode_build.h from the next bytes: size,
 *            depth, byte order, fill order, strips or tiles, a strip-length error, and CFA values.
 *            When it decodes, the CFA must come back exactly.
 *   2, 3     a small synthetic ARW with a mutated tone curve, strip layout and strip bytes.
 *            When it decodes, the result must equal a straightforward reference decode below.
 * Always: no crash, no sanitizer report; a decode either fails with a status or succeeds, the
 * whole decode on several threads equals region decodes on one thread, and nothing reads or
 * writes outside its buffers (ASan).
 */
#include "decode_build.h"
#include "decode/decode.h"

#include <stdlib.h>
#include <string.h>

static okp_ctx *ctx;

typedef struct rd {
    const uint8_t *p;
    size_t         n, i;
} rd;

static uint32_t take(rd *r)
{
    return r->i < r->n ? r->p[r->i++] : 0;
}

static uint32_t take16(rd *r)
{
    uint32_t lo = take(r);
    return lo | take(r) << 8;
}

/* Compares random regions (one thread) with the whole CFA. */
static void check_regions(const okp__container *ct, const okp__cfa *c, rd *r)
{
    for (int k = 0; k < 3; k++) {
        uint32_t x = take16(r) % c->width, y = take(r) % c->height;
        uint32_t w = 1 + take16(r) % (c->width - x), h = 1 + take(r) % (c->height - y);
        uint16_t *buf = malloc(sizeof *buf * w * h);
        if (!buf) abort();
        okp_err err;
        if (okp__decode_region(ct, x, y, w, h, buf, w, 1, NULL, &err) != OKP_OK) abort();
        for (uint32_t j = 0; j < h; j++)
            if (memcmp(buf + (size_t)j * w, c->px + (size_t)(y + j) * c->stride + x, w * sizeof *buf) != 0) abort();
        free(buf);
    }
}

/* Opens, decodes whole and by regions. Returns the open image (or NULL) and the CFA. */
static int run(const uint8_t *file, size_t n, okp__cfa *c, rd *r)
{
    okp_image *img = NULL;
    okp_err err;
    memset(c, 0, sizeof *c);
    if (okp_open_mem(ctx, file, n, &img, &err) != OKP_OK) return -1;
    const okp__container *ct = okp__image_container(img);
    int rc = okp__decode_check(ct, &err);
    if (rc == OKP_OK && (uint64_t)ct->raw.width * ct->raw.height > (1u << 22)) {
        okp_close(img); /* large but valid: skip for speed */
        return -1;
    }
    int rc2 = okp__decode_cfa(img, NULL, c, &err);
    /* Lossless JPEG data (WP-A2b) is checked header by header: a corrupt entropy-coded stream
       shows only when it is decoded. */
    const int lj = ct->raw.codec == OKP__CODEC_DNG_LJPEG || ct->raw.codec == OKP__CODEC_ARW_LOSSLESS;
    if (rc2 != rc && !(lj && rc == OKP_OK && rc2 == OKP_E_FORMAT)) abort();
    if (rc2 == OKP_OK) {
        if (!c->px || c->width != ct->raw.width || c->height != ct->raw.height) abort();
        check_regions(ct, c, r);
    } else if (c->px) {
        abort();
    }
    okp_close(img);
    return rc;
}

/* ---- reference ARW2 decode: one row as a little-endian bit string ---- */

static uint32_t row_bits(const uint8_t *row, uint64_t W, uint64_t bit, int n)
{
    uint32_t v = 0;
    for (int k = 0; k < n; k++) {
        uint64_t b = bit + (uint64_t)k;
        if (b / 8 < W && (row[b / 8] >> (b % 8) & 1)) v |= 1u << k;
    }
    return v;
}

static void ref_arw2_row(const uint8_t *row, uint32_t W, const uint16_t *lut, uint16_t *out)
{
    memset(out, 0, sizeof *out * W);
    uint64_t blk = 0;
    for (int64_t col = 0; col < (int64_t)W - 30; blk++) {
        uint64_t base = blk * 128;
        int max = (int)row_bits(row, W, base, 11), min = (int)row_bits(row, W, base + 11, 11);
        int imax = (int)row_bits(row, W, base + 22, 4), imin = (int)row_bits(row, W, base + 26, 4);
        int sh = 0;
        while (sh < 4 && (0x80 << sh) <= max - min) sh++;
        uint64_t pos = base + 30;
        for (int i = 0; i < 16; i++, col += 2) {
            int v;
            if (i == imax) v = max;
            else if (i == imin) v = min;
            else {
                v = ((int)row_bits(row, W, pos, 7) << sh) + min;
                if (v > 0x7FF) v = 0x7FF;
                pos += 7;
            }
            out[col] = lut[v];
        }
        col -= (col & 1) ? 1 : 31;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!ctx) {
        okp_ctx_opts o = {0};
        o.threads = 3;
        ctx = okp_ctx_new(&o);
    }
    if (size < 1) return 0;
    rd r = {data, size, 1};
    uint32_t mode = data[0] & 3;
    okp__cfa c;

    if (mode == 0) {
        rd tail = {data, size, size > 64 ? size - 64 : 1}; /* region positions from the end */
        if (run(data + 1, size - 1, &c, &tail) == OKP_OK) okp__cfa_free(&c);
        return 0;
    }

    uint32_t W = 1 + take16(&r) % 160, H = 1 + take(&r) % 24;
    uint32_t a = take(&r), b = take(&r), e = take(&r);
    int64_t adjust = (e & 0x80) ? -(int64_t)(e & 7) : 0;
    size_t n = 0;
    uint8_t *file = NULL;

    if (mode == 1) {
        db_dng_opts o = DB_DNG_DEFAULTS;
        o.bps = 1 + a % 16;
        o.be = (a >> 4) & 1;
        o.fill_order = (a >> 5) % 3;
        if (b & 1) {
            o.tile_w = 16 * (1 + (b >> 1) % 4);
            o.tile_h = 8 * (1 + (b >> 3) % 3);
            if (((W + o.tile_w - 1) / o.tile_w) * ((H + o.tile_h - 1) / o.tile_h) > 8) o.tile_w = o.tile_h = 0;
        }
        if (!o.tile_w) {
            o.rows_per_strip = (b >> 1) % (H + 1);
            if (o.rows_per_strip && (H + o.rows_per_strip - 1) / o.rows_per_strip > 8) o.rows_per_strip = 0;
        }
        o.len_adjust = adjust;
        uint32_t mask = (1u << o.bps) - 1;
        uint16_t *cfa = malloc(sizeof *cfa * W * H);
        if (!cfa) abort();
        for (size_t i = 0; i < (size_t)W * H; i++) cfa[i] = (uint16_t)(take16(&r) & mask);
        file = db_dng(cfa, W, H, &o, &n);
        if (file && run(file, n, &c, &r) == OKP_OK) {
            if (adjust < 0) abort(); /* a short strip must be refused */
            for (uint32_t y = 0; y < H; y++)
                if (memcmp(c.px + (size_t)y * c.stride, cfa + (size_t)y * W, W * sizeof *cfa) != 0) abort();
            okp__cfa_free(&c);
        }
        free(cfa);
    } else {
        uint16_t knots[4];
        for (int i = 0; i < 4; i++) knots[i] = (uint16_t)take16(&r);
        uint32_t rps = b % (H + 1);
        if (rps && (H + rps - 1) / rps > 8) rps = 0;
        uint8_t *strip = malloc((size_t)W * H);
        if (!strip) abort();
        for (size_t i = 0; i < (size_t)W * H; i++) strip[i] = (uint8_t)take(&r);
        file = db_arw_ex(strip, W, H, (a & 1) ? NULL : knots, rps, adjust, 2, &n);
        if (file && run(file, n, &c, &r) == OKP_OK) {
            if (adjust < 0) abort();
            okp__raw raw;
            memset(&raw, 0, sizeof raw);
            raw.has_tone_curve = !(a & 1);
            for (int i = 0; i < 4; i++) raw.tone_curve[i] = knots[i];
            uint16_t lut[2048];
            okp__arw2_build_lut(&raw, lut);
            uint16_t *ref = malloc(sizeof *ref * W);
            if (!ref) abort();
            for (uint32_t y = 0; y < H; y++) {
                ref_arw2_row(strip + (size_t)y * W, W, lut, ref);
                if (memcmp(c.px + (size_t)y * c.stride, ref, W * sizeof *ref) != 0) abort();
            }
            free(ref);
            okp__cfa_free(&c);
        }
        free(strip);
    }
    free(file);
    return 0;
}
