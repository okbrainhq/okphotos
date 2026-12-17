/* rendition.c - thumbnails, previews and embedded JPEGs made on demand when the cache misses
 * them (docs/API.md 5: "generated on demand ... the request waits for it"), as the Go daemon's
 * develop.Renditions (internal/develop/renditions.go) behind libraryapi's Renditions hook.
 *
 * What is produced (the same decisions as renditions.go):
 *   - kind jpeg: the original JPEG, as at import (ingest.MakeRenditions).
 *   - an unedited RAW (edit_rev 0, no edit_json, not a TIFF scan): the camera-embedded JPEG,
 *     first the cached cache/embedded copy (no original needed), then the file's own; a
 *     developable file's JPEG counts only when it covers the 2048 px preview.
 *   - otherwise the original rendered with the edit params (the image defaults without an
 *     edit): a transient base at the coarsest scale that still has twice the target size,
 *     okp_render of the whole developed image at the rendition size, okp_jpeg_encode. A TIFF scan
 *     the core does not develop goes through okp_export (no EXIF, no sharpening), as Go does.
 *   - the embedded JPEG: the bytes of okp_embedded_preview, unchanged.
 * Sizes and qualities of internal/ingest/thumb.go: previews fit 2048 px at q90, thumbnails 384 px
 * at q85 made from the upright preview; JPEGs are decoded at the smallest DCT scale that covers
 * the preview, area averaged and turned upright (the catalog's orientation; the image's own
 * for its embedded JPEG). Never enlarged.
 *
 * Originals are read where develop reads them (app_open_original through the shared sources of
 * dev_session.c: native the tier root file, else the SSD copy; a served Go library the inbox copy,
 * the SSD copy, else the file fetched from its local or authorized okdisk:// tier root and checked
 * against the catalog's file SHA-256 (md_original.c); no symlink followed). Core work runs in a
 * develop worker slot. a->mu is taken only by the asset lookup (dv_db_asset), never while a file
 * is decoded, rendered or written.
 *
 * Writes (internal/cache Writer.Commit): a private temporary file (.rn-*.tmp, mode 0600) in the
 * entry's own directory, written whole, fsynced and renamed over the entry's name; directories
 * are created 0700 and walked without following a symlink. A failure removes the temporary file,
 * so a failed generation never leaves a partial or fake entry. Concurrent requests for the same
 * entry wait for the one producing it (internal/cache GetOrFetch) and then serve what it
 * published. A new thumbnail or preview revision removes the asset's older revisions of that
 * kind (cache.dropOlderRevsLocked). Go keeps no catalog rows for these entries (its cache index
 * is in memory; cache_entries carries only pins of originals here), so none are written; the
 * files are the truth for GET /api/storage/cache. Temporary files a crash left behind are
 * removed by the next write to their directory once they are 15 minutes old. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rendition.h"

#include "dev_internal.h"
#include "pv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RN_THUMB_EDGE    384 /* ingest.ThumbSize, thumbQuality   */
#define RN_THUMB_Q       85
#define RN_PREVIEW_EDGE  2048 /* ingest.PreviewSize, previewQuality */
#define RN_PREVIEW_Q     90
#define RN_MAX_EMBEDDED  (128LL << 20) /* develop maxEmbeddedRenditionBytes */
#define RN_MAX_PIXELS    200000000LL   /* ingest maxDecodePixels */
#define RN_MAX_FILE      (4LL << 30)
#define RN_SLOT_WAIT     60.0
#define RN_TMP_PREFIX    ".rn-"
#define RN_TMP_TTL       900

/* ---- in-flight entries (GetOrFetch) ------------------------------------------------------- */

typedef struct flight {
    struct flight *next;
    char key[160];
} flight;

static pthread_mutex_t fl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fl_cv = PTHREAD_COND_INITIALIZER;
static flight *fl_head;

/* Makes the caller the producer of key, after any other producer of it has finished. */
static void flight_begin(flight *f, const char *key)
{
    snprintf(f->key, sizeof f->key, "%s", key);
    pthread_mutex_lock(&fl_mu);
    for (;;) {
        flight *o = fl_head;
        while (o && strcmp(o->key, f->key) != 0) o = o->next;
        if (!o) break;
        pthread_cond_wait(&fl_cv, &fl_mu);
    }
    f->next = fl_head;
    fl_head = f;
    pthread_mutex_unlock(&fl_mu);
}

