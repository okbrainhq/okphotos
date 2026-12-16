/* dev_session.c - originals, the base cache, Develop sessions, the worker pool and "latest
 * wins" (API.md 6.2 to 6.4), after internal/develop/{source,cache,session,render,prefetch}.go.
 *
 * Originals (app.h "Tier files"). With a core that decodes RAW files and builds bases, an
 * asset develops from its original: <tier root>/<stored_path>, else its SSD copy
 * cache/originals/ab/cd/<sha>.<ext> (app_open_original, no symlink followed). An original that
 * is not there is 503 root_offline, an unreadable one 503 io_error: never a stand-in image.
 * Only a stub core (no decode or base capability) develops every asset as the synthetic chart
 * at its catalog size, as the Go daemon's developSource does. Nothing outside ROOT is read.
 * An existing Go library (--state, app.h "Layouts") reads the same way through app_open_original
 * (the config.json tier roots, then CACHE/originals) and, for an asset not stored yet, first
 * okphotosd's inbox copy STATE/inbox/<import_id>/<sha>.<ext> (develop.CacheSource.Inbox);
 * an offline, foreign or okdisk:// root without an SSD copy is 503 root_offline.
 *
 * Caches. Sources (opened images) are shared by key and live while referenced. Bases are keyed
 * by (source, scale, lens flags), built once on a builder thread inside a worker slot, and
 * bounded in bytes (an eighth of physical memory, 512 MiB to 4 GiB): unused bases are evicted
 * least recently used first, a base that does not fit makes the caller fall back to a coarser
 * scale, and unused bases are dropped after 2 minutes. One render at a time per base.
 *
 * Every wait (a source opening, a base building, a worker slot, the 30 s render wait) polls its
 * cancellation under M.mu, so a newer request or a closing session ends it within 100 ms. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dev_internal.h"
#include "wire_events.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SESSIONS   4
#define SESSION_IDLE   600.0 /* API.md 6.2: 10 minutes                                       */
#define BASE_IDLE      120.0
#define READY_TIMEOUT  30.0  /* API.md 6.3                                                     */
#define OPEN_WAIT      0.15
#define PREVIEW_EDGE   2048
#define TILE_CACHE     (512LL << 20)
#define MAX_PREFETCH_Q 2

enum { ST_FETCHING, ST_DECODING, ST_READY, ST_FAILED };
static const char *const state_name[] = {"fetching", "decoding", "ready", "failed"};

struct dv_src {
    dv_src        *next;
    char           key[96];
    int            real;  /* 1: an original (key sha:...), 0: the synthetic chart of a stub core */
    uint32_t       sw, sh;
    int            refs, state, listed; /* state: 0 opening, 1 open, -1 failed                */
    dv_fail        fail;
    okp_image     *img;
    okp_image_info info;
    char          *defaults; /* full JSON (okp_params_default)                                  */
    char          *wb;       /* {"temp":…,"tint":…} as the core wrote the numbers, or NULL      */
};

struct dv_base {
    dv_base        *next;
    dv_src         *src;
    int             scale;
    uint32_t        lens;
    int             refs, state, listed; /* 0 building, 1 ready, -1 failed                    */
    dv_fail         fail;
    okp_base       *base;
    long long       bytes;
    double          last;
    pthread_mutex_t rmu; /* one render per base (okphoto.h)                                   */
};

typedef struct dv_flight {
    okp_cancel *cancel;
    int         superseded, gone;
} dv_flight;

typedef struct dv_latest {
    int        seen;
    long long  highest;
    dv_flight *cur;
} dv_latest;

struct dv_sess {
    dv_sess  *next;
    char      id[24];
    dv_asset  x; /* at open: id, sizes, sha, names (edit fields unused)                         */
    char     *init_params;
    int       refs, closed, state;
    dv_fail   fail;
    dv_src   *src;
    dv_base  *preview;
    double    last;
    dv_latest render, hist;
};

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             init;
    app            *a;
    okp_ctx        *ctx;
    dv_src         *srcs;
    dv_base        *bases;
    dv_sess        *sess;
    int             nsess;
    long long       cap, used;
    int             slots, busy;
    int             prefetch_q;
    pthread_mutex_t prefetch_mu;
} M = {.mu = PTHREAD_MUTEX_INITIALIZER, .prefetch_mu = PTHREAD_MUTEX_INITIALIZER};

okp_ctx *dv_core(void)
{
    return M.ctx;
}


int dv_core_init(app *a)
{
    pthread_mutex_lock(&M.mu);
    int rc = 0;
    if (!M.init) {
        pthread_condattr_t ca;
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        pthread_cond_init(&M.cv, &ca);
        pthread_condattr_destroy(&ca);
        okp_ctx_opts o = {0};
        o.tile_cache_bytes = (uint64_t)TILE_CACHE;
        M.ctx = okp_ctx_new(&o);
        if (!M.ctx) {
            okp_ctx_free(M.ctx);
            M.ctx = NULL;
            rc    = -1;
        } else {
            long long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
            long long phys  = pages > 0 && psz > 0 ? pages * psz : 4LL << 30;
            M.cap           = phys / 8;
            if (M.cap < 512LL << 20) M.cap = 512LL << 20;
            if (M.cap > 4LL << 30) M.cap = 4LL << 30;
            long n  = sysconf(_SC_NPROCESSORS_ONLN);
            M.slots = n < 1 ? 1 : n > 8 ? 8 : (int)n;
            M.a     = a;
            M.init  = 1;
        }
    }
    pthread_mutex_unlock(&M.mu);
    return rc;
}

/* Timed wait on M.cv for up to `slice` seconds. M.mu held. */
static void wait_slice(double slice)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long ns = ts.tv_nsec + (long)(slice * 1e9);
    ts.tv_sec += ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;
    pthread_cond_timedwait(&M.cv, &M.mu, &ts);
}

static void set_fail(dv_fail *f, int status, const char *code, const char *msg)
{
    memset(f, 0, sizeof *f);
    f->status = status;
    snprintf(f->code, sizeof f->code, "%s", code);
    snprintf(f->msg, sizeof f->msg, "%s", msg);
}

/* A core failure of a base or an open: 422 decode_failed with the core's message, or 503 for
 * memory and limits (errors.go baseFailure). */
static void core_fail(dv_fail *f, const okp_err *e, int st)
{
    const char *msg = e->msg[0] ? e->msg : okp_status_name(st);
    if (st == OKP_E_NOMEM || st == OKP_E_LIMIT) set_fail(f, 503, "unavailable", msg);
    else set_fail(f, 422, "decode_failed", msg);
}

/* ---- worker slots ----------------------------------------------------------------------- */

int dv_slot_acquire(int (*cancelled)(void *), void *arg)
{
    pthread_mutex_lock(&M.mu);
    while (M.busy >= M.slots) {
        if (cancelled && cancelled(arg)) {
            pthread_mutex_unlock(&M.mu);
            return -1;
        }
        wait_slice(0.1);
    }
    M.busy++;
    pthread_mutex_unlock(&M.mu);
    return 0;
}

void dv_slot_release(void)
{
    pthread_mutex_lock(&M.mu);
    M.busy--;
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
}

/* ---- sources ---------------------------------------------------------------------------- */

static void src_free(dv_src *s)
{
    okp_close(s->img);
    free(s->defaults);
    free(s->wb);
    free(s);
}

static void src_unlist_locked(dv_src *s)
{
    if (!s->listed) return;
    for (dv_src **pp = &M.srcs; *pp; pp = &(*pp)->next)
        if (*pp == s) {
            *pp = s->next;
            break;
        }
    s->listed = 0;
}

