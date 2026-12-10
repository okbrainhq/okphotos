/*
 * fuzz_lj92.c - libFuzzer target for the WP-A2b decoders (lossless JPEG, DNG Compression 7, Sony
 * lossless and uncompressed ARW; PLAN.md 7.6). Run with `make fuzz`. Seeds in
 * core/tests/corpus/fuzz_lj92/ are synthetic (core/tests/lj92_build.h): stream-*.bin are mode 0
 * inputs, file-*.bin whole files behind a mode byte of 4.
 *
 * The first input byte picks a mode:
 *   0 mod 5  the rest is one lossless JPEG stream: parse it and decode up to 64 lines (at most
 *            2^18 samples); a parse or decode either fails with a status or succeeds.
 *   1        a synthetic DNG built from the next bytes (size, tiles or strips, components,
 *            predictor, precision, restart interval, table shape), then up to 8 bytes of its
 *            streams flipped. Unflipped, it must decode to the CFA exactly.
 *   2        the same for Sony lossless tiles.
 *   3        the same for uncompressed ARW (16-bit words or packed 12 bits).
 *   4        the rest is a whole file (mutated real structure): open it and decode what it holds.
 * Always: no crash, no sanitizer report, no unbounded allocation; whole decodes on several
 * threads equal region decodes on one thread of a second open of the same bytes.
 */
#include "lj92_build.h"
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

static int sink(void *arg, uint32_t y, const uint16_t *s)
{
    (void)arg;
    (void)y;
    (void)s;
    return OKP_OK;
}

/* Opens twice, decodes whole on 3 threads and regions on 1, compares. Returns the status of the
   whole decode and fills c on success. */
static int run(const uint8_t *file, size_t n, okp__cfa *c, rd *r)
{
    okp_image *img = NULL, *img2 = NULL;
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
    if (rc == OKP_OK && rc2 != OKP_OK && rc2 != OKP_E_FORMAT) abort(); /* only a stream can still fail */
    if (rc != OKP_OK && rc2 != rc) abort();
    if (rc2 == OKP_OK) {
        if (!c->px || c->width != ct->raw.width || c->height != ct->raw.height) abort();
        if (okp_open_mem(ctx, file, n, &img2, &err) != OKP_OK) abort();
        const okp__container *ct2 = okp__image_container(img2);
        for (int k = 0; k < 3; k++) {
            uint32_t x = take16(r) % c->width, y = take16(r) % c->height;
            uint32_t w = 1 + take16(r) % (c->width - x), h = 1 + take(r) % (c->height - y);
            uint16_t *buf = malloc(sizeof *buf * w * h);
            if (!buf) abort();
            if (okp__decode_region(ct2, x, y, w, h, buf, w, 1, NULL, &err) != OKP_OK) abort();
            for (uint32_t j = 0; j < h; j++)
                if (memcmp(buf + (size_t)j * w, c->px + (size_t)(y + j) * c->stride + x, w * sizeof *buf) != 0) abort();
            free(buf);
        }
        okp_close(img2);
    } else if (c->px) {
        abort();
    }
    okp_close(img);
    return rc2;
}

static void enc_opts(rd *r, lj_enc *e, uint32_t max_comp)
{
    const uint32_t a = take(r), b = take(r);
    e->precision = 2 + a % 15;
    e->predictor = 1 + (a >> 4) % 7;
    e->ncomp = 1 + b % max_comp;
    e->tables = (int)((b >> 2) % 3);
    e->extras = (int)((b >> 4) & 1);
    e->frame_perm = (int)((b >> 5) & 1);
}

