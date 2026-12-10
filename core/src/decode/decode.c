/*
 * decode.c - RAW decoders, stage 1 (WP-A2): format dispatch, the region and whole-CFA entry
 * points of decode/decode.h, and the row split between threads. The formats themselves are in
 * dng_packed.c and arw2_lossy.c, and since WP-A2b arw_raw.c, lj92.c and arw_lossless.c; the
 * chunk cache of the lossless JPEG formats is at the end of this file.
 */
#include "decode/decode.h"
#include "util/pool.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Rows per piece handed to a thread: about 0.2-0.5 MB of input for the v1 bodies, small enough
   for cancellation within a few milliseconds and for an even split over 24 threads. */
#define ROWS_PER_PIECE 32

int okp__cap_decode(void)
{
    return 1;
}

/* The chunk cache of a lossless JPEG image (see the end of this file). */
struct okp__chunk_cache {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    okp__dec        dec;      /* validated once, when the container was parsed          */
    int             init_rc;  /* what okp__decode_check returns                          */
    char            init_msg[OKP_ERR_MSG_MAX];
    uint32_t        n;        /* chunks                                                  */
    uint8_t        *state;    /* CH_* per chunk                                          */
    uint16_t      **px;       /* decoded chunk i: okp__chunk_rect, rows w values apart   */
    int             fail_rc;  /* the first chunk that failed: its status and message     */
    char            fail_msg[OKP_ERR_MSG_MAX];
};

enum { CH_NONE = 0, CH_BUSY = 1, CH_DONE = 2, CH_FAILED = 3 };

static int is_chunked(okp__codec c)
{
    return c == OKP__CODEC_DNG_LJPEG || c == OKP__CODEC_ARW_LOSSLESS;
}

static int codec_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    switch (ct->raw.codec) {
    case OKP__CODEC_DNG_PACKED:       return okp__dng_packed_init(d, ct, err);
    case OKP__CODEC_ARW2:             return okp__arw2_init(d, ct, err);
    case OKP__CODEC_ARW_UNCOMPRESSED: return okp__arw_raw_init(d, ct, err);
    case OKP__CODEC_DNG_LJPEG:        return okp__dng_ljpeg_init(d, ct, err);
    case OKP__CODEC_ARW_LOSSLESS:     return okp__arw_lossless_init(d, ct, err);
    default: {
        const char *name = okp__codec_name(ct->raw.codec);
        return okp__fail(err, OKP_E_UNSUPPORTED, "no decoder for %s raw data (compression %u)", name ? name : "this",
                         (unsigned)ct->raw.compression);
    }
    }
}