static void src_unref_locked(dv_src *s)
{
    if (!s || --s->refs > 0) return;
    src_unlist_locked(s);
    src_free(s);
}

void dv_src_release(dv_src *s)
{
    if (!s) return;
    pthread_mutex_lock(&M.mu);
    src_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
}

okp_image *dv_src_img(dv_src *s)
{
    return s->img;
}

const okp_image_info *dv_src_info(dv_src *s)
{
    return &s->info;
}

const char *dv_src_defaults(dv_src *s)
{
    return s->defaults;
}

/* Real originals (Go cmd/okphotosd developSource): with a core that decodes RAW files and builds
 * bases, an asset develops from its original only; the synthetic chart is for a stub core. */
static int real_bases(void)
{
    uint32_t want = OKP_CAP_DECODE | OKP_CAP_BASE;
    return (okp_capabilities() & want) == want;
}

/* storage.OriginalExt: the lower-case extension of name, "bin" unless it is [a-z0-9]{1,16}. */
static void original_ext(const char *name, char ext[17])
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    size_t      n   = dot ? strlen(dot + 1) : 0;
    strcpy(ext, "bin");
    if (!dot || n == 0 || n > 16) return;
    char e[17];
    for (size_t i = 0; i < n; i++) {
        char c = dot[1 + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return;
        e[i] = c;
    }
    e[n] = '\0';
    memcpy(ext, e, n + 1);
}

/* Go layout: an asset not stored on a root yet (file tier '') still has its original in
 * okphotosd's inbox, STATE/inbox/<import_id>/<sha>.<ext> (storageapi InboxOriginal: a regular
 * file of the catalogued size, else none). Opened below STATE/inbox without following a
 * symlink. An fd, or -ENOENT. */
static int inbox_fd(const dv_asset *x)
{
    const char *id = x->import_id;
    if (!M.a || M.a->layout != APP_LAYOUT_GO || x->tier[0] || !id[0] || strchr(id, '/') || !strcmp(id, ".") ||
        !strcmp(id, ".."))
        return -ENOENT;
    char ext[17], rel[160];
    original_ext(x->file_name, ext);
    if (snprintf(rel, sizeof rel, "%s/%s.%s", id, x->file_sha, ext) >= (int)sizeof rel) return -ENOENT;
    int fd = app_open_in(M.a, APP_DIR_INBOX, rel, 'f');
    if (fd < 0) return -ENOENT;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != x->size) {
        close(fd);
        return -ENOENT;
    }
    return fd;
}

/* The asset's original opened for reading, or a negated errno: in a Go layout first the inbox
 * copy of an asset not stored yet (as develop.CacheSource), then app_open_original (its tier
 * root, else the SSD copy; no symlink followed) in either layout. */
static int original_fd(const dv_asset *x)
{
    if (strlen(x->file_sha) != 64 || !M.a) return -ENOENT;
    int fd = inbox_fd(x);
    if (fd >= 0) return fd;
    return app_open_original(M.a, x->tier, x->stored_path, x->file_sha, x->file_name);
}

/* Why an original cannot be developed, as an API error (API.md 6.2: 503 root_offline when the
 * original is not there; an unreadable one is not reported as missing). */
static void original_fail(dv_fail *f, const dv_asset *x, int err)
{
    memset(f, 0, sizeof *f);
    f->status = 503;
    /* app_open_original: -ENOENT missing everywhere; Go layout -EHOSTDOWN (the tier root is
     * offline or not this library's) and -ENOTSUP (an okdisk:// tier not fetched here, no SSD
     * copy): all three are develop.RootOfflineError (503 root_offline with the role). */
    if (err == -ENOENT || err == -EHOSTDOWN || err == -ENOTSUP) {
        snprintf(f->code, sizeof f->code, "root_offline");
        if (M.a && M.a->layout == APP_LAYOUT_GO) /* RootOfflineError.Error() */
            snprintf(f->msg, sizeof f->msg, "the original is not cached and root %s is offline",
                     x->tier[0] ? x->tier : "working");
        else
            snprintf(f->msg, sizeof f->msg, "the original of %s is not available (not in its %s root and not on the SSD)",
                     x->name ? x->name : "the asset", x->tier[0] ? x->tier : "tier");
        snprintf(f->root, sizeof f->root, "%s", x->tier[0] ? x->tier : "working");
    } else {
        snprintf(f->code, sizeof f->code, "io_error");
        snprintf(f->msg, sizeof f->msg, "the original of %s cannot be read: %s", x->name ? x->name : "the asset",
                 strerror(-err));
    }
}

static void synthetic_size(const dv_asset *x, uint32_t *w, uint32_t *h)
{
    long long sw = x->width, sh = x->height;
    if (sw <= 0 || sh <= 0) sw = 6000, sh = 4000;
    sw = sw < 16 ? 16 : sw > 16384 ? 16384 : sw;
    sh = sh < 16 ? 16 : sh > 16384 ? 16384 : sh;
    *w = (uint32_t)sw, *h = (uint32_t)sh;
}

/* The source key of x and, for a real original, its open fd in *fd (-1 for the synthetic chart;
 * a negated errno when the original cannot be opened). The original is opened by fd and handed
 * to the core as /proc/self/fd/N: the core maps it at open, so a later rename or move by
 * storage never changes what it reads, and no path inside the root is followed twice. */
static void src_key(const dv_asset *x, int *fd, char key[96], uint32_t *sw, uint32_t *sh)
{
    *sw = *sh = 0;
    if (real_bases()) {
        *fd = original_fd(x);
        snprintf(key, 96, "sha:%s", x->file_sha);
    } else {
        *fd = -1;
        synthetic_size(x, sw, sh);
        snprintf(key, 96, "synthetic:%ux%u", *sw, *sh);
    }
}

static int open_fd_image(int fd, okp_image **img, okp_err *e)
{
    char p[64];
    snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
    return okp_open_path(M.ctx, p, img, e);
}

static char *wb_as_shot(okp_image *img)
{
    okp_buf b = OKP_BUF_INIT;
    okp_err e;
    char   *out = NULL;
    if (okp_meta_json(img, &b, &e) == OKP_OK) {
        dj *m = dj_parse((const char *)b.data, b.len, NULL);
        dj *w = dj_get(m, "wb_as_shot");
        dj *t = dj_get(w, "temp"), *n = dj_get(w, "tint");
        if (t && n && t->t == DJ_NUM && n->t == DJ_NUM) {
            ds d = {0};
            ds_puts(&d, "{\"temp\":");
            ds_putn(&d, t->raw, t->rawlen);
            ds_puts(&d, ",\"tint\":");
            ds_putn(&d, n->raw, n->rawlen);
            ds_putc(&d, '}');
            if (ds_cstr(&d)) out = d.p, d.p = NULL;
            ds_free(&d);
        }
        dj_free(m);
    }
    okp_buf_free(&b);
    return out;
}

static char *buf_str(const okp_buf *b)
{
    char *s = malloc(b->len + 1);
    if (s) {
        memcpy(s, b->data, b->len);
        s[b->len] = '\0';
    }
    return s;
}

/* Opens s (not under M.mu). */
static void src_open(dv_src *s, int fd)
{
    okp_err    e   = {0};
    okp_image *img = NULL;
    int        st  = s->real ? open_fd_image(fd, &img, &e) : okp_open_synthetic(M.ctx, s->sw, s->sh, &img, &e);
    if (fd >= 0) close(fd); /* mapped (or failed): the fd is not needed any more */
    okp_buf    b   = OKP_BUF_INIT;
    if (st == OKP_OK) st = okp_image_get_info(img, &s->info, &e);
    if (st == OKP_OK) st = okp_params_default(img, &b, &e);
    if (st == OKP_OK && !(s->defaults = buf_str(&b))) st = e.status = OKP_E_NOMEM;
    okp_buf_free(&b);
    if (st == OKP_OK) s->wb = wb_as_shot(img);
    pthread_mutex_lock(&M.mu);
    if (st == OKP_OK) {
        s->img   = img;
        s->state = 1;
    } else {
        okp_close(img);
        core_fail(&s->fail, &e, st);
        s->state = -1;
        src_unlist_locked(s); /* the next get opens it again                                  */
    }
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
}

