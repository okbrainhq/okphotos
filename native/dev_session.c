/* dev_session.c - originals, .okpx SSD proxies, the base cache, Develop sessions, the worker
 * pool, "latest wins", and bounded preemptible background prefetch (API.md 6.2 to 6.4).
 *
 * Originals (app.h "Tier files"). With a core that decodes RAW files and builds bases, an
 * asset develops from its original: <tier root>/<stored_path>, else its SSD copy
 * cache/originals/ab/cd/<sha>.<ext> (app_open_original, no symlink followed). An original that
 * is not there is 503 root_offline, an unreadable one 503 io_error: never a stand-in image.
 * Only a stub core (no decode or base capability) develops every asset as the synthetic chart
 * at its catalog size. Nothing outside ROOT/CACHE is read.
 *
 * Sources (dv_src) are keyed purely in memory ("sha:<file_sha>", "proxy:<file_sha>", or
 * "synthetic:WxH") and deduplicated BEFORE any disk/OKDisk I/O runs. Opening an original runs
 * asynchronously on an opener thread with cooperative cancellation (md_cancel -> od_cancel),
 * so foreground opens share an in-flight prefetch download and abandoned/preempted transfers
 * abort immediately.
 *
 * Proxies (CACHE/proxies/ab/cd/<file_sha>.okpx, WP-E3, API.md 6.2). A foreground preview base
 * (scale 2/4/8) built from a real original is written asynchronously on a bounded background
 * writer thread (respecting cache.proxies_cap_bytes with LRU eviction), never for an unused
 * prefetch prediction and never delaying a render frame. Reopening an asset with a matching
 * proxy becomes ready without reading the original or contacting OKDisk; finer scales or
 * changed lens flags open the original on demand (503 root_offline if offline, with proxy
 * fallback for non-1:1 views when lens matches).
 *
 * Bases (dv_base) are keyed by (source, scale, lens flags), built once on a builder thread
 * with okp_cancel support, and bounded by M.cap (1/8 physical RAM, 512 MiB to 4 GiB) plus a
 * separate cap of MAX_HINT_BASES (3) for unpromoted prefetch hints. Hints never evict
 * foreground bases or same-batch hints; foreground allocations evict idle hints first.
 *
 * Prefetch (POST /api/develop/prefetch): non-blocking latest-wins 204. Replaces the bounded
 * background target list (1..3 asset IDs) with a new generation, cancels any stale background
 * download/build not in the new list, and returns immediately without holding an HTTP worker
 * or browser connection. A single background worker warms targets only while foreground is
 * idle; foreground opens/renders preempt speculative work (except when opening the exact asset
 * already warming, which foreground promotes and shares). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dev_internal.h"
#include "go_config.h"
#include "md_original.h"
#include "plat.h"
#include "wire_events.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SESSIONS        4
#define SESSION_IDLE        600.0 /* API.md 6.2: 10 minutes                                    */
#define BASE_IDLE           120.0
#define READY_TIMEOUT       30.0  /* API.md 6.3                                                */
#define OPEN_WAIT           0.20  /* initial open wait while ST_FETCHING                       */
#define PREVIEW_EDGE        2048
#define TILE_CACHE          (512LL << 20)
#define MAX_PREFETCH_IDS    3
#define MAX_HINT_BASES      3
#define PF_QUIET_AFTER_FG   0.15  /* pause after foreground finishes before resuming prefetch  */
#define PF_BATCH_TIMEOUT    30.0
#define PF_MAX_RETRIES      3
#define MAX_PROXY_Q         8
#define PX_WRITE_DELAY      0.20  /* delay before writing a selected proxy to SSD              */
#define PX_TMP_PREFIX       ".px-"
#define PX_TMP_TTL          900
#define DEFAULT_PROXIES_CAP 1000000000LL

enum { ST_FETCHING, ST_DECODING, ST_READY, ST_FAILED };
static const char *const state_name[] = {"fetching", "decoding", "ready", "failed"};

struct dv_src {
    dv_src        *next;
    char           key[96]; /* "sha:<hex>", "proxy:<hex>", or "synthetic:WxH"                  */
    int            real;    /* 1: file-backed original (key sha:...), 0: synthetic or proxy    */
    int            is_proxy;/* 1: opened via okp_open_proxy (.okpx)                            */
    uint32_t       sw, sh;
    int            refs, fg_refs;
    int            state;     /* 0 opening, 1 open, -1 failed                                  */
    int            listed;    /* in M.srcs                                                     */
    int            opening;   /* 1 while opener thread is running                              */
    int            abandoned; /* 1 when cancelled (no callers left or preempted)               */
    md_cancel      cancel;    /* cancels in-flight OKDisk / tier fetch immediately             */
    dv_fail        fail;
    okp_image     *img;
    okp_image_info info;
    okp_proxy_key  proxy_key;    /* valid when is_proxy == 1                                   */
    uint32_t       default_lens; /* okp_params_lens_flags(defaults) cached at open             */
    char          *defaults;     /* full JSON (okp_params_default)                             */
    char          *wb;           /* {"temp":...,"tint":...} or NULL                            */
    dv_asset       ax;           /* copied inputs for opener thread; freed when opening ends   */
};

struct dv_base {
    dv_base        *next;
    dv_src         *src;
    int             scale;
    uint32_t        lens;
    int             refs, fg_refs;
    int             state;      /* 0 building, 1 ready, -1 failed                              */
    int             listed;     /* in M.bases and accounted in M.used                          */
    int             hint;       /* 1: speculative prefetch entry not yet used by foreground    */
    int             retiring;   /* 1: cancelled while building; do not join                    */
    int             px_queued;  /* 1: proxy write already queued or done                       */
    okp_cancel     *cancel;     /* non-NULL while builder thread is running                    */
    dv_fail         fail;
    okp_base       *base;
    long long       bytes;
    double          last;
    pthread_mutex_t rmu; /* one render per base (okphoto.h)                                    */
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
    dv_asset  x; /* at open: id, sizes, sha, names (edit fields unused)                        */
    char     *init_params;
    int       refs, closed, state;
    int       full_res; /* capabilities.full_res                                               */
    dv_fail   fail;
    dv_src   *src;     /* active source (original or proxy)                                    */
    dv_src   *full;    /* on-demand original for a proxy-backed session                        */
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
    /* foreground activity tracking (prefetch yields while fg_active > 0) */
    int             fg_active;
    double          fg_last_end;
    /* bounded latest-wins background prefetch state */
    int             pf_started;
    uint64_t        pf_gen;
    long long       pf_ids[MAX_PREFETCH_IDS];
    size_t          pf_n;
    int             pf_pending;
    double          pf_batch_time;
    long long       pf_active_id;
    dv_src         *pf_src;  /* borrowed pointer (not a ref) to active prefetch opening src    */
    dv_base        *pf_base; /* borrowed pointer (not a ref) to active prefetch building base  */
    /* bounded background .okpx proxy writer queue */
    int             px_started;
    dv_base        *px_q[MAX_PROXY_Q];
    int             px_head, px_count;
} M = {.mu = PTHREAD_MUTEX_INITIALIZER};

/* Forward declarations. */
static void src_unref_locked(dv_src *s, int fg);
static void base_unref_locked(dv_base *b, int fg);
static void proxy_schedule(dv_base *b);
static int  spawn_detached(void *(*fn)(void *), void *arg);
static int  copy_asset(dv_asset *dst, const dv_asset *x);

okp_ctx *dv_core(void)
{
    return M.ctx;
}

