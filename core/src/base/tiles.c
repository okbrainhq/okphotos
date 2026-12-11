/*
 * tiles.c - the scale-1 base of a RAW file: a grid of tiles developed on demand and kept in a
 * bounded LRU cache (WP-A4), and the rectangle reader over any base. base.h states the bound
 * and the threading rules; docs/PIPELINE.md section 5 the contract ("a 47 MP float image is
 * never held whole in memory").
 *
 * Life of a tile: ABSENT -> BUILDING (one thread develops it outside the lock; others that
 * want it wait on the condition variable) -> READY (on the LRU list; pinned while a reader
 * copies from it) -> ABSENT again when it is the least recently used unpinned tile and room is
 * needed. The byte budget is charged when a build STARTS and room is made at that moment, so
 * the resident bytes never pass the limit on the way to a new tile.
 */
#include "base/base.h"

#include "decode/decode.h"
#include "util/pool.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- LRU list (indices into the grid; the lock is held) ---- */

static void lru_unlink(okp__tiles *t, int32_t i)
{
    okp__tile *e = &t->grid[i];
    if (e->prev >= 0) t->grid[e->prev].next = e->next;
    else t->lru_head = e->next;
    if (e->next >= 0) t->grid[e->next].prev = e->prev;
    else t->lru_tail = e->prev;
    e->prev = e->next = -1;
}

static void lru_push_front(okp__tiles *t, int32_t i)
{
    okp__tile *e = &t->grid[i];
    e->prev = -1;
    e->next = t->lru_head;
    if (t->lru_head >= 0) t->grid[t->lru_head].prev = i;
    else t->lru_tail = i;
    t->lru_head = i;
}

static void tile_dims(const okp__tiles *t, uint32_t tx, uint32_t ty, uint32_t *w, uint32_t *h)
{
    const uint32_t x0 = tx * OKP__TILE, y0 = ty * OKP__TILE;
    *w = t->width - x0 < OKP__TILE ? t->width - x0 : OKP__TILE;
    *h = t->height - y0 < OKP__TILE ? t->height - y0 : OKP__TILE;
}

/* Floats per row of a tile: its own width, padded so that rows start 64-byte aligned. */
static size_t tile_stride(uint32_t w)
{
    return ((size_t)w * 3 + 15u) & ~(size_t)15u;
}

static size_t tile_bytes(const okp__tiles *t, uint32_t tx, uint32_t ty)
{
    uint32_t w, h;
    tile_dims(t, tx, ty, &w, &h);
    return tile_stride(w) * h * sizeof(float);
}

/* Drops least recently used unpinned tiles until the budget holds or nothing can go. */
static void evict(okp__tiles *t)
{
    int32_t i = t->lru_tail;
    while (t->st.bytes > t->st.limit && i >= 0) {
        okp__tile *e = &t->grid[i];
        const int32_t before = e->prev;
        if (e->refs == 0) {
            lru_unlink(t, i);
            okp__aligned_free(e->px);
            e->px = NULL;
            e->state = OKP__TILE_ABSENT;
            t->st.bytes -= tile_bytes(t, (uint32_t)i % t->nx, (uint32_t)i / t->nx);
            t->st.evictions++;
        }
        i = before;
    }
}

int okp__tiles_new(okp__tiles **out, const okp_image *img, uint32_t lens, okp_err *err)
{
    okp__tiles *t = calloc(1, sizeof *t);
    if (!t) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = okp__develop_init(&t->dv, img, lens, err);
    if (rc == OKP_OK && (pthread_mutex_init(&t->mu, NULL) != 0)) rc = okp__fail(err, OKP_E_NOMEM, "cannot create a lock");
    if (rc != OKP_OK) {
        okp__develop_free(&t->dv);
        free(t);
        return rc;
    }
    if (pthread_cond_init(&t->cv, NULL) != 0) {
        pthread_mutex_destroy(&t->mu);
        okp__develop_free(&t->dv);
        free(t);
        return okp__fail(err, OKP_E_NOMEM, "cannot create a condition variable");
    }
    t->width = img->width;
    t->height = img->height;
    t->nx = (t->width + OKP__TILE - 1) / OKP__TILE;
    t->ny = (t->height + OKP__TILE - 1) / OKP__TILE;
    t->lru_head = t->lru_tail = -1;
    t->st.limit = img->ctx ? img->ctx->opts.tile_cache_bytes : 0;
    t->st.tile_bytes = tile_bytes(t, 0, 0);
    t->st.tiles_x = t->nx;
    t->st.tiles_y = t->ny;
    t->grid = calloc((size_t)t->nx * t->ny, sizeof *t->grid);
    if (!t->grid) {
        okp__tiles_free(t);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    for (size_t i = 0, n = (size_t)t->nx * t->ny; i < n; i++) t->grid[i].prev = t->grid[i].next = -1;
    *out = t;
    return OKP_OK;
}

void okp__tiles_free(okp__tiles *t)
{
    if (!t) return;
    okp_base_free(t->proxy);
    if (t->grid)
        for (size_t i = 0, n = (size_t)t->nx * t->ny; i < n; i++) okp__aligned_free(t->grid[i].px);
    free(t->grid);
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->mu);
    okp__develop_free(&t->dv);
    free(t);
}