static int dec_init(okp__dec *d, const okp__container *ct, okp_err *err)
{
    if (!ct) return okp__fail(err, OKP_E_INVALID, "not a file-backed image");
    const okp__raw *r = &ct->raw;
    if (!r->present) return okp__fail(err, OKP_E_UNSUPPORTED, "the file has no raw image");
    if (r->truncated) return okp__fail(err, OKP_E_TRUNCATED, "pixel data runs past the end of the file");
    if (is_chunked(r->codec)) {
        /* Validated when the container was parsed: every chunk header is read only once. */
        const okp__chunk_cache *c = ct->chunk_cache;
        if (!c) return okp__fail(err, OKP_E_INTERNAL, "lossless JPEG raw data without a chunk cache");
        if (c->init_rc != OKP_OK) return okp__fail(err, c->init_rc, "%s", c->init_msg);
        *d = c->dec;
        return OKP_OK;
    }
    switch (r->codec) {
    case OKP__CODEC_DNG_PACKED:
    case OKP__CODEC_ARW2:
    case OKP__CODEC_ARW_UNCOMPRESSED: return codec_init(d, ct, err);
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
    if (j->d->r->codec == OKP__CODEC_ARW_UNCOMPRESSED)
        return okp__arw_raw_rows(j->d, j->y + begin, j->y + end, j->x, j->w, dst, j->stride);
    return okp__dng_packed_rows(j->d, j->y + begin, j->y + end, j->x, j->w, dst, j->stride);
}

static int chunk_get(okp__chunk_cache *c, uint32_t i, const okp_cancel *cancel, const uint16_t **out);

/* A region of a lossless JPEG image: the chunks that touch it, each a piece. */
typedef struct chunk_job {
    const okp__container *ct;
    const okp__dec       *d;
    uint32_t              x, y, w, h;
    uint32_t              tx0, ty0, ntx; /* the chunks touched: columns tx0.., rows ty0..       */
    uint16_t             *dst;
    size_t                stride;
    const okp_cancel     *cancel;
} chunk_job;

static int chunk_piece(void *arg, uint32_t begin, uint32_t end)
{
    const chunk_job *j = arg;
    for (uint32_t k = begin; k < end; k++) {
        const uint32_t i = (j->ty0 + k / j->ntx) * j->d->across + j->tx0 + k % j->ntx;
        const uint16_t *px;
        int rc = chunk_get(j->ct->chunk_cache, i, j->cancel, &px);
        if (rc != OKP_OK) return rc;
        uint32_t cx, cy, cw, chh;
        okp__chunk_rect(j->d, i, &cx, &cy, &cw, &chh);
        const uint32_t x0 = cx > j->x ? cx : j->x, y0 = cy > j->y ? cy : j->y;
        const uint32_t x1 = cx + cw < j->x + j->w ? cx + cw : j->x + j->w;
        const uint32_t y1 = cy + chh < j->y + j->h ? cy + chh : j->y + j->h;
        for (uint32_t y = y0; y < y1; y++)
            memcpy(j->dst + (size_t)(y - j->y) * j->stride + (x0 - j->x), px + (size_t)(y - cy) * cw + (x0 - cx),
                   (size_t)(x1 - x0) * sizeof *px);
    }
    return OKP_OK;
}

static int chunk_region(okp__pool *pool, const okp__container *ct, const okp__dec *d, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h, uint16_t *dst, size_t dst_stride, uint32_t threads,
                        const okp_cancel *cancel, okp_err *err)
{
    chunk_job j = {ct, d, x, y, w, h, 0, 0, 0, dst, dst_stride, cancel};
    j.tx0 = x / d->cw;
    j.ty0 = y / d->ch;
    j.ntx = (x + w - 1) / d->cw - j.tx0 + 1;
    const uint32_t nty = (y + h - 1) / d->ch - j.ty0 + 1;
    int rc = okp__pool_ranges(pool, j.ntx * nty, 1, threads, chunk_piece, &j, cancel);
    if (rc == OKP_E_CANCELLED) return okp__fail(err, rc, "cancelled");
    if (rc == OKP_E_NOMEM) return okp__fail(err, rc, "out of memory");
    if (rc != OKP_OK) {
        okp__chunk_cache *c = ct->chunk_cache;
        pthread_mutex_lock(&c->mu);
        okp__fail(err, rc, "%s", c->fail_msg[0] ? c->fail_msg : "corrupt lossless JPEG raw data");
        pthread_mutex_unlock(&c->mu);
        return rc;
    }
    okp__err_clear(err);
    return OKP_OK;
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
    if (rc == OKP_OK && is_chunked(r->codec)) {
        rc = chunk_region(pool, ct, d, x, y, w, h, dst, dst_stride, threads, cancel, err);
    } else if (rc == OKP_OK) {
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

/* ---- the chunk cache of the lossless JPEG formats ---- */

/*
 * One per container whose codec is DNG Compression 7 or Sony lossless, created by the container
 * parser and freed with it. The container is otherwise immutable and shared between threads, so
 * everything here is behind `mu`:
 *   CH_NONE    nobody has decoded the chunk; the first thread that needs it marks it CH_BUSY,
 *              decodes it without the lock and publishes it as CH_DONE (or CH_FAILED);
 *   CH_BUSY    another thread is decoding it: wait on `cv`. That thread runs its decode to the
 *              end without waiting for anything, so a wait always ends (also inside a pool
 *              piece: no pool job is waited for);
 *   CH_DONE    px[i] holds it; it stays until the image is closed;
 *   CH_FAILED  its stream is corrupt: fail_rc / fail_msg, every later read fails the same way.
 * A cancelled decode puts the chunk back to CH_NONE.
 */

int okp__chunk_cache_new(const okp__container *ct, okp__chunk_cache **out, okp_err *err)
{
    *out = NULL;
    const okp__raw *r = &ct->raw;
    if (!r->present || r->truncated || !is_chunked(r->codec)) return OKP_OK;
    okp__chunk_cache *c = calloc(1, sizeof *c);
    if (!c) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    okp_err ierr;
    c->init_rc = codec_init(&c->dec, ct, &ierr);
    if (c->init_rc == OKP_E_NOMEM) {
        free(c);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    if (c->init_rc != OKP_OK) {
        memcpy(c->init_msg, ierr.msg, sizeof c->init_msg);
        c->init_msg[sizeof c->init_msg - 1] = '\0';
        *out = c; /* no chunk table: nothing can be decoded */
        return OKP_OK;
    }
    c->n = r->nchunks;
    c->state = calloc(c->n, sizeof *c->state);
    c->px = calloc(c->n, sizeof *c->px);
    if (!c->state || !c->px || pthread_mutex_init(&c->mu, NULL) != 0) {
        free(c->state);
        free(c->px);
        free(c);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    if (pthread_cond_init(&c->cv, NULL) != 0) {
        pthread_mutex_destroy(&c->mu);
        free(c->state);
        free(c->px);
        free(c);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    *out = c;
    return OKP_OK;
}

void okp__chunk_cache_free(okp__chunk_cache *c)
{
    if (!c) return;
    if (c->state) {
        for (uint32_t i = 0; i < c->n; i++) free(c->px[i]);
        pthread_cond_destroy(&c->cv);
        pthread_mutex_destroy(&c->mu);
    }
    free(c->state);
    free(c->px);
    free(c);
}

static int chunk_get(okp__chunk_cache *c, uint32_t i, const okp_cancel *cancel, const uint16_t **out)
{
    if (i >= c->n) return OKP_E_FORMAT;
    pthread_mutex_lock(&c->mu);
    for (;;) {
        if (c->state[i] == CH_DONE) {
            *out = c->px[i];
            pthread_mutex_unlock(&c->mu);
            return OKP_OK;
        }
        if (c->state[i] == CH_FAILED) {
            int rc = c->fail_rc;
            pthread_mutex_unlock(&c->mu);
            return rc;
        }
        if (c->state[i] == CH_NONE) break;
        pthread_cond_wait(&c->cv, &c->mu);
    }
    c->state[i] = CH_BUSY;
    pthread_mutex_unlock(&c->mu);

    uint32_t x0, y0, w, h;
    okp__chunk_rect(&c->dec, i, &x0, &y0, &w, &h);
    uint16_t *px = malloc((size_t)w * h * sizeof *px);
    okp_err err;
    int rc;
    if (!px) rc = okp__fail(&err, OKP_E_NOMEM, "out of memory");
    else if (c->dec.sony) rc = okp__arw_lossless_chunk(&c->dec, i, px, cancel, &err);
    else rc = okp__dng_ljpeg_chunk(&c->dec, i, px, cancel, &err);

    pthread_mutex_lock(&c->mu);
    if (rc == OKP_OK) {
        c->px[i] = px;
        c->state[i] = CH_DONE;
        *out = px;
    } else if (rc == OKP_E_CANCELLED || rc == OKP_E_NOMEM) {
        free(px);
        c->state[i] = CH_NONE; /* someone may try again */
    } else {
        free(px);
        c->state[i] = CH_FAILED;
        if (!c->fail_rc) {
            c->fail_rc = rc;
            snprintf(c->fail_msg, sizeof c->fail_msg, "%s %u: %.200s", c->dec.r->tiled ? "tile" : "strip", (unsigned)i,
                     err.msg);
        }
        rc = c->fail_rc;
    }
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    return rc;
}
