/*
 * decode.c - RAW decoders, stage 1 (WP-A2): format dispatch, the region and whole-CFA entry
 * points of decode/decode.h, and the row split between threads. The formats themselves are in
 * dng_packed.c and arw2_lossy.c.
 */
#include "decode/decode.h"
#include "util/pool.h"

#include <stdlib.h>
#include <string.h>

/* Rows per piece handed to a thread: about 0.2-0.5 MB of input for the v1 bodies, small enough
   for cancellation within a few milliseconds and for an even split over 24 threads. */
#define ROWS_PER_PIECE 32

int okp__cap_decode(void)
{
    return 1;
}

static int dec_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    if (!ct) return okp__fail(err, OKP_E_INVALID, "not a file-backed image");
    const okp__raw *r = &ct->raw;
    if (!r->present) return okp__fail(err, OKP_E_UNSUPPORTED, "the file has no raw image");
    if (r->truncated) return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    switch (r->codec) {
    case OKP__CODEC_DNG_PACKED: return okp__dng_packed_init(d, ct, err);
    case OKP__CODEC_ARW2:       return okp__arw2_init(d, ct, err);
    default: {
        const char *name = okp__codec_name(r->codec);
        return okp__fail(err, OKP_E_UNSUPPORTED, "no decoder for %s raw data (compression %u)", name ? name : "this",
                         (unsigned)r->compression);
    }
    }
}

int okp__decode_check(const okp__container *ct, okp_err *err)
{
    okp__dec *d = malloc(sizeof *d);
    if (!d) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = dec_init(d, ct, err);
    free(d);
    if (rc == OKP_OK) okp__err_clear(err);
    return rc;
}

typedef struct region_job {
    const okp__dec *d;
    uint32_t        x, y, w;
    uint16_t       *dst;
    size_t          stride;
} region_job;

static int region_piece(void *arg, uint32_t begin, uint32_t end)
{
    const region_job *j = arg;
    uint16_t *dst = j->dst + (size_t)begin * j->stride;
    if (j->d->r->codec == OKP__CODEC_ARW2)
        return okp__arw2_rows(j->d, j->y + begin, j->y + end, j->x, j->w, dst, j->stride);
    return okp__dng_packed_rows(j->d, j->y + begin, j->y + end, j->x, j->w, dst, j->stride);
}

/* okp__decode_region on a worker pool (NULL: threads of the call's own). */
static int decode_region_on(okp__pool *pool, const okp__container *ct, uint32_t x, uint32_t y, uint32_t w,
                            uint32_t h, uint16_t *dst, size_t dst_stride, uint32_t threads,
                            const okp_cancel *cancel, okp_err *err)
{
    if (!ct || !dst) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    const okp__raw *r = &ct->raw;
    if (w == 0 || h == 0 || dst_stride < w || (uint64_t)x + w > r->width || (uint64_t)y + h > r->height)
        return okp__fail(err, OKP_E_INVALID, "region %u,%u %ux%u is not inside the %ux%u raw image", (unsigned)x,
                         (unsigned)y, (unsigned)w, (unsigned)h, (unsigned)r->width, (unsigned)r->height);
    okp__dec *d = malloc(sizeof *d);
    if (!d) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = dec_init(d, ct, err);
    if (rc == OKP_OK) {
        region_job j = {d, x, y, w, dst, dst_stride};
        rc = okp__pool_ranges(pool, h, ROWS_PER_PIECE, threads, region_piece, &j, cancel);
        if (rc == OKP_E_CANCELLED) okp__fail(err, rc, "cancelled");
        else if (rc != OKP_OK) okp__fail(err, rc, "raw data does not match its strip or tile table");
        else okp__err_clear(err);
    }
    free(d);
    return rc;
}

int okp__decode_region(const okp__container *ct, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       uint16_t *dst, size_t dst_stride, uint32_t threads,
                       const okp_cancel *cancel, okp_err *err)
{
    return decode_region_on(NULL, ct, x, y, w, h, dst, dst_stride, threads, cancel, err);
}

uint32_t okp__decode_threads(const okp_image *img)
{
    return img && img->ctx && img->ctx->opts.threads ? img->ctx->opts.threads : 1;
}

int okp__decode_cfa(const okp_image *img, const okp_cancel *cancel, okp__cfa *out, okp_err *err)
{
    if (!img || !out) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    memset(out, 0, sizeof *out);
    const okp__container *ct = okp__image_container(img);
    if (!ct) return okp__fail(err, OKP_E_INVALID, "not a file-backed image");
    int rc = okp__decode_check(ct, err);
    if (rc != OKP_OK) return rc;
    const okp__raw *r = &ct->raw;
    size_t stride = ((size_t)r->width + 31) & ~(size_t)31;
    uint16_t *px = okp__aligned_alloc(stride * r->height * sizeof *px);
    if (!px) return okp__fail(err, OKP_E_NOMEM, "out of memory for a %ux%u CFA", (unsigned)r->width, (unsigned)r->height);
    rc = decode_region_on(okp__ctx_pool(img->ctx), ct, 0, 0, r->width, r->height, px, stride,
                          okp__decode_threads(img), cancel, err);
    if (rc != OKP_OK) {
        okp__aligned_free(px);
        return rc;
    }
    out->width = r->width;
    out->height = r->height;
    out->stride = stride;
    out->px = px;
    return OKP_OK;
}

void okp__cfa_free(okp__cfa *cfa)
{
    if (!cfa) return;
    okp__aligned_free(cfa->px);
    memset(cfa, 0, sizeof *cfa);
}