void okp__tiles_stats(okp__tiles *t, okp__tile_stats *out)
{
    pthread_mutex_lock(&t->mu);
    *out = t->st;
    pthread_mutex_unlock(&t->mu);
}

/* Waits for a build to finish, but not for longer than a few milliseconds at a time, so that
 * a cancelled waiter returns promptly even when the builder was given another cancel flag. */
static void wait_briefly(okp__tiles *t)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 5 * 1000 * 1000;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&t->cv, &t->mu, &ts);
}

int okp__tiles_acquire(okp__tiles *t, uint32_t tx, uint32_t ty, const okp_cancel *cancel, const float **px,
                       size_t *stride, uint32_t *w, uint32_t *h, okp_err *err)
{
    if (!t || !px || !stride || !w || !h || tx >= t->nx || ty >= t->ny)
        return okp__fail(err, OKP_E_INVALID, "no such tile");
    const int32_t idx = (int32_t)(ty * t->nx + tx);
    okp__tile *e = &t->grid[idx];
    tile_dims(t, tx, ty, w, h);
    *stride = tile_stride(*w);
    const size_t bytes = tile_bytes(t, tx, ty);

    pthread_mutex_lock(&t->mu);
    for (;;) {
        if (e->state == OKP__TILE_READY) {
            e->refs++;
            lru_unlink(t, idx);
            lru_push_front(t, idx);
            t->st.hits++;
            *px = e->px;
            pthread_mutex_unlock(&t->mu);
            return OKP_OK;
        }
        if (e->state == OKP__TILE_ABSENT) break;
        if (okp__cancelled(cancel)) {
            pthread_mutex_unlock(&t->mu);
            return okp__fail(err, OKP_E_CANCELLED, "cancelled");
        }
        wait_briefly(t);
    }
    /* This thread builds it. Charge the budget and make room first. */
    e->state = OKP__TILE_BUILDING;
    t->st.bytes += bytes;
    evict(t);
    if (t->st.bytes > t->st.peak) t->st.peak = t->st.bytes;
    pthread_mutex_unlock(&t->mu);

    float *buf = okp__aligned_alloc(bytes);
    int rc = buf ? okp__develop_rect(&t->dv, 1, tx * OKP__TILE, ty * OKP__TILE, *w, *h, buf, *stride, cancel, err)
                 : okp__fail(err, OKP_E_NOMEM, "out of memory for a tile");

    pthread_mutex_lock(&t->mu);
    if (rc == OKP_OK) {
        e->px = buf;
        e->state = OKP__TILE_READY;
        e->refs = 1;
        lru_push_front(t, idx);
        t->st.builds++;
        *px = buf;
    } else {
        e->state = OKP__TILE_ABSENT;
        t->st.bytes -= bytes;
    }
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    if (rc != OKP_OK) okp__aligned_free(buf);
    return rc;
}

void okp__tiles_release(okp__tiles *t, uint32_t tx, uint32_t ty)
{
    if (!t || tx >= t->nx || ty >= t->ny) return;
    pthread_mutex_lock(&t->mu);
    okp__tile *e = &t->grid[ty * t->nx + tx];
    if (e->refs > 0) e->refs--;
    /* A tile that could not be dropped while it was pinned can go now. */
    if (t->st.bytes > t->st.limit) evict(t);
    pthread_mutex_unlock(&t->mu);
}

/* ---- reading rectangles ---- */

okp__develop *okp__base_develop(const okp_base *base)
{
    return base && base->tiles ? &base->tiles->dv : NULL;
}

typedef struct read_job {
    okp__tiles       *t;
    uint32_t          x, y, w, h;   /* the rectangle                       */
    uint32_t          tx0, ty0, ntx; /* the tiles under it                 */
    float            *dst;          /* NULL: prefetch only                 */
    size_t            dst_stride;
    const uint32_t   *list;         /* prefetch: tile indices              */
    const okp_cancel *cancel;
    okp_err          *err;
    pthread_mutex_t  *err_mu;
} read_job;