dv_src *dv_src_get(app *a, const dv_asset *x)
{
    (void)a;
    char     key[96];
    uint32_t sw, sh;
    int      fd;
    src_key(x, &fd, key, &sw, &sh);
    pthread_mutex_lock(&M.mu);
    for (dv_src *s = M.srcs; s; s = s->next)
        if (strcmp(s->key, key) == 0) {
            s->refs++;
            pthread_mutex_unlock(&M.mu);
            if (fd >= 0) close(fd);
            return s;
        }
    dv_src *s = calloc(1, sizeof *s);
    if (!s) {
        pthread_mutex_unlock(&M.mu);
        if (fd >= 0) close(fd);
        return NULL;
    }
    snprintf(s->key, sizeof s->key, "%s", key);
    s->real = strncmp(key, "sha:", 4) == 0;
    s->sw = sw, s->sh = sh;
    s->refs = 1;
    if (s->real && fd < 0) {
        /* Not listed: the next get looks for the original again. */
        original_fail(&s->fail, x, fd);
        s->state = -1;
        pthread_mutex_unlock(&M.mu);
        return s;
    }
    s->listed = 1;
    s->next   = M.srcs;
    M.srcs    = s;
    pthread_mutex_unlock(&M.mu);
    src_open(s, fd);
    return s;
}

int dv_src_wait(dv_src *s, dv_fail *f)
{
    pthread_mutex_lock(&M.mu);
    while (s->state == 0) wait_slice(0.1);
    int rc = s->state == 1 ? 0 : -1;
    if (rc && f) *f = s->fail;
    pthread_mutex_unlock(&M.mu);
    return rc;
}

char *dv_image_defaults(app *a, const dv_asset *x)
{
    (void)a;
    okp_buf b   = OKP_BUF_INIT;
    okp_err e;
    char   *out = NULL;
    if (!x->reason[0]) {
        char     key[96];
        uint32_t sw, sh;
        int      fd;
        src_key(x, &fd, key, &sw, &sh);
        pthread_mutex_lock(&M.mu);
        for (dv_src *s = M.srcs; s; s = s->next)
            if (s->state == 1 && strcmp(s->key, key) == 0) {
                out = strdup(s->defaults);
                break;
            }
        pthread_mutex_unlock(&M.mu);
        if (out) {
            if (fd >= 0) close(fd);
            return out;
        }
        /* Not open: ask the core about the original (an original that cannot be opened has no
         * camera crop to lose: generic defaults). */
        okp_image *img = NULL;
        int st = OKP_E_IO;
        if (strncmp(key, "sha:", 4) != 0) st = okp_open_synthetic(M.ctx, sw, sh, &img, &e);
        else if (fd >= 0) st = open_fd_image(fd, &img, &e);
        if (fd >= 0) close(fd);
        if (st == OKP_OK && okp_params_default(img, &b, &e) == OKP_OK) out = buf_str(&b);
        okp_close(img);
        if (out) {
            okp_buf_free(&b);
            return out;
        }
    }
    if (okp_params_default(NULL, &b, &e) == OKP_OK) out = buf_str(&b);
    okp_buf_free(&b);
    return out;
}

/* ---- bases ------------------------------------------------------------------------------ */

static long long base_bytes(const dv_src *s, int scale, uint32_t lens)
{
    uint32_t w = s->info.width / (uint32_t)scale, h = s->info.height / (uint32_t)scale;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (scale == 1 && s->real) {
        if (lens == OKP_BASE_CAMERA_JPEG)
            return (long long)s->info.width * s->info.height * 3 + base_bytes(s, 8, 0);
        return TILE_CACHE;
    }
    long long stride = ((long long)w * 3 + 15) & ~15LL;
    return stride * h * 4 + 4096;
}

static void base_unlist_locked(dv_base *b)
{
    if (!b->listed) return;
    for (dv_base **pp = &M.bases; *pp; pp = &(*pp)->next)
        if (*pp == b) {
            *pp = b->next;
            break;
        }
    b->listed = 0;
    M.used -= b->bytes;
    pthread_cond_broadcast(&M.cv);
}

static void base_free_locked(dv_base *b)
{
    okp_base_free(b->base);
    pthread_mutex_destroy(&b->rmu);
    src_unref_locked(b->src);
    free(b);
}

static void base_unref_locked(dv_base *b)
{
    if (!b || --b->refs > 0) return;
    if (b->listed && b->state == 1) {
        b->last = dv_mono(); /* stays cached until evicted or idle                            */
        return;
    }
    base_unlist_locked(b);
    base_free_locked(b);
}

static void base_release(dv_base *b)
{
    if (!b) return;
    pthread_mutex_lock(&M.mu);
    base_unref_locked(b);
    pthread_mutex_unlock(&M.mu);
}

/* Evicts unused ready bases, least recently used first, until need fits. M.mu held. */
static int make_room_locked(long long need)
{
    while (M.used + need > M.cap) {
        dv_base *lru = NULL;
        for (dv_base *b = M.bases; b; b = b->next)
            if (b->refs == 0 && b->state == 1 && (!lru || b->last < lru->last)) lru = b;
        if (!lru) return -1;
        base_unlist_locked(lru);
        base_free_locked(lru);
    }
    return 0;
}

static void *builder(void *arg)
{
    dv_base *b = arg;
    okp_err  e = {0};
    okp_base *out = NULL;
    dv_slot_acquire(NULL, NULL);
    int st = okp_base_build(b->src->img, b->scale, b->lens, NULL, &out, &e);
    dv_slot_release();
    pthread_mutex_lock(&M.mu);
    if (st == OKP_OK) {
        b->base  = out;
        b->state = 1;
        b->last  = dv_mono();
    } else {
        core_fail(&b->fail, &e, st);
        b->state = -1;
        base_unlist_locked(b);
    }
    pthread_cond_broadcast(&M.cv);
    base_unref_locked(b); /* the builder's reference                                           */
    pthread_mutex_unlock(&M.mu);
    return NULL;
}

enum { BG_OK, BG_FULL, BG_FAIL, BG_CANCEL };

/* A referenced ready base of src at (scale, lens), building it when needed. cancelled is
 * called with M.mu held. */
static int base_get(dv_src *src, int scale, uint32_t lens, int (*cancelled)(void *), void *arg,
                    dv_base **out, dv_fail *f)
{
    *out = NULL;
    pthread_mutex_lock(&M.mu);
    dv_base *b = NULL;
    for (dv_base *c = M.bases; c; c = c->next)
        if (c->src == src && c->scale == scale && c->lens == lens) {
            b = c;
            break;
        }
    if (b) {
        b->refs++;
    } else {
        long long need = base_bytes(src, scale, lens);
        if (make_room_locked(need) < 0) {
            pthread_mutex_unlock(&M.mu);
            return BG_FULL;
        }
        b = calloc(1, sizeof *b);
        if (!b) {
            pthread_mutex_unlock(&M.mu);
            set_fail(f, 503, "unavailable", "out of memory");
            return BG_FAIL;
        }
        pthread_mutex_init(&b->rmu, NULL);
        b->src = src;
        src->refs++;
        b->scale = scale, b->lens = lens, b->bytes = need;
        b->refs   = 2; /* the caller and the builder                                         */
        b->listed = 1;
        b->next   = M.bases;
        M.bases   = b;
        M.used += need;
        pthread_t      t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, builder, b) != 0) {
            set_fail(&b->fail, 503, "unavailable", "cannot start a build thread");
            b->state = -1;
            base_unlist_locked(b);
            b->refs--;
        }
        pthread_attr_destroy(&at);
    }
    while (b->state == 0) {
        if (cancelled && cancelled(arg)) {
            base_unref_locked(b);
            pthread_mutex_unlock(&M.mu);
            return BG_CANCEL;
        }
        wait_slice(0.1);
    }
    if (b->state < 0) {
        *f = b->fail;
        base_unref_locked(b);
        pthread_mutex_unlock(&M.mu);
        return BG_FAIL;
    }
    b->last = dv_mono();
    pthread_mutex_unlock(&M.mu);
    *out = b;
    return BG_OK;
}