int dv_core_init(app *a)
{
    pthread_mutex_lock(&M.mu);
    int rc = 0;
    if (!M.init) {
        app_cond_init_mono(&M.cv);
        okp_ctx_opts o = {0};
        o.tile_cache_bytes = (uint64_t)TILE_CACHE;
        M.ctx = okp_ctx_new(&o);
        if (!M.ctx) {
            okp_ctx_free(M.ctx);
            M.ctx = NULL;
            rc    = -1;
        } else {
            long long phys  = app_phys_mem_bytes(4LL << 30);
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
    if (slice <= 0) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long add_ns = (long long)(slice * 1e9);
    long long sec    = add_ns / 1000000000LL;
    long long ns     = ts.tv_nsec + (add_ns % 1000000000LL);
    ts.tv_sec += (time_t)(sec + ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    app_cond_timedwait_mono(&M.cv, &M.mu, &ts);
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

static int spawn_detached(void *(*fn)(void *), void *arg)
{
    pthread_t      t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &at, fn, arg);
    pthread_attr_destroy(&at);
    return rc;
}

/* ---- foreground activity & prefetch preemption ------------------------------------------ */

static void fg_begin_locked(void)
{
    M.fg_active++;
}

static void fg_end_locked(void)
{
    if (M.fg_active > 0) M.fg_active--;
    if (M.fg_active == 0) {
        M.fg_last_end = dv_mono();
        pthread_cond_broadcast(&M.cv);
    }
}

/* Preempts any active speculative prefetch work that foreground does not want to share.
 * keep_sha (64-hex file_sha, or NULL): if the active prefetch item is for keep_sha, keep it so
 * foreground promotes and shares its in-flight progress instead of restarting it.
 * cancel_io: when nonzero, also aborts an active OKDisk/tier download for another asset.
 * M.mu held. */
static void pf_yield_locked(const char *keep_sha, int cancel_io)
{
    if (M.pf_base && M.pf_base->hint && M.pf_base->state == 0 && M.pf_base->fg_refs == 0) {
        int keep = keep_sha && keep_sha[0] && M.pf_base->src && M.pf_base->src->real &&
                   strncmp(M.pf_base->src->key, "sha:", 4) == 0 &&
                   strcmp(M.pf_base->src->key + 4, keep_sha) == 0;
        if (!keep) {
            M.pf_base->retiring = 1;
            if (M.pf_base->cancel) okp_cancel_request(M.pf_base->cancel);
            pthread_cond_broadcast(&M.cv);
        }
    }
    if (cancel_io && M.pf_src && M.pf_src->opening && M.pf_src->fg_refs == 0) {
        int keep = keep_sha && keep_sha[0] && M.pf_src->real &&
                   strncmp(M.pf_src->key, "sha:", 4) == 0 &&
                   strcmp(M.pf_src->key + 4, keep_sha) == 0;
        if (!keep) {
            M.pf_src->abandoned = 1;
            if (M.pf_src->listed) {
                for (dv_src **pp = &M.srcs; *pp; pp = &(*pp)->next)
                    if (*pp == M.pf_src) {
                        *pp = M.pf_src->next;
                        break;
                    }
                M.pf_src->listed = 0;
            }
            md_cancel_request(&M.pf_src->cancel);
            pthread_cond_broadcast(&M.cv);
        }
    }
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
        wait_slice(0.05);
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

/* ---- lens & scale helpers --------------------------------------------------------------- */

static int preview_scale(const okp_image_info *in)
{
    uint32_t lng = in->width > in->height ? in->width : in->height;
    for (int s = 8; s >= 2; s /= 2)
        if (lng / (uint32_t)s >= PREVIEW_EDGE) return s;
    return 1;
}

static long long base_bytes_info(const okp_image_info *in, int real, int scale, uint32_t lens)
{
    uint32_t w = in->width / (uint32_t)scale, h = in->height / (uint32_t)scale;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    long long stride = ((long long)w * 3 + 15) & ~15LL;
    long long full   = stride * h * 4 + 4096;
    if (scale == 1 && real) {
        if (lens == OKP_BASE_CAMERA_JPEG) {
            uint32_t w8 = in->width / 8u, h8 = in->height / 8u;
            if (w8 < 1) w8 = 1;
            if (h8 < 1) h8 = 1;
            long long s8 = ((long long)w8 * 3 + 15) & ~15LL;
            return (long long)in->width * in->height * 3 + s8 * h8 * 4 + 4096;
        }
        /* Bound scale-1 estimate by TILE_CACHE, but don't overcharge tiny images (< 512 MiB). */
        long long est = full + (4LL << 20);
        return est < TILE_CACHE ? est : TILE_CACHE;
    }
    return full;
}

static long long base_bytes(const dv_src *s, int scale, uint32_t lens)
{
    return base_bytes_info(&s->info, s->real, scale, lens);
}

static int first_preview_scale_info(const okp_image_info *in, int real)
{
    int first = preview_scale(in);
    while (first < 8 && base_bytes_info(in, real, first, 0) > M.cap / MAX_SESSIONS) first *= 2;
    return first;
}

static int first_preview_scale(const dv_src *s)
{
    return first_preview_scale_info(&s->info, s->real || s->is_proxy);
}

static uint32_t info_lens_mask(const okp_image_info *in)
{
    uint32_t m = 0;
    if (in->flags & OKP_IMG_LENS_DISTORTION) m |= OKP_LENS_DISTORTION;
    if (in->flags & OKP_IMG_LENS_VIGNETTE) m |= OKP_LENS_VIGNETTE;
    if (in->flags & OKP_IMG_LENS_CA) m |= OKP_LENS_CA;
    return m;
}

static uint32_t mask_lens(const okp_image_info *in, uint32_t lens)
{
    return lens & (info_lens_mask(in) | OKP_BASE_CAMERA_JPEG);
}

static int proxy_lens_matches_key(const okp_image_info *in, uint32_t stored_lens, uint32_t want_lens)
{
    return stored_lens == mask_lens(in, want_lens);
}

static int proxy_lens_matches(const dv_src *src, uint32_t want_lens)
{
    return src && src->is_proxy && proxy_lens_matches_key(&src->info, src->proxy_key.lens, want_lens);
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

static int hex_to_bytes32(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[2 * i + k];
            unsigned d;
            if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
            else return -1;
            v = (v << 4) | d;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

/* ---- sources ---------------------------------------------------------------------------- */

static void src_free(dv_src *s)
{
    okp_close(s->img);
    free(s->defaults);
    free(s->wb);
    dv_asset_free(&s->ax);
    md_cancel_destroy(&s->cancel);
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

static void src_unref_locked(dv_src *s, int fg)
{
    if (!s) return;
    if (fg && s->fg_refs > 0) s->fg_refs--;
    if (--s->refs == 0) {
        if (M.pf_src == s) M.pf_src = NULL;
        src_unlist_locked(s);
        src_free(s);
        return;
    }
    /* If only the opener thread still holds a reference (every caller left/cancelled), abort
     * any in-flight OKDisk / tier transfer immediately so it doesn't waste bandwidth. */
    if (s->opening && s->refs == 1 && !s->abandoned) {
        s->abandoned = 1;
        src_unlist_locked(s);
        md_cancel_request(&s->cancel);
        pthread_cond_broadcast(&M.cv);
    }
}

static void src_release_ex(dv_src *s, int fg)
{
    if (!s) return;
    pthread_mutex_lock(&M.mu);
    src_unref_locked(s, fg);
    pthread_mutex_unlock(&M.mu);
}

void dv_src_release(dv_src *s)
{
    src_release_ex(s, 1);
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
 * okphotosd's inbox, STATE/inbox/<import_id>/<sha>.<ext>. An fd, or -ENOENT. */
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

/* The asset's original opened for reading, or a negated errno. In Go layout supports
 * cooperative cancellation via md_cancel (aborting OKDisk transfers immediately). */
static int original_fd_ex(const dv_asset *x, md_cancel *cancel)
{
    if (strlen(x->file_sha) != 64 || !M.a) return -ENOENT;
    if (M.a->layout == APP_LAYOUT_GO) {
        int fd = inbox_fd(x);
        if (fd >= 0) return fd;
        return md_open_original_go_ex(M.a, x->tier, x->stored_path, x->file_sha, x->file_name, cancel);
    }
    if (cancel && (md_cancel_requested(cancel) || app_stopping())) return -ECANCELED;
    return app_open_original(M.a, x->tier, x->stored_path, x->file_sha, x->file_name);
}

/* Fast local availability check for capabilities.full_res when opening from a .okpx proxy:
 * 1 = original available locally, 2 = authorized okdisk:// root (probe in background), 0 = offline. */
static int original_local_status(app *a, const dv_asset *x)
{
    if (!a || strlen(x->file_sha) != 64) return 0;
    if (a->layout == APP_LAYOUT_GO)
        return md_original_local_go(a, x->tier, x->stored_path, x->file_sha, x->file_name);
    int fd = app_open_original(a, x->tier, x->stored_path, x->file_sha, x->file_name);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    return 0;
}

/* Why an original cannot be developed, as an API error (API.md 6.2). */
static void original_fail(dv_fail *f, const dv_asset *x, int err)
{
    memset(f, 0, sizeof *f);
    f->status = 503;
    if (err == -ENOENT || err == -EHOSTDOWN || err == -ENOTSUP) {
        snprintf(f->code, sizeof f->code, "root_offline");
        if (M.a && M.a->layout == APP_LAYOUT_GO)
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

/* Pure in-memory source key calculation (NO disk or network I/O). */
static void src_key_only(const dv_asset *x, char key[96], int *is_real, uint32_t *sw, uint32_t *sh)
{
    *sw = *sh = 0;
    if (real_bases()) {
        *is_real = 1;
        snprintf(key, 96, "sha:%s", x->file_sha);
    } else {
        *is_real = 0;
        synthetic_size(x, sw, sh);
        snprintf(key, 96, "synthetic:%ux%u", *sw, *sh);
    }
}

static int open_fd_image(int fd, okp_image **img, okp_err *e)
{
    char p[64];
    snprintf(p, sizeof p, APP_FD_PATH_FMT, fd);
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

/* Async opener thread for a new dv_src (holds one non-fg ref on s). */
static void *src_opener(void *arg)
{
    dv_src        *s        = arg;
    okp_err        e        = {0};
    okp_image     *img      = NULL;
    okp_image_info info     = {0};
    char          *defaults = NULL;
    char          *wb       = NULL;
    uint32_t       dlens    = OKP_LENS_ALL;
    dv_fail        fail     = {0};
    int            ok       = 0;

    if (s->real) {
        int fd = original_fd_ex(&s->ax, &s->cancel);
        if (fd < 0) {
            if (fd != -ECANCELED && !md_cancel_requested(&s->cancel))
                original_fail(&fail, &s->ax, fd);
            else
                set_fail(&fail, 503, "unavailable", "the request was cancelled");
        } else if (md_cancel_requested(&s->cancel) || app_stopping()) {
            close(fd);
            set_fail(&fail, 503, "unavailable", "the request was cancelled");
        } else {
            int st = open_fd_image(fd, &img, &e);
            close(fd); /* mapped (or failed): the fd is not needed any more */
            okp_buf b = OKP_BUF_INIT;
            if (st == OKP_OK) st = okp_image_get_info(img, &info, &e);
            if (st == OKP_OK) st = okp_params_default(img, &b, &e);
            if (st == OKP_OK && !(defaults = buf_str(&b))) st = e.status = OKP_E_NOMEM;
            okp_buf_free(&b);
            if (st == OKP_OK) {
                wb    = wb_as_shot(img);
                dlens = lens_of(defaults);
                ok    = 1;
            } else {
                okp_close(img);
                img = NULL;
                core_fail(&fail, &e, st);
            }
        }
    } else {
        int     st = okp_open_synthetic(M.ctx, s->sw, s->sh, &img, &e);
        okp_buf b  = OKP_BUF_INIT;
        if (st == OKP_OK) st = okp_image_get_info(img, &info, &e);
        if (st == OKP_OK) st = okp_params_default(img, &b, &e);
        if (st == OKP_OK && !(defaults = buf_str(&b))) st = e.status = OKP_E_NOMEM;
        okp_buf_free(&b);
        if (st == OKP_OK) {
            wb    = wb_as_shot(img);
            dlens = lens_of(defaults);
            ok    = 1;
        } else {
            okp_close(img);
            img = NULL;
            core_fail(&fail, &e, st);
        }
    }

    pthread_mutex_lock(&M.mu);
    dv_asset_free(&s->ax);
    s->opening = 0;
    if (M.pf_src == s) M.pf_src = NULL;
    if (ok && !s->abandoned && s->refs > 1) {
        s->img          = img;
        s->info         = info;
        s->defaults     = defaults;
        s->wb           = wb;
        s->default_lens = dlens;
        s->state        = 1;
    } else {
        okp_close(img);
        free(defaults);
        free(wb);
        s->fail  = fail;
        s->state = -1;
        src_unlist_locked(s); /* failed or abandoned: next get opens it fresh */
    }
    pthread_cond_broadcast(&M.cv);
    src_unref_locked(s, 0); /* the opener's reference */
    pthread_mutex_unlock(&M.mu);
    return NULL;
}

/* Returns a referenced dv_src for x, checking M.srcs BEFORE any I/O and opening asynchronously
 * on a miss. foreground=1 promotes an in-flight prefetch source so it won't be preempted. */
static dv_src *src_get_ex(app *a, const dv_asset *x, int foreground)
{
    (void)a;
    char     key[96];
    uint32_t sw, sh;
    int      is_real = 0;
    src_key_only(x, key, &is_real, &sw, &sh);

    pthread_mutex_lock(&M.mu);
    for (dv_src *s = M.srcs; s; s = s->next) {
        if (!s->abandoned && strcmp(s->key, key) == 0) {
            s->refs++;
            if (foreground) s->fg_refs++;
            pthread_mutex_unlock(&M.mu);
            return s;
        }
    }
    dv_src *s = calloc(1, sizeof *s);
    if (!s) {
        pthread_mutex_unlock(&M.mu);
        return NULL;
    }
    md_cancel_init(&s->cancel);
    snprintf(s->key, sizeof s->key, "%s", key);
    s->real = is_real;
    s->sw = sw, s->sh = sh;
    if (is_real && copy_asset(&s->ax, x) < 0) {
        md_cancel_destroy(&s->cancel);
        free(s);
        pthread_mutex_unlock(&M.mu);
        return NULL;
    }
    s->refs    = 2; /* caller + opener thread                                                  */
    s->fg_refs = foreground ? 1 : 0;
    s->opening = 1;
    s->listed  = 1;
    s->next    = M.srcs;
    M.srcs     = s;
    if (spawn_detached(src_opener, s) != 0) {
        s->opening = 0;
        s->refs    = 1;
        src_unlist_locked(s);
        dv_asset_free(&s->ax);
        set_fail(&s->fail, 503, "unavailable", "cannot start a source open thread");
        s->state = -1;
    }
    pthread_mutex_unlock(&M.mu);
    return s;
}

dv_src *dv_src_get(app *a, const dv_asset *x)
{
    return src_get_ex(a, x, 1);
}

/* Waits for s to finish opening. cancelled is called with M.mu held.
 * Returns 0 open, -1 failed (f filled), -2 cancelled. */
static int dv_src_wait_ex(dv_src *s, int (*cancelled)(void *), void *arg, dv_fail *f)
{
    pthread_mutex_lock(&M.mu);
    while (s->state == 0) {
        if (s->abandoned || (cancelled && cancelled(arg))) {
            pthread_mutex_unlock(&M.mu);
            return -2;
        }
        wait_slice(0.05);
    }
    int rc = s->state == 1 ? 0 : -1;
    if (rc && f) *f = s->fail;
    pthread_mutex_unlock(&M.mu);
    return rc;
}

int dv_src_wait(dv_src *s, dv_fail *f)
{
    return dv_src_wait_ex(s, NULL, NULL, f) == 0 ? 0 : -1;
}

/* Full image defaults of an asset: open source (original or proxy), else local copy only (never
 * triggers an OKDisk network download during paste), else generic defaults. */
char *dv_image_defaults(app *a, const dv_asset *x)
{
    okp_buf b   = OKP_BUF_INIT;
    okp_err e;
    char   *out = NULL;
    if (!x->reason[0]) {
        char     key[96], pkey[96];
        uint32_t sw, sh;
        int      is_real = 0;
        src_key_only(x, key, &is_real, &sw, &sh);
        snprintf(pkey, sizeof pkey, "proxy:%s", x->file_sha);
        pthread_mutex_lock(&M.mu);
        for (dv_src *s = M.srcs; s; s = s->next) {
            if (s->state == 1 && (strcmp(s->key, key) == 0 || (is_real && strcmp(s->key, pkey) == 0))) {
                out = strdup(s->defaults);
                break;
            }
        }
        pthread_mutex_unlock(&M.mu);
        if (out) return out;

        okp_image *img = NULL;
        int        st  = OKP_E_IO;
        if (!is_real) {
            st = okp_open_synthetic(M.ctx, sw, sh, &img, &e);
        } else {
            /* Try an existing SSD proxy first (fast, local). */
            if (a && a->cache_dir && strlen(x->file_sha) == 64) {
                char rel[160];
                snprintf(rel, sizeof rel, "proxies/%.2s/%.2s/%s.okpx", x->file_sha, x->file_sha + 2, x->file_sha);
                int pfd = app_open_in(a, APP_DIR_CACHE, rel, 'f');
                if (pfd >= 0) {
                    char p[64];
                    snprintf(p, sizeof p, APP_FD_PATH_FMT, pfd);
                    st = okp_open_proxy(M.ctx, p, NULL, &img, &e);
                    close(pfd);
                }
            }
            /* Else local copy only (inbox/SSD cache in Go layout; local root/SSD in native). */
            if (st != OKP_OK && a && strlen(x->file_sha) == 64) {
                int fd = a->layout == APP_LAYOUT_GO
                             ? md_open_original_local_go(a, x->tier, x->stored_path, x->file_sha, x->file_name)
                             : app_open_original(a, x->tier, x->stored_path, x->file_sha, x->file_name);
                if (fd >= 0) {
                    st = open_fd_image(fd, &img, &e);
                    close(fd);
                }
            }
        }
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

/* ---- .okpx SSD proxies (CACHE/proxies/ab/cd/<file_sha>.okpx, WP-E3) --------------------- */

static long long proxies_cap(app *a)
{
    if (!a || !a->cache_dir) return 0;
    if (a->layout == APP_LAYOUT_GO) {
        if (!a->go) return 0;
        go_file *f = malloc(sizeof *f);
        if (!f) return 0;
        go_store_get(a->go, f);
        long long cap = f->s.proxies_cap;
        free(f);
        return cap;
    }
    /* Native layout: read $.cache.proxies_cap_bytes from settings('config'), default 1 GB. */
    long long cap = DEFAULT_PROXIES_CAP;
    pthread_mutex_lock(&a->mu);
    if (a->db) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(a->db,
                               "SELECT json_extract(value, '$.cache.proxies_cap_bytes') FROM settings "
                               "WHERE key = 'config' AND json_valid(value)",
                               -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_INTEGER)
                cap = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return cap;
}

static int proxy_bucket_open(app *a, const char *sha, int create)
{
    if (!a || !a->cache_dir || strlen(sha) != 64) return -ENOENT;
    char        ab[3]   = {sha[0], sha[1], 0}, cd[3] = {sha[2], sha[3], 0};
    const char *comp[3] = {"proxies", ab, cd};
    int         fd      = open(a->cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    for (int i = 0; i < 3; i++) {
        int nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && create && (mkdirat(fd, comp[i], 0700) == 0 || errno == EEXIST))
            nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int e = nfd < 0 ? -errno : 0;
        close(fd);
        if (nfd < 0) return e;
        fd = nfd;
    }
    return fd;
}

static void proxy_remove_file(app *a, const char *sha)
{
    int bfd = proxy_bucket_open(a, sha, 0);
    if (bfd < 0) return;
    char fname[80];
    snprintf(fname, sizeof fname, "%s.okpx", sha);
    unlinkat(bfd, fname, 0);
    close(bfd);
}

static void proxy_tidy_tmp(int bfd)
{
    int  fd = openat(bfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d  = fd >= 0 ? fdopendir(fd) : NULL;
    if (!d) {
        if (fd >= 0) close(fd);
        return;
    }
    time_t         now = time(NULL);
    struct dirent *de;
    while ((de = readdir(d))) {
        struct stat st;
        if (strncmp(de->d_name, PX_TMP_PREFIX, strlen(PX_TMP_PREFIX)) == 0 &&
            fstatat(bfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
            st.st_mtime < now - PX_TMP_TTL)
            unlinkat(bfd, de->d_name, 0);
    }
    closedir(d);
}

typedef struct px_ent {
    char   *rel; /* "ab/cd/<sha>.okpx" below CACHE/proxies */
    char    sha[65];
    int64_t size;
    time_t  mtime;
} px_ent;

static int cmp_px_lru(const void *x, const void *y)
{
    const px_ent *a = x, *b = y;
    if (a->mtime != b->mtime) return a->mtime < b->mtime ? -1 : 1;
    return strcmp(a->rel, b->rel);
}

static int proxy_sha_in_use(const char *sha)
{
    char key[96];
    snprintf(key, sizeof key, "proxy:%s", sha);
    int used = 0;
    pthread_mutex_lock(&M.mu);
    for (dv_src *s = M.srcs; s; s = s->next)
        if (strcmp(s->key, key) == 0) {
            used = 1;
            break;
        }
    pthread_mutex_unlock(&M.mu);
    return used;
}

/* LRU trim of CACHE/proxies to <= cap bytes, skipping keep_sha and any proxy currently open. */
static void proxy_trim(app *a, long long cap, const char *keep_sha)
{
    if (!a || !a->cache_dir || cap < 0) return;
    int cfd = open(a->cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (cfd < 0) return;
    int pfd = openat(cfd, "proxies", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(cfd);
    if (pfd < 0) return;

    px_ent   *list  = NULL;
    size_t    n     = 0, lcap = 0;
    long long total = 0;

    int  d0fd = openat(pfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d0   = d0fd >= 0 ? fdopendir(d0fd) : NULL;
    if (!d0) {
        if (d0fd >= 0) close(d0fd);
        close(pfd);
        return;
    }
    struct dirent *e0;
    while ((e0 = readdir(d0))) {
        if (e0->d_name[0] == '.' || strlen(e0->d_name) != 2) continue;
        int d1fd = openat(pfd, e0->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (d1fd < 0) continue;
        DIR *d1 = fdopendir(d1fd);
        if (!d1) {
            close(d1fd);
            continue;
        }
        struct dirent *e1;
        while ((e1 = readdir(d1))) {
            if (e1->d_name[0] == '.' || strlen(e1->d_name) != 2) continue;
            int d2fd = openat(d1fd, e1->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (d2fd < 0) continue;
            DIR *d2 = fdopendir(d2fd);
            if (!d2) {
                close(d2fd);
                continue;
            }
            struct dirent *e2;
            while ((e2 = readdir(d2))) {
                const char *nm = e2->d_name;
                if (nm[0] == '.' || strlen(nm) != 69 || strcmp(nm + 64, ".okpx") != 0) continue;
                struct stat st;
                if (fstatat(d2fd, nm, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) continue;
                total += (long long)st.st_size;
                if (n == lcap) {
                    size_t  nc = lcap ? lcap * 2 : 64;
                    px_ent *nl = realloc(list, nc * sizeof *nl);
                    if (!nl) continue;
                    list = nl;
                    lcap = nc;
                }
                char rel[96];
                snprintf(rel, sizeof rel, "%s/%s/%s", e0->d_name, e1->d_name, nm);
                list[n].rel = strdup(rel);
                if (!list[n].rel) continue;
                memcpy(list[n].sha, nm, 64);
                list[n].sha[64] = '\0';
                list[n].size    = (int64_t)st.st_size;
                list[n].mtime   = st.st_mtime;
                n++;
            }
            closedir(d2);
        }
        closedir(d1);
    }
    closedir(d0);

    if (total > cap && n > 0) {
        qsort(list, n, sizeof *list, cmp_px_lru);
        for (size_t i = 0; i < n && total > cap; i++) {
            if (keep_sha && strcmp(list[i].sha, keep_sha) == 0) continue;
            if (proxy_sha_in_use(list[i].sha)) continue;
            if (unlinkat(pfd, list[i].rel, 0) == 0) total -= list[i].size;
        }
    }
    for (size_t i = 0; i < n; i++) free(list[i].rel);
    free(list);
    close(pfd);
}

typedef struct px_wctx {
    int fd;
} px_wctx;

static int px_write_cb(void *user, const uint8_t *data, size_t len)
{
    px_wctx *w = user;
    if (app_stopping()) return 1;
    while (len > 0) {
        ssize_t k = write(w->fd, data, len);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 1;
        data += k;
        len -= (size_t)k;
    }
    return 0;
}

static void proxy_write_one(dv_base *b)
{
    if (!M.a || !M.a->cache_dir || app_stopping()) return;
    if (!b->base || !b->src || !b->src->real || b->src->is_proxy || b->scale < 2) return;
    if (strncmp(b->src->key, "sha:", 4) != 0) return;
    const char *sha = b->src->key + 4;
    uint8_t     raw[32];
    if (hex_to_bytes32(sha, raw) != 0) return;
    long long cap = proxies_cap(M.a);
    if (cap <= 0) return;

    okp_proxy_key want;
    memcpy(want.sha256, raw, 32);
    want.scale = (uint32_t)b->scale;
    want.lens  = mask_lens(&b->src->info, b->lens);

    /* Skip write if an identical proxy already exists on SSD. */
    char rel[160], fname[80];
    snprintf(fname, sizeof fname, "%s.okpx", sha);
    snprintf(rel, sizeof rel, "proxies/%.2s/%.2s/%s", sha, sha + 2, fname);
    int efd = app_open_in(M.a, APP_DIR_CACHE, rel, 'f');
    if (efd >= 0) {
        char p[64];
        snprintf(p, sizeof p, APP_FD_PATH_FMT, efd);
        okp_image *chk = NULL;
        int        cst = okp_open_proxy(M.ctx, p, &want, &chk, NULL);
        close(efd);
        if (cst == OKP_OK) {
            okp_close(chk);
            return;
        }
    }

    int bfd = proxy_bucket_open(M.a, sha, 1);
    if (bfd < 0) return;
    char tmp[64];
    int  tfd = -1;
    for (int tries = 0; tfd < 0 && tries < 16; tries++) {
        unsigned char r[8];
        if (app_random_bytes(r, sizeof r) != 0) break;
        snprintf(tmp, sizeof tmp, PX_TMP_PREFIX "%02x%02x%02x%02x%02x%02x%02x%02x.tmp", r[0], r[1], r[2], r[3], r[4],
                 r[5], r[6], r[7]);
        tfd = openat(bfd, tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (tfd < 0 && errno != EEXIST) break;
    }
    if (tfd < 0) {
        close(bfd);
        return;
    }
    okp_cancel *c = okp_cancel_new();
    okp_err     e = {0};
    px_wctx     w = {tfd};
    int         st = okp_proxy_write(b->base, raw, px_write_cb, &w, c, &e);
    okp_cancel_free(c);
    if (st == OKP_OK && !app_stopping() && fsync(tfd) == 0 && renameat(bfd, tmp, bfd, fname) == 0) {
        fsync(bfd);
        proxy_tidy_tmp(bfd);
        close(tfd);
        close(bfd);
        /* Unlist any stale cached proxy:<sha> with old lens flags so future opens see this one. */
        char pkey[96];
        snprintf(pkey, sizeof pkey, "proxy:%s", sha);
        pthread_mutex_lock(&M.mu);
        for (dv_src *s = M.srcs; s; s = s->next) {
            if (strcmp(s->key, pkey) == 0 &&
                (s->proxy_key.scale != want.scale || s->proxy_key.lens != want.lens)) {
                src_unlist_locked(s);
                break;
            }
        }
        pthread_mutex_unlock(&M.mu);
        proxy_trim(M.a, cap, sha);
        return;
    }
    unlinkat(bfd, tmp, 0);
    close(tfd);
    close(bfd);
    if (!app_stopping() && st != OKP_OK && st != OKP_E_CANCELLED)
        fprintf(stderr, "okphotos: develop proxy %.12s (scale %d): %s\n", sha, b->scale,
                e.msg[0] ? e.msg : okp_status_name(st));
}

static void *proxy_writer_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&M.mu);
        while (M.px_count == 0 && !app_stopping()) wait_slice(1.0);
        if (app_stopping()) {
            while (M.px_count > 0) {
                dv_base *drop = M.px_q[M.px_head];
                M.px_q[M.px_head] = NULL;
                M.px_head = (M.px_head + 1) % MAX_PROXY_Q;
                M.px_count--;
                base_unref_locked(drop, 0);
            }
            M.px_started = 0;
            pthread_mutex_unlock(&M.mu);
            return NULL;
        }
        /* Yield while foreground is active and briefly after so writing never delays a frame. */
        double now = dv_mono();
        if (M.fg_active > 0) {
            wait_slice(0.1);
            pthread_mutex_unlock(&M.mu);
            continue;
        }
        if (now - M.fg_last_end < PX_WRITE_DELAY) {
            wait_slice(PX_WRITE_DELAY - (now - M.fg_last_end));
            pthread_mutex_unlock(&M.mu);
            continue;
        }
        dv_base *b = M.px_q[M.px_head];
        M.px_q[M.px_head] = NULL;
        M.px_head = (M.px_head + 1) % MAX_PROXY_Q;
        M.px_count--;
        pthread_mutex_unlock(&M.mu);

        proxy_write_one(b);

        pthread_mutex_lock(&M.mu);
        base_unref_locked(b, 0);
        pthread_mutex_unlock(&M.mu);
    }
}

static void proxy_schedule(dv_base *b)
{
    if (!b || !M.a || !M.a->cache_dir || app_stopping()) return;
    pthread_mutex_lock(&M.mu);
    if (!b->base || b->state != 1 || b->hint || b->px_queued || !b->src || !b->src->real || b->src->is_proxy ||
        b->scale < 2 || b->scale != first_preview_scale(b->src)) {
        pthread_mutex_unlock(&M.mu);
        return;
    }
    b->px_queued = 1;
    if (M.px_count == MAX_PROXY_Q) {
        /* Drop oldest pending entry so queue stays strictly bounded. */
        dv_base *old = M.px_q[M.px_head];
        M.px_q[M.px_head] = NULL;
        M.px_head = (M.px_head + 1) % MAX_PROXY_Q;
        M.px_count--;
        if (old) {
            old->px_queued = 0;
            base_unref_locked(old, 0);
        }
    }
    int tail      = (M.px_head + M.px_count) % MAX_PROXY_Q;
    M.px_q[tail]  = b;
    M.px_count++;
    b->refs++; /* proxy writer's reference */
    if (!M.px_started) {
        if (spawn_detached(proxy_writer_main, NULL) == 0) {
            M.px_started = 1;
        } else {
            M.px_count--;
            M.px_q[tail] = NULL;
            b->px_queued = 0;
            base_unref_locked(b, 0);
        }
    }
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
}

/* Tries to open a matching SSD .okpx proxy for x. Returns a referenced dv_src (with fg_refs
 * incremented when !is_hint) or NULL when no matching proxy exists. */
static dv_src *proxy_open_for(app *a, const dv_asset *x, uint32_t want_lens, int use_defaults, int is_hint)
{
    if (!real_bases() || !a || !a->cache_dir || x->reason[0] || strlen(x->file_sha) != 64) return NULL;
    uint8_t want_sha[32];
    if (hex_to_bytes32(x->file_sha, want_sha) != 0) return NULL;

    char pkey[96];
    snprintf(pkey, sizeof pkey, "proxy:%s", x->file_sha);

    /* Fast path: matching proxy already open in M.srcs. */
    pthread_mutex_lock(&M.mu);
    for (dv_src *s = M.srcs; s; s = s->next) {
        if (s->state == 1 && !s->abandoned && strcmp(s->key, pkey) == 0) {
            uint32_t eff = use_defaults ? s->default_lens : want_lens;
            if ((int)s->proxy_key.scale == first_preview_scale(s) && proxy_lens_matches(s, eff)) {
                s->refs++;
                if (!is_hint) s->fg_refs++;
                pthread_mutex_unlock(&M.mu);
                return s;
            }
            break;
        }
    }
    pthread_mutex_unlock(&M.mu);

    char rel[160];
    snprintf(rel, sizeof rel, "proxies/%.2s/%.2s/%s.okpx", x->file_sha, x->file_sha + 2, x->file_sha);
    int fd = app_open_in(a, APP_DIR_CACHE, rel, 'f');
    if (fd < 0) return NULL;
    (void)futimens(fd, NULL); /* bump LRU mtime */

    char           fdp[64];
    okp_image     *img = NULL;
    okp_err        e   = {0};
    okp_image_info info;
    okp_proxy_key  pk;
    snprintf(fdp, sizeof fdp, APP_FD_PATH_FMT, fd);
    int st = okp_open_proxy(M.ctx, fdp, NULL, &img, &e);
    close(fd);
    if (st != OKP_OK) {
        if (!is_hint && st != OKP_E_NOMEM) {
            fprintf(stderr, "okphotos: develop proxy of asset %lld unusable, removing: %s\n", x->id,
                    e.msg[0] ? e.msg : okp_status_name(st));
            proxy_remove_file(a, x->file_sha);
        }
        return NULL;
    }
    okp_buf b        = OKP_BUF_INIT;
    char   *defaults = NULL;
    if (okp_image_get_info(img, &info, &e) != OKP_OK || okp_proxy_get_key(img, &pk, &e) != OKP_OK ||
        okp_params_default(img, &b, &e) != OKP_OK || !(defaults = buf_str(&b))) {
        okp_buf_free(&b);
        free(defaults);
        okp_close(img);
        return NULL;
    }
    okp_buf_free(&b);
    uint32_t dlens = lens_of(defaults);
    uint32_t eff   = use_defaults ? dlens : want_lens;
    if (memcmp(pk.sha256, want_sha, 32) != 0 || (int)pk.scale != first_preview_scale_info(&info, 1) ||
        !proxy_lens_matches_key(&info, pk.lens, eff)) {
        free(defaults);
        okp_close(img);
        return NULL;
    }
    char *wb = wb_as_shot(img);

    pthread_mutex_lock(&M.mu);
    for (dv_src *s = M.srcs; s; s = s->next) {
        if (s->state == 1 && !s->abandoned && strcmp(s->key, pkey) == 0) {
            if (s->proxy_key.scale == pk.scale && s->proxy_key.lens == pk.lens) {
                s->refs++;
                if (!is_hint) s->fg_refs++;
                pthread_mutex_unlock(&M.mu);
                free(defaults);
                free(wb);
                okp_close(img);
                return s;
            }
            src_unlist_locked(s); /* superseded by newly written proxy on disk */
            break;
        }
    }
    dv_src *s = calloc(1, sizeof *s);
    if (!s) {
        pthread_mutex_unlock(&M.mu);
        free(defaults);
        free(wb);
        okp_close(img);
        return NULL;
    }
    md_cancel_init(&s->cancel);
    snprintf(s->key, sizeof s->key, "%s", pkey);
    s->is_proxy     = 1;
    s->refs         = 1;
    s->fg_refs      = is_hint ? 0 : 1;
    s->state        = 1;
    s->img          = img;
    s->info         = info;
    s->proxy_key    = pk;
    s->default_lens = dlens;
    s->defaults     = defaults;
    s->wb           = wb;
    s->listed       = 1;
    s->next         = M.srcs;
    M.srcs          = s;
    pthread_mutex_unlock(&M.mu);
    return s;
}

/* ---- bases ------------------------------------------------------------------------------ */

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
    okp_cancel_free(b->cancel);
    pthread_mutex_destroy(&b->rmu);
    src_unref_locked(b->src, 0);
    free(b);
}

static void base_unref_locked(dv_base *b, int fg)
{
    if (!b) return;
    if (fg && b->fg_refs > 0) b->fg_refs--;
    if (--b->refs == 0) {
        if (M.pf_base == b) M.pf_base = NULL;
        if (b->listed && b->state == 1) {
            b->last = dv_mono(); /* stays cached until evicted or idle */
            pthread_cond_broadcast(&M.cv);
            return;
        }
        base_unlist_locked(b);
        base_free_locked(b);
        return;
    }
    /* If only the builder thread still holds a reference (every caller cancelled/closed),
     * cancel okp_base_build immediately so rapid navigation doesn't leave zombie RAW decodes. */
    if (b->state == 0 && b->refs == 1 && !b->retiring) {
        b->retiring = 1;
        if (b->cancel) okp_cancel_request(b->cancel);
        pthread_cond_broadcast(&M.cv);
    }
}

static void base_release_ex(dv_base *b, int fg)
{
    if (!b) return;
    pthread_mutex_lock(&M.mu);
    base_unref_locked(b, fg);
    pthread_mutex_unlock(&M.mu);
}

static void base_release(dv_base *b)
{
    base_release_ex(b, 1);
}

/* Evicts idle ready bases until need fits (and hint count < MAX_HINT_BASES for hints).
 * Foreground evicts idle hints first, then idle foreground bases (LRU).
 * Hints ONLY evict idle hints from strictly older batches (b->last < batch_time), never
 * foreground bases or same-batch hints. M.mu held. */
static int make_room_locked(long long need, int is_hint, double batch_time)
{
    int hints = 0;
    if (is_hint) {
        for (dv_base *b = M.bases; b; b = b->next)
            if (b->hint && !b->retiring) hints++;
    }
    while (M.used + need > M.cap || (is_hint && hints >= MAX_HINT_BASES)) {
        dv_base *lru = NULL;
        for (dv_base *b = M.bases; b; b = b->next) {
            if (b->refs != 0 || b->state != 1) continue;
            if (is_hint) {
                if (!b->hint || b->last >= batch_time) continue;
                if (!lru || b->last < lru->last) lru = b;
            } else {
                /* Foreground: prefer evicting idle hints first, then oldest foreground base. */
                if (!lru || (b->hint != lru->hint ? b->hint : b->last < lru->last)) lru = b;
            }
        }
        if (!lru) return -1;
        if (lru->hint) hints--;
        base_unlist_locked(lru);
        base_free_locked(lru);
    }
    return 0;
}

static int cancel_flag_cb(void *arg)
{
    return okp_cancel_requested((const okp_cancel *)arg) || app_stopping();
}

static void *builder(void *arg)
{
    dv_base  *b   = arg;
    okp_err   e   = {0};
    okp_base *out = NULL;
    int       st  = OKP_E_CANCELLED;
    if (!okp_cancel_requested(b->cancel) && !app_stopping()) {
        if (dv_slot_acquire(cancel_flag_cb, b->cancel) == 0) {
            if (!okp_cancel_requested(b->cancel) && !app_stopping())
                st = okp_base_build(b->src->img, b->scale, b->lens, b->cancel, &out, &e);
            dv_slot_release();
        }
    }
    pthread_mutex_lock(&M.mu);
    if (M.pf_base == b) M.pf_base = NULL;
    if (st == OKP_OK && !b->retiring && !app_stopping()) {
        b->base  = out;
        b->state = 1;
        b->last  = dv_mono();
    } else {
        okp_base_free(out);
        if (b->retiring || st == OKP_E_CANCELLED)
            set_fail(&b->fail, 503, "unavailable", "the request was cancelled");
        else
            core_fail(&b->fail, &e, st);
        b->state = -1;
        base_unlist_locked(b);
    }
    pthread_cond_broadcast(&M.cv);
    base_unref_locked(b, 0); /* the builder's reference */
    pthread_mutex_unlock(&M.mu);
    return NULL;
}

enum { BG_OK, BG_FULL, BG_FAIL, BG_CANCEL };

static int base_lens_eq(const dv_src *src, uint32_t a, uint32_t b)
{
    return mask_lens(&src->info, a) == mask_lens(&src->info, b);
}

/* A referenced ready base of src at (scale, lens), building it when needed.
 * is_hint=1: speculative prefetch (bounded by MAX_HINT_BASES, never evicts foreground).
 * is_hint=0: foreground (promotes any matching hint entry so it won't be preempted).
 * cancelled is called with M.mu held. */
static int base_get_ex(dv_src *src, int scale, uint32_t lens, int is_hint, double batch_time,
                       int (*cancelled)(void *), void *arg, dv_base **out, dv_fail *f)
{
    *out = NULL;
    pthread_mutex_lock(&M.mu);
    dv_base *b = NULL;
    for (dv_base *c = M.bases; c; c = c->next) {
        if (!c->retiring && c->src == src && c->scale == scale && base_lens_eq(src, c->lens, lens)) {
            b = c;
            break;
        }
    }
    if (b) {
        b->refs++;
        if (!is_hint) {
            b->fg_refs++;
            if (b->hint) {
                b->hint = 0;
                if (M.pf_base == b) M.pf_base = NULL;
            }
        }
    } else {
        long long need = base_bytes(src, scale, lens);
        if (make_room_locked(need, is_hint, batch_time) < 0) {
            pthread_mutex_unlock(&M.mu);
            return BG_FULL;
        }
        b = calloc(1, sizeof *b);
        if (!b || !(b->cancel = okp_cancel_new())) {
            if (b) {
                okp_cancel_free(b->cancel);
                free(b);
            }
            pthread_mutex_unlock(&M.mu);
            set_fail(f, 503, "unavailable", "out of memory");
            return BG_FAIL;
        }
        pthread_mutex_init(&b->rmu, NULL);
        b->src = src;
        src->refs++; /* base's non-fg ref keeps src alive while base is cached */
        b->scale   = scale;
        b->lens    = src->is_proxy ? src->proxy_key.lens : lens;
        b->bytes   = need;
        b->refs    = 2; /* caller + builder */
        b->fg_refs = is_hint ? 0 : 1;
        b->hint    = is_hint;
        b->last    = is_hint ? batch_time : dv_mono();
        b->listed  = 1;
        b->next    = M.bases;
        M.bases    = b;
        M.used += need;
        if (is_hint) M.pf_base = b;
        if (spawn_detached(builder, b) != 0) {
            if (M.pf_base == b) M.pf_base = NULL;
            set_fail(&b->fail, 503, "unavailable", "cannot start a build thread");
            b->state = -1;
            base_unlist_locked(b);
            b->refs--;
        }
    }
    while (b->state == 0) {
        if ((cancelled && cancelled(arg)) || (is_hint && b->retiring)) {
            base_unref_locked(b, !is_hint);
            pthread_mutex_unlock(&M.mu);
            return BG_CANCEL;
        }
        wait_slice(0.05);
    }
    if (b->state < 0) {
        int was_ret = b->retiring;
        if (f) *f = b->fail;
        base_unref_locked(b, !is_hint);
        pthread_mutex_unlock(&M.mu);
        return was_ret ? BG_CANCEL : BG_FAIL;
    }
    b->last = dv_mono();
    pthread_mutex_unlock(&M.mu);
    *out = b;
    return BG_OK;
}

static int base_get(dv_src *src, int scale, uint32_t lens, int (*cancelled)(void *), void *arg,
                    dv_base **out, dv_fail *f)
{
    return base_get_ex(src, scale, lens, 0, 0.0, cancelled, arg, out, f);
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

/* Closes s: its requests answer session_gone; its sources and preview base are released (the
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
    base_unref_locked(s->preview, 1);
    src_unref_locked(s->src, 1);
    src_unref_locked(s->full, 1);
    s->preview = NULL;
    s->src     = NULL;
    s->full    = NULL;
    pthread_cond_broadcast(&M.cv);
    sess_unref_locked(s); /* the table's reference */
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

/* app.h "Live catalog maintenance": another catalog was installed. Every session is closed and
 * pending prefetch targets are cleared; content-keyed sources and bases stay valid. */
void develop_catalog_replaced(app *a)
{
    (void)a;
    if (!M.init) return;
    pthread_mutex_lock(&M.mu);
    M.pf_gen++;
    M.pf_n       = 0;
    M.pf_pending = 0;
    pf_yield_locked(NULL, 1);
    for (dv_sess *s = M.sess, *n; s; s = n) {
        n = s->next;
        sess_close_locked(s);
    }
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
}

static int sess_closed(void *arg)
{
    return ((dv_sess *)arg)->closed || app_stopping();
}

static void sess_fail(dv_sess *s, const dv_fail *f)
{
    pthread_mutex_lock(&M.mu);
    int pub = !s->closed;
    if (pub) {
        s->state    = ST_FAILED;
        s->fail     = *f;
        s->full_res = 0;
        pthread_cond_broadcast(&M.cv);
    }
    pthread_mutex_unlock(&M.mu);
    if (pub) wire_ev_develop(s->id, "failed", f->msg, 0);
}

static void sess_set_full_res(dv_sess *s, int v)
{
    pthread_mutex_lock(&M.mu);
    int pub = !s->closed && s->state == ST_READY && s->full_res != v;
    if (pub) s->full_res = v;
    pthread_mutex_unlock(&M.mu);
    if (pub) wire_ev_develop(s->id, "ready", NULL, v);
}

/* Background probe of a remote okdisk:// root for a proxy-opened session (docs/API.md 6.2). */
static void *probe_remote_full_res(void *arg)
{
    dv_sess *s = arg;
    if (!app_stopping()) {
        int online = md_original_probe_remote_go(M.a, s->x.tier, s->x.stored_path, s->x.file_sha, s->x.file_name);
        if (online) sess_set_full_res(s, 1);
    }
    sess_unref(s);
    return NULL;
}

static void maybe_probe_remote(dv_sess *s, int local_st)
{
    if (local_st != 2 || app_stopping()) return;
    pthread_mutex_lock(&M.mu);
    if (s->closed) {
        pthread_mutex_unlock(&M.mu);
        return;
    }
    s->refs++;
    pthread_mutex_unlock(&M.mu);
    if (spawn_detached(probe_remote_full_res, s) != 0) sess_unref(s);
}

static int finish_warm(dv_sess *s, dv_src *src, dv_base *be, int full_res, int local_st)
{
    pthread_mutex_lock(&M.mu);
    int ready = !s->closed;
    if (!ready) {
        base_unref_locked(be, 1);
    } else {
        if (s->src != src) {
            src_unref_locked(s->src, 1);
            s->src = src;
            src->refs++;
            src->fg_refs++;
        }
        s->preview  = be;
        s->state    = ST_READY;
        s->full_res = full_res;
        pthread_cond_broadcast(&M.cv);
    }
    pthread_mutex_unlock(&M.mu);
    if (ready) {
        wire_ev_develop(s->id, "ready", NULL, full_res);
        if (!src->is_proxy) proxy_schedule(be);
        else maybe_probe_remote(s, local_st);
    }
    return ready;
}

/* Fast in-memory cache check: finds an already-ready preview base of x (original first, then
 * proxy) without spawning a thread or touching disk/network. M.mu held. */
static int find_hot_preview_locked(const dv_asset *x, uint32_t want_lens, int has_params,
                                   dv_src **out_src, dv_base **out_base)
{
    char     okey[96], pkey[96];
    uint32_t sw, sh;
    int      is_real = 0;
    src_key_only(x, okey, &is_real, &sw, &sh);
    int has_sha = is_real && strlen(x->file_sha) == 64;
    if (has_sha) snprintf(pkey, sizeof pkey, "proxy:%s", x->file_sha);

    const char *keys[2] = {okey, has_sha ? pkey : NULL};
    for (int k = 0; k < 2; k++) {
        if (!keys[k]) continue;
        for (dv_src *s = M.srcs; s; s = s->next) {
            if (s->state != 1 || s->abandoned || strcmp(s->key, keys[k]) != 0) continue;
            uint32_t eff = has_params ? want_lens : s->default_lens;
            int      sc  = first_preview_scale(s);
            if (s->is_proxy && ((int)s->proxy_key.scale != sc || !proxy_lens_matches(s, eff))) continue;
            for (dv_base *b = M.bases; b; b = b->next) {
                if (b->state == 1 && !b->retiring && b->src == s && b->scale == sc && base_lens_eq(s, b->lens, eff)) {
                    s->refs++;
                    s->fg_refs++;
                    b->refs++;
                    b->fg_refs++;
                    if (b->hint) {
                        b->hint = 0;
                        if (M.pf_base == b) M.pf_base = NULL;
                    }
                    b->last  = dv_mono();
                    *out_src  = s;
                    *out_base = b;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Opens the proxy or original and builds the preview base (session.go warm). Holds one session
 * ref and one M.fg_active count (released before returning). */
static void *warm(void *arg)
{
    dv_sess *s    = arg;
    dv_src  *src  = NULL;
    dv_fail  f    = {0};
    int      hasp = s->init_params != NULL;
    uint32_t lens = hasp ? lens_of(s->init_params) : OKP_LENS_ALL;

    /* 1. Try matching SSD .okpx proxy first (instant cold open + offline develop). */
    if ((src = proxy_open_for(M.a, &s->x, lens, !hasp, 0)) != NULL) {
        int local_st = original_local_status(M.a, &s->x);
        int full     = local_st == 1;
        pthread_mutex_lock(&M.mu);
        if (s->closed) {
            pthread_mutex_unlock(&M.mu);
            goto out;
        }
        s->src      = src;
        src->refs++;
        src->fg_refs++;
        s->full_res = full;
        if (s->state == ST_FETCHING) s->state = ST_DECODING;
        pthread_cond_broadcast(&M.cv);
        pthread_mutex_unlock(&M.mu);
        wire_ev_develop(s->id, "decoding", NULL, full);

        dv_base *be = NULL;
        for (;;) {
            int r = base_get(src, (int)src->proxy_key.scale, src->proxy_key.lens, sess_closed, s, &be, &f);
            if (r == BG_OK) {
                finish_warm(s, src, be, full, local_st);
                goto out;
            }
            if (r == BG_CANCEL) goto out;
            if (r == BG_FAIL) {
                /* Proxy base failed unexpectedly: drop proxy and fall back to original. */
                pthread_mutex_lock(&M.mu);
                if (s->src == src) {
                    s->src = NULL;
                    src_unref_locked(src, 1);
                }
                s->full_res = 1;
                pthread_mutex_unlock(&M.mu);
                src_release_ex(src, 1);
                src = NULL;
                break;
            }
            /* BG_FULL: wait for cache room. */
            pthread_mutex_lock(&M.mu);
            int closed = s->closed || app_stopping();
            if (!closed) wait_slice(0.5);
            pthread_mutex_unlock(&M.mu);
            if (closed) goto out;
        }
    }

    /* 2. Open original (reuses in-flight prefetch download if already running for this sha). */
    src = src_get_ex(M.a, &s->x, 1);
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
    src->refs++;
    src->fg_refs++;
    pthread_mutex_unlock(&M.mu);

    int wr = dv_src_wait_ex(src, sess_closed, s, &f);
    if (wr == -2) goto out;
    if (wr < 0) {
        sess_fail(s, &f);
        goto out;
    }

    int full_res = ((okp_capabilities() & OKP_CAP_BASE) != 0) || ((src->info.flags & OKP_IMG_SYNTHETIC) != 0);
    pthread_mutex_lock(&M.mu);
    int decoding = !s->closed && s->state == ST_FETCHING;
    if (decoding) {
        s->state    = ST_DECODING;
        s->full_res = full_res;
    }
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
    if (decoding) wire_ev_develop(s->id, "decoding", NULL, full_res);

    lens = hasp ? lens : src->default_lens;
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
        pthread_mutex_lock(&M.mu);
        int closed = s->closed || app_stopping();
        if (!closed) wait_slice(0.5);
        pthread_mutex_unlock(&M.mu);
        if (closed) goto out;
    }
    finish_warm(s, src, be, full_res, 1);
out:
    src_release_ex(src, 1);
    pthread_mutex_lock(&M.mu);
    fg_end_locked();
    sess_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
    return NULL;
}

static int new_id(char out[24])
{
    unsigned char b[8];
    if (app_random_bytes(b, sizeof b) != 0) return -1;
    snprintf(out, 24, "s_%02x%02x%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    return 0;
}

static int copy_asset(dv_asset *dst, const dv_asset *x)
{
    *dst                 = *x;
    dst->name            = strdup(x->name ? x->name : "");
    dst->file_name       = strdup(x->file_name ? x->file_name : "");
    dst->stored_path     = strdup(x->stored_path ? x->stored_path : "");
    dst->captured_at     = strdup(x->captured_at ? x->captured_at : "");
    dst->imported_at     = strdup(x->imported_at ? x->imported_at : "");
    dst->edit_json       = NULL;
    dst->edit_updated_at = NULL;
    if (!dst->name || !dst->file_name || !dst->stored_path || !dst->captured_at || !dst->imported_at) {
        dv_asset_free(dst);
        return -1;
    }
    return 0;
}

/* Returns a referenced session for the asset: instant synchronous ready on a hot in-memory
 * cache hit (prefetched or revisited), otherwise starts warm() and yields conflicting prefetch. */
static dv_sess *sess_open(const dv_asset *x, const char *params)
{
    int      hasp      = params != NULL;
    uint32_t want_lens = hasp ? lens_of(params) : OKP_LENS_ALL;

    pthread_mutex_lock(&M.mu);
    for (dv_sess *s = M.sess; s; s = s->next) {
        if (s->x.id == x->id) {
            if (s->state != ST_FAILED) {
                s->last = dv_mono();
                s->refs++;
                pthread_mutex_unlock(&M.mu);
                return s;
            }
            sess_close_locked(s); /* opening again retries a failed session */
            break;
        }
    }
    dv_sess *s = calloc(1, sizeof *s);
    if (!s || new_id(s->id) < 0 || copy_asset(&s->x, x) < 0 ||
        (params && !(s->init_params = strdup(params)))) {
        if (s) sess_free(s);
        pthread_mutex_unlock(&M.mu);
        return NULL;
    }
    s->last = dv_mono();

    /* Fast path: exact preview base already ready in M.bases (prefetched or recent). */
    dv_src  *hot_src  = NULL;
    dv_base *hot_base = NULL;
    int      hot       = find_hot_preview_locked(x, want_lens, hasp, &hot_src, &hot_base);
    int      hot_proxy = hot && hot_src->is_proxy;
    int      init_full = 1;
    if (hot) {
        s->src      = hot_src;
        s->preview  = hot_base;
        s->state    = ST_READY;
        s->full_res = hot_proxy ? 0 : (((okp_capabilities() & OKP_CAP_BASE) != 0) ||
                                       ((hot_src->info.flags & OKP_IMG_SYNTHETIC) != 0));
        init_full   = s->full_res;
        s->refs     = 2; /* table + caller */
    } else {
        s->state    = ST_FETCHING;
        s->full_res = 1;
        s->refs     = 3; /* table + warm thread + caller */
        fg_begin_locked();
        /* Preempt background prefetch of OTHER assets so foreground gets 100% network + CPU.
         * If prefetch is already warming THIS asset, keep it so warm() shares its progress! */
        pf_yield_locked(x->file_sha, 1);
    }

    s->next = M.sess;
    M.sess  = s;
    M.nsess++;
    while (M.nsess > MAX_SESSIONS) {
        dv_sess *lru = NULL;
        for (dv_sess *o = M.sess; o; o = o->next)
            if (o != s && (!lru || o->last < lru->last)) lru = o;
        if (!lru) break;
        sess_close_locked(lru);
    }
    pthread_mutex_unlock(&M.mu);

    if (hot) {
        int local_st = 1;
        if (hot_proxy) {
            local_st = original_local_status(M.a, x);
            if (local_st == 1) {
                init_full = 1;
                pthread_mutex_lock(&M.mu);
                if (!s->closed) s->full_res = 1;
                pthread_mutex_unlock(&M.mu);
            }
        }
        wire_ev_develop(s->id, "ready", NULL, init_full);
        if (!hot_proxy) proxy_schedule(hot_base);
        else maybe_probe_remote(s, local_st);
        return s;
    }

    wire_ev_develop(s->id, "fetching", NULL, 1);
    if (spawn_detached(warm, s) != 0) {
        dv_fail f;
        set_fail(&f, 503, "unavailable", "cannot start a thread");
        sess_fail(s, &f);
        pthread_mutex_lock(&M.mu);
        fg_end_locked();
        sess_unref_locked(s);
        pthread_mutex_unlock(&M.mu);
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
    while ((s->state == ST_FETCHING || (s->state == ST_DECODING && s->src && s->src->is_proxy)) && !s->closed &&
           dv_mono() - t0 < OPEN_WAIT)
        wait_slice(0.02);
    int      state    = s->state;
    dv_fail  fail     = s->fail;
    int      full_res = s->full_res;
    dv_src  *src      = s->src && s->src->state == 1 ? s->src : NULL;
    int      pscale   = s->preview ? s->preview->scale : 0;
    if (src) {
        src->refs++;
        src->fg_refs++;
    }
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
    ds             caps     = {0};
    if (src) {
        info     = src->info;
        defaults = strdup(src->defaults);
        if (!src->is_proxy)
            full_res = ((okp_capabilities() & OKP_CAP_BASE) != 0) || ((info.flags & OKP_IMG_SYNTHETIC) != 0);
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
        full_res         = (okp_capabilities() & OKP_CAP_BASE) != 0;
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
    return f->superseded || f->gone || app_stopping();
}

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
        wait_slice(0.05);
    if (s->closed) f->gone = 1;
    int     cancelled = flight_cancelled(f), state = s->state;
    dv_fail fail      = s->fail;
    if (!cancelled && state == ST_READY) {
        *src  = s->src;
        *prev = s->preview;
        (*src)->refs++;
        (*src)->fg_refs++;
        (*prev)->refs++;
        (*prev)->fg_refs++;
    }
    pthread_mutex_unlock(&M.mu);
    if (cancelled) return flight_error(res, f);
    if (state == ST_FAILED) return send_fail(res, &fail);
    if (state != ST_READY)
        return dv_error(res, 503, "not_ready", "the photo is still being fetched or decoded", NULL);
    return 1;
}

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
        if (prev && sc == prev->scale && base_lens_eq(src, lens, prev->lens)) {
            pthread_mutex_lock(&M.mu);
            prev->refs++;
            prev->fg_refs++;
            prev->last = dv_mono();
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

/* Opens the original on demand for a proxy-backed session (caches in s->full). */
static int sess_ensure_full(dv_sess *s, dv_flight *f, dv_src **out, dv_fail *fail)
{
    *out = NULL;
    pthread_mutex_lock(&M.mu);
    if (s->closed) {
        f->gone = 1;
        pthread_mutex_unlock(&M.mu);
        return BG_CANCEL;
    }
    if (s->full) {
        *out = s->full;
        (*out)->refs++;
        (*out)->fg_refs++;
        pthread_mutex_unlock(&M.mu);
        return BG_OK;
    }
    pf_yield_locked(s->x.file_sha, 1);
    pthread_mutex_unlock(&M.mu);

    dv_src *full = src_get_ex(M.a, &s->x, 1);
    if (!full) {
        set_fail(fail, 503, "unavailable", "out of memory");
        return BG_FAIL;
    }
    int wr = dv_src_wait_ex(full, flight_cancelled, f, fail);
    if (wr == -2) {
        src_release_ex(full, 1);
        return BG_CANCEL;
    }
    if (wr < 0) {
        src_release_ex(full, 1);
        if (strcmp(fail->code, "root_offline") == 0) sess_set_full_res(s, 0);
        return BG_FAIL;
    }
    pthread_mutex_lock(&M.mu);
    if (s->closed) {
        f->gone = 1;
        pthread_mutex_unlock(&M.mu);
        src_release_ex(full, 1);
        return BG_CANCEL;
    }
    if (!s->full) {
        s->full = full;
        full->refs++;
        full->fg_refs++;
    }
    pthread_mutex_unlock(&M.mu);
    sess_set_full_res(s, 1);
    *out = full;
    return BG_OK;
}

/* Base resolution for a foreground session request (original or proxy-backed). */
static int sess_base(dv_sess *s, dv_src *src, dv_base *prev, int want, uint32_t lens, int allow_proxy_fallback,
                     dv_flight *f, dv_base **out, dv_fail *fail)
{
    if (!src->is_proxy) return base_at(src, prev, want, lens, f, out, fail);
    if (want >= prev->scale && proxy_lens_matches(src, lens)) {
        pthread_mutex_lock(&M.mu);
        prev->refs++;
        prev->fg_refs++;
        prev->last = dv_mono();
        pthread_mutex_unlock(&M.mu);
        *out = prev;
        return BG_OK;
    }
    dv_src *full = NULL;
    int     sr   = sess_ensure_full(s, f, &full, fail);
    if (sr == BG_CANCEL) return BG_CANCEL;
    if (sr != BG_OK) {
        if (allow_proxy_fallback && strcmp(fail->code, "root_offline") == 0 && want > 1 &&
            proxy_lens_matches(src, lens)) {
            pthread_mutex_lock(&M.mu);
            prev->refs++;
            prev->fg_refs++;
            prev->last = dv_mono();
            pthread_mutex_unlock(&M.mu);
            *out = prev;
            return BG_OK;
        }
        return BG_FAIL;
    }
    int r = base_at(full, NULL, want, lens, f, out, fail);
    if (r == BG_OK && (*out)->scale == first_preview_scale(full)) proxy_schedule(*out);
    src_release_ex(full, 1);
    return r;
}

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

static int send_bytes(const ok_request *req, ok_response *res, const char *mime, const void *data, size_t n)
{
    if (ok_res_bytes(res, 200, mime, data, n) == 0) return 0;
    if (!M.a || !M.a->temp_dir) return -1;
    int fd = app_open_tmpfile_dir(M.a->temp_dir);
    if (fd < 0 && M.a->layout == APP_LAYOUT_GO && M.a->cache_dir)
        fd = app_open_tmpfile_dir(M.a->cache_dir);
    if (fd < 0) return -1;
    const uint8_t *p    = data;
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
    pthread_mutex_lock(&M.mu);
    fg_begin_locked();
    pf_yield_locked(NULL, 0); /* stop any speculative CPU base build during interactive render */
    pthread_mutex_unlock(&M.mu);

    int         superseded, rc = 0;
    dv_flight  *f    = latest_begin(s, &s->render, seq, &superseded);
    dv_src     *src  = NULL;
    dv_base    *prev = NULL, *be = NULL;
    okp_params *p    = NULL;
    uint8_t    *px   = NULL;
    jbuf        jb   = {0};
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
    uint32_t dw, dh;
    dv_developed_size(src->info.width, src->info.height, src->info.orientation, p, v->no_crop, &dw, &dh);
    int want = prev->scale;
    for (int sc = prev->scale; sc >= 1; sc /= 2) {
        want = sc;
        if (v->w * dw / sc >= v->out_w && v->h * dh / sc >= v->out_h) break;
    }
    dv_fail fail;
    int     r = sess_base(s, src, prev, want, okp_params_lens_flags(p), 1, f, &be, &fail);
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
    if (st == OKP_OK && cancelled) st = OKP_E_CANCELLED;
    if (st != OKP_OK) {
        rc = run_error(res, f, st, &e);
        goto out;
    }
    if (send_bytes(req, res, jpeg ? "image/jpeg" : "application/octet-stream", jpeg ? (void *)jb.p : (void *)px,
                   jpeg ? jb.n : n) != 0) {
        rc = dv_internal(res);
        goto out;
    }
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
    pthread_mutex_lock(&M.mu);
    fg_end_locked();
    sess_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
    return rc;
}

int dv_histogram(app *a, const ok_request *req, ok_response *res, const char *sid, long long seq,
                 const char *params_json, size_t params_len)
{
    dv_sess *s = sess_lookup(sid);
    if (!s) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    pthread_mutex_lock(&M.mu);
    fg_begin_locked();
    pf_yield_locked(NULL, 0);
    pthread_mutex_unlock(&M.mu);

    int         superseded, rc = 0;
    dv_flight  *f          = latest_begin(s, &s->hist, seq, &superseded);
    dv_src     *src        = NULL;
    dv_base    *prev       = NULL, *be = NULL;
    okp_params *p          = NULL;
    uint32_t (*hist)[256]  = NULL;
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
    int     r = sess_base(s, src, prev, prev->scale, okp_params_lens_flags(p), 0, f, &be, &fail);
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
    ds               d       = {0};
    static const int chan[4] = {2, -1, 1, 3};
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
    pthread_mutex_lock(&M.mu);
    fg_end_locked();
    sess_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
    return rc;
}

int dv_wbpick(app *a, const ok_request *req, ok_response *res, const char *sid, const char *params_json,
              size_t params_len, double x, double y, int no_crop)
{
    dv_sess *s = sess_lookup(sid);
    if (!s) return dv_error(res, 404, "session_gone", "the Develop session is closed; open it again", NULL);
    pthread_mutex_lock(&M.mu);
    fg_begin_locked();
    pf_yield_locked(NULL, 0);
    pthread_mutex_unlock(&M.mu);

    dv_flight  *f    = calloc(1, sizeof *f);
    dv_src     *src  = NULL;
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
    int     r = sess_base(s, src, prev, prev->scale, okp_params_lens_flags(p), 0, f, &be, &fail);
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
    pthread_mutex_lock(&M.mu);
    fg_end_locked();
    sess_unref_locked(s);
    pthread_mutex_unlock(&M.mu);
    return rc;
}

/* ---- bounded latest-wins background prefetch -------------------------------------------- */

typedef struct pf_ctx {
    uint64_t  gen;
    long long id;
    double    deadline;
    int       preempted;
} pf_ctx;

static int pf_id_wanted_locked(long long id)
{
    for (size_t i = 0; i < M.pf_n; i++)
        if (M.pf_ids[i] == id) return 1;
    return 0;
}

/* Called with M.mu held. Cancels if daemon is stopping, deadline passed, or generation moved
 * on to a window that no longer wants c->id (overlapping windows keep in-flight downloads). */
static int pf_cancelled_src(void *arg)
{
    pf_ctx *c = arg;
    if (app_stopping() || dv_mono() > c->deadline) return 1;
    if (M.pf_gen != c->gen && !pf_id_wanted_locked(c->id)) return 1;
    return 0;
}

/* Called with M.mu held while building a speculative base: also yields immediately to foreground. */
static int pf_cancelled_base(void *arg)
{
    pf_ctx *c = arg;
    if (app_stopping() || dv_mono() > c->deadline) return 1;
    if (M.pf_gen != c->gen && !pf_id_wanted_locked(c->id)) return 1;
    if (M.fg_active > 0) {
        c->preempted = 1;
        return 1;
    }
    return 0;
}

/* Checks O(1) under M.mu whether a ready preview base already exists for x (original or proxy),
 * touching its LRU timestamp so it stays warm. */
static int pf_already_warm_locked(const dv_asset *x, uint32_t want_lens, int has_params)
{
    char     okey[96], pkey[96];
    uint32_t sw, sh;
    int      is_real = 0;
    src_key_only(x, okey, &is_real, &sw, &sh);
    int has_sha = is_real && strlen(x->file_sha) == 64;
    if (has_sha) snprintf(pkey, sizeof pkey, "proxy:%s", x->file_sha);

    const char *keys[2] = {okey, has_sha ? pkey : NULL};
    for (int k = 0; k < 2; k++) {
        if (!keys[k]) continue;
        for (dv_src *s = M.srcs; s; s = s->next) {
            if (s->state != 1 || s->abandoned || strcmp(s->key, keys[k]) != 0) continue;
            uint32_t eff = has_params ? want_lens : s->default_lens;
            int      sc  = first_preview_scale(s);
            if (s->is_proxy && ((int)s->proxy_key.scale != sc || !proxy_lens_matches(s, eff))) continue;
            for (dv_base *b = M.bases; b; b = b->next) {
                if (b->state == 1 && !b->retiring && b->src == s && b->scale == sc && base_lens_eq(s, b->lens, eff)) {
                    b->last = dv_mono();
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int pf_wait_idle_locked(uint64_t gen, double batch_time, double deadline)
{
    for (;;) {
        if (app_stopping() || M.pf_gen != gen || dv_mono() > deadline) return -1;
        if (M.fg_active > 0 || M.busy >= M.slots) {
            wait_slice(0.05);
            continue;
        }
        /* If foreground ran AFTER this prefetch batch was queued (e.g. interactive slider drag),
         * wait briefly for quiet so we never thrash between slider ticks. */
        if (M.fg_last_end > batch_time) {
            double left = PF_QUIET_AFTER_FG - (dv_mono() - M.fg_last_end);
            if (left > 0.002) {
                wait_slice(left);
                continue;
            }
        }
        return 0;
    }
}

/* Warms one asset in the background. Returns 0 done/skipped, 1 preempted (caller may retry). */
static int pf_warm_one(long long id, uint64_t gen, double batch_time, double deadline)
{
    dv_asset x;
    if (dv_db_asset(M.a, id, &x) != 0) return 0;
    if (x.reason[0] || x.trashed) {
        dv_asset_free(&x);
        return 0;
    }
    int      hasp      = x.edit_json != NULL;
    uint32_t want_lens = hasp ? lens_of(x.edit_json) : OKP_LENS_ALL;

    pthread_mutex_lock(&M.mu);
    int skip = app_stopping() || M.pf_gen != gen || pf_already_warm_locked(&x, want_lens, hasp);
    for (dv_sess *s = M.sess; !skip && s; s = s->next)
        if (s->x.id == id) skip = 1;
    if (!skip) M.pf_active_id = id;
    pthread_mutex_unlock(&M.mu);
    if (skip) {
        dv_asset_free(&x);
        return 0;
    }

    int      preempted = 0;
    pf_ctx   pctx      = {gen, id, deadline, 0};
    dv_src  *src       = NULL;
    dv_base *be        = NULL;
    dv_fail  f         = {0};

    /* 1. Matching SSD .okpx proxy: warm its base without touching the original or OKDisk. */
    if ((src = proxy_open_for(M.a, &x, want_lens, !hasp, 1)) != NULL) {
        pthread_mutex_lock(&M.mu);
        int    idle = pf_wait_idle_locked(gen, batch_time, deadline) == 0;
        double bt   = M.pf_batch_time > batch_time ? M.pf_batch_time : batch_time;
        pthread_mutex_unlock(&M.mu);
        if (idle) {
            int r = base_get_ex(src, (int)src->proxy_key.scale, src->proxy_key.lens, 1, bt,
                                pf_cancelled_base, &pctx, &be, &f);
            if (r == BG_OK) base_release_ex(be, 0);
            else if (r == BG_CANCEL) {
                pthread_mutex_lock(&M.mu);
                if (pctx.preempted || (M.pf_gen == gen && !app_stopping() && dv_mono() <= deadline)) preempted = 1;
                pthread_mutex_unlock(&M.mu);
            }
        }
        src_release_ex(src, 0);
        goto done;
    }

    /* 2. Open original asynchronously (cancellable via M.pf_src -> md_cancel -> od_cancel). */
    src = src_get_ex(M.a, &x, 0);
    if (!src) goto done;
    pthread_mutex_lock(&M.mu);
    if (src->opening && src->fg_refs == 0) M.pf_src = src;
    pthread_mutex_unlock(&M.mu);

    int wr = dv_src_wait_ex(src, pf_cancelled_src, &pctx, NULL);
    pthread_mutex_lock(&M.mu);
    if (M.pf_src == src) M.pf_src = NULL;
    int    was_abandoned = src->abandoned;
    int    same_gen      = M.pf_gen == gen && !app_stopping();
    int    still_wanted  = pf_id_wanted_locked(id) && !app_stopping();
    double bt            = M.pf_batch_time > batch_time ? M.pf_batch_time : batch_time;
    pthread_mutex_unlock(&M.mu);
    if (wr != 0) {
        if (was_abandoned && same_gen) preempted = 1;
        src_release_ex(src, 0);
        goto done;
    }

    /* Yield before CPU-heavy RAW demosaic if foreground became active while fetching. */
    pthread_mutex_lock(&M.mu);
    if (M.fg_active > 0 || M.busy >= M.slots || (!same_gen && !still_wanted)) {
        if (same_gen) preempted = 1;
        pthread_mutex_unlock(&M.mu);
        src_release_ex(src, 0);
        goto done;
    }
    pthread_mutex_unlock(&M.mu);

    uint32_t eff_lens = hasp ? want_lens : src->default_lens;
    int      sc       = first_preview_scale(src);
    int      r        = base_get_ex(src, sc, eff_lens, 1, bt, pf_cancelled_base, &pctx, &be, &f);
    if (r == BG_OK) base_release_ex(be, 0);
    else if (r == BG_CANCEL) {
        pthread_mutex_lock(&M.mu);
        if (pctx.preempted || (M.pf_gen == gen && !app_stopping() && dv_mono() <= deadline)) preempted = 1;
        pthread_mutex_unlock(&M.mu);
    }
    src_release_ex(src, 0);

done:
    pthread_mutex_lock(&M.mu);
    if (M.pf_active_id == id) M.pf_active_id = 0;
    pthread_mutex_unlock(&M.mu);
    dv_asset_free(&x);
    return preempted;
}

static void *pf_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&M.mu);
        while (!M.pf_pending && !app_stopping()) wait_slice(1.0);
        if (app_stopping()) {
            M.pf_started = 0;
            pthread_mutex_unlock(&M.mu);
            return NULL;
        }
        uint64_t  gen        = M.pf_gen;
        size_t    n          = M.pf_n;
        double    batch_time = M.pf_batch_time;
        long long ids[MAX_PREFETCH_IDS];
        memcpy(ids, M.pf_ids, n * sizeof ids[0]);
        M.pf_pending = 0;
        pthread_mutex_unlock(&M.mu);

        dv_sweep();
        double deadline = dv_mono() + PF_BATCH_TIMEOUT;
        for (size_t i = 0; i < n; i++) {
            int retries = 0;
            for (;;) {
                pthread_mutex_lock(&M.mu);
                int ok = pf_wait_idle_locked(gen, batch_time, deadline) == 0;
                pthread_mutex_unlock(&M.mu);
                if (!ok) break;
                int preempted = pf_warm_one(ids[i], gen, batch_time, deadline);
                if (!preempted || ++retries >= PF_MAX_RETRIES) break;
            }
            pthread_mutex_lock(&M.mu);
            int stale = app_stopping() || M.pf_gen != gen || dv_mono() > deadline;
            pthread_mutex_unlock(&M.mu);
            if (stale) break;
        }
    }
}

/* Non-blocking latest-wins background prefetch: replaces target list, cancels stale work not in
 * the new target list, wakes the single background worker, and returns immediately (204). */
int dv_prefetch(app *a, const long long *ids, size_t n)
{
    (void)a;
    if (n == 0 || n > MAX_PREFETCH_IDS || app_stopping()) return 0;
    pthread_mutex_lock(&M.mu);
    M.pf_gen++;
    M.pf_n          = n;
    M.pf_batch_time = dv_mono();
    memcpy(M.pf_ids, ids, n * sizeof ids[0]);
    M.pf_pending = 1;

    /* Keep in-progress warmup if its asset is still in the new lookahead window; otherwise cancel. */
    int keep_active = 0;
    if (M.pf_active_id > 0) {
        for (size_t i = 0; i < n; i++)
            if (ids[i] == M.pf_active_id) {
                keep_active = 1;
                break;
            }
    }
    if (!keep_active) pf_yield_locked(NULL, 1);

    if (!M.pf_started) {
        if (spawn_detached(pf_worker_main, NULL) == 0) M.pf_started = 1;
    }
    pthread_cond_broadcast(&M.cv);
    pthread_mutex_unlock(&M.mu);
    return 0;
}