static int copy_tile(const read_job *j, uint32_t tx, uint32_t ty)
{
    okp__tiles *t = j->t;
    const float *px;
    size_t stride;
    uint32_t tw, th;
    okp_err local;
    int rc = okp__tiles_acquire(t, tx, ty, j->cancel, &px, &stride, &tw, &th, &local);
    if (rc != OKP_OK) {
        /* Several pieces may fail at once: the first message wins. */
        pthread_mutex_lock(j->err_mu);
        if (j->err && j->err->status == OKP_OK) *j->err = local;
        pthread_mutex_unlock(j->err_mu);
        return rc;
    }
    if (j->dst) {
        /* The part of the rectangle that lies in this tile. */
        const uint32_t ox = tx * OKP__TILE, oy = ty * OKP__TILE;
        const uint32_t x0 = j->x > ox ? j->x : ox, y0 = j->y > oy ? j->y : oy;
        const uint32_t x1 = j->x + j->w < ox + tw ? j->x + j->w : ox + tw;
        const uint32_t y1 = j->y + j->h < oy + th ? j->y + j->h : oy + th;
        for (uint32_t y = y0; y < y1; y++)
            memcpy(j->dst + (size_t)(y - j->y) * j->dst_stride + (size_t)(x0 - j->x) * 3,
                   px + (size_t)(y - oy) * stride + (size_t)(x0 - ox) * 3, (size_t)(x1 - x0) * 3 * sizeof(float));
    }
    okp__tiles_release(t, tx, ty);
    return OKP_OK;
}

static int read_piece(void *arg, uint32_t begin, uint32_t end)
{
    const read_job *j = arg;
    for (uint32_t i = begin; i < end; i++) {
        uint32_t tx, ty;
        if (j->list) {
            tx = j->list[i] % j->t->nx;
            ty = j->list[i] / j->t->nx;
        } else {
            tx = j->tx0 + i % j->ntx;
            ty = j->ty0 + i / j->ntx;
        }
        int rc = copy_tile(j, tx, ty);
        if (rc != OKP_OK) return rc;
    }
    return OKP_OK;
}

static int run_read(read_job *j, uint32_t n, uint32_t threads, okp_err *err)
{
    pthread_mutex_t err_mu = PTHREAD_MUTEX_INITIALIZER;
    okp_err first;
    memset(&first, 0, sizeof first);
    j->err = &first;
    j->err_mu = &err_mu;
    int rc = okp__pool_ranges(okp__ctx_pool(j->t->dv.img->ctx), n, 1, threads, read_piece, j, j->cancel);
    pthread_mutex_destroy(&err_mu);
    if (rc == OKP_OK) return OKP_OK;
    if (first.status == rc && err) {
        *err = first;
        return rc;
    }
    return okp__fail(err, rc, rc == OKP_E_CANCELLED ? "cancelled" : "cannot develop a tile");
}

int okp__base_read_rect(const okp_base *base, uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst,
                        size_t dst_stride, uint32_t threads, const okp_cancel *cancel, okp_err *err)
{
    if (!base || !dst) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    if (w == 0 || h == 0 || (uint64_t)x + w > base->width || (uint64_t)y + h > base->height || dst_stride < (size_t)w * 3)
        return okp__fail(err, OKP_E_INVALID, "rectangle %u,%u %ux%u is not inside the %ux%u base", (unsigned)x,
                         (unsigned)y, (unsigned)w, (unsigned)h, (unsigned)base->width, (unsigned)base->height);
    if (base->camera_rgb) return okp__camera_rect(base, x, y, w, h, dst, dst_stride, cancel, err);
    if (base->px) {
        for (uint32_t j = 0; j < h; j++)
            memcpy(dst + (size_t)j * dst_stride, base->px + (size_t)(y + j) * base->stride + (size_t)x * 3,
                   (size_t)w * 3 * sizeof(float));
        return OKP_OK;
    }
    okp__tiles *t = base->tiles;
    if (!t) return okp__fail(err, OKP_E_INVALID, "the base has no pixels");
    read_job j;
    memset(&j, 0, sizeof j);
    j.t = t;
    j.x = x;
    j.y = y;
    j.w = w;
    j.h = h;
    j.tx0 = x / OKP__TILE;
    j.ty0 = y / OKP__TILE;
    j.ntx = (x + w - 1) / OKP__TILE - j.tx0 + 1;
    const uint32_t nty = (y + h - 1) / OKP__TILE - j.ty0 + 1;
    j.dst = dst;
    j.dst_stride = dst_stride;
    j.cancel = cancel;

    /* Threads are only worth starting when something has to be developed. */
    uint32_t missing = 0;
    pthread_mutex_lock(&t->mu);
    for (uint32_t ty = j.ty0; ty < j.ty0 + nty; ty++)
        for (uint32_t tx = j.tx0; tx < j.tx0 + j.ntx; tx++) missing += t->grid[ty * t->nx + tx].state != OKP__TILE_READY;
    pthread_mutex_unlock(&t->mu);
    if (threads > missing) threads = missing;
    return run_read(&j, j.ntx * nty, threads, err);
}