static int preview_scale(const okp_image_info *in)
{
    uint32_t lng = in->width > in->height ? in->width : in->height;
    for (int s = 8; s >= 2; s /= 2)
        if (lng / (uint32_t)s >= PREVIEW_EDGE) return s;
    return 1;
}

/* The preview scale, coarser while one base is more than a session's share of the cache. */
static int first_preview_scale(const dv_src *s)
{
    int first = preview_scale(&s->info);
    while (first < 8 && base_bytes(s, first, 0) > M.cap / MAX_SESSIONS) first *= 2;
    return first;
}

static uint32_t lens_of(const char *json)
{
    okp_err     e;
    okp_params *p = json ? dv_params_parse(json, strlen(json), &e) : NULL;
    if (!p) {
        p = malloc(sizeof *p);
        if (!p) return OKP_LENS_ALL;
        okp_params_init(p);
    }
    uint32_t l = okp_params_lens_flags(p);
    free(p);
    return l;
}

void dv_developed_size(uint32_t w, uint32_t h, uint32_t orientation, const okp_params *p, int no_crop,
                       uint32_t *dw, uint32_t *dh)
{
    double uw = w, uh = h;
    if (orientation >= 5) uw = h, uh = w;
    double cw = no_crop ? uw : p->crop_w * uw, ch = no_crop ? uh : p->crop_h * uh;
    double fw = cw + 0.5 < 1 ? 1 : (double)(long long)(cw + 0.5);
    double fh = ch + 0.5 < 1 ? 1 : (double)(long long)(ch + 0.5);
    if (p->rotate == 90 || p->rotate == 270) {
        double t = fw;
        fw = fh, fh = t;
    }
    *dw = (uint32_t)fw, *dh = (uint32_t)fh;
}

/* ---- sessions --------------------------------------------------------------------------- */

static void sess_free(dv_sess *s)
{
    dv_asset_free(&s->x);
    free(s->init_params);
    free(s);
}

static void sess_unref_locked(dv_sess *s)
{
    if (--s->refs == 0) sess_free(s);
}

static void sess_unref(dv_sess *s)
{
    pthread_mutex_lock(&M.mu);
    sess_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
}

static void flight_gone_locked(dv_flight *f)
{
    if (!f) return;
    f->gone = 1;
    okp_cancel_request(f->cancel);
}

/* Closes s: its requests answer session_gone; its source and preview base are released (the
 * base stays cached until evicted). M.mu held. */
static void sess_close_locked(dv_sess *s)
{
    if (s->closed) return;
    s->closed = 1;
    for (dv_sess **pp = &M.sess; *pp; pp = &(*pp)->next)
        if (*pp == s) {
            *pp = s->next;
            M.nsess--;
            break;
        }
    flight_gone_locked(s->render.cur);
    flight_gone_locked(s->hist.cur);
    base_unref_locked(s->preview);
    src_unref_locked(s->src);
    s->preview = NULL;
    s->src     = NULL;
    pthread_cond_broadcast(&M.cv);
    sess_unref_locked(s); /* the table's reference                                           */
}

void dv_sweep(void)
{
    if (!M.init) return;
    pthread_mutex_lock(&M.mu);
    double now = dv_mono();
    for (dv_sess *s = M.sess, *n; s; s = n) {
        n = s->next;
        if (now - s->last >= SESSION_IDLE) sess_close_locked(s);
    }
    for (dv_base *b = M.bases, *n; b; b = n) {
        n = b->next;
        if (b->refs == 0 && b->state == 1 && now - b->last >= BASE_IDLE) {
            base_unlist_locked(b);
            base_free_locked(b);
        }
    }
    pthread_mutex_unlock(&M.mu);
}

/* app.h "Live catalog maintenance": another catalog was installed. Every session is closed (its
 * asset row and edit revision were the old catalog's; the client opens it again), as an idle
 * session is. Sources and bases are keyed by the original's content and stay. */
void develop_catalog_replaced(app *a)
{
    (void)a;
    if (!M.init) return;
    pthread_mutex_lock(&M.mu);
    for (dv_sess *s = M.sess, *n; s; s = n) {
        n = s->next;
        sess_close_locked(s);
    }
    pthread_mutex_unlock(&M.mu);
}

static int sess_closed(void *arg)
{
    return ((dv_sess *)arg)->closed;
}

static void sess_fail(dv_sess *s, const dv_fail *f)
{
    pthread_mutex_lock(&M.mu);
    int pub = !s->closed;
    if (pub) {
        s->state = ST_FAILED;
        s->fail  = *f;
        pthread_cond_broadcast(&M.cv);
    }
    pthread_mutex_unlock(&M.mu);
    /* session.go fail: a `develop` event, after the lock, unless the session was closed */
    if (pub) wire_ev_develop(s->id, "failed", f->msg, 0);
}

/* Opens the original and builds the preview base (session.go warm). Holds a session ref. */
static void *warm(void *arg)
{
    dv_sess *s   = arg;
    dv_src  *src = dv_src_get(M.a, &s->x);
    dv_fail  f;
    if (!src) {
        set_fail(&f, 503, "unavailable", "out of memory");
        sess_fail(s, &f);
        goto out;
    }
    pthread_mutex_lock(&M.mu);
    if (s->closed) {
        pthread_mutex_unlock(&M.mu);
        goto out;
    }
    s->src = src;
    src->refs++; /* the session's reference                                                 */
    pthread_mutex_unlock(&M.mu);
    if (dv_src_wait(src, &f) < 0) {
        sess_fail(s, &f);
        goto out;
    }
    pthread_mutex_lock(&M.mu);
    int decoding = !s->closed && s->state == ST_FETCHING;
    if (decoding) s->state = ST_DECODING;
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
    /* session.go setState: sessions open from the original here, so full_res is true */
    if (decoding) wire_ev_develop(s->id, "decoding", NULL, 1);
    uint32_t lens  = lens_of(s->init_params ? s->init_params : src->defaults);
    int      first = first_preview_scale(src);
    dv_base *be    = NULL;
    for (;;) {
        for (int sc = first; sc <= 8 && !be; sc *= 2) {
            int r = base_get(src, sc, lens, sess_closed, s, &be, &f);
            if (r == BG_FAIL) {
                sess_fail(s, &f);
                goto out;
            }
            if (r == BG_CANCEL) goto out;
        }
        if (be) break;
        /* Not even scale 8 fits: wait for sessions to close and renders to end. */
        pthread_mutex_lock(&M.mu);
        int closed = s->closed;
        if (!closed) wait_slice(1.0);
        pthread_mutex_unlock(&M.mu);
        if (closed) goto out;
    }
    pthread_mutex_lock(&M.mu);
    int ready = !s->closed;
    if (!ready) {
        base_unref_locked(be);
    } else {
        s->preview = be;
        s->state   = ST_READY;
        pthread_cond_broadcast(&M.cv);
    }
    pthread_mutex_unlock(&M.mu);
    if (ready) wire_ev_develop(s->id, "ready", NULL, 1); /* session.go finishWarm */
out:
    dv_src_release(src);
    sess_unref(s);
    return NULL;
}