static void flight_end(flight *f)
{
    pthread_mutex_lock(&fl_mu);
    for (flight **pp = &fl_head; *pp; pp = &(*pp)->next)
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    pthread_cond_broadcast(&fl_cv);
    pthread_mutex_unlock(&fl_mu);
}

/* ---- small helpers ------------------------------------------------------------------------ */

typedef struct rbuf {
    uint8_t *p;
    size_t n, cap;
} rbuf;

static int rbuf_write(void *user, const uint8_t *d, size_t len)
{
    rbuf *b = user;
    if (len > SIZE_MAX / 2 - b->n) return 1;
    if (b->n + len > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->n + len) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) return 1;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, d, len);
    b->n += len;
    return 0;
}

static void rbuf_reset(rbuf *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* Develop's condition for real originals (cmd/okphotosd realBases): without it the Go daemon
 * installs no rendition fallback and a miss is 503 unavailable. */
static int real_bases(void)
{
    uint32_t want = OKP_CAP_DECODE | OKP_CAP_BASE;
    return (okp_capabilities() & want) == want;
}

static int slot_expired(void *arg)
{
    return dv_mono() > *(const double *)arg;
}

static int slot_acquire(char *why, size_t wn)
{
    double deadline = dv_mono() + RN_SLOT_WAIT;
    if (dv_slot_acquire(slot_expired, &deadline) == 0) return 0;
    snprintf(why, wn, "no worker slot became free");
    return -1;
}

static void core_why(char *why, size_t wn, const okp_err *e, int st)
{
    snprintf(why, wn, "%s", e->msg[0] ? e->msg : okp_status_name(st));
}

/* ingest fitSize: fit w x h inside edge x edge, never enlarged. */
static void fit(long long w, long long h, int edge, int *ow, int *oh)
{
    if (w <= edge && h <= edge) {
        *ow = (int)w, *oh = (int)h;
        return;
    }
    if (w >= h) {
        long v = lround((double)h * edge / (double)w);
        *ow = edge, *oh = v < 1 ? 1 : (int)v;
    } else {
        long v = lround((double)w * edge / (double)h);
        *ow = v < 1 ? 1 : (int)v, *oh = edge;
    }
}

/* ---- pixels (RGB8, tightly packed) -------------------------------------------------------- */

typedef struct rpix {
    uint8_t *p;
    int w, h;
} rpix;

/* Area weights of one axis: output i averages source samples [i*ext/n, (i+1)*ext/n) of size. */
typedef struct taps {
    int *first, *count, per;
    float *w;
} taps;

static void taps_free(taps *t)
{
    free(t->first);
    free(t->count);
    free(t->w);
}

static int taps_make(taps *t, double ext, int size, int n)
{
    double r = ext / n;
    t->per = (int)ceil(r) + 2;
    t->first = malloc(sizeof(int) * (size_t)n);
    t->count = malloc(sizeof(int) * (size_t)n);
    t->w = malloc(sizeof(float) * (size_t)n * (size_t)t->per);
    if (!t->first || !t->count || !t->w) return -1;
    for (int i = 0; i < n; i++) {
        double x0 = i * r, x1 = (i + 1) * r;
        int s0 = (int)floor(x0), s1 = (int)ceil(x1);
        if (s1 > size) s1 = size;
        if (s0 > size - 1) s0 = size - 1;
        float *w = t->w + (size_t)i * (size_t)t->per, sum = 0;
        int c = 0;
        for (int s = s0; s < s1 && c < t->per; s++) {
            double lo = s > x0 ? s : x0, hi = s + 1 < x1 ? s + 1 : x1;
            w[c] = hi > lo ? (float)(hi - lo) : 0;
            sum += w[c++];
        }
        t->first[i] = s0;
        if (c == 0 || sum <= 0) {
            t->count[i] = 1;
            w[0] = 1;
        } else {
            t->count[i] = c;
            for (int k = 0; k < c; k++) w[k] /= sum;
        }
    }
    return 0;
}

/* Area-averages the top-left extw x exth samples of in to dw x dh. */
static int resize_ext(const rpix *in, double extw, double exth, int dw, int dh, rpix *out)
{
    taps tx = {0}, ty = {0};
    int rows = (int)ceil(exth);
    if (rows > in->h) rows = in->h;
    float *tmp = malloc(sizeof(float) * (size_t)dw * 3 * (size_t)rows);
    uint8_t *o = malloc((size_t)dw * (size_t)dh * 3);
    int rc = -1;
    if (!tmp || !o || taps_make(&tx, extw, in->w, dw) || taps_make(&ty, exth, rows, dh)) goto done;
    for (int y = 0; y < rows; y++) {
        const uint8_t *row = in->p + (size_t)y * (size_t)in->w * 3;
        float *t = tmp + (size_t)y * (size_t)dw * 3;
        for (int x = 0; x < dw; x++) {
            const float *w = tx.w + (size_t)x * (size_t)tx.per;
            const uint8_t *px = row + (size_t)tx.first[x] * 3;
            float a0 = 0, a1 = 0, a2 = 0;
            for (int k = 0; k < tx.count[x]; k++, px += 3) {
                a0 += w[k] * px[0];
                a1 += w[k] * px[1];
                a2 += w[k] * px[2];
            }
            t[3 * x] = a0, t[3 * x + 1] = a1, t[3 * x + 2] = a2;
        }
    }
    for (int y = 0; y < dh; y++) {
        uint8_t *orow = o + (size_t)y * (size_t)dw * 3;
        const float *w = ty.w + (size_t)y * (size_t)ty.per;
        for (int x = 0; x < dw * 3; x++) {
            float acc = 0;
            for (int k = 0; k < ty.count[y]; k++) acc += w[k] * tmp[(size_t)(ty.first[y] + k) * (size_t)dw * 3 + (size_t)x];
            long v = lrintf(acc);
            orow[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    out->p = o, out->w = dw, out->h = dh;
    o = NULL;
    rc = 0;
done:
    taps_free(&tx);
    taps_free(&ty);
    free(tmp);
    free(o);
    return rc;
}

/* EXIF orientation 2..8 applied (ingest orient); 1 copies nothing (out = in). */
static int orient_px(rpix *in, int o, rpix *out)
{
    if (o <= 1 || o > 8) {
        *out = *in;
        in->p = NULL;
        return 0;
    }
    int w = in->w, h = in->h, ow = o >= 5 ? h : w, oh = o >= 5 ? w : h;
    int x0 = 0, y0 = 0, xx = 0, xy = 0, yx = 0, yy = 0;
    switch (o) {
    case 2: x0 = w - 1, xx = -1, yy = 1; break;
    case 3: x0 = w - 1, y0 = h - 1, xx = -1, yy = -1; break;
    case 4: y0 = h - 1, xx = 1, yy = -1; break;
    case 5: xy = 1, yx = 1; break;
    case 6: x0 = h - 1, xy = -1, yx = 1; break;
    case 7: x0 = h - 1, y0 = w - 1, xy = -1, yx = -1; break;
    case 8: y0 = w - 1, xy = 1, yx = -1; break;
    }
    uint8_t *p = malloc((size_t)ow * (size_t)oh * 3);
    if (!p) return -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int dx = x0 + x * xx + y * xy, dy = y0 + x * yx + y * yy;
            memcpy(p + ((size_t)dy * (size_t)ow + (size_t)dx) * 3, in->p + ((size_t)y * (size_t)w + (size_t)x) * 3, 3);
        }
    free(in->p);
    in->p = NULL;
    out->p = p, out->w = ow, out->h = oh;
    return 0;
}

static int encode_rgb(const rpix *x, int quality, rbuf *out, char *why, size_t wn)
{
    okp_pixels px = {x->p, (uint32_t)x->w, (uint32_t)x->h, (size_t)x->w * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_jpeg_opts o;
    memset(&o, 0, sizeof o);
    o.quality = quality;
    okp_err e = {0};
    int st = okp_jpeg_encode(&px, &o, rbuf_write, out, &e);
    if (st != OKP_OK) {
        core_why(why, wn, &e, st);
        rbuf_reset(out);
        return -1;
    }
    return 0;
}

/* ingest.MakeRenditions, the one rendition asked for: the preview fits 2048 px, the thumbnail
 * fits 384 px and is made from the upright preview. o: EXIF orientation 1..8. */
static int from_jpeg(const uint8_t *d, size_t n, int o, int preview, rbuf *out, char *why, size_t wn)
{
    okp_jpeg_info info;
    okp_err e = {0};
    int st = okp_jpeg_read_info(d, n, &info, &e);
    if (st != OKP_OK) {
        core_why(why, wn, &e, st);
        return -1;
    }
    long long w = info.width, h = info.height;
    if (w < 1 || h < 1 || w * h > RN_MAX_PIXELS) {
        snprintf(why, wn, "JPEG of %lld x %lld is out of range", w, h);
        return -1;
    }
    int s = 1;
    for (int c = 8; c >= 2; c /= 2) {
        long long sw = (w + c - 1) / c, sh = (h + c - 1) / c;
        if ((sw > sh ? sw : sh) >= RN_PREVIEW_EDGE) {
            s = c;
            break;
        }
    }
    rpix dec = {NULL, (int)((w + s - 1) / s), (int)((h + s - 1) / s)}, prev = {0}, up = {0}, th = {0};
    int rc = -1, pw, ph;
    dec.p = malloc((size_t)dec.w * (size_t)dec.h * 3);
    if (!dec.p) {
        snprintf(why, wn, "out of memory");
        goto out;
    }
    st = okp_jpeg_decode(d, n, s, OKP_PIX_RGB8, dec.p, (size_t)dec.w * 3, NULL, &e);
    if (st != OKP_OK) {
        core_why(why, wn, &e, st);
        goto out;
    }
    fit(w, h, RN_PREVIEW_EDGE, &pw, &ph);
    if (pw != dec.w || ph != dec.h) {
        if (resize_ext(&dec, (double)w / s, (double)h / s, pw, ph, &prev) != 0) {
            snprintf(why, wn, "out of memory");
            goto out;
        }
    } else {
        prev = dec;
        dec.p = NULL;
    }
    if (orient_px(&prev, o, &up) != 0) {
        snprintf(why, wn, "out of memory");
        goto out;
    }
    if (preview) {
        rc = encode_rgb(&up, RN_PREVIEW_Q, out, why, wn);
        goto out;
    }
    int tw, tth;
    fit(up.w, up.h, RN_THUMB_EDGE, &tw, &tth);
    if (tw != up.w || tth != up.h) {
        if (resize_ext(&up, up.w, up.h, tw, tth, &th) != 0) {
            snprintf(why, wn, "out of memory");
            goto out;
        }
        rc = encode_rgb(&th, RN_THUMB_Q, out, why, wn);
    } else {
        rc = encode_rgb(&up, RN_THUMB_Q, out, why, wn);
    }
out:
    free(dec.p);
    free(prev.p);
    free(up.p);
    free(th.p);
    return rc;
}

/* develop embeddedSufficient: a readable JPEG, and for a developable file one that covers the
 * preview (else the RAW is rendered instead). */
static int sufficient(const uint8_t *d, size_t n, int developable)
{
    okp_jpeg_info info;
    if (n == 0 || (long long)n > RN_MAX_EMBEDDED || okp_jpeg_read_info(d, n, &info, NULL) != OKP_OK) return 0;
    if (info.width == 0 || info.height == 0) return 0;
    uint32_t m = info.width > info.height ? info.width : info.height;
    return !(developable && m < RN_PREVIEW_EDGE);
}

/* ---- producing ---------------------------------------------------------------------------- */

static void original_why(const dv_asset *x, int err, char *why, size_t wn)
{
    if (err == -ENOENT)
        snprintf(why, wn, "the original is not available (not in its %s root and not on the SSD)", x->tier[0] ? x->tier : "tier");
    else if (err == -EHOSTDOWN)
        snprintf(why, wn, "the original is not on the SSD and its %s root is offline", x->tier[0] ? x->tier : "working");
    else if (err == -EBADMSG)
        snprintf(why, wn, "the original's copy does not match the catalog's size and SHA-256 (verify the library)");
    else
        snprintf(why, wn, "the original cannot be read: %s", strerror(-err));
}

/* A JPEG original (renditions.go jpeg). */
static int from_original_jpeg(app *a, const dv_asset *x, int o, int preview, rbuf *out, char *why, size_t wn)
{
    int fd = app_open_original(a, x->tier, x->stored_path, x->file_sha, x->file_name);
    if (fd < 0) {
        original_why(x, fd, why, wn);
        return -1;
    }
    struct stat st;
    void *m = MAP_FAILED;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= RN_MAX_FILE)
        m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        snprintf(why, wn, "the original cannot be read");
        return -1;
    }
    int rc = -1;
    if (slot_acquire(why, wn) == 0) {
        rc = from_jpeg(m, (size_t)st.st_size, o, preview, out, why, wn);
        dv_slot_release();
    }
    munmap(m, (size_t)st.st_size);
    return rc;
}

/* Cache paths are relative to a->cache_dir (ROOT/cache; a Go library's CACHE), never a->root +
 * "cache/": the same <kind>/ab/cd/<name> entries in either layout (app_open_in(APP_DIR_CACHE) of
 * the Go-layout integration). */
static int cache_open(app *a, const char *rel)
{
    return a->cache_dir ? app_open_beneath(a->cache_dir, rel, 'f') : -ENOENT;
}

/* renditions.go tryCachedEmbedded: 0 made, 1 not usable (go on with the original). */
static int from_cached_embedded(app *a, const dv_asset *x, int o, int preview, rbuf *out, char *why, size_t wn)
{
    char rel[160];
    snprintf(rel, sizeof rel, "embedded/%.2s/%.2s/%s.jpg", x->file_sha, x->file_sha + 2, x->file_sha);
    int fd = cache_open(a, rel);
    if (fd < 0) return 1;
    struct stat st;
    uint8_t *d = NULL;
    size_t n = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= RN_MAX_EMBEDDED &&
        (d = malloc((size_t)st.st_size))) {
        while (n < (size_t)st.st_size) {
            ssize_t k = read(fd, d + n, (size_t)st.st_size - n);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            n += (size_t)k;
        }
    }
    close(fd);
    int rc = 1;
    if (d && n == (size_t)st.st_size && sufficient(d, n, x->reason[0] == '\0') && slot_acquire(why, wn) == 0) {
        char ignored[256];
        rc = from_jpeg(d, n, o, preview, out, ignored, sizeof ignored) == 0 ? 0 : 1;
        dv_slot_release();
    }
    free(d);
    return rc;
}

/* The original rendered with the params (renditions.go render, after the embedded JPEG). */
static int render_src(dv_src *src, const dv_asset *x, int preview, rbuf *out, char *why, size_t wn)
{
    const char *doc = x->edit_json ? x->edit_json : dv_src_defaults(src);
    okp_err e = {0};
    okp_params *p = doc ? dv_params_parse(doc, strlen(doc), &e) : NULL;
    if (!p) {
        snprintf(why, wn, "params: %s", e.msg[0] ? e.msg : "unreadable");
        return -1;
    }
    const okp_image_info *in = dv_src_info(src);
    int edge = preview ? RN_PREVIEW_EDGE : RN_THUMB_EDGE, q = preview ? RN_PREVIEW_Q : RN_THUMB_Q, st;
    if (!(in->flags & OKP_IMG_DEVELOPABLE) && !strcmp(x->reason, "tiff")) {
        okp_export_opts eo;
        memset(&eo, 0, sizeof eo);
        eo.format = OKP_EXPORT_JPEG;
        eo.max_width = eo.max_height = (uint32_t)edge;
        eo.jpeg_quality = q;
        eo.colorspace = OKP_CS_SRGB;
        eo.flags = OKP_EXPORT_NO_EXIF | OKP_EXPORT_NO_SHARPEN;
        st = okp_export(dv_src_img(src), p, &eo, rbuf_write, out, &e);
    } else {
        uint32_t dw, dh;
        dv_developed_size(in->width, in->height, in->orientation, p, 0, &dw, &dh);
        int w, h;
        fit(dw, dh, edge, &w, &h);
        uint32_t big = dw > dh ? dw : dh, want = (uint32_t)(w > h ? w : h);
        int scale = 1;
        while (scale < 8 && big / (uint32_t)(2 * scale) >= want) scale *= 2;
        okp_base *base = NULL;
        uint8_t *pix = NULL;
        st = okp_base_build(dv_src_img(src), scale, okp_params_lens_flags(p), NULL, &base, &e);
        if (st == OKP_OK) {
            size_t stride = (size_t)w * 4;
            pix = malloc(stride * (size_t)h);
            okp_view v = {0, 0, 1, 1, (uint32_t)w, (uint32_t)h, 0, OKP_CS_SRGB};
            if (!pix) st = e.status = OKP_E_NOMEM;
            else st = okp_render(base, p, &v, OKP_PIX_RGBA8, pix, stride, NULL, &e);
            if (st == OKP_OK) {
                okp_pixels px = {pix, (uint32_t)w, (uint32_t)h, stride, OKP_PIX_RGBA8, OKP_CS_SRGB};
                okp_jpeg_opts jo;
                memset(&jo, 0, sizeof jo);
                jo.quality = q;
                st = okp_jpeg_encode(&px, &jo, rbuf_write, out, &e);
            }
        }
        free(pix);
        okp_base_free(base);
    }
    free(p);
    if (st != OKP_OK) {
        core_why(why, wn, &e, st);
        rbuf_reset(out);
        return -1;
    }
    return 0;
}

/* renditions.go render: the bytes of the thumbnail or preview of x at x->edit_rev. */
static int produce(app *a, const dv_asset *x, int preview, rbuf *out, char *why, size_t wn)
{
    if (!real_bases()) {
        snprintf(why, wn, "the core does not decode originals");
        return -1;
    }
    int o = x->orientation >= 1 && x->orientation <= 8 ? x->orientation : 1;
    if (!strcmp(x->kind, "jpeg")) return from_original_jpeg(a, x, o, preview, out, why, wn);
    /* Only an unedited RAW may use a camera-embedded JPEG (internal/ingest/run.go). */
    int use_emb = !strcmp(x->kind, "raw") && strcmp(x->reason, "tiff") != 0 && x->edit_rev == 0 && !x->edit_json;
    if (use_emb && from_cached_embedded(a, x, o, preview, out, why, wn) == 0) return 0;
    dv_src *src = dv_src_get(a, x);
    if (!src) {
        snprintf(why, wn, "out of memory");
        return -1;
    }
    dv_fail f;
    if (dv_src_wait(src, &f) != 0) {
        snprintf(why, wn, "%s: %s", f.code, f.msg);
        dv_src_release(src);
        return -1;
    }
    int rc = -1, done = 0;
    if (slot_acquire(why, wn) == 0) {
        const okp_image_info *in = dv_src_info(src);
        int developable = (in->flags & OKP_IMG_DEVELOPABLE) != 0;
        if (use_emb) {
            const uint8_t *jp;
            size_t jn;
            if (okp_embedded_preview(dv_src_img(src), &jp, &jn, NULL) == OKP_OK && sufficient(jp, jn, developable)) {
                int io = in->orientation >= 1 && in->orientation <= 8 ? (int)in->orientation : 1;
                if (from_jpeg(jp, jn, io, preview, out, why, wn) == 0) rc = 0, done = 1;
                else if (!developable) done = 1;
            }
        }
        if (!done) rc = render_src(src, x, preview, out, why, wn);
        dv_slot_release();
    }
    dv_src_release(src);
    return rc;
}

/* ---- publishing --------------------------------------------------------------------------- */

/* <cache>/<kind>/ab/cd, created 0700 where missing; no symlink followed. A dir fd or -1. */
static int entry_dir(app *a, const char *kind, const char *hex)
{
    char ab[3] = {hex[0], hex[1], 0}, cd[3] = {hex[2], hex[3], 0};
    const char *comp[3] = {kind, ab, cd};
    if (!a->cache_dir) {
        errno = ENOENT;
        return -1;
    }
    int fd = open(a->cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (int i = 0; fd >= 0 && i < 3; i++) {
        int nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && (mkdirat(fd, comp[i], 0700) == 0 || errno == EEXIST))
            nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        close(fd);
        errno = saved;
        fd = nfd;
    }
    return fd;
}

/* After rev of an asset's thumbnail or preview is published, its older revisions go
 * (cache.dropOlderRevsLocked; a reader keeps its open file); temporary files a crash left behind
 * go once they are RN_TMP_TTL old. */
static void tidy_dir(int dfd, const char *hex, int64_t rev)
{
    int fd = openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    if (!d) {
        if (fd >= 0) close(fd);
        return;
    }
    time_t now = time(NULL);
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *nm = de->d_name;
        struct stat st;
        if (!strncmp(nm, RN_TMP_PREFIX, strlen(RN_TMP_PREFIX))) {
            if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_mtime < now - RN_TMP_TTL)
                unlinkat(dfd, nm, 0);
            continue;
        }
        if (rev <= 0 || strncmp(nm, hex, 64) != 0 || nm[64] != '-') continue;
        const char *p = nm + 65, *dot = strchr(p, '.');
        if (!dot || dot == p || strcmp(dot, ".jpg") != 0 || dot - p > 18 || (p[0] == '0' && dot - p > 1)) continue;
        long long v = 0;
        int ok = 1;
        for (const char *q = p; q < dot && ok; q++) ok = *q >= '0' && *q <= '9', v = v * 10 + (*q - '0');
        if (ok && v < rev && fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 && (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)))
            unlinkat(dfd, nm, 0);
    }
    closedir(d);
}

