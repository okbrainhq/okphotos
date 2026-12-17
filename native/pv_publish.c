/* pv_publish.c - shared previews on the previews root of a served Go library (pv.h).
 *
 * The okphotosd counterpart is internal/sharedpreview (Engine.Ensure, Warm, the APP15 format) and
 * internal/server/storageapi/previews.go (the build job, warm, the async publisher), over
 * internal/fsx (ReplacePreview, FetchBatch). What this file does, and what it does not:
 *
 *  - publish: for an asset (current id, sha256 and edit_rev, Supported), read both shared objects
 *    (OKDisk: one batch read; local: two confined reads); an object whose marker names this
 *    sha/kind/edit_rev/format is current and skipped; a missing, stale or corrupt one is
 *    republished from the local CACHE rendition (thumbs|previews/ab/cd/<sha>-<rev>.jpg) wrapped in
 *    the marker, after the asset is checked to be unchanged once more. Writes: OKDisk replace
 *    (od_replace_mem: atomic, the server allows it only for previews roots and these exact paths,
 *    the parent is made once on "missing"); a local root as fsx.replaceLocal: confined mkdir
 *    (0755), a temp `.<name>.part-x<8hex>` (0644) in the destination directory, fsync, close, the
 *    destination re-checked (absent or a regular file), the root's marker re-checked, rename over
 *    exactly that path, fsync of the directory. Nothing else on the root is written or removed.
 *  - a rendition missing from CACHE is rendered from the original when sharedpreview.CanGenerate
 *    allows it (an undeveloped RAW, a camera JPEG), as Engine.Ensure's renderFallback: rendition.c
 *    (rendition_render) makes it and keeps it in CACHE, its original found by app_open_original
 *    (the inbox copy, the SSD copy, or fetched from a local or authorized okdisk:// tier root and
 *    checked against the catalog's file SHA-256: md_original.c), so a cold CACHE is no obstacle.
 *    A failed render is the asset's failure (unless it changed meanwhile: skipped cleanly); a
 *    rendition that cannot be generated (a TIFF scan, a RAW with a develop_reason) is reported
 *    (build result `unrendered`, the asset counted in `skipped`). Nothing is ever faked.
 *  - warm: shared thumbnails only, verified (marker and payload hash) and stripped, into the local
 *    CACHE (temp in CACHE/tmp, fsync, rename, older revs of the asset removed, as cache.Writer);
 *    never reads originals; a no-op when the previews root is unset or not online.
 *
 * An unauthorized okdisk:// root is offline and never contacted (go_config.h). Locks: G.mu (this
 * module's queue and job state) is never held while taking a->mu; G.pub serializes the publishing
 * of one asset at a time across the build job and the publisher (never held with G.mu); a->mu only
 * around single catalog reads. */
#define _GNU_SOURCE 1

#include "pv.h"
#include "plat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "go_config.h"
#include "od_client.h"
#include "rendition.h"

#define PV_MAX_OBJECT (16u << 20) /* a shared object or a cache rendition (fsx batch payload limit) */
#define PV_PAGE 128               /* previewBuildPageSize */
#define PV_MAX_WARM 64            /* DefaultMaxWarmAssets */
#define PV_MAX_QUEUE 65536        /* pv_schedule: ids waiting */
#define PV_ONLINE_SECS 5          /* fsx MarkerTTL: the root is re-checked at most this often */
#define PV_THUMB_BATCH 32         /* sharedpreview.DefaultThumbBatchSize */
#define PV_PREVIEW_BATCH 8        /* sharedpreview.DefaultPreviewBatchSize */
#define PV_MAX_BATCHES 2          /* sharedpreview.DefaultMaxConcurrentBatches */
#define PV_MAX_PENDING 128        /* bounded queued coalesced GET misses */
#define PV_COALESCE_MS 2          /* sharedpreview.DefaultCoalesceWindow */
#define PV_WAIT_MS 15000          /* bounded wait for joined warm / coalesced batch */

#ifdef APP_TEST_HOOKS
/* Test builds only (okphotos-native-hooks): PV_TEST_DELAY_MS=N waits N ms before each asset of a
 * previews_build job, so a test can cancel it midway; PV_TEST_WARM_DELAY_MS=N waits N ms after
 * pv_post_warm registers pending flights, so a test can deterministically join warm with GET. */
static void pv_test_delay(void)
{
    const char *s = getenv("PV_TEST_DELAY_MS");
    if (s && atoi(s) > 0)
        usleep((useconds_t)atoi(s) * 1000);
}
static void pv_test_warm_delay(void)
{
    const char *s = getenv("PV_TEST_WARM_DELAY_MS");
    if (s && atoi(s) > 0)
        usleep((useconds_t)atoi(s) * 1000);
}
#else
#define pv_test_delay() ((void)0)
#define pv_test_warm_delay() ((void)0)
#endif

/* ---- APP15 OKPREV v1 (internal/sharedpreview/format.go) ------------------------------------- */

#define PV_MAGIC "OKPREV"
#define PV_PAYLOAD 66 /* magic 6 + version 2 + kind 1 + flags 1 + rev 8 + sha 32 + sum 16 */

typedef struct pv_scan {
    size_t insert;      /* after SOI, or after an immediate APP0 */
    size_t ms, me;      /* our APP15 segment [ms, me) when has */
    const uint8_t *body; /* its body (after the length) */
    size_t blen;
    int has;
} pv_scan;

/* scanJPEGHeaders: SOI .. first SOS framing, EOI at the end, the OKPREV segment, the insert point. */
static int pv_scan_headers(const uint8_t *d, size_t n, pv_scan *s)
{
    memset(s, 0, sizeof *s);
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8 || d[n - 2] != 0xFF || d[n - 1] != 0xD9)
        return PV_FMT_CORRUPT;
    s->insert = 2;
    size_t pos = 2;
    int first = 1;
    while (pos < n) {
        size_t seg = pos;
        if (d[pos] != 0xFF)
            return PV_FMT_CORRUPT;
        while (pos < n && d[pos] == 0xFF)
            pos++;
        if (pos >= n)
            return PV_FMT_CORRUPT;
        uint8_t mk = d[pos++];
        if (mk == 0x00 || mk == 0xD8 || mk == 0xD9 || mk == 0x01 || (mk >= 0xD0 && mk <= 0xD7))
            return PV_FMT_CORRUPT;
        if (pos + 2 > n)
            return PV_FMT_CORRUPT;
        size_t len = ((size_t)d[pos] << 8) | d[pos + 1];
        if (len < 2 || pos + len > n)
            return PV_FMT_CORRUPT;
        size_t end = pos + len;
        if (mk == 0xDA)
            return end + 2 > n ? PV_FMT_CORRUPT : 0;
        if (first && mk == 0xE0)
            s->insert = end;
        first = 0;
        if (mk == 0xEF && len - 2 >= 6 && memcmp(d + pos + 2, PV_MAGIC, 6) == 0) {
            if (s->has)
                return PV_FMT_CORRUPT; /* duplicate freshness marker */
            s->has = 1;
            s->ms = seg;
            s->me = end;
            s->body = d + pos + 2;
            s->blen = len - 2;
        }
        pos = end;
    }
    return PV_FMT_CORRUPT; /* missing SOS */
}

/* validateCleanJPEG: what image/jpeg.DecodeConfig needs. Markers up to the first SOS: SOF0-2 with
 * 8-bit precision, 1, 3 or 4 components and positive dimensions; DHT, DQT, DRI, APPn and COM are
 * skipped; any other marker, or SOS before a SOF, is refused. */
static int pv_valid_clean(const uint8_t *d, size_t n)
{
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
        return PV_FMT_CORRUPT;
    size_t pos = 2;
    while (pos < n) {
        if (d[pos] != 0xFF) { /* extraneous data before a marker */
            pos++;
            continue;
        }
        while (pos < n && d[pos] == 0xFF)
            pos++;
        if (pos >= n)
            return PV_FMT_CORRUPT;
        uint8_t mk = d[pos++];
        if (mk == 0x00 || (mk >= 0xD0 && mk <= 0xD7))
            continue;
        if (mk == 0xD9 || mk == 0xDA || pos + 2 > n)
            return PV_FMT_CORRUPT;
        size_t len = ((size_t)d[pos] << 8) | d[pos + 1];
        if (len < 2 || pos + len > n)
            return PV_FMT_CORRUPT;
        const uint8_t *b = d + pos + 2;
        size_t bl = len - 2;
        if (mk == 0xC0 || mk == 0xC1 || mk == 0xC2) {
            if (bl < 6)
                return PV_FMT_CORRUPT;
            unsigned h = ((unsigned)b[1] << 8) | b[2], w = ((unsigned)b[3] << 8) | b[4], nc = b[5];
            if (b[0] != 8 || (nc != 1 && nc != 3 && nc != 4) || bl != 6 + 3 * (size_t)nc || w == 0 || h == 0)
                return PV_FMT_CORRUPT;
            return 0;
        }
        if (!(mk == 0xC4 || mk == 0xDB || mk == 0xDD || mk == 0xFE || (mk >= 0xE0 && mk <= 0xEF)))
            return PV_FMT_CORRUPT;
        pos += len;
    }
    return PV_FMT_CORRUPT;
}

int pv_valid_raw(const uint8_t *data, size_t n)
{
    pv_scan s;
    return data && pv_scan_headers(data, n, &s) == 0 && pv_valid_clean(data, n) == 0;
}