static int spawn(void *(*fn)(void *), void *arg)
{
    pthread_t      t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &at, fn, arg);
    pthread_attr_destroy(&at);
    return rc;
}

static int new_id(char out[24])
{
    unsigned char b[8];
    if (getrandom(b, sizeof b, 0) != (ssize_t)sizeof b) return -1;
    snprintf(out, 24, "s_%02x%02x%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    return 0;
}

static int copy_asset(dv_asset *dst, const dv_asset *x)
{
    *dst                 = *x;
    dst->name            = strdup(x->name);
    dst->file_name       = strdup(x->file_name);
    dst->stored_path     = strdup(x->stored_path ? x->stored_path : "");
    dst->captured_at     = strdup(x->captured_at);
    dst->imported_at     = strdup(x->imported_at);
    dst->edit_json       = NULL;
    dst->edit_updated_at = NULL;
    if (!dst->name || !dst->file_name || !dst->stored_path || !dst->captured_at || !dst->imported_at) {
        dv_asset_free(dst);
        return -1;
    }
    return 0;
}

/* Returns a referenced session for the asset, opening one (and starting its warm thread). */
static dv_sess *sess_open(const dv_asset *x, const char *params)
{
    pthread_mutex_lock(&M.mu);
    for (dv_sess *s = M.sess; s; s = s->next)
        if (s->x.id == x->id) {
            if (s->state != ST_FAILED) {
                s->last = dv_mono();
                s->refs++;
                pthread_mutex_unlock(&M.mu);
                return s;
            }
            sess_close_locked(s); /* opening again retries a failed session                    */
            break;
        }
    dv_sess *s = calloc(1, sizeof *s);
    if (!s || new_id(s->id) < 0 || copy_asset(&s->x, x) < 0 ||
        (params && !(s->init_params = strdup(params)))) {
        if (s) sess_free(s);
        pthread_mutex_unlock(&M.mu);
        return NULL;
    }
    s->state = ST_FETCHING;
    s->last  = dv_mono();
    s->refs  = 3; /* the table, the warm thread, the caller                                  */
    s->next  = M.sess;
    M.sess   = s;
    M.nsess++;
    while (M.nsess > MAX_SESSIONS) {
        dv_sess *lru = NULL;
        for (dv_sess *o = M.sess; o; o = o->next)
            if (o != s && (!lru || o->last < lru->last)) lru = o;
        if (!lru) break;
        sess_close_locked(lru);
    }
    pthread_mutex_unlock(&M.mu);
    wire_ev_develop(s->id, "fetching", NULL, 1); /* session.go open, before warm starts */
    if (spawn(warm, s) != 0) {
        dv_fail f;
        set_fail(&f, 503, "unavailable", "cannot start a thread");
        sess_fail(s, &f);
        sess_unref(s);
    }
    return s;
}

/* The open session with this id, referenced and touched, or NULL. */
static dv_sess *sess_lookup(const char *sid)
{
    pthread_mutex_lock(&M.mu);
    dv_sess *s = M.sess;
    for (; s; s = s->next)
        if (strcmp(s->id, sid) == 0) break;
    if (s) {
        s->refs++;
        s->last = dv_mono();
    }
    pthread_mutex_unlock(&M.mu);
    return s;
}

int dv_close(const char *sid)
{
    pthread_mutex_lock(&M.mu);
    for (dv_sess *s = M.sess; s; s = s->next)
        if (strcmp(s->id, sid) == 0) {
            sess_close_locked(s);
            break;
        }
    pthread_mutex_unlock(&M.mu);
    return 0;
}

/* ---- open ------------------------------------------------------------------------------- */

static int send_fail(ok_response *res, const dv_fail *f)
{
    if (f->root[0]) {
        ds d = {0};
        ds_puts(&d, ",\"root\":");
        ds_jstrz(&d, f->root);
        int rc = dv_error(res, f->status, f->code, f->msg, ds_cstr(&d));
        ds_free(&d);
        return rc;
    }
    return dv_error(res, f->status, f->code, f->msg, NULL);
}

static void size_obj(ds *d, const char *name, uint32_t w, uint32_t h)
{
    ds_printf(d, ",\"%s\":{\"width\":%u,\"height\":%u}", name, w, h);
}

int dv_open(app *a, const ok_request *req, ok_response *res, const dv_asset *x, const dv_edit *e)
{
    (void)a;
    /* openJSON's member order: session first, then id, sha, edit_rev, params, ... */
    ds d = {0}, head = {0};
    ds_printf(&head, ",\"id\":%lld,\"sha\":\"%s\",\"edit_rev\":%lld,\"params\":", x->id, x->sha, e->edit_rev);
    ds_puts(&head, e->params ? e->params : "null");
    if (!ds_cstr(&head)) {
        ds_free(&head);
        return dv_internal(res);
    }
    if (x->reason[0]) {
        ds_puts(&d, "{\"session\":null");
        ds_puts(&d, head.p);
        ds_free(&head);
        ds_puts(&d, ",\"defaults\":null,\"size\":null,\"full\":null,\"base\":null,"
                    "\"capabilities\":{\"develop\":false,\"reason\":");
        ds_jstrz(&d, x->reason);
        ds_puts(&d, ",\"lens\":null,\"wb_as_shot\":null,\"full_res\":false}}");
        return dv_send(req, res, 200, &d);
    }
    dv_sess *s = sess_open(x, e->params);
    if (!s) {
        ds_free(&head);
        return dv_error(res, 503, "unavailable", "cannot open a Develop session", NULL);
    }
    double t0 = dv_mono();
    pthread_mutex_lock(&M.mu);
    while (s->state == ST_FETCHING && !s->closed && dv_mono() - t0 < OPEN_WAIT) wait_slice(0.02);
    int      state = s->state;
    dv_fail  fail  = s->fail;
    dv_src  *src   = s->src && s->src->state == 1 ? s->src : NULL;
    int      pscale = s->preview ? s->preview->scale : 0;
    if (src) src->refs++;
    pthread_mutex_unlock(&M.mu);
    if (state == ST_FAILED && strcmp(fail.code, "root_offline") == 0) {
        dv_close(s->id);
        sess_unref(s);
        dv_src_release(src);
        ds_free(&head);
        return send_fail(res, &fail);
    }
    ds_puts(&d, "{\"session\":");
    ds_jstrz(&d, s->id);
    ds_puts(&d, head.p);
    ds_free(&head);
    okp_image_info info;
    char          *defaults = NULL;
    int            full_res = (okp_capabilities() & OKP_CAP_BASE) != 0;
    ds             caps     = {0};
    if (src) {
        info     = src->info;
        defaults = strdup(src->defaults);
        full_res = full_res || (info.flags & OKP_IMG_SYNTHETIC);
        ds_printf(&caps, ",\"lens\":{\"distortion\":%s,\"vignette\":%s,\"ca\":%s},\"wb_as_shot\":%s",
                  info.flags & OKP_IMG_LENS_DISTORTION ? "true" : "false",
                  info.flags & OKP_IMG_LENS_VIGNETTE ? "true" : "false",
                  info.flags & OKP_IMG_LENS_CA ? "true" : "false", src->wb ? src->wb : "null");
    } else {
        /* Still fetching: what the catalog knows, and the generic defaults. */
        memset(&info, 0, sizeof info);
        info.width       = x->width > 0 ? (uint32_t)x->width : 0;
        info.height      = x->height > 0 ? (uint32_t)x->height : 0;
        info.orientation = x->orientation > 1 ? (uint32_t)x->orientation : 1;
        okp_buf b        = OKP_BUF_INIT;
        okp_err er;
        if (okp_params_default(NULL, &b, &er) == OKP_OK) defaults = buf_str(&b);
        okp_buf_free(&b);
        ds_puts(&caps, ",\"lens\":{\"distortion\":false,\"vignette\":false,\"ca\":false},\"wb_as_shot\":null");
    }
    dv_src_release(src);
    ds_puts(&d, ",\"defaults\":");
    ds_puts(&d, defaults ? defaults : "null");
    okp_err     er;
    okp_params *p = e->params ? dv_params_parse(e->params, strlen(e->params), &er) : NULL;
    if (!p && defaults) p = dv_params_parse(defaults, strlen(defaults), &er);
    if (!p && (p = malloc(sizeof *p))) okp_params_init(p);
    if (p && info.width > 0 && info.height > 0) {
        uint32_t sw, sh, fw, fh;
        dv_developed_size(info.width, info.height, info.orientation, p, 0, &sw, &sh);
        dv_developed_size(info.width, info.height, info.orientation, p, 1, &fw, &fh);
        size_obj(&d, "size", sw, sh);
        size_obj(&d, "full", fw, fh);
        int      scale = pscale ? pscale : preview_scale(&info);
        uint32_t bw = info.width / (uint32_t)scale, bh = info.height / (uint32_t)scale;
        if (bw < 1) bw = 1;
        if (bh < 1) bh = 1;
        if (info.orientation >= 5) {
            uint32_t t = bw;
            bw = bh, bh = t;
        }
        ds_printf(&d, ",\"base\":{\"scale\":%d,\"width\":%u,\"height\":%u,\"state\":\"%s\"}", scale, bw, bh,
                  state_name[state]);
    } else {
        ds_puts(&d, ",\"size\":null,\"full\":null,\"base\":null");
    }
    free(p);
    free(defaults);
    ds_puts(&d, ",\"capabilities\":{\"develop\":true,\"reason\":null");
    if (ds_cstr(&caps)) ds_puts(&d, caps.p);
    else d.oom = 1;
    ds_printf(&d, ",\"full_res\":%s}}", full_res ? "true" : "false");
    ds_free(&caps);
    sess_unref(s);
    return dv_send(req, res, 200, &d);
}

/* ---- latest wins ------------------------------------------------------------------------ */

/* Registers request seq: NULL when a higher seq was seen (409 superseded); otherwise the
 * flight, which a newer request or the session closing cancels. */
static dv_flight *latest_begin(dv_sess *s, dv_latest *l, long long seq, int *superseded)
{
    dv_flight *f = calloc(1, sizeof *f);
    if (f && !(f->cancel = okp_cancel_new())) {
        free(f);
        f = NULL;
    }
    *superseded = 0;
    if (!f) return NULL;
    pthread_mutex_lock(&M.mu);
    if (s->closed) {
        f->gone = 1;
    } else if (l->seen && seq < l->highest) {
        *superseded = 1;
    } else {
        l->seen    = 1;
        l->highest = seq;
        if (l->cur) {
            l->cur->superseded = 1;
            okp_cancel_request(l->cur->cancel);
            pthread_cond_broadcast(&M.cv);
        }
        l->cur = f;
    }
    pthread_mutex_unlock(&M.mu);
    if (*superseded) {
        okp_cancel_free(f->cancel);
        free(f);
        return NULL;
    }
    return f;
}

static void latest_end(dv_latest *l, dv_flight *f)
{
    if (!f) return;
    pthread_mutex_lock(&M.mu);
    if (l && l->cur == f) l->cur = NULL;
    pthread_mutex_unlock(&M.mu);
    okp_cancel_free(f->cancel);
    free(f);
}

static int flight_cancelled(void *arg)
{
    dv_flight *f = arg;
    return f->superseded || f->gone;
}

/* The answer of a request that ended through its flight (errors.go requestEnded). */
static int flight_error(ok_response *res, const dv_flight *f)
{
    if (f->superseded) return dv_error(res, 409, "superseded", "a newer request replaced this one", NULL);
    if (f->gone) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    return dv_error(res, 503, "unavailable", "the request was cancelled", NULL);
}

/* Waits for the session's preview base (up to 30 s) and returns referenced src and preview. */
static int acquire_ready(ok_response *res, dv_sess *s, dv_flight *f, dv_src **src, dv_base **prev)
{
    double t0 = dv_mono();
    pthread_mutex_lock(&M.mu);
    while ((s->state == ST_FETCHING || s->state == ST_DECODING) && !s->closed && !flight_cancelled(f) &&
           dv_mono() - t0 < READY_TIMEOUT)
        wait_slice(0.1);
    if (s->closed) f->gone = 1;
    int     cancelled = flight_cancelled(f), state = s->state;
    dv_fail fail      = s->fail;
    if (!cancelled && state == ST_READY) {
        *src  = s->src;
        *prev = s->preview;
        (*src)->refs++;
        (*prev)->refs++;
    }
    pthread_mutex_unlock(&M.mu);
    if (cancelled) return flight_error(res, f);
    if (state == ST_FAILED) return send_fail(res, &fail);
    if (state != ST_READY)
        return dv_error(res, 503, "not_ready", "the photo is still being fetched or decoded", NULL);
    return 1;
}

/* params of a request, or the stored edit, or the image defaults. NULL after answering. */
static okp_params *request_params(app *a, ok_response *res, dv_sess *s, dv_src *src, const char *json,
                                  size_t len)
{
    okp_err e;
    if (json) {
        okp_params *p = dv_params_parse(json, len, &e);
        if (!p) e.status == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
        return p;
    }
    dv_edit ed;
    pthread_mutex_lock(&a->mu);
    int rc = dv_db_get_edit_locked(a, s->x.id, &ed);
    pthread_mutex_unlock(&a->mu);
    if (rc == 1) {
        long long id = s->x.id;
        dv_not_found_ids(res, &id, 1);
        return NULL;
    }
    if (rc < 0) {
        dv_internal(res);
        return NULL;
    }
    const char *doc = ed.params ? ed.params : src->defaults;
    okp_params *p   = dv_params_parse(doc, strlen(doc), &e);
    dv_edit_free(&ed);
    if (!p) e.status == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
    return p;
}

/* A referenced base at scale or coarser (render.go baseAt). */
static int base_at(dv_src *src, dv_base *prev, int scale, uint32_t lens, dv_flight *f, dv_base **out, dv_fail *fail)
{
    int r = BG_FULL;
    for (int sc = scale; sc <= 8; sc *= 2) {
        if (sc == prev->scale && lens == prev->lens) {
            pthread_mutex_lock(&M.mu);
            prev->refs++;
            pthread_mutex_unlock(&M.mu);
            *out = prev;
            return BG_OK;
        }
        r = base_get(src, sc, lens, flight_cancelled, f, out, fail);
        if (r != BG_FULL) return r;
    }
    set_fail(fail, 503, "unavailable", "not enough memory for this photo's base image; close other photos and retry");
    return BG_FAIL;
}

/* The answer to a failed core call (errors.go runError). */
static int run_error(ok_response *res, dv_flight *f, int st, const okp_err *e)
{
    pthread_mutex_lock(&M.mu);
    int cancelled = flight_cancelled(f);
    pthread_mutex_unlock(&M.mu);
    if (cancelled || st == OKP_E_CANCELLED) return flight_error(res, f);
    const char *msg = e->msg[0] ? e->msg : okp_status_name(st);
    switch (st) {
    case OKP_E_PARAMS: return dv_bad_params(res, e);
    case OKP_E_NOMEM:
    case OKP_E_LIMIT: return dv_error(res, 503, "unavailable", msg, NULL);
    case OKP_E_INVALID: {
        ds d = {0};
        ds_puts(&d, ",\"param\":\"view\"");
        int rc = dv_error(res, 400, "bad_request", msg, ds_cstr(&d));
        ds_free(&d);
        return rc;
    }
    }
    return dv_error(res, 422, "decode_failed", msg, NULL);
}

static int base_error(ok_response *res, dv_flight *f, int r, const dv_fail *fail)
{
    if (r == BG_CANCEL) return flight_error(res, f);
    return send_fail(res, fail);
}

/* ---- render ----------------------------------------------------------------------------- */

typedef struct jbuf {
    uint8_t *p;
    size_t   n, cap;
} jbuf;

static int jbuf_write(void *user, const uint8_t *data, size_t len)
{
    jbuf *b = user;
    if (b->n + len > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1 << 16;
        while (nc < b->n + len) nc *= 2;
        uint8_t *p = realloc(b->p, nc);
        if (!p) return 1;
        b->p   = p;
        b->cap = nc;
    }
    memcpy(b->p + b->n, data, len);
    b->n += len;
    return 0;
}

/* Sends a binary body: in memory when the host takes it, else through a temporary file in
 * a->temp_dir (ROOT/temp; ok_res_file), which is how frames over the host's in-memory limit go out. */
static int send_bytes(const ok_request *req, ok_response *res, const char *mime, const void *data, size_t n)
{
    if (ok_res_bytes(res, 200, mime, data, n) == 0) return 0;
    if (!M.a || !M.a->temp_dir) return -1;
    int fd = open(M.a->temp_dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    /* Go layout: the temp directory may not exist yet (okphotosd makes CACHE/tmp on demand); an
     * unnamed file in CACHE itself leaves nothing behind either. */
    if (fd < 0 && M.a->layout == APP_LAYOUT_GO && M.a->cache_dir)
        fd = open(M.a->cache_dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    const uint8_t *p = data;
    size_t         left = n;
    while (left) {
        ssize_t w = write(fd, p, left);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            close(fd);
            return -1;
        }
        p += w;
        left -= (size_t)w;
    }
    int rc = lseek(fd, 0, SEEK_SET) == 0 ? ok_res_file(res, req, fd, mime) : -1;
    close(fd);
    return rc;
}

static void header(ok_response *res, const char *name, long long v)
{
    char b[32];
    snprintf(b, sizeof b, "%lld", v);
    ok_res_header(res, name, b);
}

int dv_render(app *a, const ok_request *req, ok_response *res, const char *sid, long long seq,
              const char *params_json, size_t params_len, const dv_view *v, int jpeg, int quality)
{
    dv_sess *s = sess_lookup(sid);
    if (!s) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    int        superseded, rc = 0;
    dv_flight *f = latest_begin(s, &s->render, seq, &superseded);
    dv_src    *src  = NULL;
    dv_base   *prev = NULL, *be = NULL;
    okp_params *p   = NULL;
    uint8_t   *px   = NULL;
    jbuf       jb   = {0};
    if (!f) {
        rc = superseded ? dv_error(res, 409, "superseded", "a newer request replaced this one", NULL)
                        : dv_internal(res);
        goto out;
    }
    if (f->gone) {
        rc = flight_error(res, f);
        goto out;
    }
    if (acquire_ready(res, s, f, &src, &prev) != 1) goto out;
    if (!(p = request_params(a, res, s, src, params_json, params_len))) goto out;
    /* The coarsest base that still covers the view's pixel density (render.go pickBase). */
    uint32_t dw, dh;
    dv_developed_size(src->info.width, src->info.height, src->info.orientation, p, v->no_crop, &dw, &dh);
    int want = prev->scale;
    for (int sc = prev->scale; sc >= 1; sc /= 2) {
        want = sc;
        if (v->w * dw / sc >= v->out_w && v->h * dh / sc >= v->out_h) break;
    }
    dv_fail fail;
    int     r = base_at(src, prev, want, okp_params_lens_flags(p), f, &be, &fail);
    if (r != BG_OK) {
        rc = base_error(res, f, r, &fail);
        goto out;
    }
    if (dv_slot_acquire(flight_cancelled, f) < 0) {
        rc = flight_error(res, f);
        goto out;
    }
    size_t   stride = (size_t)v->out_w * 4, n = stride * v->out_h;
    okp_err  e      = {0};
    int      st     = OKP_E_NOMEM;
    okp_view view   = {v->x, v->y, v->w, v->h, v->out_w, v->out_h, v->no_crop ? OKP_VIEW_NO_CROP : 0, OKP_CS_SRGB};
    if ((px = okp_pixels_alloc(n))) {
        pthread_mutex_lock(&be->rmu);
        st = okp_render(be->base, p, &view, OKP_PIX_RGBA8, px, stride, f->cancel, &e);
        pthread_mutex_unlock(&be->rmu);
        if (st == OKP_OK && jpeg) {
            okp_pixels    pix = {px, v->out_w, v->out_h, stride, OKP_PIX_RGBA8, OKP_CS_SRGB};
            okp_jpeg_opts jo  = {0};
            jo.quality        = quality;
            jo.cancel         = f->cancel;
            st                = okp_jpeg_encode(&pix, &jo, jbuf_write, &jb, &e);
        }
    }
    dv_slot_release();
    pthread_mutex_lock(&M.mu);
    if (s->closed) f->gone = 1;
    int cancelled = flight_cancelled(f);
    pthread_mutex_unlock(&M.mu);
    if (st == OKP_OK && cancelled) st = OKP_E_CANCELLED; /* finished, but a newer one arrived */
    if (st != OKP_OK) {
        rc = run_error(res, f, st, &e);
        goto out;
    }
    if (send_bytes(req, res, jpeg ? "image/jpeg" : "application/octet-stream", jpeg ? (void *)jb.p : (void *)px,
                   jpeg ? jb.n : n) != 0) {
        rc = dv_internal(res);
        goto out;
    }
    /* The four headers the UI reads (static/api.js, modules/develop.js) first, then
     * X-OKPhotos-Seq (render.go), which only repeats the request's seq: an SDK with
     * OK_MAX_RES_HEADERS 4 (OkCore 0.3) refuses the fifth line (ENOSPC) and the response goes
     * without it; a newer SDK with room sends all five, as the Go daemon does. */
    header(res, "X-OKPhotos-Width", v->out_w);
    header(res, "X-OKPhotos-Height", v->out_h);
    ok_res_header(res, "X-OKPhotos-Format", jpeg ? "jpeg" : "rgba8");
    header(res, "X-OKPhotos-Scale", be->scale);
    header(res, "X-OKPhotos-Seq", seq);
out:
    okp_pixels_free(px);
    free(jb.p);
    free(p);
    latest_end(&s->render, f);
    base_release(be);
    base_release(prev);
    dv_src_release(src);
    sess_unref(s);
    return rc;
}

int dv_histogram(app *a, const ok_request *req, ok_response *res, const char *sid, long long seq,
                 const char *params_json, size_t params_len)
{
    dv_sess *s = sess_lookup(sid);
    if (!s) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    int         superseded, rc = 0;
    dv_flight  *f   = latest_begin(s, &s->hist, seq, &superseded);
    dv_src     *src = NULL;
    dv_base    *prev = NULL, *be = NULL;
    okp_params *p    = NULL;
    uint32_t  (*hist)[256] = NULL;
    if (!f) {
        rc = superseded ? dv_error(res, 409, "superseded", "a newer request replaced this one", NULL)
                        : dv_internal(res);
        goto out;
    }
    if (f->gone) {
        rc = flight_error(res, f);
        goto out;
    }
    if (acquire_ready(res, s, f, &src, &prev) != 1) goto out;
    if (!(p = request_params(a, res, s, src, params_json, params_len))) goto out;
    dv_fail fail;
    int     r = base_at(src, prev, prev->scale, okp_params_lens_flags(p), f, &be, &fail);
    if (r != BG_OK) {
        rc = base_error(res, f, r, &fail);
        goto out;
    }
    if (dv_slot_acquire(flight_cancelled, f) < 0) {
        rc = flight_error(res, f);
        goto out;
    }
    okp_err e  = {0};
    int     st = OKP_E_NOMEM;
    if ((hist = calloc(4, sizeof *hist))) {
        pthread_mutex_lock(&be->rmu);
        st = okp_histogram(be->base, p, hist, &e);
        pthread_mutex_unlock(&be->rmu);
    }
    dv_slot_release();
    pthread_mutex_lock(&M.mu);
    if (s->closed) f->gone = 1;
    int cancelled = flight_cancelled(f);
    pthread_mutex_unlock(&M.mu);
    if (st == OKP_OK && cancelled) st = OKP_E_CANCELLED;
    if (st != OKP_OK) {
        rc = run_error(res, f, st, &e);
        goto out;
    }
    unsigned long long pixels = 0;
    for (int i = 0; i < 256; i++) pixels += hist[3][i];
    /* developapi writes a map: its keys in byte order (b, bins, g, luma, pixels, r, seq). */
    ds d = {0};
    static const int chan[4] = {2, -1, 1, 3}; /* b, (bins), g, luma; hist[] is r, g, b, luma */
    for (int k = 0; k < 4; k++) {
        if (chan[k] < 0) {
            ds_puts(&d, ",\"bins\":256");
            continue;
        }
        ds_printf(&d, "%s\"%s\":[", k ? "," : "{", chan[k] == 2 ? "b" : chan[k] == 1 ? "g" : "luma");
        for (int i = 0; i < 256; i++) ds_printf(&d, i ? ",%u" : "%u", hist[chan[k]][i]);
        ds_putc(&d, ']');
    }
    ds_printf(&d, ",\"pixels\":%llu,\"r\":[", pixels);
    for (int i = 0; i < 256; i++) ds_printf(&d, i ? ",%u" : "%u", hist[0][i]);
    ds_printf(&d, "],\"seq\":%lld}", seq);
    rc = dv_send(req, res, 200, &d);
out:
    free(hist);
    free(p);
    latest_end(&s->hist, f);
    base_release(be);
    base_release(prev);
    dv_src_release(src);
    sess_unref(s);
    return rc;
}

int dv_wbpick(app *a, const ok_request *req, ok_response *res, const char *sid, const char *params_json,
              size_t params_len, double x, double y, int no_crop)
{
    dv_sess *s = sess_lookup(sid);
    if (!s) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    /* No seq: nothing supersedes a pick, but the session closing ends it. */
    dv_flight  *f   = calloc(1, sizeof *f);
    dv_src     *src = NULL;
    dv_base    *prev = NULL, *be = NULL;
    okp_params *p    = NULL;
    int         rc   = 0;
    if (!f || !(f->cancel = okp_cancel_new())) {
        rc = dv_internal(res);
        goto out;
    }
    if (acquire_ready(res, s, f, &src, &prev) != 1) goto out;
    if (!(p = request_params(a, res, s, src, params_json, params_len))) goto out;
    dv_fail fail;
    int     r = base_at(src, prev, prev->scale, okp_params_lens_flags(p), f, &be, &fail);
    if (r != BG_OK) {
        rc = base_error(res, f, r, &fail);
        goto out;
    }
    if (dv_slot_acquire(sess_closed, s) < 0) {
        f->gone = 1;
        rc      = flight_error(res, f);
        goto out;
    }
    okp_err     e  = {0};
    okp_wb_pick pk = {0};
    pthread_mutex_lock(&be->rmu);
    int st = okp_base_wb_pick(be->base, p, x, y, no_crop ? OKP_VIEW_NO_CROP : 0, &pk, &e);
    pthread_mutex_unlock(&be->rmu);
    dv_slot_release();
    pthread_mutex_lock(&M.mu);
    if (s->closed) f->gone = 1;
    pthread_mutex_unlock(&M.mu);
    if (st == OKP_OK && f->gone) st = OKP_E_CANCELLED;
    if (st != OKP_OK) {
        rc = run_error(res, f, st, &e);
        goto out;
    }
    ds d = {0};
    if (pk.status == OKP_WB_PICK_OK) {
        ds_puts(&d, "{\"wb\":{\"mode\":\"custom\",\"temp\":");
        ds_f32(&d, pk.temp);
        ds_puts(&d, ",\"tint\":");
        ds_f32(&d, pk.tint);
        ds_puts(&d, "},\"reason\":null}");
    } else {
        ds_printf(&d, "{\"wb\":null,\"reason\":\"%s\"}", pk.status == OKP_WB_PICK_CLIPPED ? "clipped" : "too_dark");
    }
    rc = dv_send(req, res, 200, &d);
out:
    free(p);
    latest_end(NULL, f);
    base_release(be);
    base_release(prev);
    dv_src_release(src);
    sess_unref(s);
    return rc;
}

/* ---- prefetch --------------------------------------------------------------------------- */

static double prefetch_deadline;

static int prefetch_expired(void *arg)
{
    (void)arg;
    return dv_mono() > prefetch_deadline;
}

/* Best-effort warmup of the preview bases of up to three assets (prefetch.go): serialised,
 * at most one more waiting, skipped when every worker is busy, never a session. */
int dv_prefetch(app *a, const long long *ids, size_t n)
{
    pthread_mutex_lock(&M.mu);
    if (M.prefetch_q >= MAX_PREFETCH_Q) {
        pthread_mutex_unlock(&M.mu);
        return 0;
    }
    M.prefetch_q++;
    pthread_mutex_unlock(&M.mu);
    double start = dv_mono();
    pthread_mutex_lock(&M.prefetch_mu);
    pthread_mutex_lock(&M.mu);
    prefetch_deadline = start + READY_TIMEOUT;
    pthread_mutex_unlock(&M.mu);
    for (size_t i = 0; i < n && dv_mono() < start + READY_TIMEOUT; i++) {
        pthread_mutex_lock(&M.mu);
        int busy = M.busy >= M.slots, open = 0;
        for (dv_sess *s = M.sess; s; s = s->next)
            if (s->x.id == ids[i]) open = 1;
        pthread_mutex_unlock(&M.mu);
        if (busy) break;
        if (open) continue;
        dv_asset x;
        if (dv_db_asset(a, ids[i], &x) != 0) continue;
        if (x.reason[0] || x.trashed) {
            dv_asset_free(&x);
            continue;
        }
        dv_src *src = dv_src_get(a, &x);
        if (src && dv_src_wait(src, NULL) == 0) {
            uint32_t lens = lens_of(x.edit_json ? x.edit_json : src->defaults);
            dv_base *be   = NULL;
            dv_fail  f;
            if (base_get(src, first_preview_scale(src), lens, prefetch_expired, NULL, &be, &f) == BG_OK)
                base_release(be);
        }
        dv_src_release(src);
        dv_asset_free(&x);
    }
    pthread_mutex_unlock(&M.prefetch_mu);
    pthread_mutex_lock(&M.mu);
    M.prefetch_q--;
    pthread_mutex_unlock(&M.mu);
    return 0;
}