/* Writes data as <cache>/<kind>/ab/cd/<name> (see the top of the file). Returns a read fd
 * of the published file at offset 0, or -1 with nothing left behind. */
static int publish(app *a, const char *kind, const char *hex, const char *name, const uint8_t *data, size_t n,
                   int64_t rev, char *why, size_t wn)
{
    int dfd = entry_dir(a, kind, hex);
    if (dfd < 0) {
        snprintf(why, wn, "cache directory: %s", strerror(errno));
        return -1;
    }
    char tmp[64];
    int fd = -1;
    for (int tries = 0; fd < 0 && tries < 16; tries++) {
        unsigned char r[8];
        if (app_random_bytes(r, sizeof r) != 0) break;
        snprintf(tmp, sizeof tmp, RN_TMP_PREFIX "%02x%02x%02x%02x%02x%02x%02x%02x.tmp", r[0], r[1], r[2], r[3], r[4], r[5],
                 r[6], r[7]);
        fd = openat(dfd, tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) {
        snprintf(why, wn, "cache file: %s", strerror(errno));
        close(dfd);
        return -1;
    }
    int rc = 0;
    for (size_t off = 0; rc == 0 && off < n;) {
        ssize_t k = write(fd, data + off, n - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) rc = -1;
        else off += (size_t)k;
    }
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    if (rc == 0 && renameat(dfd, tmp, dfd, name) != 0) rc = -1;
    if (rc != 0) {
        snprintf(why, wn, "cache write: %s", strerror(errno ? errno : EIO));
        unlinkat(dfd, tmp, 0);
        close(fd);
        close(dfd);
        return -1;
    }
    fsync(dfd); /* the name's durability only: a lost entry is made again */
    tidy_dir(dfd, hex, rev);
    close(dfd);
    if (lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        snprintf(why, wn, "cache file: %s", strerror(errno));
        return -1;
    }
    return fd;
}

/* ---- public ------------------------------------------------------------------------------- */

static int load(app *a, int64_t id, const char *file_sha, dv_asset *x, char *why, size_t wn)
{
    if (dv_core_init(a) != 0) {
        snprintf(why, wn, "the core could not be initialised");
        return -1;
    }
    int r = dv_db_asset(a, id, x);
    if (r != 0) {
        snprintf(why, wn, r > 0 ? "the asset no longer exists" : "cannot read the catalog");
        return -1;
    }
    if (file_sha && strlen(file_sha) == 64) memcpy(x->file_sha, file_sha, 65);
    return 0;
}

static int rendition_render_impl(app *a, int64_t id, const char *file_sha, int preview, int64_t rev, int allow_shared)
{
    const char *kind = preview ? "previews" : "thumbs";
    char why[300] = "", name[96], rel[192], key[128];
    dv_asset x;
    int fd = -1;
    if (load(a, id, file_sha, &x, why, sizeof why) != 0) goto log;
    if (x.edit_rev != rev) {
        /* A concurrent save must not put newer pixels under an immutable older URL. */
        snprintf(why, sizeof why, "the edit changed during the rendition lookup");
    } else {
        snprintf(name, sizeof name, "%s-%lld.jpg", x.sha, (long long)rev);
        snprintf(rel, sizeof rel, "%s/%.2s/%.2s/%s", kind, x.sha, x.sha + 2, name);
        snprintf(key, sizeof key, "%s/%s", kind, name);
        flight fl;
        flight_begin(&fl, key);
        fd = cache_open(a, rel); /* produced meanwhile */
        if (fd < 0 && allow_shared && a->layout == APP_LAYOUT_GO) {
            if (pv_fetch_rendition(a, id, x.sha, preview, rev) == 1) fd = cache_open(a, rel);
        }
        if (fd < 0) {
            rbuf b = {0};
            fd = produce(a, &x, preview, &b, why, sizeof why) == 0 ? publish(a, kind, x.sha, name, b.p, b.n, rev, why, sizeof why) : -1;
            rbuf_reset(&b);
        }
        flight_end(&fl);
    }
    dv_asset_free(&x);
log:
    if (fd < 0)
        fprintf(stderr, "okphotos: GET /img/%s: asset %lld rev %lld: %s\n", preview ? "preview" : "thumb", (long long)id,
                (long long)rev, why[0] ? why : "failed");
    return fd;
}

int rendition_render(app *a, int64_t id, const char *file_sha, int preview, int64_t rev)
{
    return rendition_render_impl(a, id, file_sha, preview, rev, 1);
}

int rendition_render_local(app *a, int64_t id, const char *file_sha, int preview, int64_t rev)
{
    return rendition_render_impl(a, id, file_sha, preview, rev, 0);
}

int rendition_embedded(app *a, int64_t id, const char *file_sha)
{
    char why[300] = "", name[96], rel[192], key[128];
    dv_asset x;
    int fd = -1;
    if (load(a, id, file_sha, &x, why, sizeof why) != 0) goto log;
    snprintf(name, sizeof name, "%s.jpg", x.file_sha);
    snprintf(rel, sizeof rel, "embedded/%.2s/%.2s/%s", x.file_sha, x.file_sha + 2, name);
    snprintf(key, sizeof key, "embedded/%s", name);
    flight fl;
    flight_begin(&fl, key);
    fd = cache_open(a, rel);
    if (fd < 0) {
        fd = -1;
        dv_src *src = NULL;
        dv_fail f;
        const uint8_t *jp;
        size_t jn;
        okp_err e = {0};
        int st;
        if (!real_bases()) snprintf(why, sizeof why, "the core does not decode originals");
        else if (!(src = dv_src_get(a, &x))) snprintf(why, sizeof why, "out of memory");
        else if (dv_src_wait(src, &f) != 0) snprintf(why, sizeof why, "%s: %s", f.code, f.msg);
        else if ((st = okp_embedded_preview(dv_src_img(src), &jp, &jn, &e)) != OKP_OK) core_why(why, sizeof why, &e, st);
        else fd = publish(a, "embedded", x.file_sha, name, jp, jn, 0, why, sizeof why);
        dv_src_release(src);
    }
    flight_end(&fl);
    dv_asset_free(&x);
log:
    if (fd < 0) fprintf(stderr, "okphotos: GET /img/embedded: asset %lld: %s\n", (long long)id, why[0] ? why : "failed");
    return fd;
}