static void pv_be16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* data without [ms, me) (malloc'd). */
static uint8_t *pv_cut(const uint8_t *d, size_t n, size_t ms, size_t me, size_t *outn)
{
    uint8_t *o = malloc(n - (me - ms) + 1);
    if (!o)
        return NULL;
    memcpy(o, d, ms);
    memcpy(o + ms, d + me, n - me);
    *outn = n - (me - ms);
    return o;
}

int pv_wrap(const uint8_t *raw, size_t n, const pv_meta *m, uint8_t **out, size_t *outn)
{
    *out = NULL;
    *outn = 0;
    if (!m || m->edit_rev < 0 || (m->kind != PV_KIND_THUMB && m->kind != PV_KIND_PREVIEW))
        return PV_FMT_INVALID;
    pv_scan s;
    int r = pv_scan_headers(raw, n, &s);
    if (r)
        return r;
    const uint8_t *clean = raw;
    size_t cn = n, ins = s.insert;
    uint8_t *cut = NULL;
    if (s.has) {
        if (!(cut = pv_cut(raw, n, s.ms, s.me, &cn)))
            return PV_FMT_NOMEM;
        clean = cut;
        if (ins > s.ms)
            ins -= s.me - s.ms;
    }
    if ((r = pv_valid_clean(clean, cn)) != 0) {
        free(cut);
        return r;
    }
    uint8_t sum[32], seg[4 + PV_PAYLOAD];
    od_sha256(clean, cn, sum);
    seg[0] = 0xFF;
    seg[1] = 0xEF;
    pv_be16(seg + 2, 2 + PV_PAYLOAD);
    memcpy(seg + 4, PV_MAGIC, 6);
    pv_be16(seg + 10, m->version ? m->version : PV_FORMAT_VERSION);
    seg[12] = (uint8_t)m->kind;
    seg[13] = 0;
    for (int i = 0; i < 8; i++)
        seg[14 + i] = (uint8_t)((unsigned long long)m->edit_rev >> (56 - 8 * i));
    memcpy(seg + 22, m->sha, 32);
    memcpy(seg + 54, sum, 16);
    uint8_t *o = malloc(cn + sizeof seg);
    if (!o) {
        free(cut);
        return PV_FMT_NOMEM;
    }
    memcpy(o, clean, ins);
    memcpy(o + ins, seg, sizeof seg);
    memcpy(o + ins + sizeof seg, clean + ins, cn - ins);
    *out = o;
    *outn = cn + sizeof seg;
    free(cut);
    return 0;
}

int pv_inspect(const uint8_t *data, size_t n, pv_meta *m, uint8_t **clean, size_t *cleann)
{
    *clean = NULL;
    *cleann = 0;
    memset(m, 0, sizeof *m);
    pv_scan s;
    int r = pv_scan_headers(data, n, &s);
    if (r)
        return r;
    if (!s.has)
        return pv_valid_clean(data, n) ? PV_FMT_CORRUPT : PV_FMT_STALE; /* missing freshness marker */
    if (s.blen < 8)
        return PV_FMT_CORRUPT;
    size_t cn;
    uint8_t *c = pv_cut(data, n, s.ms, s.me, &cn);
    if (!c)
        return PV_FMT_NOMEM;
    const uint8_t *b = s.body;
    unsigned ver = ((unsigned)b[6] << 8) | b[7];
    m->version = ver;
    if (ver != PV_FORMAT_VERSION)
        r = pv_valid_clean(c, cn) ? PV_FMT_CORRUPT : PV_FMT_STALE;
    else if (s.blen != PV_PAYLOAD || (b[8] != PV_KIND_THUMB && b[8] != PV_KIND_PREVIEW) || b[9] != 0 || (b[10] & 0x80))
        r = PV_FMT_CORRUPT; /* size, unknown kind, flags, negative edit_rev */
    if (r) {
        free(c);
        return r;
    }
    m->kind = b[8];
    unsigned long long rev = 0;
    for (int i = 0; i < 8; i++)
        rev = rev << 8 | b[10 + i];
    m->edit_rev = (long long)rev;
    memcpy(m->sha, b + 18, 32);
    uint8_t sum[32];
    od_sha256(c, cn, sum);
    if (memcmp(sum, b + 50, 16) != 0 || pv_valid_clean(c, cn) != 0) {
        free(c);
        return PV_FMT_CORRUPT;
    }
    *clean = c;
    *cleann = cn;
    return 0;
}

int pv_unwrap(const uint8_t *data, size_t n, int kind, const uint8_t sha[32], long long rev, uint8_t **clean,
              size_t *cleann)
{
    pv_meta m;
    int r = pv_inspect(data, n, &m, clean, cleann);
    if (r)
        return r;
    if (m.kind != kind || memcmp(m.sha, sha, 32) != 0 || m.edit_rev != rev) {
        free(*clean);
        *clean = NULL;
        *cleann = 0;
        return PV_FMT_STALE;
    }
    return 0;
}

/* ---- module state ---------------------------------------------------------------------------- */

static struct {
    pthread_mutex_t mu;  /* everything below */
    pthread_mutex_t pub; /* one asset is published at a time (engine.lockAsset, coarser) */
    long long build_id;  /* the running previews_build job, 0 when none */
    long long *q;        /* pv_schedule: ids waiting, in order, deduplicated */
    size_t qn, qcap;
    long long drain_id;  /* the previews_publish job draining q, 0 when none */
} G = {.mu = PTHREAD_MUTEX_INITIALIZER, .pub = PTHREAD_MUTEX_INITIALIZER};

/* ---- errors ---------------------------------------------------------------------------------- */

enum { PV_OK = 0, PV_MISS, PV_OFFLINE, PV_IO, PV_PERM, PV_CANCEL };

typedef struct pv_err {
    int cls;        /* PV_* */
    char code[32];  /* previewFailureOf: root_offline, io_error, source_missing, decode_failed, ... */
    char msg[400];
} pv_err;

static int pv_fail(pv_err *e, int cls, const char *code, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int pv_fail(pv_err *e, int cls, const char *code, const char *fmt, ...)
{
    if (e) {
        va_list ap;
        e->cls = cls;
        snprintf(e->code, sizeof e->code, "%s", code);
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static int pv_fail_errno(pv_err *e, int en, const char *what, const char *rel)
{
    if (en == ENOENT)
        return pv_fail(e, PV_MISS, "source_missing", "%s %s: %s", what, rel, strerror(en));
    int retry = en == EIO || en == ENOTCONN || en == ESTALE || en == ETIMEDOUT || en == ENOSPC || en == EAGAIN;
    return pv_fail(e, retry ? PV_IO : PV_PERM, retry ? "io_error" : "decode_failed", "%s %s: %s", what, rel, strerror(en));
}

static int pv_fail_od(pv_err *e, od_client *c, od_err oe, const char *what, const char *rel)
{
    const char *d = c ? od_last_detail(c) : "";
    int cls = PV_PERM;
    const char *code = "decode_failed";
    if (oe == OD_ENOENT)
        cls = PV_MISS, code = "source_missing";
    else if (oe == OD_ECANCELED)
        cls = PV_CANCEL, code = "cancelled";
    else if (od_err_class(oe) == OD_CLASS_OFFLINE)
        cls = PV_OFFLINE, code = "root_offline";
    else if (od_err_class(oe) == OD_CLASS_RETRYABLE)
        cls = PV_IO, code = "io_error";
    return pv_fail(e, cls, code, "%s %s: %s%s%s", what, rel, od_strerror(oe), d && d[0] ? ": " : "", d ? d : "");
}

/* ---- the previews root ----------------------------------------------------------------------- */

typedef struct pv_vol {
    int okdisk;
    int dirfd;           /* local: the root directory, its marker checked when opened */
    dev_t dev;
    ino_t ino;
    od_client *od;       /* okdisk: a client with this library's identity and role previews */
    time_t checked;      /* the last online check */
    char path[PATH_MAX]; /* as configured */
} pv_vol;

enum { PV_ROOT_ONLINE = 0, PV_ROOT_UNSET = 1, PV_ROOT_OFFLINE = 2 };

static void pv_vol_close(pv_vol *v)
{
    if (v->dirfd >= 0)
        close(v->dirfd);
    v->dirfd = -1;
    od_close(v->od);
    v->od = NULL;
}

/* The configured previews root, checked live (marker); an unauthorized okdisk:// root is never
 * contacted (app_root_get reports it offline). */
static int pv_vol_open(app *a, pv_vol *v, char *why, size_t cap)
{
    memset(v, 0, sizeof *v);
    v->dirfd = -1;
    why[0] = 0;
    app_root *r = malloc(sizeof *r);
    if (!r || app_root_get(a, "previews", r) != 0) {
        free(r);
        snprintf(why, cap, "the storage roots cannot be read");
        return PV_ROOT_OFFLINE;
    }
    int rc = PV_ROOT_OFFLINE;
    snprintf(v->path, sizeof v->path, "%s", r->path);
    if (r->state == APP_ROOT_UNSET) {
        snprintf(why, cap, "no previews root is configured");
        rc = PV_ROOT_UNSET;
    } else if (r->state != APP_ROOT_ONLINE) {
        snprintf(why, cap, "%s", r->why[0] ? r->why : "the previews root is not online");
    } else if (r->okdisk) {
        v->od = app_root_okdisk(a, "previews", why, cap);
        if (v->od) {
            v->okdisk = 1;
            rc = PV_ROOT_ONLINE;
        }
    } else {
        struct stat st;
        v->dirfd = open(r->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (v->dirfd >= 0 && fstat(v->dirfd, &st) == 0) {
            v->dev = st.st_dev;
            v->ino = st.st_ino;
            rc = PV_ROOT_ONLINE;
        } else {
            snprintf(why, cap, "opening %.200s: %s", r->dir, strerror(errno));
        }
    }
    v->checked = time(NULL);
    free(r);
    if (rc != PV_ROOT_ONLINE)
        pv_vol_close(v);
    return rc;
}

/* A fresh marker check (local: the same directory is still the online previews root). */
static int pv_vol_online(app *a, pv_vol *v, pv_err *e)
{
    v->checked = time(NULL);
    if (v->okdisk) {
        od_err oe = od_online(v->od);
        return oe == OD_OK ? 0 : pv_fail_od(e, v->od, oe, "checking", "the previews root");
    }
    app_root *r = malloc(sizeof *r);
    struct stat st;
    int ok = r && app_root_get(a, "previews", r) == 0 && r->state == APP_ROOT_ONLINE && !r->okdisk &&
             stat(r->dir, &st) == 0 && st.st_dev == v->dev && st.st_ino == v->ino;
    int rc = ok ? 0
                : pv_fail(e, PV_OFFLINE, "root_offline", "the previews root is not online: %s",
                          r && r->why[0] ? r->why : "it changed");
    free(r);
    return rc;
}

/* At most every PV_ONLINE_SECS (fsx MarkerTTL), as vol.Online(). */
static int pv_vol_online_ttl(app *a, pv_vol *v, pv_err *e)
{
    return time(NULL) - v->checked < PV_ONLINE_SECS ? 0 : pv_vol_online(a, v, e);
}

static const char *pv_shared_dir(int kind) { return kind == PV_KIND_THUMB ? "thumbnails" : "previews"; }
static const char *pv_cache_dir(int kind) { return kind == PV_KIND_THUMB ? "thumbs" : "previews"; }

/* sharedpreview.RelPath */
static void pv_rel(int kind, const char *sha, char out[96])
{
    snprintf(out, 96, "%s/%.2s/%s.jpg", pv_shared_dir(kind), sha, sha);
}

/* cache.relPath of Thumbs/Previews */
static void pv_cache_rel(int kind, const char *sha, long long rev, char out[128])
{
    snprintf(out, 128, "%s/%.2s/%.2s/%s-%lld.jpg", pv_cache_dir(kind), sha, sha + 2, sha, rev);
}

/* Reads a whole regular file from fd (at most PV_MAX_OBJECT bytes). 0, or -errno (EFBIG). */
static int pv_read_fd(int fd, uint8_t **out, size_t *n)
{
    struct stat st;
    *out = NULL;
    *n = 0;
    if (fstat(fd, &st) != 0)
        return -errno;
    if (!S_ISREG(st.st_mode))
        return -EINVAL;
    if (st.st_size > (off_t)PV_MAX_OBJECT)
        return -EFBIG;
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0 && (fl & O_NONBLOCK))
        fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    size_t cap = (size_t)st.st_size + 1, got = 0;
    uint8_t *b = malloc(cap);
    if (!b)
        return -ENOMEM;
    for (;;) {
        if (got == cap) {
            if (cap > PV_MAX_OBJECT) {
                free(b);
                return -EFBIG;
            }
            uint8_t *nb = realloc(b, cap * 2);
            if (!nb) {
                free(b);
                return -ENOMEM;
            }
            b = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, b + got, cap - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            int en = errno;
            free(b);
            return -en;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    if (got > PV_MAX_OBJECT) {
        free(b);
        return -EFBIG;
    }
    *out = b;
    *n = got;
    return 0;
}

/* Opens dir components of rel below root without following symlinks; mkdir (mode) the missing
 * ones when create. Returns the fd of the last directory, or -errno. */
static int pv_open_dirs(int root, const char *rel, int create, mode_t mode)
{
    int fd = dup(root);
    if (fd < 0)
        return -errno;
    const char *p = rel;
    while (*p) {
        const char *sl = strchr(p, '/');
        size_t n = sl ? (size_t)(sl - p) : strlen(p);
        char comp[NAME_MAX + 1];
        if (n == 0 || n > NAME_MAX) {
            close(fd);
            return -EINVAL;
        }
        memcpy(comp, p, n);
        comp[n] = 0;
        int nfd = openat(fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && create) {
            if (mkdirat(fd, comp, mode) != 0 && errno != EEXIST) {
                int en = errno;
                close(fd);
                return -en;
            }
            fsync(fd);
            nfd = openat(fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        int en = errno;
        close(fd);
        if (nfd < 0)
            return en == ELOOP ? -ENOTDIR : -en;
        fd = nfd;
        p = sl ? sl + 1 : p + n;
    }
    return fd;
}

/* A file of the local previews root: 0 (*out), or -1 with e (PV_MISS when absent). */
static int pv_local_read(pv_vol *v, const char *rel, uint8_t **out, size_t *n, pv_err *e)
{
    char dir[96];
    const char *name = strrchr(rel, '/');
    snprintf(dir, sizeof dir, "%.*s", (int)(name - rel), rel);
    int dfd = pv_open_dirs(v->dirfd, dir, 0, 0);
    if (dfd < 0)
        return pv_fail_errno(e, -dfd, "reading", rel);
    int fd = openat(dfd, name + 1, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int en = errno;
    close(dfd);
    if (fd < 0)
        return pv_fail_errno(e, en == ELOOP ? EINVAL : en, "reading", rel);
    int r = pv_read_fd(fd, out, n);
    close(fd);
    return r ? pv_fail_errno(e, -r, "reading", rel) : 0;
}

static void pv_token(char out[10])
{
    uint8_t b[4] = {0};
    if (app_random_bytes(b, sizeof b) != 0) {
        unsigned long x = (unsigned long)time(NULL) ^ (unsigned long)getpid() ^ (unsigned long)(uintptr_t)out;
        memcpy(b, &x, sizeof b);
    }
    snprintf(out, 10, "x%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
}

static int pv_write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* fsx.replaceLocal (see the top of this file). */
static int pv_local_replace(app *a, pv_vol *v, const char *rel, const uint8_t *data, size_t n, pv_err *e)
{
    char dir[96], part[NAME_MAX + 1], tok[10];
    const char *name = strrchr(rel, '/') + 1;
    snprintf(dir, sizeof dir, "%.*s", (int)(name - 1 - rel), rel);
    int dfd = pv_open_dirs(v->dirfd, dir, 1, 0755);
    if (dfd < 0)
        return pv_fail_errno(e, -dfd == ENOTDIR ? EINVAL : -dfd, "creating the directory of", rel);
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode)) {
            close(dfd);
            return pv_fail(e, PV_PERM, "decode_failed", "replacing %s: the destination is not a regular file", rel);
        }
    } else if (errno != ENOENT) {
        int en = errno;
        close(dfd);
        return pv_fail_errno(e, en, "replacing", rel);
    }
    pv_token(tok);
    snprintf(part, sizeof part, ".%s.part-%s", name, tok);
    int fd = openat(dfd, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        int en = errno;
        close(dfd);
        return pv_fail_errno(e, en, "creating a temp file for", rel);
    }
    int rc = 0;
    if (pv_write_all(fd, data, n) || fsync(fd)) {
        rc = pv_fail_errno(e, errno, "writing", rel);
        close(fd);
    } else if (close(fd)) {
        rc = pv_fail_errno(e, errno, "closing", rel);
    } else if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 ? !S_ISREG(st.st_mode) : errno != ENOENT) {
        rc = pv_fail(e, PV_PERM, "decode_failed", "replacing %s: the destination is not a regular file", rel);
    } else if (pv_vol_online(a, v, e)) {
        rc = -1;
    } else if (renameat(dfd, part, dfd, name) != 0) {
        rc = pv_fail(e, PV_PERM, "decode_failed", "renaming into %s: %s", rel, strerror(errno));
    } else {
        fsync(dfd);
        close(dfd);
        return 0;
    }
    unlinkat(dfd, part, 0);
    close(dfd);
    return rc;
}

static int pv_replace(app *a, pv_vol *v, const char *rel, const uint8_t *data, size_t n, pv_err *e)
{
    if (!v->okdisk)
        return pv_local_replace(a, v, rel, data, n, e);
    od_err oe = od_replace_mem(v->od, rel, data, n);
    return oe == OD_OK ? 0 : pv_fail_od(e, v->od, oe, "replacing", rel);
}

/* FetchBatch: n verified reads, results per index (data malloc'd, or err). Returns 0, or -1
 * with e when the batch itself failed (items not delivered keep PV_IO in their err). */
typedef struct pv_item {
    uint8_t *data;
    size_t len;
    pv_err err;
    int done;
} pv_item;

typedef struct pv_bctx {
    pv_item *it;
    size_t n;
    od_client *c;
    const char *const *rels;
} pv_bctx;

static int pv_batch_cb(void *arg, size_t index, const void *data, size_t len, od_err item_err)
{
    pv_bctx *b = arg;
    if (index >= b->n || b->it[index].done)
        return 0;
    pv_item *it = &b->it[index];
    it->done = 1;
    if (item_err != OD_OK) {
        /* isGenuineMissErr: missing or a checksum mismatch is a miss; the rest fails. */
        if (item_err == OD_ENOENT || item_err == OD_EMISMATCH)
            pv_fail(&it->err, PV_MISS, "source_missing", "%s: %s", b->rels[index], od_strerror(item_err));
        else
            pv_fail_od(&it->err, NULL, item_err, "reading", b->rels[index]);
        return 0;
    }
    it->data = malloc(len ? len : 1);
    if (!it->data) {
        pv_fail(&it->err, PV_IO, "io_error", "%s: out of memory", b->rels[index]);
        return 0;
    }
    memcpy(it->data, data, len);
    it->len = len;
    return 0;
}

static int pv_fetch(pv_vol *v, const char *const *rels, size_t n, pv_item *it, pv_err *e)
{
    memset(it, 0, n * sizeof *it);
    if (!v->okdisk) {
        for (size_t i = 0; i < n; i++) {
            it[i].done = 1;
            pv_local_read(v, rels[i], &it[i].data, &it[i].len, &it[i].err);
        }
        return 0;
    }
    pv_bctx b = {it, n, v->od, rels};
    od_err oe = od_batch(v->od, rels, n, pv_batch_cb, &b);
    if (oe != OD_OK) {
        pv_fail_od(e, v->od, oe, "reading", "shared previews");
        for (size_t i = 0; i < n; i++)
            if (!it[i].done)
                it[i].err = *e;
        return -1;
    }
    for (size_t i = 0; i < n; i++)
        if (!it[i].done) /* ErrInterrupted */
            pv_fail(&it[i].err, PV_IO, "io_error", "%s: not delivered by the batch", rels[i]);
    return 0;
}

static void pv_items_free(pv_item *it, size_t n)
{
    for (size_t i = 0; i < n; i++)
        free(it[i].data);
}

/* ---- the catalog ----------------------------------------------------------------------------- */

typedef struct pv_asset {
    long long id, rev;
    char sha[65];
    uint8_t shab[32];
    char kind[16], reason[32], name[256];
    int damaged, trashed;
} pv_asset;

static const char *const pv_supported_where =
    "trashed_at IS NULL AND damaged = 0 AND ifnull(develop_reason, '') <> 'damaged' AND (kind IN ('raw', 'jpeg') "
    "OR (kind = 'other' AND develop_reason = 'tiff'))";

/* 1 found, 0 not found, -1 error. */
static int pv_asset_get(app *a, long long id, pv_asset *x)
{
    memset(x, 0, sizeof *x);
    int rc = -1;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    if (a->db && sqlite3_prepare_v2(a->db,
                                    "SELECT id, lower(hex(sha256)), edit_rev, kind, ifnull(develop_reason, ''), damaged, "
                                    "trashed_at IS NOT NULL, name FROM assets WHERE id = ?1",
                                    -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        int sr = sqlite3_step(st);
        if (sr == SQLITE_ROW) {
            const char *t;
            x->id = sqlite3_column_int64(st, 0);
            snprintf(x->sha, sizeof x->sha, "%s", (t = (const char *)sqlite3_column_text(st, 1)) ? t : "");
            x->rev = sqlite3_column_int64(st, 2);
            snprintf(x->kind, sizeof x->kind, "%s", (t = (const char *)sqlite3_column_text(st, 3)) ? t : "");
            snprintf(x->reason, sizeof x->reason, "%s", (t = (const char *)sqlite3_column_text(st, 4)) ? t : "");
            x->damaged = sqlite3_column_int(st, 5) != 0;
            x->trashed = sqlite3_column_int(st, 6) != 0;
            snprintf(x->name, sizeof x->name, "%s", (t = (const char *)sqlite3_column_text(st, 7)) ? t : "");
            rc = strlen(x->sha) == 64 ? 1 : -1;
            for (int i = 0; rc == 1 && i < 32; i++) {
                unsigned b;
                sscanf(x->sha + 2 * i, "%2x", &b);
                x->shab[i] = (uint8_t)b;
            }
        } else if (sr == SQLITE_DONE) {
            rc = 0;
        }
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    return rc;
}

/* sharedpreview.Supported */
static int pv_supported(const pv_asset *x)
{
    if (x->damaged || strcmp(x->reason, "damaged") == 0)
        return 0;
    if (strcmp(x->kind, "raw") == 0 || strcmp(x->kind, "jpeg") == 0)
        return 1;
    return strcmp(x->kind, "other") == 0 && strcmp(x->reason, "tiff") == 0;
}

/* verifyCurrentCatalog: 1 the row still has x's id, sha and edit_rev and is supported; 0 not;
 * -1 the catalog could not be read. */
static int pv_current(app *a, const pv_asset *x)
{
    pv_asset cur;
    int r = pv_asset_get(a, x->id, &cur);
    if (r <= 0)
        return r;
    return strcmp(cur.sha, x->sha) == 0 && cur.rev == x->rev && pv_supported(&cur);
}

/* A local CACHE rendition (clean JPEG). 0, 1 absent or not a valid JPEG, -1 error (e). */
static int pv_cache_read(app *a, int kind, const pv_asset *x, uint8_t **out, size_t *n, pv_err *e)
{
    char rel[128];
    pv_cache_rel(kind, x->sha, x->rev, rel);
    *out = NULL;
    *n = 0;
    int fd = app_open_in(a, APP_DIR_CACHE, rel, 'f');
    if (fd == -ENOENT)
        return 1;
    if (fd < 0)
        return pv_fail_errno(e, -fd, "reading the cache entry", rel);
    int r = pv_read_fd(fd, out, n);
    close(fd);
    if (r == -EFBIG || r == -EINVAL)
        return 1;
    if (r)
        return pv_fail_errno(e, -r, "reading the cache entry", rel);
    if (!pv_valid_raw(*out, *n)) {
        free(*out);
        *out = NULL;
        return 1;
    }
    return 0;
}

/* cache.Writer.Commit of a Thumbs/Previews entry: CACHE/tmp/<kind>-*, fsync, rename into
 * <kind>/ab/cd/<sha>-<rev>.jpg (directories 0700), fsync, older revs of the asset removed. */
static int pv_cache_put(app *a, int kind, const pv_asset *x, const uint8_t *data, size_t n)
{
    int cfd = app_open_in(a, APP_DIR_CACHE, "", 'd');
    if (cfd < 0)
        return -1;
    int tfd = pv_open_dirs(cfd, "tmp", 1, 0700);
    char sub[16], tname[64], tok[10], fname[96];
    snprintf(sub, sizeof sub, "%s", pv_cache_dir(kind));
    pv_token(tok);
    snprintf(tname, sizeof tname, "%s-pv%s", pv_cache_dir(kind), tok + 1);
    snprintf(fname, sizeof fname, "%s-%lld.jpg", x->sha, x->rev);
    char bucket[64];
    snprintf(bucket, sizeof bucket, "%s/%.2s/%.2s", sub, x->sha, x->sha + 2);
    int bfd = tfd >= 0 ? pv_open_dirs(cfd, bucket, 1, 0700) : -1;
    close(cfd);
    int fd = bfd >= 0 ? openat(tfd, tname, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    int rc = -1;
    if (fd >= 0) {
        int ok = pv_write_all(fd, data, n) == 0 && fsync(fd) == 0;
        ok = close(fd) == 0 && ok;
        if (ok && renameat(tfd, tname, bfd, fname) == 0) {
            fsync(bfd);
            rc = 0;
        } else {
            unlinkat(tfd, tname, 0);
        }
    }
    if (rc == 0 && x->rev > 0) { /* dropOlderRevsLocked */
        int dfd = dup(bfd);
        DIR *d = dfd >= 0 ? fdopendir(dfd) : NULL;
        struct dirent *de;
        size_t sl = strlen(x->sha);
        while (d && (de = readdir(d)) != NULL) {
            const char *nm = de->d_name;
            if (strncmp(nm, x->sha, sl) != 0 || nm[sl] != '-')
                continue;
            const char *dg = nm + sl + 1, *end = dg;
            long long r = 0;
            while (*end >= '0' && *end <= '9' && end - dg < 18)
                r = r * 10 + (*end++ - '0');
            if (end == dg || strcmp(end, ".jpg") != 0 || (dg[0] == '0' && end - dg > 1) || r >= x->rev)
                continue; /* not a canonical name (cache.ParseName), or not older */
            unlinkat(bfd, nm, 0);
        }
        if (d)
            closedir(d);
        else if (dfd >= 0)
            close(dfd);
    }
    if (tfd >= 0)
        close(tfd);
    if (bfd >= 0)
        close(bfd);
    return rc;
}

/* ---- publishing one asset (Engine.Ensure, without rendering from originals) ------------------ */

typedef struct pv_stats {
    long long published, current, unrendered, rendered;
} pv_stats;

/* sharedpreview.CanGenerate: a rendition the fallback may make from the original. */
static int pv_can_generate(const pv_asset *x)
{
    if (!pv_supported(x))
        return 0;
    if (strcmp(x->kind, "raw") == 0)
        return x->reason[0] == '\0';
    if (strcmp(x->kind, "jpeg") == 0)
        return x->reason[0] == '\0' || strcmp(x->reason, "jpeg") == 0;
    return 0;
}

/* 0 ensured (both objects current or published now, or the asset changed meanwhile), 1 skipped
 * (a needed rendition is not in the local CACHE: not rendered from the original), -1 failed (e). */
static int pv_ensure(app *a, pv_vol *v, const pv_asset *x, pv_stats *st, pv_err *e)
{
    static const int kinds[2] = {PV_KIND_THUMB, PV_KIND_PREVIEW};
    char rels[2][96];
    const char *rp[2] = {rels[0], rels[1]};
    pv_item it[2];
    int rc = 0;
    pthread_mutex_lock(&G.pub);
    int cur = pv_current(a, x);
    if (cur <= 0) {
        pthread_mutex_unlock(&G.pub);
        return cur < 0 ? pv_fail(e, PV_IO, "io_error", "reading asset %lld from the catalog", x->id) : 0;
    }
    for (int k = 0; k < 2; k++)
        pv_rel(kinds[k], x->sha, rels[k]);
    /* checkRemoteFreshness: both shared objects in one read. */
    int need[2] = {0, 0};
    pv_fetch(v, rp, 2, it, e);
    for (int k = 0; k < 2 && !rc; k++) {
        if (it[k].data) {
            uint8_t *clean = NULL;
            size_t cn = 0;
            int r = pv_unwrap(it[k].data, it[k].len, kinds[k], x->shab, x->rev, &clean, &cn);
            free(clean);
            if (r == PV_FMT_NOMEM)
                rc = pv_fail(e, PV_IO, "io_error", "out of memory");
            need[k] = r != 0;
        } else if (it[k].err.cls == PV_MISS) {
            need[k] = 1;
        } else {
            *e = it[k].err;
            rc = -1;
        }
    }
    pv_items_free(it, 2);
    int skipped = 0;
    for (int k = 0; k < 2 && rc == 0; k++) {
        if (!need[k]) {
            st->current++;
            continue;
        }
        uint8_t *raw = NULL, *wrapped = NULL;
        size_t rn = 0, wn = 0;
        int r = pv_cache_read(a, kinds[k], x, &raw, &rn, e);
        if (r < 0) {
            rc = -1;
            break;
        }
        if (r == 1 && pv_can_generate(x)) {
            /* allowRender: renderFallback (develop.Renditions), the rendition made from the
             * original now and kept in CACHE (rendition.c; local-only so it never recurses into
             * shared preview reads). */
            int fd = rendition_render_local(a, x->id, NULL, kinds[k] == PV_KIND_PREVIEW, x->rev);
            if (fd >= 0) {
                int rr = pv_read_fd(fd, &raw, &rn);
                close(fd);
                r = rr == 0 && pv_valid_raw(raw, rn) ? 0 : 1;
                if (r) {
                    free(raw);
                    raw = NULL;
                }
            }
            if (r) {
                /* edited or removed meanwhile: skipped cleanly (Go: nil), else the asset failed */
                cur = pv_current(a, x);
                if (cur == 0) {
                    skipped = 0;
                    break;
                }
                rc = pv_fail(e, PV_IO, cur < 0 ? "io_error" : "unavailable",
                             "the %s of asset %lld cannot be rendered from its original now (see the daemon log)",
                             kinds[k] == PV_KIND_THUMB ? "thumbnail" : "preview", x->id);
                break;
            }
            st->rendered++;
        } else if (r == 1) { /* not CanGenerate: nothing to publish (Go: nil), reported */
            st->unrendered++;
            skipped = 1;
            continue;
        }
        pv_meta m = {.kind = kinds[k], .edit_rev = x->rev, .version = PV_FORMAT_VERSION};
        memcpy(m.sha, x->shab, 32);
        r = pv_wrap(raw, rn, &m, &wrapped, &wn);
        free(raw);
        if (r) {
            rc = pv_fail(e, PV_PERM, "decode_failed", "wrapping the %s of %s: not a valid JPEG",
                         kinds[k] == PV_KIND_THUMB ? "thumbnail" : "preview", x->sha);
            break;
        }
        /* Recheck the catalog identity and edit_rev right before publishing. */
        cur = pv_current(a, x);
        if (cur <= 0) {
            free(wrapped);
            if (cur < 0)
                rc = pv_fail(e, PV_IO, "io_error", "reading asset %lld from the catalog", x->id);
            skipped = 0; /* changed meanwhile: a newer publication follows (Go: nil) */
            break;
        }
        r = pv_replace(a, v, rels[k], wrapped, wn, e);
        free(wrapped);
        if (r) {
            rc = -1;
            break;
        }
        st->published++;
    }
    pthread_mutex_unlock(&G.pub);
    return rc == 0 && skipped ? 1 : rc;
}

/* ---- HTTP helpers ---------------------------------------------------------------------------- */

static int pv_hex(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* server.CheckQuery with no parameter allowed: the first query key is 400 bad_request. 1 when a
 * response was set. */
static int pv_check_query(const ok_request *req, ok_response *res, int *rc)
{
    const char *q = ok_req_query(req);
    while (q && *q == '&')
        q++;
    if (!q || !*q)
        return 0;
    char key[128];
    size_t k = 0;
    for (const char *p = q; *p && *p != '&' && *p != '=' && k + 1 < sizeof key; p++) {
        int c = (unsigned char)*p;
        if (c == '+')
            c = ' ';
        else if (c == '%' && pv_hex(p[1]) >= 0 && pv_hex(p[2]) >= 0) {
            c = pv_hex(p[1]) * 16 + pv_hex(p[2]);
            p += 2;
        }
        key[k++] = (char)c;
    }
    key[k] = 0;
    char *jk = app_json_str(key), msg[200];
    snprintf(msg, sizeof msg, "unknown query parameter %s", jk ? jk : "\"?\"");
    free(jk);
    *rc = app_error_param(res, 400, "bad_request", msg, key);
    return 1;
}

static sqlite3 *pv_jdb(void)
{
    sqlite3 *m = NULL;
    if (sqlite3_open_v2(":memory:", &m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(m);
        return NULL;
    }
    return m;
}

/* First object member not in allowed (NULL-terminated) of the JSON object body, malloc'd, or NULL. */
static char *pv_unknown_key(sqlite3 *m, const char *body, const char *allowed)
{
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(m, "SELECT key FROM json_each(?1) WHERE ?2 IS NULL OR key <> ?2 LIMIT 1", -1, &st, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(st, 1, body, -1, SQLITE_STATIC);
        if (allowed)
            sqlite3_bind_text(st, 2, allowed, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
            out = strdup((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return out;
}

static int pv_unknown_field(ok_response *res, const char *key)
{
    char *jk = app_json_str(key), msg[200];
    snprintf(msg, sizeof msg, "unknown field %s", jk ? jk : "\"?\"");
    free(jk);
    return app_error_param(res, 400, "bad_request", msg, key);
}

static int pv_root_offline(ok_response *res)
{
    return app_json(res, 503, "{\"error\":\"root_offline\",\"message\":\"the previews root is not online\",\"root\":\"previews\"}");
}

/* ---- POST /api/storage/previews/build (job previews_build) ----------------------------------- */

typedef struct pv_build {
    app *a;
    int ran;
} pv_build;

typedef struct pv_bres {
    long long total, processed, ensured, skipped, failed;
    pv_stats st;
    char errs[200]; /* the first failures, as far as they fit the job's result */
    int nerr;
} pv_bres;

static void pv_note_failure(pv_bres *r, const pv_asset *x, long long id, const pv_err *e)
{
    char one[200];
    char *jn = app_json_str(x ? x->name : ""), *jm = app_json_str(e->msg);
    int n = snprintf(one, sizeof one, "%s{\"asset_id\":%lld,\"error\":\"%s\"}", r->nerr ? "," : "", id, e->code);
    if (n > 0 && (size_t)n < sizeof r->errs - strlen(r->errs))
        strcat(r->errs, one), r->nerr++;
    fprintf(stderr, "previews: asset %lld (%s): %s: %s\n", id, jn ? jn : "?", e->code, jm ? jm : "?");
    free(jn);
    free(jm);
}

/* The job's result (its final message; <ok/jobs.h> keeps OK_JOBS_MAX_MESSAGE bytes). */
static void pv_result(ok_job *j, const pv_bres *r)
{
    char msg[OK_JOBS_MAX_MESSAGE + 1];
    int n = snprintf(msg, sizeof msg,
                     "{\"total\":%lld,\"processed\":%lld,\"ensured\":%lld,\"skipped\":%lld,\"failed\":%lld,"
                     "\"published\":%lld,\"current\":%lld,\"unrendered\":%lld",
                     r->total, r->processed, r->ensured, r->skipped, r->failed, r->st.published, r->st.current,
                     r->st.unrendered);
    if (n > 0 && r->nerr && (size_t)n + strlen(r->errs) + 13 < sizeof msg)
        n += snprintf(msg + n, sizeof msg - (size_t)n, ",\"errors\":[%s]", r->errs);
    if (n > 0 && (size_t)n + 1 < sizeof msg)
        snprintf(msg + n, sizeof msg - (size_t)n, "}");
    long long total = r->total > r->processed ? r->total : r->processed;
    ok_job_progress(j, (unsigned)r->processed, (unsigned)total, msg);
}

static int pv_build_fn(ok_job *j, void *arg)
{
    pv_build *b = arg;
    app *a = b->a;
    b->ran = 1;
    pv_bres r = {0};
    pv_vol v;
    pv_err e = {0};
    char why[256];
    int rc = -1;
    if (pv_vol_open(a, &v, why, sizeof why) != PV_ROOT_ONLINE) {
        char msg[300];
        snprintf(msg, sizeof msg, "root_offline: the previews root is not online: %.200s", why);
        ok_job_progress(j, 0, 0, msg);
        goto out;
    }
    sqlite3_stmt *st = NULL;
    char sql[512];
    pthread_mutex_lock(&a->mu);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM assets WHERE %s", pv_supported_where);
    if (a->db && sqlite3_prepare_v2(a->db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        r.total = sqlite3_column_int64(st, 0);
    else
        r.total = -1;
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    if (r.total < 0) {
        ok_job_progress(j, 0, 0, "io_error: the catalog cannot be read");
        goto out;
    }
    ok_job_progress(j, 0, (unsigned)r.total, "");
    long long after = 0, ids[PV_PAGE];
    for (;;) {
        int n = 0;
        pthread_mutex_lock(&a->mu);
        snprintf(sql, sizeof sql, "SELECT id FROM assets WHERE id > ?1 AND %s ORDER BY id ASC LIMIT %d", pv_supported_where,
                 PV_PAGE);
        st = NULL;
        int ok = a->db && sqlite3_prepare_v2(a->db, sql, -1, &st, NULL) == SQLITE_OK;
        if (ok)
            sqlite3_bind_int64(st, 1, after);
        while (ok && n < PV_PAGE) {
            int sr = sqlite3_step(st);
            if (sr == SQLITE_ROW)
                ids[n++] = sqlite3_column_int64(st, 0);
            else {
                ok = sr == SQLITE_DONE;
                break;
            }
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&a->mu);
        if (!ok) {
            ok_job_progress(j, (unsigned)r.processed, (unsigned)r.total, "io_error: the catalog cannot be read");
            goto out;
        }
        if (n == 0)
            break;
        after = ids[n - 1];
        for (int i = 0; i < n; i++) {
            pv_test_delay();
            if (ok_job_cancelled(j)) {
                ok_job_progress(j, (unsigned)r.processed, (unsigned)r.total, "cancelled: the build was cancelled");
                goto out;
            }
            if (pv_vol_online_ttl(a, &v, &e)) {
                char msg[480];
                snprintf(msg, sizeof msg, "root_offline: previews root offline: %s", e.msg);
                ok_job_progress(j, (unsigned)r.processed, (unsigned)r.total, msg);
                goto out;
            }
            pv_asset x;
            int g = pv_asset_get(a, ids[i], &x);
            r.processed++;
            if (g < 0) {
                r.failed++;
                pv_fail(&e, PV_IO, "io_error", "reading asset %lld from the catalog", ids[i]);
                pv_note_failure(&r, NULL, ids[i], &e);
            } else if (g == 0 || x.trashed || !pv_supported(&x)) {
                r.skipped++;
            } else {
                memset(&e, 0, sizeof e);
                int er = pv_ensure(a, &v, &x, &r.st, &e);
                if (er < 0 && (e.cls == PV_OFFLINE || pv_vol_online(a, &v, &e) != 0)) {
                    char msg[480];
                    snprintf(msg, sizeof msg, "root_offline: previews root offline: %s", e.msg);
                    ok_job_progress(j, (unsigned)(r.processed - 1), (unsigned)r.total, msg);
                    goto out;
                }
                if (er < 0) {
                    r.failed++;
                    pv_note_failure(&r, &x, x.id, &e);
                } else if (er == 1) {
                    r.skipped++;
                } else {
                    r.ensured++;
                }
            }
            long long tot = r.total > r.processed ? r.total : r.processed;
            ok_job_progress(j, (unsigned)r.processed, (unsigned)tot, x.name);
        }
    }
    fprintf(stderr,
            "previews: build missing previews: %lld processed, %lld ensured, %lld skipped (%lld renditions that cannot be "
            "generated), %lld failed; %lld published (%lld rendered from originals), %lld current\n",
            r.processed, r.ensured, r.skipped, r.st.unrendered, r.failed, r.st.published, r.st.rendered, r.st.current);
    pv_result(j, &r);
    rc = 0;
out:
    pv_vol_close(&v);
    pthread_mutex_lock(&G.mu);
    G.build_id = 0;
    pthread_mutex_unlock(&G.mu);
    return rc;
}

static void pv_build_destroy(void *arg)
{
    pv_build *b = arg;
    if (!b->ran) {
        pthread_mutex_lock(&G.mu);
        G.build_id = 0;
        pthread_mutex_unlock(&G.mu);
    }
    free(b);
}

static int pv_post_build(app *a, const ok_request *req, ok_response *res)
{
    int rc;
    if (pv_check_query(req, res, &rc))
        return rc;
    char *body = NULL;
    if (app_body(req, &body, 0) != 0) {
        int en = errno;
        if (en != ENODATA)
            return app_body_error(res, en);
    }
    if (body) {
        sqlite3 *m = pv_jdb();
        char *k = m ? pv_unknown_key(m, body, NULL) : NULL;
        sqlite3_close(m);
        free(body);
        if (!m)
            return -1;
        if (k) {
            rc = pv_unknown_field(res, k);
            free(k);
            return rc;
        }
    }
    pthread_mutex_lock(&a->mu);
    int have = a->db != NULL;
    pthread_mutex_unlock(&a->mu);
    if (!have)
        return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    pthread_mutex_lock(&G.mu);
    long long running = G.build_id;
    pthread_mutex_unlock(&G.mu);
    if (running) {
        char buf[160];
        snprintf(buf, sizeof buf,
                 "{\"error\":\"job_running\",\"message\":\"a previews_build job is already running\",\"job_id\":\"j_%05lld\"}",
                 running);
        return app_json(res, 409, buf);
    }
    /* vol == nil || vol.Online() != nil: unset, offline, foreign or unauthorized (never contacted). */
    pv_vol v;
    char why[256];
    int st = pv_vol_open(a, &v, why, sizeof why);
    pv_vol_close(&v);
    if (st != PV_ROOT_ONLINE)
        return pv_root_offline(res);
    pv_build *b = calloc(1, sizeof *b);
    if (!b)
        return -1;
    b->a = a;
    pthread_mutex_lock(&G.mu);
    if (G.build_id) {
        pthread_mutex_unlock(&G.mu);
        free(b);
        return app_error(res, 409, "job_running", "a previews_build job is already running");
    }
    G.build_id = -1; /* reserved until the id is known */
    pthread_mutex_unlock(&G.mu);
    long long id = a->jobs ? app_jobs_submit(a->jobs, "previews_build", pv_build_fn, b, pv_build_destroy) : -1;
    pthread_mutex_lock(&G.mu);
    if (id <= 0)
        G.build_id = 0;
    else if (G.build_id == -1)
        G.build_id = id;
    pthread_mutex_unlock(&G.mu);
    if (id <= 0) {
        free(b);
        return app_error(res, 503, "unavailable", "the job could not be started");
    }
    char buf[64];
    snprintf(buf, sizeof buf, "{\"job_id\":\"j_%05lld\"}", id);
    return app_json(res, 202, buf);
}

/* ---- shared rendition reads: warm joining, progressive delivery & coalesced batches ---------- */

enum { PV_FL_PENDING = 0, PV_FL_HIT = 1, PV_FL_MISS = 2, PV_FL_ERR = 3 };

/* Fast lock-only check of the configured previews root path in config.json (no I/O).
 * Returns 1 when set (filling out when non-NULL and *is_okdisk when non-NULL), 0 when unset. */
static int pv_previews_cfg(app *a, char out[PATH_MAX], int *is_okdisk)
{
    if (out)
        out[0] = '\0';
    if (is_okdisk)
        *is_okdisk = 0;
    if (!a || a->layout != APP_LAYOUT_GO || !a->go)
        return 0;
    go_file *f = malloc(sizeof *f);
    if (!f)
        return 0;
    go_store_get(a->go, f);
    int set = f->root_set[GO_PREVIEWS] && f->root[GO_PREVIEWS][0] != '\0';
    if (set) {
        if (out)
            snprintf(out, PATH_MAX, "%s", f->root[GO_PREVIEWS]);
        if (is_okdisk)
            *is_okdisk = strncmp(f->root[GO_PREVIEWS], "okdisk://", 9) == 0;
    }
    free(f);
    return set;
}

typedef struct pv_flight {
    struct pv_flight *next;   /* PF.flights: active (PV_FL_PENDING) entries */
    struct pv_flight *qnext;  /* PF.pending: queued entries awaiting batch pickup */
    char root_path[PATH_MAX]; /* configured previews root path when registered */
    int kind;                 /* PV_KIND_THUMB or PV_KIND_PREVIEW */
    long long id;
    char sha[65];
    uint8_t shab[32];
    long long rev;
    char rel[96];
    int state;                /* PV_FL_* */
    int listed;               /* 1 while in PF.flights */
    int queued;               /* 1 while in PF.pending */
    int refs;                 /* freed when refs == 0 */
} pv_flight;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int init;
    pv_flight *flights;
    pv_flight *qhead, *qtail;
    int pending_count;
    int pending_kind[3];      /* indexed by PV_KIND_THUMB (1), PV_KIND_PREVIEW (2) */
    int coalescing[3];        /* 1 while a leader is in its 2 ms coalesce window for kind */
    int active_batches;
} PF = {.mu = PTHREAD_MUTEX_INITIALIZER};

static long long pv_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void pv_pf_ensure_init_locked(void)
{
    if (!PF.init) {
        app_cond_init_mono(&PF.cv);
        PF.init = 1;
    }
}

static void pv_pf_wait_ms_locked(long long ms)
{
    if (ms <= 0)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long ns = (long long)ts.tv_nsec + ms * 1000000LL;
    ts.tv_sec += (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    app_cond_timedwait_mono(&PF.cv, &PF.mu, &ts);
}

static pv_flight *pv_flight_find_locked(const char *root_path, int kind, const char *sha, long long rev)
{
    for (pv_flight *f = PF.flights; f; f = f->next) {
        if (f->kind == kind && f->rev == rev && strcmp(f->sha, sha) == 0 && strcmp(f->root_path, root_path) == 0)
            return f;
    }
    return NULL;
}

static void pv_flight_unlist_locked(pv_flight *f)
{
    if (!f->listed)
        return;
    for (pv_flight **pp = &PF.flights; *pp; pp = &(*pp)->next) {
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    }
    f->next = NULL;
    f->listed = 0;
}

static void pv_flight_unqueue_locked(pv_flight *f)
{
    if (!f->queued)
        return;
    pv_flight *prev = NULL;
    for (pv_flight *cur = PF.qhead; cur; prev = cur, cur = cur->qnext) {
        if (cur == f) {
            if (prev)
                prev->qnext = cur->qnext;
            else
                PF.qhead = cur->qnext;
            if (PF.qtail == cur)
                PF.qtail = prev;
            cur->qnext = NULL;
            cur->queued = 0;
            PF.pending_count--;
            if (cur->kind >= 1 && cur->kind <= 2)
                PF.pending_kind[cur->kind]--;
            break;
        }
    }
}

static void pv_flight_unref_locked(pv_flight *f)
{
    if (!f)
        return;
    if (--f->refs == 0)
        free(f);
}

static void pv_flight_finish(pv_flight *f, int state)
{
    pthread_mutex_lock(&PF.mu);
    if (f->state == PV_FL_PENDING) {
        f->state = state;
        pv_flight_unlist_locked(f);
        pv_flight_unqueue_locked(f);
        pthread_cond_broadcast(&PF.cv);
    }
    pthread_mutex_unlock(&PF.mu);
}

static int pv_hex_to_bytes(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64)
        return -1;
    for (int i = 0; i < 32; i++) {
        int hi = pv_hex((unsigned char)hex[2 * i]);
        int lo = pv_hex((unsigned char)hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

typedef struct pv_prog_ctx {
    app *a;
    pv_flight **items;
    unsigned char *done;
    size_t n;
    const char *root_path;
} pv_prog_ctx;

/* Verifies one delivered shared object (APP15 OKPREV freshness + current catalog identity +
 * unchanged configured previews root), publishes clean bytes atomically into local CACHE, and
 * wakes waiters. */
static void pv_deliver_item(pv_prog_ctx *ctx, size_t idx, const void *data, size_t len, od_err item_err)
{
    if (idx >= ctx->n || ctx->done[idx])
        return;
    ctx->done[idx] = 1;
    pv_flight *f = ctx->items[idx];
    if (item_err != OD_OK) {
        int st = (item_err == OD_ENOENT || item_err == OD_EMISMATCH) ? PV_FL_MISS : PV_FL_ERR;
        pv_flight_finish(f, st);
        return;
    }
    if (!data || len == 0 || len > PV_MAX_OBJECT) {
        pv_flight_finish(f, PV_FL_MISS);
        return;
    }
    uint8_t *clean = NULL;
    size_t cn = 0;
    int u = pv_unwrap((const uint8_t *)data, len, f->kind, f->shab, f->rev, &clean, &cn);
    if (u != 0) {
        free(clean);
        pv_flight_finish(f, u == PV_FMT_NOMEM ? PV_FL_ERR : PV_FL_MISS);
        return;
    }
    /* Re-verify previews root identity and current catalog row before publishing clean bytes. */
    char cur_root[PATH_MAX];
    pv_asset chk;
    memset(&chk, 0, sizeof chk);
    chk.id = f->id;
    chk.rev = f->rev;
    memcpy(chk.sha, f->sha, sizeof chk.sha);
    int st = PV_FL_MISS;
    if (pv_previews_cfg(ctx->a, cur_root, NULL) && strcmp(cur_root, ctx->root_path) == 0 &&
        pv_current(ctx->a, &chk) == 1)
        st = pv_cache_put(ctx->a, f->kind, &chk, clean, cn) == 0 ? PV_FL_HIT : PV_FL_ERR;
    free(clean);
    pv_flight_finish(f, st);
}

static int pv_prog_batch_cb(void *arg, size_t idx, const void *data, size_t len, od_err item_err)
{
    pv_prog_ctx *ctx = arg;
    pv_deliver_item(ctx, idx, data, len, item_err);
    return app_stopping() ? 1 : 0;
}

/* Executes one batch of n shared-preview reads with progressive per-item verification, atomic
 * cache publication, and waiter wakeup. Always resolves every flight in items[0..n-1]. */
static void pv_run_batch(app *a, pv_vol *v, pv_flight **items, size_t n, const char *root_path)
{
    if (n == 0)
        return;
    const char *rels[PV_MAX_WARM];
    unsigned char done[PV_MAX_WARM];
    if (n > PV_MAX_WARM)
        n = PV_MAX_WARM;
    memset(done, 0, n);
    for (size_t i = 0; i < n; i++)
        rels[i] = items[i]->rel;
    pv_prog_ctx ctx = {a, items, done, n, root_path};
    if (!v->okdisk) {
        for (size_t i = 0; i < n && !app_stopping(); i++) {
            uint8_t *buf = NULL;
            size_t blen = 0;
            pv_err le = {0};
            int r = pv_local_read(v, rels[i], &buf, &blen, &le);
            if (r == 0)
                pv_deliver_item(&ctx, i, buf, blen, OD_OK);
            else
                pv_deliver_item(&ctx, i, NULL, 0, le.cls == PV_MISS ? OD_ENOENT : OD_EIO);
            free(buf);
        }
    } else {
        (void)od_batch(v->od, rels, n, pv_prog_batch_cb, &ctx);
    }
    for (size_t i = 0; i < n; i++) {
        if (!done[i])
            pv_flight_finish(items[i], PV_FL_ERR);
    }
}

int pv_fetch_rendition(app *a, long long id, const char *sha_hex, int preview, long long rev)
{
    if (!a || a->layout != APP_LAYOUT_GO || !a->go || id <= 0 || rev < 0 || app_stopping())
        return 0;
    char root_path[PATH_MAX];
    int is_okd = 0;
    if (!pv_previews_cfg(a, root_path, &is_okd))
        return 0;
    uint8_t shab[32];
    if (pv_hex_to_bytes(sha_hex, shab) != 0)
        return 0;
    int kind = preview ? PV_KIND_PREVIEW : PV_KIND_THUMB;
    size_t max_batch = (size_t)(preview ? PV_PREVIEW_BATCH : PV_THUMB_BATCH);
    long long deadline = pv_mono_ns() + (long long)PV_WAIT_MS * 1000000LL;

    pthread_mutex_lock(&PF.mu);
    pv_pf_ensure_init_locked();
    pv_flight *existing = pv_flight_find_locked(root_path, kind, sha_hex, rev);
    if (existing) {
        existing->refs++;
        while (existing->state == PV_FL_PENDING && !app_stopping()) {
            long long rem_ms = (deadline - pv_mono_ns()) / 1000000LL;
            if (rem_ms <= 0)
                break;
            pv_pf_wait_ms_locked(rem_ms > 100 ? 100 : rem_ms);
        }
        int st = existing->state;
        pv_flight_unref_locked(existing);
        pthread_mutex_unlock(&PF.mu);
        return st == PV_FL_HIT ? 1 : 0;
    }
    if (PF.pending_count >= PV_MAX_PENDING) {
        pthread_mutex_unlock(&PF.mu);
        return 0;
    }
    pv_flight *f = calloc(1, sizeof *f);
    if (!f) {
        pthread_mutex_unlock(&PF.mu);
        return 0;
    }
    snprintf(f->root_path, sizeof f->root_path, "%s", root_path);
    f->kind = kind;
    f->id = id;
    memcpy(f->sha, sha_hex, 65);
    memcpy(f->shab, shab, 32);
    f->rev = rev;
    pv_rel(kind, sha_hex, f->rel);
    f->state = PV_FL_PENDING;
    f->listed = 1;
    f->next = PF.flights;
    PF.flights = f;
    f->queued = 1;
    if (PF.qtail)
        PF.qtail->qnext = f;
    else
        PF.qhead = f;
    PF.qtail = f;
    PF.pending_count++;
    PF.pending_kind[kind]++;
    f->refs = 2; /* 1 for caller, 1 for queue/batch owner */
    pthread_cond_broadcast(&PF.cv);

    while (f->queued && !app_stopping()) {
        long long rem_ms = (deadline - pv_mono_ns()) / 1000000LL;
        if (rem_ms <= 0)
            break;
        if (PF.active_batches < PV_MAX_BATCHES && !PF.coalescing[kind]) {
            PF.active_batches++;
            PF.coalescing[kind] = 1;
            if (is_okd && (size_t)PF.pending_kind[kind] < max_batch) {
                long long cend = pv_mono_ns() + (long long)PV_COALESCE_MS * 1000000LL;
                if (cend > deadline)
                    cend = deadline;
                while (f->queued && (size_t)PF.pending_kind[kind] < max_batch && !app_stopping()) {
                    long long crem = (cend - pv_mono_ns()) / 1000000LL;
                    if (crem <= 0)
                        break;
                    pv_pf_wait_ms_locked(crem);
                }
            }
            PF.coalescing[kind] = 0;
            if (app_stopping() || pv_mono_ns() >= deadline) {
                PF.active_batches--;
                pthread_cond_broadcast(&PF.cv);
                break;
            }
            pv_flight *batch[PV_THUMB_BATCH];
            size_t nb = 0;
            pv_flight *prev = NULL, *cur = PF.qhead;
            while (cur && nb < max_batch) {
                pv_flight *nxt = cur->qnext;
                if (cur->kind == kind && strcmp(cur->root_path, root_path) == 0) {
                    if (prev)
                        prev->qnext = nxt;
                    else
                        PF.qhead = nxt;
                    if (PF.qtail == cur)
                        PF.qtail = prev;
                    cur->qnext = NULL;
                    cur->queued = 0;
                    PF.pending_count--;
                    PF.pending_kind[kind]--;
                    batch[nb++] = cur; /* inherits queue ref */
                } else {
                    prev = cur;
                }
                cur = nxt;
            }
            if (nb == 0) {
                PF.active_batches--;
                pthread_cond_broadcast(&PF.cv);
                continue;
            }
            pthread_cond_broadcast(&PF.cv);
            pthread_mutex_unlock(&PF.mu);

            pv_vol v;
            char why[256];
            if (pv_vol_open(a, &v, why, sizeof why) == PV_ROOT_ONLINE && strcmp(v.path, root_path) == 0) {
                pv_run_batch(a, &v, batch, nb, root_path);
                pv_vol_close(&v);
            } else {
                pv_vol_close(&v);
                for (size_t i = 0; i < nb; i++)
                    pv_flight_finish(batch[i], PV_FL_ERR);
            }
            pthread_mutex_lock(&PF.mu);
            for (size_t i = 0; i < nb; i++)
                pv_flight_unref_locked(batch[i]);
            PF.active_batches--;
            pthread_cond_broadcast(&PF.cv);
            continue;
        }
        pv_pf_wait_ms_locked(rem_ms > 100 ? 100 : rem_ms);
    }

    if (f->queued) {
        /* Timed out or stopping before any batch picked up f: withdraw cleanly. */
        pv_flight_unqueue_locked(f);
        pv_flight_unlist_locked(f);
        f->state = PV_FL_ERR;
        pthread_cond_broadcast(&PF.cv);
        pv_flight_unref_locked(f); /* queue ref */
    } else {
        while (f->state == PV_FL_PENDING && !app_stopping()) {
            long long rem_ms = (deadline - pv_mono_ns()) / 1000000LL;
            if (rem_ms <= 0)
                break;
            pv_pf_wait_ms_locked(rem_ms > 100 ? 100 : rem_ms);
        }
    }
    int st = f->state;
    pv_flight_unref_locked(f); /* caller ref */
    pthread_mutex_unlock(&PF.mu);
    return st == PV_FL_HIT ? 1 : 0;
}

/* ---- POST /api/storage/previews/warm --------------------------------------------------------- */

static int pv_post_warm(app *a, const ok_request *req, ok_response *res)
{
    int rc;
    if (pv_check_query(req, res, &rc))
        return rc;
    char *body = NULL;
    if (app_body(req, &body, 0) != 0)
        return app_body_error(res, errno);
    sqlite3 *m = pv_jdb();
    if (!m) {
        free(body);
        return -1;
    }
    long long ids[PV_MAX_WARM];
    int n = 0;
    rc = 1;
    char *k = pv_unknown_key(m, body, "ids");
    sqlite3_stmt *st = NULL;
    if (k) {
        rc = pv_unknown_field(res, k);
        free(k);
        goto done;
    }
    if (sqlite3_prepare_v2(m, "SELECT json_type(?1, '$.ids')", -1, &st, NULL) != SQLITE_OK) {
        rc = -1;
        goto done;
    }
    sqlite3_bind_text(st, 1, body, -1, SQLITE_STATIC);
    const char *t = sqlite3_step(st) == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 0) : NULL;
    if (!t || strcmp(t, "null") == 0) {
        rc = app_error_param(res, 400, "bad_request", "ids is required", "ids");
        goto done;
    }
    if (strcmp(t, "array") != 0) {
        rc = app_error_param(res, 400, "bad_request", "ids has the wrong type", "ids");
        goto done;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(m, "SELECT type, CASE WHEN type = 'integer' THEN value END FROM json_each(?1, '$.ids')", -1, &st,
                           NULL) != SQLITE_OK) {
        rc = -1;
        goto done;
    }
    sqlite3_bind_text(st, 1, body, -1, SQLITE_STATIC);
    int total = 0, wrong = 0, bad = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        total++;
        const char *ty = (const char *)sqlite3_column_text(st, 0);
        if (!ty || strcmp(ty, "integer") != 0) {
            wrong = 1;
            continue;
        }
        long long id = sqlite3_column_int64(st, 1);
        if (id <= 0 || id > (1LL << 53) - 1) {
            bad = 1;
            continue;
        }
        int dup = 0;
        for (int i = 0; i < n; i++)
            dup |= ids[i] == id;
        if (!dup && n < PV_MAX_WARM)
            ids[n++] = id;
    }
    if (wrong) {
        rc = app_error_param(res, 400, "bad_request", "ids has the wrong type", "ids");
        goto done;
    }
    if (total > PV_MAX_WARM) {
        rc = app_error_param(res, 400, "bad_request", "ids must list at most 64 asset ids", "ids");
        goto done;
    }
    if (bad) {
        rc = app_error_param(res, 400, "bad_request", "ids must contain positive integer ids", "ids");
        goto done;
    }
done:
    sqlite3_finalize(st);
    sqlite3_close(m);
    free(body);
    if (rc != 1)
        return rc;
    pthread_mutex_lock(&a->mu);
    int have = a->db != NULL;
    pthread_mutex_unlock(&a->mu);
    if (!have)
        return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    char root_path[PATH_MAX];
    if (n == 0 || !pv_previews_cfg(a, root_path, NULL))
        return app_json(res, 200, "{\"ok\":true}");
    /* Filter local cache hits first: zero OKDisk requests when all hinted thumbnails are cached. */
    pv_asset x[PV_MAX_WARM];
    int nt = 0;
    for (int i = 0; i < n; i++) {
        if (pv_asset_get(a, ids[i], &x[nt]) != 1 || !pv_supported(&x[nt]))
            continue;
        char crel[128];
        pv_cache_rel(PV_KIND_THUMB, x[nt].sha, x[nt].rev, crel);
        int fd = app_open_in(a, APP_DIR_CACHE, crel, 'f');
        if (fd >= 0) {
            close(fd);
            continue;
        }
        nt++;
    }
    if (nt == 0)
        return app_json(res, 200, "{\"ok\":true}");
    /* Register pending flights before network I/O so concurrent GET /img/thumb joins this batch
     * instead of racing to fetch full originals. Skip any key already in flight. */
    pv_flight *batch[PV_MAX_WARM];
    size_t nw = 0;
    pthread_mutex_lock(&PF.mu);
    pv_pf_ensure_init_locked();
    for (int i = 0; i < nt; i++) {
        if (pv_flight_find_locked(root_path, PV_KIND_THUMB, x[i].sha, x[i].rev))
            continue;
        pv_flight *f = calloc(1, sizeof *f);
        if (!f)
            continue;
        snprintf(f->root_path, sizeof f->root_path, "%s", root_path);
        f->kind = PV_KIND_THUMB;
        f->id = x[i].id;
        memcpy(f->sha, x[i].sha, 65);
        memcpy(f->shab, x[i].shab, 32);
        f->rev = x[i].rev;
        pv_rel(PV_KIND_THUMB, x[i].sha, f->rel);
        f->state = PV_FL_PENDING;
        f->listed = 1;
        f->next = PF.flights;
        PF.flights = f;
        f->refs = 1;
        batch[nw++] = f;
    }
    pthread_mutex_unlock(&PF.mu);
    if (nw == 0)
        return app_json(res, 200, "{\"ok\":true}");
    pv_test_warm_delay();
    pv_vol v;
    char why[256];
    if (pv_vol_open(a, &v, why, sizeof why) == PV_ROOT_ONLINE && strcmp(v.path, root_path) == 0) {
        pv_run_batch(a, &v, batch, nw, root_path);
        pv_vol_close(&v);
    } else {
        pv_vol_close(&v);
        for (size_t i = 0; i < nw; i++)
            pv_flight_finish(batch[i], PV_FL_ERR);
    }
    pthread_mutex_lock(&PF.mu);
    for (size_t i = 0; i < nw; i++)
        pv_flight_unref_locked(batch[i]);
    pthread_mutex_unlock(&PF.mu);
    return app_json(res, 200, "{\"ok\":true}");
}

/* ---- the publisher (pv_schedule) ------------------------------------------------------------- */

static long long pv_pop(void)
{
    long long id = 0;
    pthread_mutex_lock(&G.mu);
    if (G.qn) {
        id = G.q[0];
        memmove(G.q, G.q + 1, (G.qn - 1) * sizeof *G.q);
        G.qn--;
    }
    pthread_mutex_unlock(&G.mu);
    return id;
}

static int pv_publish_fn(ok_job *j, void *arg)
{
    app *a = arg;
    pv_vol v;
    char why[256];
    int open = 0;
    long long done = 0;
    for (;;) {
        if (ok_job_cancelled(j))
            break;
        long long id = pv_pop();
        if (!id) {
            pthread_mutex_lock(&G.mu);
            int more = G.qn > 0;
            if (!more)
                G.drain_id = 0; /* the next pv_schedule starts a new drainer */
            pthread_mutex_unlock(&G.mu);
            if (!more)
                break;
            continue;
        }
        pv_err e = {0};
        if (!open) {
            int st = pv_vol_open(a, &v, why, sizeof why);
            if (st != PV_ROOT_ONLINE) { /* unset or offline: what is queued is skipped (okphotosd logs it) */
                if (st == PV_ROOT_OFFLINE)
                    fprintf(stderr, "previews: shared preview publish skipped while the previews root is offline: %s\n", why);
                pthread_mutex_lock(&G.mu);
                G.qn = 0;
                pthread_mutex_unlock(&G.mu);
                continue;
            }
            open = 1;
        } else if (pv_vol_online_ttl(a, &v, &e)) {
            fprintf(stderr, "previews: shared preview publish skipped while the previews root is offline: %s\n", e.msg);
            continue;
        }
        pv_asset x;
        if (pv_asset_get(a, id, &x) != 1 || x.trashed || !pv_supported(&x))
            continue;
        pv_stats st = {0};
        int r = pv_ensure(a, &v, &x, &st, &e);
        if (r < 0)
            fprintf(stderr, "previews: shared preview publish asset %lld (%.8s rev %lld): %s\n", x.id, x.sha, x.rev, e.msg);
        else if (r == 1)
            fprintf(stderr, "previews: asset %lld (%.8s rev %lld): %lld rendition(s) not in the cache that cannot be generated\n",
                    x.id, x.sha, x.rev, st.unrendered);
        ok_job_progress(j, (unsigned)++done, 0, NULL);
    }
    if (open)
        pv_vol_close(&v);
    pthread_mutex_lock(&G.mu);
    if (G.drain_id == ok_job_id(j))
        G.drain_id = 0;
    pthread_mutex_unlock(&G.mu);
    return 0;
}

void pv_schedule(app *a, long long asset_id)
{
    if (!a || a->layout != APP_LAYOUT_GO || !a->go || asset_id <= 0 || app_stopping())
        return;
    /* No previews root in config.json: nothing to publish, no job (okphotosd has no engine). */
    go_file *f = malloc(sizeof *f);
    if (!f)
        return;
    go_store_get(a->go, f);
    int set = f->root_set[GO_PREVIEWS];
    free(f);
    if (!set)
        return;
    pthread_mutex_lock(&G.mu);
    int dup = 0;
    for (size_t i = 0; i < G.qn && !dup; i++)
        dup = G.q[i] == asset_id;
    if (!dup && G.qn == G.qcap && G.qcap < PV_MAX_QUEUE) {
        size_t nc = G.qcap ? G.qcap * 2 : 256;
        long long *nq = realloc(G.q, nc * sizeof *nq);
        if (nq)
            G.q = nq, G.qcap = nc;
    }
    if (!dup && G.qn < G.qcap)
        G.q[G.qn++] = asset_id;
    int start = G.qn > 0 && G.drain_id == 0;
    if (start)
        G.drain_id = -1;
    pthread_mutex_unlock(&G.mu);
    if (!start)
        return;
    long long id = a->jobs ? app_jobs_submit(a->jobs, "previews_publish", pv_publish_fn, a, NULL) : -1;
    pthread_mutex_lock(&G.mu);
    if (G.drain_id == -1)
        G.drain_id = id > 0 ? id : 0;
    pthread_mutex_unlock(&G.mu);
}

/* ---- routing --------------------------------------------------------------------------------- */

int pv_handle(app *a, const ok_request *req, ok_response *res)
{
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!a || !path || !method)
        return -1;
    int build = strcmp(path, "/api/storage/previews/build") == 0, warm = strcmp(path, "/api/storage/previews/warm") == 0;
    if ((!build && !warm) || a->layout != APP_LAYOUT_GO)
        return 1;
    if (strcmp(method, "POST") != 0)
        return app_error(res, 405, "method_not_allowed", "wrong method for the path");
    return build ? pv_post_build(a, req, res) : pv_post_warm(a, req, res);
}