/* Flips up to 8 bytes of the file after its first 8 (the TIFF header stays). Returns the number. */
static int flip(uint8_t *file, size_t n, rd *r)
{
    const int k = (int)(take(r) % 9);
    for (int i = 0; i < k && n > 8; i++) {
        size_t at = 8 + take16(r) * 131u % (n - 8);
        file[at] ^= (uint8_t)(1 + take(r) % 255);
    }
    return k;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!ctx) {
        okp_ctx_opts o = {0};
        o.threads = 3;
        ctx = okp_ctx_new(&o);
    }
    if (size < 1) return 0;
    const uint32_t mode = data[0] % 5;
    rd r = {data, size, 1};
    okp__cfa c;

    if (mode == 0) {
        okp__lj92 *j = malloc(sizeof *j);
        if (!j) abort();
        okp_err err;
        if (okp__lj92_header(j, data + 1, size - 1, &err) == OKP_OK) {
            uint32_t lines = j->height < 64 ? j->height : 64;
            if ((uint64_t)lines * j->width * j->ncomp <= (1u << 18)) {
                int rc = okp__lj92_decode(j, lines, sink, NULL, NULL, &err);
                if (rc != OKP_OK && rc != OKP_E_FORMAT) abort();
            }
        }
        free(j);
        return 0;
    }
    if (mode == 4) {
        rd tail = {data, size, size > 64 ? size - 64 : 1};
        if (run(data + 1, size - 1, &c, &tail) == OKP_OK) okp__cfa_free(&c);
        return 0;
    }

    uint32_t W = 1 + take16(&r) % 200;
    const uint32_t H = 1 + take(&r) % 40;
    const uint32_t layout = take(&r);
    lb_opts o = LB_DNG_DEFAULTS;
    if (mode == 1) {
        enc_opts(&r, &o.enc, 4);
        if (layout & 1) {
            o.tile_w = o.enc.ncomp * (1 + (layout >> 1) % 24);
            o.tile_h = 1 + (layout >> 4) % 16;
        } else {
            o.rows_per_strip = (layout >> 1) % (H + 1);
        }
        const uint32_t cw = o.tile_w ? o.tile_w : W;
        if (cw % o.enc.ncomp) o.enc.ncomp = 1;
        if (layout & 0x80) o.enc.restart = (cw / o.enc.ncomp) * (1 + take(&r) % 3);
        o.dng_version[1] = (uint8_t)(take(&r) & 1 ? 4 : 0);
        o.enc.ssss16_bits = o.dng_version[1] == 0;
    } else if (mode == 2) {
        o = (lb_opts)LB_ARW_DEFAULTS;
        enc_opts(&r, &o.enc, 1);
        o.tile_w = 2 * (1 + layout % 16);
        o.tile_h = 2 * (1 + (layout >> 4) % 8);
        if (take(&r) & 1) o.enc.restart = o.tile_w / 2;
    } else {
        o = (lb_opts)LB_ARW_DEFAULTS;
        o.compression = 1;
        o.sony_uncompressed = 1 + (layout & 1);
        o.bps = o.sony_uncompressed == 2 ? 12 : 8 + layout % 9;
        /* One packed 12-bit photosite per row takes 2 bytes, as a 16-bit word does: the layouts
           are told apart by size, so that one width is ambiguous (and no camera's). */
        if (o.sony_uncompressed == 2 && W < 2) W = 2;
        o.enc.precision = o.bps;
        o.rows_per_strip = (layout >> 1) % (H + 1);
    }
    const uint32_t bits = mode == 3 ? o.bps : o.enc.precision;
    const uint32_t mask = bits >= 16 ? 0xFFFF : (1u << bits) - 1;
    uint16_t *cfa = malloc(sizeof *cfa * W * H);
    if (!cfa) abort();
    for (size_t i = 0; i < (size_t)W * H; i++) cfa[i] = (uint16_t)(take16(&r) & mask);
    size_t n = 0;
    uint8_t *file = mode == 1 ? lb_dng(cfa, W, H, &o, &n) : lb_arw(cfa, W, H, &o, &n);
    if (file) {
        const int flipped = flip(file, n, &r);
        if (run(file, n, &c, &r) == OKP_OK) {
            if (!flipped)
                for (uint32_t y = 0; y < H; y++)
                    if (memcmp(c.px + (size_t)y * c.stride, cfa + (size_t)y * W, W * sizeof *cfa) != 0) abort();
            okp__cfa_free(&c);
        } else if (!flipped) {
            abort(); /* every unflipped file of these layouts is readable */
        }
    }
    free(file);
    free(cfa);
    return 0;
}