int okp__base_prefetch(const okp_base *base, const uint32_t (*rects)[4], size_t n, uint32_t threads,
                       const okp_cancel *cancel, okp_err *err)
{
    if (!base || (!rects && n)) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    okp__tiles *t = base->tiles;
    if (base->px || !t || n == 0) return OKP_OK;
    const size_t total = (size_t)t->nx * t->ny;
    uint8_t *want = calloc(total, 1);
    uint32_t *list = malloc(total * sizeof *list);
    if (!want || !list) {
        free(want);
        free(list);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    for (size_t k = 0; k < n; k++) {
        const uint32_t *r = rects[k];
        if (r[2] == 0 || r[3] == 0 || r[0] >= t->width || r[1] >= t->height) continue;
        const uint32_t x1 = r[0] + r[2] < t->width ? r[0] + r[2] : t->width;
        const uint32_t y1 = r[1] + r[3] < t->height ? r[1] + r[3] : t->height;
        for (uint32_t ty = r[1] / OKP__TILE; ty <= (y1 - 1) / OKP__TILE; ty++)
            for (uint32_t tx = r[0] / OKP__TILE; tx <= (x1 - 1) / OKP__TILE; tx++) want[ty * t->nx + tx] = 1;
    }
    uint32_t count = 0;
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; i < total; i++)
        if (want[i] && t->grid[i].state != OKP__TILE_READY) list[count++] = (uint32_t)i;
    pthread_mutex_unlock(&t->mu);
    int rc = OKP_OK;
    if (count > 1 && threads > 1) { /* a single missing tile is developed by the read itself */
        read_job j;
        memset(&j, 0, sizeof j);
        j.t = t;
        j.list = list;
        j.cancel = cancel;
        rc = run_read(&j, count, threads, err);
    }
    free(want);
    free(list);
    return rc;
}

/* Bytes of the scale-8 overview of a base of w x h pixels (pipeline/base.c lays it out). */
static uint64_t overview_bytes(uint32_t w, uint32_t h)
{
    const uint64_t ow = w / 8 ? w / 8 : 1, oh = h / 8 ? h / 8 : 1;
    return ((ow * 3 + 15u) & ~(uint64_t)15u) * oh * sizeof(float);
}

const okp_base *okp__base_overview(const okp_base *base)
{
    if (!base) return NULL;
    if (base->camera_overview) return base->camera_overview;
    if (base->px) return base;
    okp__tiles *t = base->tiles;
    if (!t) return NULL;
    /* Built once, by whichever render asks first, outside the lock (tile readers are not held
     * up). Two renders cannot run on one base at the same time (okphoto.h); should two threads
     * get here together anyway, both build and one result is dropped.
     *
     * The overview is memory this base holds for as long as it lives, so it is charged to the
     * budget of the tile cache like a tile: room is made before it is built, and the base as a
     * whole stays inside okp_ctx_opts.tile_cache_bytes (what a caller accounts a scale-1 base
     * at). 1/64 of the float image: 9 MB of the 512 MiB default for a 47 MP file. */
    const uint64_t bytes = overview_bytes(t->width, t->height);
    pthread_mutex_lock(&t->mu);
    const okp_base *proxy = t->proxy;
    const int failed = t->proxy_failed;
    if (!proxy && !failed) {
        t->st.bytes += bytes;
        evict(t);
        if (t->st.bytes > t->st.peak) t->st.peak = t->st.bytes;
    }
    pthread_mutex_unlock(&t->mu);
    if (proxy || failed) return proxy;
    okp_base *built = NULL;
    int rc = okp_base_build(base->img, 8, base->lens, NULL, &built, NULL);
    pthread_mutex_lock(&t->mu);
    if (t->proxy) { /* another thread was faster */
        t->st.bytes -= bytes;
        pthread_mutex_unlock(&t->mu);
        okp_base_free(built);
        return t->proxy;
    }
    if (rc == OKP_OK) {
        t->proxy = built;
    } else {
        t->proxy_failed = 1;
        t->st.bytes -= bytes;
    }
    proxy = t->proxy;
    pthread_mutex_unlock(&t->mu);
    return proxy;
}
