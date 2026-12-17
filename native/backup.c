/* backup.c - catalog backup (SQLite online backup, gzip, SHA-256, verify, manifest, retention),
 * durable restart-safe restore and the settings API for the native daemon. See bk_backup.h for
 * the layout and the API; docs/STORAGE.md 10 and docs/API.md 9-10 for the contracts.
 *
 * Locking: a->mu guards a->db and is never held on entry. bk.mu guards this module's status and
 * is never held while taking a->mu. One backup or restore runs at a time (bk.busy).
 *
 * Restore never swaps the catalog while the daemon uses it (see "restore" below):
 *   job:   1. fetch the snapshot into state/snapshots/restore-<stamp>.db: hash (against the
 *             manifest or the catalog row), gunzip (CRC and length), integrity_check, schema
 *             version, library_id = the root marker's
 *          2. close the writer gate (app.h: new write requests 503, writer jobs not
 *             submitted), wait for the write requests in progress, check that no writer job
 *             (storage_ops included) is queued or running; any failure opens the gate again
 *          3. write the journal state/snapshots/restore.json, phase "staged"; from now on
 *             backup_restore_pending is 1 and the gate stays closed until the restart
 *   start: backup_recover, before the catalog is opened: verify the staged copy again (private
 *          regular file, size + SHA-256, integrity, schema, library_id), journal phase
 *          "installing", rename the catalog (and -wal/-shm) to okphotos.db.replaced-<stamp>,
 *          rename the staged copy into place, finish the install (backups row ok, no local rows,
 *          restore.reconcile_needed, root.backup, settings), remove the journal. A crash is
 *          completed forward; a staged copy that fails its checks is never installed. */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1

#include "bk_backup.h"
#include "bk_restore_go.h"
#include "plat.h"
#include "go_config.h"
#include "go_layout.h"
#include "go_setup.h"
#include "od_client.h"
#include "policy.h"
#include "pv.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

/* storage (st_cache.c, st_ops.c), when compiled in: the `cache` and `plan` events after PUT
 * /api/settings (storageapi settings.go: PlanChanged, publishCache). */
void storage_publish_cache(app *a) __attribute__((weak));
void storage_publish_plan(app *a) __attribute__((weak));

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define BK_SNAP_PREFIX "okphotos-"
#define BK_SNAP_SUFFIX ".db.gz"
#define BK_NAME_LEN 31 /* okphotos-YYYYMMDDTHHMMSSZ.db.gz */
#define BK_MANIFEST "latest.json"
#define BK_JOURNAL "restore.json"
#define BK_MAX_MANIFEST (64 * 1024)
#define BK_MAX_BODY (64 * 1024)
#define BK_MAX_SNAPS 512
#define BK_STEP_PAGES 256
#define BK_DRAIN_MS 30000 /* restore: the longest wait for write requests in progress */

#ifdef APP_TEST_HOOKS
/* Test builds only (native.mk's okphotos-native-hooks): BK_CRASH_AT=N ends the process at crash
 * point N, as a power cut would. build/okphotos-native has no crash points. */
static void bk_crash_point(int n)
{
    const char *s = getenv("BK_CRASH_AT");
    if (s && atoi(s) == n)
        _exit(77);
}
/* BK_HOLD_AT=N with BK_HOLD_FILE=PATH: the restore job waits at hold point N while PATH exists
 * (at most 60 s), so a test can act inside the window (30: before the writer gate closes, 31:
 * closed, before the last check for writers). BK_DRAIN_MS: how long the job waits for write
 * requests in progress (default BK_DRAIN_MS). */
static void bk_hold_point(int n)
{
    const char *s = getenv("BK_HOLD_AT"), *f = getenv("BK_HOLD_FILE");
    if (!s || !f || atoi(s) != n)
        return;
    fprintf(stderr, "backup: test hold point %d\n", n);
    for (int i = 0; i < 3000 && access(f, F_OK) == 0; i++)
        usleep(20000);
}
static int bk_drain_ms(void)
{
    const char *s = getenv("BK_DRAIN_MS");
    return s && atoi(s) > 0 ? atoi(s) : BK_DRAIN_MS;
}
/* BK_FAIL_AT=N: step N of a live install fails without ending the process (46: the restored
 * catalog is treated as one the daemon cannot open). */
static int bk_fail_point(int n)
{
    const char *s = getenv("BK_FAIL_AT");
    return s && atoi(s) == n;
}
#else
#define bk_crash_point(n) ((void)0)
#define bk_hold_point(n) ((void)0)
#define bk_drain_ms() BK_DRAIN_MS
#define bk_fail_point(n) 0
#endif

/* ---- errors -------------------------------------------------------------------------------- */

typedef struct bk_err {
    char code[40];
    char msg[400];
} bk_err;

static int bk_fail(bk_err *e, const char *code, const char *fmt, ...)
{
    if (e && !e->code[0]) {
        va_list ap;
        snprintf(e->code, sizeof e->code, "%s", code);
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static const char *bk_errno_code(int en)
{
    if (en == ENOSPC || en == EDQUOT)
        return "no_space";
    if (en == ETIMEDOUT)
        return "timeout";
    return "io_error";
}

static int bk_fail_errno(bk_err *e, const char *what, const char *path)
{
    int en = errno;
    return bk_fail(e, bk_errno_code(en), "%s %s: %s", what, path, strerror(en));
}

/* ---- string builder (JSON) ----------------------------------------------------------------- */

typedef struct sb {
    char *p;
    size_t n, cap;
    int bad;
} sb;

static void sb_put(sb *b, const char *s, size_t n)
{
    if (b->bad)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + n + 1)
            c *= 2;
        char *q = realloc(b->p, c);
        if (!q) {
            b->bad = 1;
            return;
        }
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void sb_s(sb *b, const char *s) { sb_put(b, s, strlen(s)); }

static void sb_f(sb *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        b->bad = 1;
        return;
    }
    sb_put(b, tmp, (size_t)n);
}

static void sb_q(sb *b, const char *s)
{
    if (!s) {
        sb_s(b, "null");
        return;
    }
    sb_s(b, "\"");
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        char esc[8];
        if (*c == '"' || *c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)*c;
            sb_put(b, esc, 2);
        } else if (*c < 0x20 || *c == '<' || *c == '>' || *c == '&') {
            snprintf(esc, sizeof esc, "\\u%04x", *c);
            sb_put(b, esc, 6);
        } else {
            sb_put(b, (const char *)c, 1);
        }
    }
    sb_s(b, "\"");
}

static void sb_free(sb *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* ---- SHA-256 ------------------------------------------------------------------------------- */

typedef struct bk_sha {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t n;
} bk_sha;

static const uint32_t bk_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define BK_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void bk_sha_block(bk_sha *s, const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 |
               (uint32_t)p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = BK_ROR(w[i - 15], 7) ^ BK_ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = BK_ROR(w[i - 2], 17) ^ BK_ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (BK_ROR(e, 6) ^ BK_ROR(e, 11) ^ BK_ROR(e, 25)) + ((e & f) ^ (~e & g)) + bk_k[i] + w[i];
        uint32_t t2 = (BK_ROR(a, 2) ^ BK_ROR(a, 13) ^ BK_ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d;
    s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void bk_sha_init(bk_sha *s)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->n = 0;
}

static void bk_sha_update(bk_sha *s, const void *data, size_t n)
{
    const unsigned char *p = data;
    s->len += n;
    while (n) {
        size_t k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, n -= k;
        if (s->n == 64) {
            bk_sha_block(s, s->buf);
            s->n = 0;
        }
    }
}

static void bk_sha_hex(bk_sha *s, char out[65])
{
    uint64_t bits = s->len * 8;
    unsigned char pad = 0x80, z = 0, l[8];
    bk_sha_update(s, &pad, 1);
    while (s->n != 56)
        bk_sha_update(s, &z, 1);
    for (int i = 0; i < 8; i++)
        l[i] = (unsigned char)(bits >> (56 - 8 * i));
    bk_sha_update(s, l, 8);
    for (int i = 0; i < 8; i++)
        snprintf(out + 8 * i, 9, "%08x", (unsigned)s->h[i]);
}

/* ---- time and names ------------------------------------------------------------------------ */

static long long bk_days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void bk_fmt(time_t t, const char *fmt, char *out, size_t cap)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    if (!strftime(out, cap, fmt, &tm))
        out[0] = 0;
}

static void bk_ts(time_t t, char out[32]) { bk_fmt(t, "%Y-%m-%dT%H:%M:%SZ", out, 32); }

static void bk_snapshot_name(time_t t, char out[BK_NAME_LEN + 1])
{
    char stamp[24];
    bk_fmt(t, "%Y%m%dT%H%M%SZ", stamp, sizeof stamp);
    snprintf(out, BK_NAME_LEN + 1, BK_SNAP_PREFIX "%.16s" BK_SNAP_SUFFIX, stamp);
}

/* Accepts only names bk_snapshot_name produces (no directory part, exact stamp). */
static int bk_parse_name(const char *name, time_t *out)
{
    if (!name || strlen(name) != BK_NAME_LEN || strncmp(name, BK_SNAP_PREFIX, 9) != 0 ||
        strcmp(name + 25, BK_SNAP_SUFFIX) != 0)
        return 0;
    const char *s = name + 9; /* YYYYMMDDTHHMMSSZ */
    for (int i = 0; i < 16; i++) {
        if (i == 8 ? s[i] != 'T' : i == 15 ? s[i] != 'Z' : (s[i] < '0' || s[i] > '9'))
            return 0;
    }
#define D2(i) ((s[i] - '0') * 10 + (s[i + 1] - '0'))
    int y = D2(0) * 100 + D2(2), mo = D2(4), d = D2(6), h = D2(9), mi = D2(11), se = D2(13);
#undef D2
    static const int mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mo < 1 || mo > 12 || d < 1 || d > mdays[mo - 1] || h > 23 || mi > 59 || se > 59)
        return 0;
    if (mo == 2 && d == 29 && !((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        return 0;
    time_t t = (time_t)(bk_days_from_civil(y, mo, d) * 86400LL + h * 3600 + mi * 60 + se);
    if (out)
        *out = t;
    return 1;
}

static int bk_valid_hex(const char *s, size_t n)
{
    if (!s || strlen(s) != n)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return 0;
    return 1;
}

/* ---- files --------------------------------------------------------------------------------- */

typedef struct bk_paths {
    char root[PATH_MAX];   /* realpath of a->root */
    char catdir[PATH_MAX]; /* state/catalog */
    char cat[PATH_MAX];    /* state/catalog/okphotos.db */
    char snaps[PATH_MAX];  /* state/snapshots */
    char journal[PATH_MAX];
    char broot[PATH_MAX]; /* backup */
    char bcat[PATH_MAX];  /* backup/catalog */
    char temp[PATH_MAX];  /* temp */
    /* Go layout: the config.json backup root as configured and its live state. */
    int go;               /* a served Go library */
    int rstate;           /* APP_ROOT_* */
    int okdisk;           /* the root is an okdisk:// URI */
    int authorized;       /* okdisk: the operator authorized its endpoint (--okdisk) */
    char rpath[PATH_MAX]; /* as configured ("" when unset) */
    char why[256];        /* not online: why */
} bk_paths;

static int bk_join(char *out, const char *a, const char *b)
{
    int n = snprintf(out, PATH_MAX, "%s/%s", a, b);
    return n > 0 && n < PATH_MAX ? 0 : -1;
}

/* The served Go library (app.h "Layouts", native/EXISTING.md "Backup"): the catalog in STATE,
 * the backup root of config.json (a local directory whose marker is this library's; an
 * okdisk:// or offline root leaves broot empty, which every caller reports as root_offline),
 * staging in a private directory below the Go temp directory (never STATE/snapshots, which is
 * okphotosd's own), and no restore (refused before bk_paths is used). */
static const app *bk_go_app; /* set while serving a Go layout: bk_settings_load reads config.json */

static int bk_paths_go(const app *a, bk_paths *p)
{
    app_root r;
    if (!a->state_dir || !realpath(a->state_dir, p->root) || !a->catalog_path || !a->temp_dir)
        return -1;
    if (bk_join(p->catdir, p->root, "catalog") || snprintf(p->cat, PATH_MAX, "%s", a->catalog_path) >= PATH_MAX ||
        snprintf(p->temp, PATH_MAX, "%s", a->temp_dir) >= PATH_MAX || bk_join(p->snaps, a->temp_dir, "okphotos-native-backup") ||
        bk_join(p->journal, p->snaps, BK_JOURNAL))
        return -1;
    p->go = 1;
    if (app_root_get((app *)a, "backup", &r) != 0)
        return -1;
    p->rstate = r.state;
    p->okdisk = r.okdisk;
    p->authorized = r.authorized;
    snprintf(p->rpath, sizeof p->rpath, "%s", r.path);
    snprintf(p->why, sizeof p->why, "%s", r.state == APP_ROOT_UNSET ? "no backup root is configured" : r.why);
    if (r.state == APP_ROOT_ONLINE && !r.okdisk && r.dir[0]) {
        if (snprintf(p->broot, PATH_MAX, "%s", r.dir) >= PATH_MAX || bk_join(p->bcat, p->broot, "catalog"))
            return -1;
    }
    return 0;
}

static int bk_paths_init(const app *a, bk_paths *p)
{
    memset(p, 0, sizeof *p);
    if (a && a->layout == APP_LAYOUT_GO)
        return bk_paths_go(a, p);
    if (!a || !a->root || !realpath(a->root, p->root))
        return -1;
    if (bk_join(p->catdir, p->root, "state/catalog") || bk_join(p->cat, p->catdir, "okphotos.db") ||
        bk_join(p->snaps, p->root, "state/snapshots") || bk_join(p->journal, p->snaps, BK_JOURNAL) ||
        bk_join(p->broot, p->root, "backup") || bk_join(p->bcat, p->broot, "catalog") ||
        bk_join(p->temp, p->root, "temp"))
        return -1;
    return 0;
}

static int bk_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static int bk_is_dir(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int bk_fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

/* mkdir for a directory whose parent is inside the root; an existing directory is fine. */
static int bk_mkdir(const char *path, bk_err *e)
{
    if (mkdir(path, 0700) == 0 || (errno == EEXIST && bk_is_dir(path)))
        return 0;
    return bk_fail_errno(e, "creating", path);
}

/* The Go temp directory before anything is staged in it: CACHE/tmp (the default) is made as
 * okphotosd makes it; --temp, OKPHOTOS_TEMP or config.json temp_dir must still be an existing,
 * local, writable directory (config.CheckTempDir) and is never created. */
static int bk_go_temp(const app *a, const char *temp, bk_err *e)
{
    char why[PATH_MAX + 128];
    if (!a->temp_source || strcmp(a->temp_source, "default") == 0)
        return bk_mkdir(temp, e);
    if (go_temp_check(temp, why, sizeof why) != 0)
        return bk_fail(e, "io_error", "temp directory (%s): %s; it is not created", a->temp_source, why);
    return 0;
}

static int bk_write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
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

/* Writes data to dir/name durably: a temp file, fsync, rename (replaces), fsync dir. */
static int bk_write_atomic(const char *dir, const char *name, const char *data, size_t n, bk_err *e)
{
    char tmp[PATH_MAX], fin[PATH_MAX], tname[128];
    snprintf(tname, sizeof tname, ".%s.tmp-%ld", name, (long)getpid());
    if (bk_join(tmp, dir, tname) || bk_join(fin, dir, name))
        return bk_fail(e, "internal_error", "path too long");
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return bk_fail_errno(e, "creating", tmp);
    if (bk_write_all(fd, data, n) || fsync(fd)) {
        bk_fail_errno(e, "writing", tmp);
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) || rename(tmp, fin) || bk_fsync_dir(dir)) {
        bk_fail_errno(e, "installing", fin);
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Reads a whole small file (< max bytes). Returns 1 read, 0 absent, -1 error, -2 too large. */
static int bk_read_small(const char *path, size_t max, char **out)
{
    *out = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    char *buf = malloc(max + 1);
    size_t n = 0;
    if (!buf) {
        close(fd);
        return -1;
    }
    for (;;) {
        ssize_t r = read(fd, buf + n, max + 1 - n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0)
            break;
        n += (size_t)r;
        if (n > max) {
            free(buf);
            close(fd);
            return -2;
        }
    }
    close(fd);
    buf[n] = 0;
    *out = buf;
    return 1;
}

/* SHA-256 and length of an open file, read from its start; fd stays open. */
static int bk_hash_fd(int fd, char sha[65], long long *size)
{
    if (lseek(fd, 0, SEEK_SET) != 0)
        return -1;
    bk_sha s;
    bk_sha_init(&s);
    unsigned char buf[65536];
    long long total = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        bk_sha_update(&s, buf, (size_t)r);
        total += r;
    }
    bk_sha_hex(&s, sha);
    if (size)
        *size = total;
    return 0;
}

static int bk_hash_file(const char *path, char sha[65], long long *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    bk_sha s;
    bk_sha_init(&s);
    unsigned char buf[65536];
    long long total = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            int en = errno;
            close(fd);
            errno = en;
            return -1;
        }
        if (r == 0)
            break;
        bk_sha_update(&s, buf, (size_t)r);
        total += r;
    }
    close(fd);
    bk_sha_hex(&s, sha);
    if (size)
        *size = total;
    return 0;
}

/* Copies src into dir/name without replacing: temp, fsync, link (EEXIST fails), fsync dir. */
static int bk_put_file(const char *src, const char *dir, const char *name, bk_err *e)
{
    char tmp[PATH_MAX], fin[PATH_MAX], tname[128];
    snprintf(tname, sizeof tname, ".%s.tmp-%ld", name, (long)getpid());
    if (bk_join(tmp, dir, tname) || bk_join(fin, dir, name))
        return bk_fail(e, "internal_error", "path too long");
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return bk_fail_errno(e, "opening", src);
    unlink(tmp);
    int out = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) {
        close(in);
        return bk_fail_errno(e, "creating", tmp);
    }
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            rc = bk_fail_errno(e, "reading", src);
            break;
        }
        if (r == 0)
            break;
        if (bk_write_all(out, buf, (size_t)r)) {
            rc = bk_fail_errno(e, "writing", tmp);
            break;
        }
    }
    if (!rc && fsync(out))
        rc = bk_fail_errno(e, "syncing", tmp);
    close(in);
    if (close(out) && !rc)
        rc = bk_fail_errno(e, "closing", tmp);
    if (!rc) {
        if (link(tmp, fin) != 0) {
            if (errno == EEXIST)
                rc = bk_fail(e, "conflict", "%s already exists on the backup root", name);
            else if ((errno == EPERM || errno == ENOTSUP || errno == EOPNOTSUPP || errno == EXDEV) &&
                     !bk_exists(fin)) {
                if (rename(tmp, fin))
                    rc = bk_fail_errno(e, "installing", fin);
            } else {
                rc = bk_fail_errno(e, "installing", fin);
            }
        }
    }
    unlink(tmp);
    if (!rc && bk_fsync_dir(dir))
        rc = bk_fail_errno(e, "syncing", dir);
    return rc;
}

/* gzip src into dst (created, must not exist), hashing the compressed bytes. */
static int bk_gzip(const char *src, const char *dst, char sha[65], long long *size, bk_err *e)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return bk_fail_errno(e, "opening", src);
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) {
        close(in);
        return bk_fail_errno(e, "creating", dst);
    }
    z_stream z;
    memset(&z, 0, sizeof z);
    if (deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        close(in);
        close(out);
        unlink(dst);
        return bk_fail(e, "internal_error", "deflateInit2 failed");
    }
    static unsigned char ibuf[65536], obuf[65536]; /* job threads: one backup at a time */
    bk_sha s;
    bk_sha_init(&s);
    long long total = 0;
    int rc = 0, flush = Z_NO_FLUSH;
    while (!rc && flush != Z_FINISH) {
        ssize_t r = read(in, ibuf, sizeof ibuf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            rc = bk_fail_errno(e, "reading", src);
            break;
        }
        flush = r == 0 ? Z_FINISH : Z_NO_FLUSH;
        z.next_in = ibuf;
        z.avail_in = (uInt)r;
        do {
            z.next_out = obuf;
            z.avail_out = sizeof obuf;
            int zr = deflate(&z, flush);
            if (zr == Z_STREAM_ERROR) {
                rc = bk_fail(e, "internal_error", "deflate failed");
                break;
            }
            size_t have = sizeof obuf - z.avail_out;
            if (have && bk_write_all(out, obuf, have)) {
                rc = bk_fail_errno(e, "writing", dst);
                break;
            }
            bk_sha_update(&s, obuf, have);
            total += (long long)have;
        } while (z.avail_out == 0);
    }
    deflateEnd(&z);
    close(in);
    if (!rc && fsync(out))
        rc = bk_fail_errno(e, "syncing", dst);
    if (close(out) && !rc)
        rc = bk_fail_errno(e, "closing", dst);
    if (rc) {
        unlink(dst);
        return -1;
    }
    bk_sha_hex(&s, sha);
    *size = total;
    return 0;
}

/* Reads a gzip file to its end (one member, CRC and length checked, no trailing bytes), hashing
 * the compressed bytes, and writes the data to dst when dst is not NULL (created, fsynced).
 * Returns 0, -1 for an I/O error, -2 for a damaged stream. */
static int bk_gunzip(const char *src, const char *dst, char sha[65], long long *gz_size, bk_err *e)
{
    int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0) {
        bk_fail_errno(e, "opening", src);
        return -1;
    }
    int out = -1;
    if (dst) {
        out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (out < 0) {
            bk_fail_errno(e, "creating", dst);
            close(in);
            return -1;
        }
    }
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit2(&z, 15 + 16) != Z_OK) {
        close(in);
        if (out >= 0) {
            close(out);
            unlink(dst);
        }
        bk_fail(e, "internal_error", "inflateInit2 failed");
        return -1;
    }
    unsigned char *ibuf = malloc(65536), *obuf = malloc(65536);
    bk_sha s;
    bk_sha_init(&s);
    long long total = 0;
    int rc = 0, ended = 0;
    if (!ibuf || !obuf)
        rc = -1, bk_fail(e, "internal_error", "out of memory");
    while (!rc) {
        ssize_t r = read(in, ibuf, 65536);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            rc = -1, bk_fail_errno(e, "reading", src);
            break;
        }
        if (r == 0)
            break;
        bk_sha_update(&s, ibuf, (size_t)r);
        total += r;
        if (ended) { /* bytes after the gzip member */
            rc = -2, bk_fail(e, "snapshot_invalid", "trailing data after the gzip stream");
            continue;
        }
        z.next_in = ibuf;
        z.avail_in = (uInt)r;
        while (z.avail_in && !rc && !ended) {
            z.next_out = obuf;
            z.avail_out = 65536;
            int zr = inflate(&z, Z_NO_FLUSH);
            if (zr != Z_OK && zr != Z_STREAM_END) {
                rc = zr == Z_MEM_ERROR ? -1 : -2;
                bk_fail(e, rc == -1 ? "internal_error" : "snapshot_invalid", "gzip stream: %s",
                        z.msg ? z.msg : "damaged");
                break;
            }
            size_t have = 65536 - z.avail_out;
            if (out >= 0 && have && bk_write_all(out, obuf, have)) {
                rc = -1, bk_fail_errno(e, "writing", dst);
                break;
            }
            if (zr == Z_STREAM_END) {
                ended = 1;
                if (z.avail_in)
                    rc = -2, bk_fail(e, "snapshot_invalid", "trailing data after the gzip stream");
            }
        }
    }
    if (!rc && !ended)
        rc = -2, bk_fail(e, "snapshot_invalid", "gzip stream is truncated");
    inflateEnd(&z);
    free(ibuf);
    free(obuf);
    close(in);
    if (out >= 0) {
        if (!rc && fsync(out))
            rc = -1, bk_fail_errno(e, "syncing", dst);
        if (close(out) && !rc)
            rc = -1, bk_fail_errno(e, "closing", dst);
        if (rc)
            unlink(dst);
    }
    if (!rc) {
        bk_sha_hex(&s, sha);
        if (gz_size)
            *gz_size = total;
    }
    return rc;
}

/* ---- SQLite helpers ------------------------------------------------------------------------ */

static int db_exec(sqlite3 *db, const char *sql)
{
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

/* Binds up to three text parameters (NULL binds SQL NULL). */
static sqlite3_stmt *db_prep(sqlite3 *db, const char *sql, const char *p1, const char *p2, const char *p3)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return NULL;
    const char *ps[3] = {p1, p2, p3};
    int np = sqlite3_bind_parameter_count(st);
    for (int i = 0; i < np && i < 3; i++) {
        if (ps[i])
            sqlite3_bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(st, i + 1);
    }
    return st;
}

static int db_int(sqlite3 *db, const char *sql, long long *out)
{
    sqlite3_stmt *st = db_prep(db, sql, NULL, NULL, NULL);
    if (!st)
        return -1;
    int rc = sqlite3_step(st) == SQLITE_ROW ? 0 : -1;
    if (!rc)
        *out = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return rc;
}

/* First column of the first row as a malloc'd string; *out NULL when no row or SQL NULL. */
static int db_text(sqlite3 *db, const char *sql, const char *p1, const char *p2, const char *p3, char **out)
{
    *out = NULL;
    sqlite3_stmt *st = db_prep(db, sql, p1, p2, p3);
    if (!st)
        return -1;
    int r = sqlite3_step(st), rc = 0;
    if (r == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        if (t && !(*out = strdup((const char *)t)))
            rc = -1;
    } else if (r != SQLITE_DONE) {
        rc = -1;
    }
    sqlite3_finalize(st);
    return rc;
}

static int db_set_setting(sqlite3 *db, const char *key, const char *value)
{
    sqlite3_stmt *st = db_prep(db,
                               "INSERT INTO settings(key, value) VALUES(?1, ?2) "
                               "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
                               key, value, NULL);
    if (!st)
        return -1;
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    return rc;
}

/* Opens a catalog read-write the way the daemon keeps it (WAL, synchronous FULL, foreign keys). */
#ifndef SQLITE_OPEN_NOFOLLOW
#define SQLITE_OPEN_NOFOLLOW 0 /* SQLite before 3.31: the callers lstat first */
#endif

static int bk_open_catalog(const char *path, sqlite3 **out)
{
    sqlite3 *db = NULL;
    long long n;
    *out = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW, NULL) !=
            SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    APP_SQLITE_NO_PERSIST_WAL(db);
    if (sqlite3_busy_timeout(db, 5000) != SQLITE_OK || db_exec(db, "PRAGMA journal_mode=WAL") ||
        db_exec(db, "PRAGMA synchronous=FULL") || db_exec(db, "PRAGMA foreign_keys=ON") ||
        db_int(db, "SELECT count(*) FROM sqlite_master", &n)) {
        sqlite3_close(db);
        return -1;
    }
    *out = db;
    return 0;
}

/* ---- JSON through SQLite's JSON functions (a private in-memory connection) ---------------- */

static sqlite3 *jmem(void)
{
    sqlite3 *m = NULL;
    if (sqlite3_open_v2(":memory:", &m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(m);
        return NULL;
    }
    return m;
}

/* type: json_type ("" when the path is absent); text/int: the value. Returns 0, -1 on error. */
static int jget(sqlite3 *m, const char *json, const char *path, char *type, size_t tcap, char *text,
                size_t cap, long long *iv)
{
    sqlite3_stmt *st = db_prep(m, "SELECT json_type(?1, ?2), json_extract(?1, ?2)", json, path, NULL);
    if (!st)
        return -1;
    if (type)
        type[0] = 0;
    if (text)
        text[0] = 0;
    if (iv)
        *iv = 0;
    int r = sqlite3_step(st);
    if (r == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        if (type && t)
            snprintf(type, tcap, "%s", (const char *)t);
        const unsigned char *v = sqlite3_column_text(st, 1);
        if (text && v)
            snprintf(text, cap, "%s", (const char *)v);
        if (iv)
            *iv = sqlite3_column_int64(st, 1);
    }
    sqlite3_finalize(st);
    return r == SQLITE_ROW ? 0 : -1;
}

static int jis_object(sqlite3 *m, const char *json)
{
    char t[16];
    long long valid = 0;
    sqlite3_stmt *st = db_prep(m, "SELECT json_valid(?1)", json, NULL, NULL);
    if (!st)
        return 0;
    if (sqlite3_step(st) == SQLITE_ROW)
        valid = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return valid && jget(m, json, "$", t, sizeof t, NULL, 0, NULL) == 0 && strcmp(t, "object") == 0;
}

/* ---- settings (API.md 10) ------------------------------------------------------------------ */

enum { V_ENUM, V_HHMM, V_INT, V_BOOL, V_INTNULL };

typedef struct bk_leaf {
    const char *path;
    int kind;
    long long lo, hi;
    const char *enums; /* "|a|b|" */
} bk_leaf;

static const bk_leaf bk_leaves[] = {
    {"apply.policy", V_ENUM, 0, 0, "|manual|scheduled|idle|"},
    {"apply.at", V_HHMM, 0, 0, NULL},
    {"apply.idle_minutes", V_INT, 1, 1440, NULL},
    {"auto_demote", V_BOOL, 0, 0, NULL},
    {"verify", V_ENUM, 0, 0, "|hash|size|"},
    {"transfers_per_root", V_INT, 1, 8, NULL},
    {"watchdog_seconds", V_INT, 5, 600, NULL},
    {"cache.originals_cap_bytes", V_INT, 0, (1LL << 53), NULL},
    {"cache.previews_cap_bytes", V_INT, 0, (1LL << 53), NULL},
    {"cache.embedded_cap_bytes", V_INT, 0, (1LL << 53), NULL},
    {"cache.proxies_cap_bytes", V_INT, 0, (1LL << 53), NULL},
    {"cache.inbox_min_free_bytes", V_INT, 1LL << 30, (1LL << 53), NULL},
    {"backup.schedule.mode", V_ENUM, 0, 0, "|daily|interval|off|"},
    {"backup.schedule.at", V_HHMM, 0, 0, NULL},
    {"backup.schedule.interval_minutes", V_INTNULL, 15, 10080, NULL},
    {"backup.schedule.after_apply", V_BOOL, 0, 0, NULL},
    {"backup.retention.daily", V_INT, 1, 365, NULL},
    {"backup.retention.weekly", V_INT, 0, 520, NULL},
    {"backup.retention.monthly", V_INT, 0, 1200, NULL},
    {"deep_verify.mode", V_ENUM, 0, 0, "|off|nightly|"},
    {"deep_verify.at", V_HHMM, 0, 0, NULL},
    {"deep_verify.slice_minutes", V_INT, 5, 600, NULL},
};
static const char *const bk_objects[] = {"apply", "cache", "backup", "backup.schedule", "backup.retention",
                                         "deep_verify"};
#define BK_NLEAVES (sizeof bk_leaves / sizeof bk_leaves[0])
#define BK_NOBJECTS (sizeof bk_objects / sizeof bk_objects[0])

static const bk_leaf *bk_leaf_of(const char *path)
{
    for (size_t i = 0; i < BK_NLEAVES; i++)
        if (strcmp(bk_leaves[i].path, path) == 0)
            return &bk_leaves[i];
    return NULL;
}

static int bk_is_object_path(const char *path)
{
    for (size_t i = 0; i < BK_NOBJECTS; i++)
        if (strcmp(bk_objects[i], path) == 0)
            return 1;
    return 0;
}

/* Every member must be a known object or leaf; null only for interval_minutes. Keys are taken
 * raw (json_tree's key column) and must be [a-z_]+, so no quoting or dots can alias a path. */
static int bk_check_keys(sqlite3 *m, const char *json, char *param, size_t pcap)
{
    enum { MAXN = 256 };
    static const char none[] = "";
    sqlite3_stmt *st = db_prep(m, "SELECT id, parent, key, type FROM json_tree(?1) ORDER BY id", json, NULL, NULL);
    long long ids[MAXN];
    char paths[MAXN][96], types[MAXN][8];
    int n = 0, rc = 0;
    snprintf(param, pcap, "%s", none);
    if (!st)
        return -1;
    while (rc == 0 && sqlite3_step(st) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(st, 0);
        const char *key = (const char *)sqlite3_column_text(st, 2);
        const char *ty = (const char *)sqlite3_column_text(st, 3);
        int pi = -1;
        if (n == MAXN) {
            rc = -1;
            break;
        }
        if (sqlite3_column_type(st, 1) != SQLITE_NULL) {
            long long parent = sqlite3_column_int64(st, 1);
            for (int i = 0; i < n; i++)
                if (ids[i] == parent)
                    pi = i;
            if (pi < 0) {
                rc = -1;
                break;
            }
        }
        ids[n] = id;
        snprintf(types[n], sizeof types[n], "%s", ty ? ty : "");
        paths[n][0] = 0;
        if (pi >= 0 && strcmp(types[pi], "object") == 0) {
            /* a member of an object (descendants of arrays or rejected leaves are not checked) */
            int okkey = key && key[0] && strlen(key) < 40 && sqlite3_column_type(st, 2) == SQLITE_TEXT;
            for (const char *k = key; okkey && *k; k++)
                okkey = (*k >= 'a' && *k <= 'z') || *k == '_';
            char parent_path[96];
            memcpy(parent_path, paths[pi], sizeof parent_path);
            if (okkey) {
                int w = snprintf(paths[n], sizeof paths[n], "%s%s%s", parent_path, parent_path[0] ? "." : "", key);
                okkey = w > 0 && (size_t)w < sizeof paths[n];
            }
            const bk_leaf *lf = okkey ? bk_leaf_of(paths[n]) : NULL;
            int ok = okkey && (strcmp(types[n], "object") == 0 ? bk_is_object_path(paths[n])
                               : strcmp(types[n], "null") == 0 ? lf && lf->kind == V_INTNULL
                                                                : lf != NULL);
            if (!ok) {
                char full[96 + 1 + 41];
                if (okkey) {
                    size_t pl = strlen(paths[n]);
                    memcpy(full, paths[n], pl < sizeof full ? pl + 1 : sizeof full);
                    full[sizeof full - 1] = 0;
                } else
                    snprintf(full, sizeof full, "%s%s%.40s", parent_path, parent_path[0] ? "." : "", key ? key : "");
                size_t l = strlen(full);
                l = l < pcap - 1 ? l : pcap - 1;
                memcpy(param, full, l);
                param[l] = 0;
                rc = -1;
            }
            if (strcmp(types[n], "object") != 0)
                snprintf(types[n], sizeof types[n], "%s", "leaf"); /* its children are not members */
        } else if (pi >= 0) {
            snprintf(types[n], sizeof types[n], "%s", "leaf");
        }
        n++;
    }
    sqlite3_finalize(st);
    return rc;
}

static int bk_check_value(sqlite3 *m, const char *json, const bk_leaf *lf)
{
    char path[96], type[16], text[64];
    long long iv;
    snprintf(path, sizeof path, "$.%s", lf->path);
    if (jget(m, json, path, type, sizeof type, text, sizeof text, &iv))
        return -1;
    switch (lf->kind) {
    case V_ENUM: {
        char pat[80];
        snprintf(pat, sizeof pat, "|%s|", text);
        return strcmp(type, "text") == 0 && text[0] && !strchr(text, '|') && strstr(lf->enums, pat) ? 0 : -1;
    }
    case V_HHMM:
        return strcmp(type, "text") == 0 && strlen(text) == 5 && text[2] == ':' && text[0] >= '0' &&
                       text[0] <= '2' && text[1] >= '0' && text[1] <= '9' && text[3] >= '0' && text[3] <= '5' &&
                       text[4] >= '0' && text[4] <= '9' && (text[0] - '0') * 10 + (text[1] - '0') < 24
                   ? 0
                   : -1;
    case V_BOOL:
        return strcmp(type, "true") == 0 || strcmp(type, "false") == 0 ? 0 : -1;
    case V_INTNULL:
        if (strcmp(type, "null") == 0 || type[0] == 0)
            return 0;
        /* fall through */
    default:
        return strcmp(type, "integer") == 0 && iv >= lf->lo && iv <= lf->hi ? 0 : -1;
    }
}

/* Validates a whole settings object. */
static int bk_settings_valid(sqlite3 *m, const char *json, char *param, size_t pcap)
{
    if (!jis_object(m, json)) {
        snprintf(param, pcap, "%s", "");
        return -1;
    }
    if (bk_check_keys(m, json, param, pcap))
        return -1;
    for (size_t i = 0; i < BK_NLEAVES; i++) {
        if (bk_check_value(m, json, &bk_leaves[i])) {
            snprintf(param, pcap, "%s", bk_leaves[i].path);
            return -1;
        }
    }
    char mode[16];
    char type[16];
    if (jget(m, json, "$.backup.schedule.mode", NULL, 0, mode, sizeof mode, NULL) ||
        jget(m, json, "$.backup.schedule.interval_minutes", type, sizeof type, NULL, 0, NULL))
        return -1;
    if (strcmp(mode, "interval") == 0 && strcmp(type, "integer") != 0) {
        snprintf(param, pcap, "%s", "backup.schedule.interval_minutes");
        return -1;
    }
    return 0;
}

static void bk_settings_defaults(const char *root, char *out, size_t cap)
{
    long long inbox = 20000000000LL;
    struct statvfs vfs;
    if (root && statvfs(root, &vfs) == 0) {
        long long freeb = (long long)vfs.f_bavail * (long long)vfs.f_frsize;
        inbox = freeb / 4;
        if (inbox < (1LL << 30))
            inbox = 1LL << 30;
        if (inbox > 20000000000LL)
            inbox = 20000000000LL;
    }
    snprintf(out, cap,
             "{\"apply\":{\"policy\":\"manual\",\"at\":\"02:00\",\"idle_minutes\":15},\"auto_demote\":false,"
             "\"verify\":\"hash\",\"transfers_per_root\":2,\"watchdog_seconds\":30,"
             "\"cache\":{\"originals_cap_bytes\":0,\"previews_cap_bytes\":1000000000,\"embedded_cap_bytes\":0,"
             "\"proxies_cap_bytes\":1000000000,\"inbox_min_free_bytes\":%lld},"
             "\"backup\":{\"schedule\":{\"mode\":\"daily\",\"at\":\"03:00\",\"interval_minutes\":null,"
             "\"after_apply\":false},\"retention\":{\"daily\":7,\"weekly\":4,\"monthly\":12}},"
             "\"deep_verify\":{\"mode\":\"off\",\"at\":\"01:00\",\"slice_minutes\":60}}",
             inbox);
}

/* json_patch(base, patch) keeping an explicit or absent interval_minutes as JSON null (json_patch
 * deletes members set to null). Returns a malloc'd string or NULL. */
static char *bk_merge(sqlite3 *m, const char *base, const char *patch)
{
    char *out = NULL;
    if (db_text(m,
                "SELECT CASE WHEN json_type(p, '$.backup.schedule') = 'object' THEN "
                "json_set(p, '$.backup.schedule.interval_minutes', "
                "json_extract(p, '$.backup.schedule.interval_minutes')) ELSE p END "
                "FROM (SELECT json_patch(?1, ?2) AS p)",
                base, patch, NULL, &out))
        return NULL;
    return out;
}

/* The current settings: the catalog's "config" merged over the defaults; the defaults when the
 * stored value is missing or invalid. Caller holds a->mu when db is a->db. malloc'd. */
static char *bk_settings_load(sqlite3 *db, sqlite3 *m, const char *root)
{
    char defaults[1024], param[96];
    char *go = NULL;
    if (bk_go_app && app_settings_json((app *)bk_go_app, &go) == 0) /* Go: config.json is the authority */
        return go;
    bk_settings_defaults(root, defaults, sizeof defaults);
    char *stored = NULL, *merged = NULL;
    if (db && db_text(db, "SELECT value FROM settings WHERE key = 'config'", NULL, NULL, NULL, &stored) == 0 &&
        stored && jis_object(m, stored))
        merged = bk_merge(m, defaults, stored);
    free(stored);
    if (merged && bk_settings_valid(m, merged, param, sizeof param) == 0)
        return merged;
    free(merged);
    return strdup(defaults);
}

/* ---- module state -------------------------------------------------------------------------- */

enum { BK_IDLE = 0, BK_BACKUP = 1, BK_RESTORE = 2 };

static struct {
    pthread_mutex_t mu;
    int busy;               /* BK_IDLE, BK_BACKUP or BK_RESTORE */
    long long job_id;       /* the running job */
    int failed;             /* the last backup attempt failed */
    char err_code[40];
    char err_msg[400];
    char last_attempt[32];
    /* A restore staged for the next start (backup_restore_pending). */
    int pending;
    char pend_snapshot[BK_NAME_LEN + 1];
    char pend_at[32];        /* the snapshot's time */
    char pend_staged_at[32];
    long long pend_assets;
    /* What the start did with the last staged restore: "" (nothing), installed, rejected, failed. */
    char rs_state[16];
    char rs_snapshot[BK_NAME_LEN + 1];
    char rs_at[32];
    char rs_msg[400];
} bk = {.mu = PTHREAD_MUTEX_INITIALIZER};

/* Remembers what the start did with a staged restore (GET /api/backup "last_restore"). */
static void bk_note_restore(const char *state, const char *snapshot, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void bk_note_restore(const char *state, const char *snapshot, const char *fmt, ...)
{
    char now[32];
    bk_ts(time(NULL), now);
    pthread_mutex_lock(&bk.mu);
    snprintf(bk.rs_state, sizeof bk.rs_state, "%s", state);
    snprintf(bk.rs_snapshot, sizeof bk.rs_snapshot, "%s", snapshot ? snapshot : "");
    snprintf(bk.rs_at, sizeof bk.rs_at, "%s", now);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(bk.rs_msg, sizeof bk.rs_msg, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&bk.mu);
}

/* ---- manifest (STORAGE.md 10) -------------------------------------------------------------- */

typedef struct bk_manifest {
    char library_id[33];
    char snapshot[BK_NAME_LEN + 1];
    char sha256[65];
    long long size, schema, assets;
} bk_manifest;

/* The checks of a manifest's text (backup.Manifest.check): 1 valid (in *mf), -2 invalid. */
static int bk_parse_manifest(sqlite3 *m, const char *raw, bk_manifest *mf)
{
    int rc = -2;
    char fmt[40], t[16];
    long long ver = 0;
    memset(mf, 0, sizeof *mf);
    if (jis_object(m, raw) && jget(m, raw, "$.format", NULL, 0, fmt, sizeof fmt, NULL) == 0 &&
        strcmp(fmt, "okphotos-backup") == 0 && jget(m, raw, "$.version", t, sizeof t, NULL, 0, &ver) == 0 &&
        strcmp(t, "integer") == 0 && ver == 1 &&
        jget(m, raw, "$.library_id", NULL, 0, mf->library_id, sizeof mf->library_id, NULL) == 0 &&
        bk_valid_hex(mf->library_id, 32) &&
        jget(m, raw, "$.snapshot", NULL, 0, mf->snapshot, sizeof mf->snapshot, NULL) == 0 &&
        bk_parse_name(mf->snapshot, NULL) &&
        jget(m, raw, "$.sha256", NULL, 0, mf->sha256, sizeof mf->sha256, NULL) == 0 &&
        bk_valid_hex(mf->sha256, 64) && jget(m, raw, "$.size", t, sizeof t, NULL, 0, &mf->size) == 0 &&
        strcmp(t, "integer") == 0 && mf->size > 0 &&
        jget(m, raw, "$.schema_version", t, sizeof t, NULL, 0, &mf->schema) == 0 && strcmp(t, "integer") == 0 &&
        mf->schema > 0 && jget(m, raw, "$.asset_count", t, sizeof t, NULL, 0, &mf->assets) == 0 &&
        strcmp(t, "integer") == 0 && mf->assets >= 0)
        rc = 1;
    if (rc != 1)
        memset(mf, 0, sizeof *mf);
    return rc;
}

/* Returns 1 (valid manifest in *mf), 0 (none), -2 (present but invalid), -1 (I/O error). */
static int bk_read_manifest(const bk_paths *p, sqlite3 *m, bk_manifest *mf)
{
    char path[PATH_MAX], *raw = NULL;
    memset(mf, 0, sizeof *mf);
    if (bk_join(path, p->bcat, BK_MANIFEST))
        return -1;
    int r = bk_read_small(path, BK_MAX_MANIFEST, &raw);
    if (r <= 0)
        return r == -2 ? -2 : r;
    r = bk_parse_manifest(m, raw, mf);
    free(raw);
    return r;
}

static long long bk_file_size(const char *dir, const char *name)
{
    char path[PATH_MAX];
    struct stat st;
    if (bk_join(path, dir, name) || lstat(path, &st) || !S_ISREG(st.st_mode))
        return -1;
    return (long long)st.st_size;
}

/* ---- snapshot listing ---------------------------------------------------------------------- */

typedef struct bk_snap {
    char name[BK_NAME_LEN + 1];
    time_t t;
    long long size; /* on the root, -1 when absent */
} bk_snap;

static int bk_cmp_newest(const void *x, const void *y)
{
    const bk_snap *a = x, *b = y;
    return a->t < b->t ? 1 : a->t > b->t ? -1 : strcmp(b->name, a->name);
}

/* Snapshot files on the backup root, newest first. Returns the count, -1 on error. */
static int bk_list_root(const bk_paths *p, bk_snap *out, int max)
{
    DIR *d = opendir(p->bcat);
    if (!d)
        return errno == ENOENT ? 0 : -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        time_t t;
        if (!bk_parse_name(de->d_name, &t))
            continue;
        long long sz = bk_file_size(p->bcat, de->d_name);
        if (sz < 0)
            continue;
        memcpy(out[n].name, de->d_name, BK_NAME_LEN + 1); /* length checked by bk_parse_name */
        out[n].t = t;
        out[n].size = sz;
        n++;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof *out, bk_cmp_newest);
    return n;
}

/* Removes what this module leaves behind in dir. BK_CLEAN_ROOT: ".okphotos-*.tmp-*" and
 * ".latest.json.tmp-*" (backup/catalog); BK_CLEAN_STAGING: also backup-*, restore-* and temp files
 * (state/snapshots, ours alone); BK_CLEAN_TEMP: validate-* only (temp/ is shared). */
enum { BK_CLEAN_ROOT, BK_CLEAN_STAGING, BK_CLEAN_TEMP };
static void bk_clean_dir(const char *dir, int mode)
{
    struct stat dst;
    if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode)) /* never through a symlink */
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *de;
    char path[PATH_MAX];
    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        int tmp = n[0] == '.' && strstr(n, ".tmp-") != NULL &&
                  (mode == BK_CLEAN_STAGING || strncmp(n, "." BK_SNAP_PREFIX, 10) == 0 ||
                   strncmp(n, "." BK_MANIFEST ".tmp-", 18) == 0);
        int stage = mode == BK_CLEAN_STAGING && (strncmp(n, "backup-", 7) == 0 || strncmp(n, "restore-", 8) == 0);
        int val = mode == BK_CLEAN_TEMP && strncmp(n, "validate-", 9) == 0;
        if (mode == BK_CLEAN_TEMP)
            tmp = 0;
        if ((tmp || stage || val) && bk_join(path, dir, n) == 0)
            unlink(path);
    }
    closedir(d);
}

/* ---- retention (STORAGE.md 10) ------------------------------------------------------------- */

static int bk_key(time_t t, int which)
{
    char b[16];
    bk_fmt(t, which == 0 ? "%Y%j" : which == 1 ? "%G%V" : "%Y%m", b, sizeof b);
    return atoi(b);
}

/* Marks keep[i] for snaps (newest first) per daily/weekly/monthly; protected names are kept. */
static void bk_prune(const bk_snap *s, int n, const long long lim[3], const char *protect1,
                     const char *protect2, int *keep)
{
    for (int i = 0; i < n; i++)
        keep[i] = (protect1 && strcmp(s[i].name, protect1) == 0) || (protect2 && strcmp(s[i].name, protect2) == 0);
    for (int w = 0; w < 3; w++) {
        int seen[BK_MAX_SNAPS], ns = 0;
        if (lim[w] <= 0)
            continue;
        for (int i = 0; i < n; i++) {
            int k = bk_key(s[i].t, w), dup = 0;
            for (int j = 0; j < ns; j++)
                dup |= seen[j] == k;
            if (dup)
                continue;
            if (ns == lim[w])
                break;
            seen[ns++] = k;
            keep[i] = 1;
        }
    }
}

/* ---- snapshot rows ------------------------------------------------------------------------- */

static void bk_snapshot_json(sb *b, sqlite3_stmt *st, int latest)
{
    /* columns: name, at, size, sha256, schema_version, asset_count, state */
    sb_s(b, "{\"name\":");
    sb_q(b, (const char *)sqlite3_column_text(st, 0));
    sb_s(b, ",\"at\":");
    sb_q(b, (const char *)sqlite3_column_text(st, 1));
    sb_s(b, ",\"size\":");
    if (sqlite3_column_type(st, 2) == SQLITE_NULL)
        sb_s(b, "null");
    else
        sb_f(b, "%lld", (long long)sqlite3_column_int64(st, 2));
    sb_s(b, ",\"sha256\":");
    sb_q(b, (const char *)sqlite3_column_text(st, 3));
    sb_f(b, ",\"schema\":%lld,\"assets\":%lld,\"state\":", (long long)sqlite3_column_int64(st, 4),
         (long long)sqlite3_column_int64(st, 5));
    sb_q(b, (const char *)sqlite3_column_text(st, 6));
    sb_f(b, ",\"latest\":%s}", latest ? "true" : "false");
}

static int bk_put_row(sqlite3 *db, const char *name, const char *at, const char *path, const char *sha,
                      long long size, long long schema, long long assets, const char *state)
{
    char now[32];
    bk_ts(time(NULL), now);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO backups(name, at, path, sha256, size, schema_version, asset_count, state, "
                           "created_at, updated_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?9) "
                           "ON CONFLICT(name) DO UPDATE SET at = excluded.at, path = excluded.path, "
                           "sha256 = excluded.sha256, size = excluded.size, schema_version = excluded.schema_version, "
                           "asset_count = excluded.asset_count, state = excluded.state, updated_at = excluded.updated_at",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, at, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, path, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, sha, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, size);
    sqlite3_bind_int64(st, 6, schema);
    sqlite3_bind_int64(st, 7, assets);
    sqlite3_bind_text(st, 8, state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 9, now, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    return rc;
}

/* Locked wrappers over a->db. */
static int bk_locked_exec(app *a, const char *sql, const char *p1, const char *p2)
{
    pthread_mutex_lock(&a->mu);
    int rc = -1;
    if (a->db) {
        sqlite3_stmt *st = db_prep(a->db, sql, p1, p2, NULL);
        if (st) {
            rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
            sqlite3_finalize(st);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return rc;
}

/* ---- validation of a snapshot file --------------------------------------------------------- */

typedef struct bk_check {
    char sha256[65];
    long long size, schema, assets;
    char library_id[33];
} bk_check;

/* Checks dir/name: hash (against expect_sha when given), gunzip to staged (kept on success),
 * integrity_check, schema == want_schema (when > 0), library_id == want_lib (when given), no
 * work in progress; the kept copy is left in journal mode WAL when wal (a Go catalog: okphotosd
 * and go_catalog_open need it), else DELETE. Returns 0, -1 I/O error, -2 invalid, -3 invalid
 * for a reason an older snapshot is no answer to (another schema, work in progress) (e->code
 * snapshot_invalid). */
static int bk_check_snapshot(const char *dir, const char *name, const char *expect_sha, long long want_schema,
                             const char *want_lib, const char *staged, bk_check *c, bk_err *e, int wal)
{
    char src[PATH_MAX];
    memset(c, 0, sizeof *c);
    if (bk_join(src, dir, name))
        return bk_fail(e, "internal_error", "path too long");
    unlink(staged);
    int r = bk_gunzip(src, staged, c->sha256, &c->size, e);
    if (r)
        return r;
    if (expect_sha && expect_sha[0] && strcmp(expect_sha, c->sha256) != 0) {
        unlink(staged);
        bk_fail(e, "snapshot_invalid", "%s: SHA-256 %s does not match the recorded %s", name, c->sha256, expect_sha);
        return -2;
    }
    sqlite3 *db = NULL;
    char *ic = NULL, *lib = NULL;
    int rc = 0;
    int open_ok = sqlite3_open_v2(staged, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK;
    if (open_ok) APP_SQLITE_NO_PERSIST_WAL(db);
    if (!open_ok) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: not an SQLite database", name);
    } else if (db_text(db, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: integrity_check: %s", name, ic ? ic : "failed");
    } else if (db_int(db, "PRAGMA user_version", &c->schema) || c->schema <= 0) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: no schema version", name);
    } else if (want_schema > 0 && c->schema != want_schema) {
        rc = -3, bk_fail(e, "snapshot_invalid", "%s: schema version %lld, this build uses %lld%s", name, c->schema,
                         want_schema, c->schema < want_schema ? " (migrating an older snapshot is not supported)" : "");
    } else if (db_int(db, "SELECT count(*) FROM assets", &c->assets)) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: no assets table", name);
    } else if (db_text(db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &lib)) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: no settings table", name);
    } else {
        if (lib && bk_valid_hex(lib, 32))
            snprintf(c->library_id, sizeof c->library_id, "%s", lib);
        char why[160];
        long long lw = 0;
        if (want_lib && want_lib[0] && strcmp(c->library_id, want_lib) != 0)
            rc = -2, bk_fail(e, "snapshot_invalid", "%s: library_id %s differs from the backup root's %s", name,
                             c->library_id[0] ? c->library_id : "(none)", want_lib);
        /* Work the snapshot recorded in progress would be resumed against tier files that have
         * moved on since (app.h "restore reconcile"): such a snapshot is never restored. A Go
         * library's snapshot of an older schema has not every table this query reads: its work in
         * progress is checked by go_catalog_upgrade_staged before it migrates the staged copy,
         * and again on the migrated copy (bk_stage_schema). */
        else if (!(want_schema == 0 && c->schema < go_catalog_migration_count()) &&
                 (lw = app_live_work(db, NULL, why, sizeof why)) != 0)
            rc = -3, bk_fail(e, "snapshot_invalid", "%s: %s; restoring it would resume that work", name,
                             lw < 0 ? "its work in progress cannot be read" : why);
        /* A self-contained file for the rename into place: no WAL beside it. */
        else if (db_exec(db, wal ? "PRAGMA journal_mode=WAL" : "PRAGMA journal_mode=DELETE"))
            rc = -1, bk_fail(e, "io_error", "%s: %s", name, sqlite3_errmsg(db));
    }
    free(ic);
    free(lib);
    if (sqlite3_close(db) != SQLITE_OK && !rc)
        rc = -1, bk_fail(e, "io_error", "closing %s", staged);
    if (rc)
        unlink(staged);
    return rc;
}

/* ---- backup run (STORAGE.md 10, steps 1-7) ------------------------------------------------- */

typedef struct bk_job {
    app *a;
    int kind;
    int ran;
    char snapshot[BK_NAME_LEN + 1]; /* restore: "" = newest valid */
    int replace, keep_settings;
    /* A Go layout without a library (a new install): the backup root the request named, a
     * local directory or an authorized okdisk:// root with a backup marker of any library. */
    int fresh;
    char from[PATH_MAX];
} bk_job;

static int bk_cancelled(ok_job *j) { return j && ok_job_cancelled(j); }

static void bk_progress(ok_job *j, unsigned done, unsigned total, const char *msg)
{
    if (j)
        ok_job_progress(j, done, total, msg);
}

static int bk_library_id(app *a, char out[33], bk_err *e)
{
    char *lib = NULL;
    out[0] = 0;
    pthread_mutex_lock(&a->mu);
    int rc = a->db ? db_text(a->db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &lib)
                   : -1;
    if (rc == 0 && !lib) {
        /* First backup of a library without an id: give it one (STORAGE.md 3.1 format). */
        unsigned char rnd[16];
        char hex[33];
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read(fd, rnd, sizeof rnd) != (ssize_t)sizeof rnd)
            rc = -1;
        if (fd >= 0)
            close(fd);
        if (rc == 0) {
            for (int i = 0; i < 16; i++)
                snprintf(hex + 2 * i, 3, "%02x", rnd[i]);
            sqlite3_stmt *st =
                db_prep(a->db, "INSERT OR IGNORE INTO settings(key, value) VALUES('library_id', ?1)", hex, NULL, NULL);
            rc = st && sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
            sqlite3_finalize(st);
            if (rc == 0)
                rc = db_text(a->db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &lib);
        }
    }
    pthread_mutex_unlock(&a->mu);
    if (rc || !lib || !bk_valid_hex(lib, 32)) {
        free(lib);
        return bk_fail(e, rc ? "io_error" : "internal_error", "the catalog has no valid library_id");
    }
    snprintf(out, 33, "%s", lib);
    free(lib);
    return 0;
}

/* Step 1: what an interrupted run left. Manifest problems remove the manifest (the commit). */
static int bk_repair(app *a, ok_job *j, const bk_paths *p, sqlite3 *m, bk_err *e)
{
    if (bk_exists(p->journal)) /* a staged restore: its copy stays until the next start */
        return bk_fail(e, "restore_pending", "a restore was interrupted; restart OkPhotos so that it is completed or undone");
    bk_clean_dir(p->snaps, BK_CLEAN_STAGING);
    bk_clean_dir(p->bcat, BK_CLEAN_ROOT);
    if (bk_locked_exec(a, "DELETE FROM backups WHERE state = 'local'", NULL, NULL))
        return bk_fail(e, "io_error", "clearing local backup rows");
    bk_manifest mf;
    int r = bk_read_manifest(p, m, &mf);
    if (r == -1)
        return bk_fail(e, "io_error", "reading %s/" BK_MANIFEST, p->bcat);
    long long fsz = r == 1 ? bk_file_size(p->bcat, mf.snapshot) : 0;
    if (r == -2 || (r == 1 && fsz != mf.size)) {
        char path[PATH_MAX];
        /* internal/backup run.go repair: t.Warnf("removing catalog/latest.json: %s", bad) */
        if (j && r == -2)
            wire_job_log(j, "warn", "removing catalog/" BK_MANIFEST ": the manifest is not valid");
        else if (j && fsz < 0)
            wire_job_log(j, "warn", "removing catalog/" BK_MANIFEST ": snapshot %s named by the manifest is missing",
                         mf.snapshot);
        else if (j)
            wire_job_log(j, "warn", "removing catalog/" BK_MANIFEST ": snapshot %s has %lld bytes, the manifest says %lld",
                         mf.snapshot, fsz, mf.size);
        if (bk_join(path, p->bcat, BK_MANIFEST) || (unlink(path) && errno != ENOENT) || bk_fsync_dir(p->bcat))
            return bk_fail(e, "io_error", "removing a manifest that names no usable snapshot");
    }
    return 0;
}

/* latest.json exactly as json.MarshalIndent(backup.Manifest, "", "  ") + "\n" writes it (every
 * member is hex, a snapshot name, an integer or a timestamp: nothing to escape). Its length, or
 * -1 when it does not fit. */
static int bk_manifest_text(char *buf, size_t cap, const char *lib, const char *name, const char *sha, long long size,
                            long long schema, long long assets)
{
    char now[32];
    bk_ts(time(NULL), now);
    int n = snprintf(buf, cap,
                     "{\n  \"format\": \"okphotos-backup\",\n  \"version\": 1,\n  \"library_id\": \"%s\",\n"
                     "  \"snapshot\": \"%s\",\n  \"sha256\": \"%s\",\n  \"size\": %lld,\n  \"schema_version\": %lld,\n"
                     "  \"asset_count\": %lld,\n  \"created_at\": \"%s\"\n}\n",
                     lib, name, sha, size, schema, assets, now);
    return n <= 0 || (size_t)n >= cap ? -1 : n;
}

static int bk_write_manifest(const bk_paths *p, const char *lib, const char *name, const char *sha, long long size,
                             long long schema, long long assets, bk_err *e)
{
    char buf[1024];
    int n = bk_manifest_text(buf, sizeof buf, lib, name, sha, size, schema, assets);
    if (n < 0)
        return bk_fail(e, "internal_error", "manifest too long");
    return bk_write_atomic(p->bcat, BK_MANIFEST, buf, (size_t)n, e);
}

/* Step 6: retention; errors are reported, the backup stays committed. */
static void bk_retention(app *a, const bk_paths *p, sqlite3 *m, const char *newest, sb *pruned, char *warn,
                         size_t wcap)
{
    static bk_snap s[BK_MAX_SNAPS];
    int keep[BK_MAX_SNAPS];
    long long lim[3] = {7, 4, 12};
    bk_manifest mf;
    pthread_mutex_lock(&a->mu);
    char *cfg = bk_settings_load(a->db, m, p->root);
    pthread_mutex_unlock(&a->mu);
    if (cfg) {
        jget(m, cfg, "$.backup.retention.daily", NULL, 0, NULL, 0, &lim[0]);
        jget(m, cfg, "$.backup.retention.weekly", NULL, 0, NULL, 0, &lim[1]);
        jget(m, cfg, "$.backup.retention.monthly", NULL, 0, NULL, 0, &lim[2]);
        free(cfg);
    }
    int n = bk_list_root(p, s, BK_MAX_SNAPS);
    if (n < 0) {
        snprintf(warn, wcap, "retention: listing the backup root failed");
        return;
    }
    int have = bk_read_manifest(p, m, &mf) == 1;
    bk_prune(s, n, lim, have ? mf.snapshot : NULL, newest, keep);
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        if (bk_join(path, p->bcat, s[i].name))
            continue;
        if (!keep[i]) {
            if (unlink(path) == 0) {
                bk_locked_exec(a, "DELETE FROM backups WHERE name = ?1", s[i].name, NULL);
                if (pruned->n > 1)
                    sb_s(pruned, ",");
                sb_q(pruned, s[i].name);
            } else {
                snprintf(warn, wcap, "retention: removing %s: %s", s[i].name, strerror(errno));
            }
            continue;
        }
        /* A kept file the catalog does not record as verified is read through gzip. */
        long long okrow = 0;
        pthread_mutex_lock(&a->mu);
        sqlite3_stmt *st = a->db ? db_prep(a->db, "SELECT count(*) FROM backups WHERE name = ?1 AND state = 'ok'",
                                           s[i].name, NULL, NULL)
                                 : NULL;
        if (st && sqlite3_step(st) == SQLITE_ROW)
            okrow = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        pthread_mutex_unlock(&a->mu);
        if (!okrow) {
            char sha[65];
            bk_err ge = {{0}, {0}};
            if (bk_gunzip(path, NULL, sha, NULL, &ge) == -2 && unlink(path) == 0) {
                if (pruned->n > 1)
                    sb_s(pruned, ",");
                sb_q(pruned, s[i].name);
            }
        }
    }
    bk_fsync_dir(p->bcat);
    /* Rows follow the root: recorded ok but gone -> missing. */
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = a->db ? db_prep(a->db, "SELECT name FROM backups WHERE state = 'ok'", NULL, NULL, NULL) : NULL;
    char gone[BK_MAX_SNAPS][BK_NAME_LEN + 1];
    int ng = 0;
    while (st && ng < BK_MAX_SNAPS && sqlite3_step(st) == SQLITE_ROW) {
        const char *nm = (const char *)sqlite3_column_text(st, 0);
        if (nm && bk_file_size(p->bcat, nm) < 0)
            snprintf(gone[ng++], BK_NAME_LEN + 1, "%s", nm);
    }
    sqlite3_finalize(st);
    char now[32];
    bk_ts(time(NULL), now);
    for (int i = 0; i < ng && a->db; i++) {
        sqlite3_stmt *u = db_prep(a->db, "UPDATE backups SET state = 'missing', updated_at = ?2 WHERE name = ?1",
                                  gone[i], now, NULL);
        if (u)
            sqlite3_step(u);
        sqlite3_finalize(u);
    }
    pthread_mutex_unlock(&a->mu);
}

/* Step 3 and the compression of step 4 (both layouts): an SQLite online backup of a->db into
 * staged (a->mu released between steps, cancellable), integrity_check, schema version and asset
 * count, journal_mode DELETE; then gzip into gz hashing the compressed bytes. staged stays (the
 * caller removes it). go_schema: the schema version is max(version) of schema_migrations, as
 * okphotosd's readMeta reads it; else PRAGMA user_version. */
static int bk_stage(app *a, ok_job *j, const char *staged, const char *gz, int go_schema, char sha[65],
                    long long *size, long long *schema, long long *assets, bk_err *e)
{
    bk_progress(j, 1, 5, "snapshot");
    sqlite3 *dst = NULL;
    if (sqlite3_open_v2(staged, &dst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
        sqlite3_close(dst);
        return bk_fail(e, "io_error", "creating %s", staged);
    }
    APP_SQLITE_NO_PERSIST_WAL(dst);
    pthread_mutex_lock(&a->mu);
    sqlite3_backup *bu = a->db ? sqlite3_backup_init(dst, "main", a->db, "main") : NULL;
    pthread_mutex_unlock(&a->mu);
    int br = bu ? SQLITE_OK : SQLITE_ERROR;
    while (bu && (br == SQLITE_OK || br == SQLITE_BUSY || br == SQLITE_LOCKED)) {
        if (bk_cancelled(j)) {
            br = SQLITE_ABORT;
            break;
        }
        pthread_mutex_lock(&a->mu);
        br = sqlite3_backup_step(bu, BK_STEP_PAGES);
        pthread_mutex_unlock(&a->mu);
        if (br == SQLITE_BUSY || br == SQLITE_LOCKED)
            sqlite3_sleep(20);
    }
    if (bu) {
        pthread_mutex_lock(&a->mu);
        sqlite3_backup_finish(bu);
        pthread_mutex_unlock(&a->mu);
    }
    if (br != SQLITE_DONE) {
        sqlite3_close(dst);
        if (br == SQLITE_ABORT)
            return bk_fail(e, "cancelled", "the backup was cancelled");
        return bk_fail(e, br == SQLITE_FULL ? "no_space" : "io_error", "SQLite backup: %s", sqlite3_errstr(br));
    }
    char *ic = NULL;
    int bad = db_text(dst, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0 ||
              db_int(dst, go_schema ? "SELECT ifnull(max(version), 0) FROM schema_migrations" : "PRAGMA user_version",
                     schema) ||
              *schema <= 0 || db_int(dst, "SELECT count(*) FROM assets", assets) ||
              db_exec(dst, "PRAGMA journal_mode=DELETE");
    free(ic);
    if (sqlite3_close(dst) != SQLITE_OK || bad)
        return bk_fail(e, "io_error", "the snapshot copy failed its integrity check");
    bk_crash_point(10);
    bk_progress(j, 2, 5, "compress");
    return bk_gzip(staged, gz, sha, size, e);
}

/* ---- backup to an okdisk:// root (served Go library) ----------------------------------------
 *
 * The same run as okphotosd's backup.Service.backup over an OKDisk backup root, used only when
 * the operator authorized its endpoint (--okdisk; app_root_okdisk gives a client with this
 * library's identity, so every call is guarded by the server against the marker): the snapshot
 * is staged locally as for a local root, then Put to catalog/okphotos-<stamp>.db.gz (no-clobber),
 * verified by the server's hash, latest.json written last as Remove + Put and checked (read
 * back by hash, both files listed with their sizes), retention, and a last check. Errors are
 * classified as backup.classify does (offline -> root_offline, mismatch -> hash_mismatch,
 * retryable -> io_error, ...). An unauthorized or offline root fails with root_offline before
 * anything is staged; an unauthorized one is never contacted. */

#define BK_OD_MANIFEST "catalog/" BK_MANIFEST

/* backup.classify of an fsx error over OKDisk, as a job error. */
static int bk_od_fail(bk_err *e, od_client *c, od_err oe, const char *what)
{
    const char *code = "internal_error";
    if (oe == OD_EMISMATCH)
        code = "hash_mismatch";
    else if (oe == OD_ECANCELED)
        code = "cancelled";
    else if (oe == OD_ETIMEDOUT)
        code = "timeout";
    else if (oe == OD_ELOCAL) {
        int en = c ? od_last_errno(c) : 0;
        code = en == ECANCELED ? "cancelled" : (en == ENOSPC || en == EDQUOT) ? "no_space" : "io_error";
    } else if (od_err_class(oe) == OD_CLASS_OFFLINE)
        code = "root_offline";
    else if (od_err_class(oe) == OD_CLASS_RETRYABLE || oe == OD_ENOENT || oe == OD_EEXIST)
        code = "io_error"; /* on the backup root: a lost write or a leftover; the next run repairs */
    const char *d = c ? od_last_detail(c) : "";
    if (strcmp(code, "cancelled") == 0)
        return bk_fail(e, code, "the backup was cancelled");
    return bk_fail(e, code, "%s: %s%s%s", what, od_strerror(oe), d && d[0] ? ": " : "", d ? d : "");
}

/* One file of catalog/ on the root (listRoot: subdirectories are not ours). */
typedef struct bk_odent {
    char name[128];
    long long size;
} bk_odent;

typedef struct bk_odlist {
    bk_odent *v;
    int n, cap, oom;
} bk_odlist;

static int bk_odl_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    bk_odlist *l = arg;
    (void)mtime;
    if (strncmp(rel, "catalog/", 8) != 0 || strchr(rel + 8, '/') || strlen(rel + 8) >= sizeof l->v[0].name)
        return 0;
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 64;
        bk_odent *nv = nc <= 65536 ? realloc(l->v, (size_t)nc * sizeof *nv) : NULL;
        if (!nv) {
            l->oom = 1;
            return 1;
        }
        l->v = nv;
        l->cap = nc;
    }
    snprintf(l->v[l->n].name, sizeof l->v[0].name, "%s", rel + 8);
    l->v[l->n].size = size;
    l->n++;
    return 0;
}

/* listRoot: every file in catalog/ (a missing directory is an empty list). */
static od_err bk_od_list(od_client *c, bk_odlist *l)
{
    memset(l, 0, sizeof *l);
    od_err oe = od_walk(c, "catalog", bk_odl_cb, l);
    if (oe == OD_ESTOPPED && l->oom)
        oe = OD_ENOMEM;
    if (oe == OD_ENOENT) {
        l->n = 0;
        oe = OD_OK;
    }
    return oe;
}

static long long bk_odl_size(const bk_odlist *l, const char *name)
{
    for (int i = 0; i < l->n; i++)
        if (l->v[i].size >= 0 && strcmp(l->v[i].name, name) == 0)
            return l->v[i].size;
    return -1;
}

/* readManifest over OKDisk: 1 valid (*mf), 0 none, -2 present but not a valid manifest, -1 the
 * root could not be read (*oe). */
static int bk_od_manifest(od_client *c, sqlite3 *m, bk_manifest *mf, od_err *oe)
{
    void *data = NULL;
    size_t len = 0;
    memset(mf, 0, sizeof *mf);
    *oe = od_get_mem(c, BK_OD_MANIFEST, BK_MAX_MANIFEST, &data, &len, NULL);
    if (*oe == OD_ENOENT || *oe == OD_ETOOLARGE) {
        int r = *oe == OD_ENOENT ? 0 : -2;
        *oe = OD_OK;
        return r;
    }
    if (*oe != OD_OK)
        return -1;
    char *raw = malloc(len + 1);
    if (!raw) {
        free(data);
        *oe = OD_ENOMEM;
        return -1;
    }
    memcpy(raw, data, len);
    raw[len] = 0;
    free(data);
    int r = memchr(raw, 0, len) ? -2 : bk_parse_manifest(m, raw, mf);
    free(raw);
    return r;
}

/* A row of the backups table (catalogRows: newest first). */
typedef struct bk_row {
    char name[128], at[40], sha[72], state[16];
    long long size, schema, assets;
} bk_row;

static int bk_rows(app *a, bk_row **out)
{
    *out = NULL;
    int n = 0, cap = 0, rc = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = a->db ? db_prep(a->db,
                                       "SELECT name, at, ifnull(sha256, ''), ifnull(size, 0), schema_version, asset_count, "
                                       "state FROM backups ORDER BY at DESC, name DESC",
                                       NULL, NULL, NULL)
                             : NULL;
    if (!st)
        rc = -1;
    while (st && rc == 0) {
        int sr = sqlite3_step(st);
        if (sr == SQLITE_DONE)
            break;
        if (sr != SQLITE_ROW) {
            rc = -1;
            break;
        }
        if (n == cap) {
            int nc = cap ? cap * 2 : 32;
            bk_row *nv = nc <= 65536 ? realloc(*out, (size_t)nc * sizeof *nv) : NULL;
            if (!nv) {
                rc = -1;
                break;
            }
            *out = nv;
            cap = nc;
        }
        bk_row *r = &(*out)[n++];
        memset(r, 0, sizeof *r);
        const char *t;
        snprintf(r->name, sizeof r->name, "%s", (t = (const char *)sqlite3_column_text(st, 0)) ? t : "");
        snprintf(r->at, sizeof r->at, "%s", (t = (const char *)sqlite3_column_text(st, 1)) ? t : "");
        snprintf(r->sha, sizeof r->sha, "%s", (t = (const char *)sqlite3_column_text(st, 2)) ? t : "");
        r->size = sqlite3_column_int64(st, 3);
        r->schema = sqlite3_column_int64(st, 4);
        r->assets = sqlite3_column_int64(st, 5);
        snprintf(r->state, sizeof r->state, "%s", (t = (const char *)sqlite3_column_text(st, 6)) ? t : "");
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    if (rc) {
        free(*out);
        *out = NULL;
        return -1;
    }
    return n;
}

/* The upload's source: the staged file, stopped by a cancel of the job (OD_ELOCAL, ECANCELED). */
typedef struct bk_src {
    int fd;
    ok_job *j;
} bk_src;

static ssize_t bk_src_read(void *arg, void *buf, size_t len)
{
    bk_src *s = arg;
    if (bk_cancelled(s->j)) {
        errno = ECANCELED;
        return -1;
    }
    for (;;) {
        ssize_t r = read(s->fd, buf, len);
        if (r < 0 && errno == EINTR)
            continue;
        return r;
    }
}

/* checkCommitted: the manifest reads back by hash and, in one listing of catalog/, the
 * manifest and the snapshot it names are both there with their sizes. On failure the manifest
 * is removed (unless the root is offline) so it never names a snapshot that is not there. */
static int bk_od_committed(od_client *c, const char *mtext, size_t mlen, const char *snap, long long snap_size,
                           bk_err *e)
{
    uint8_t h[32];
    od_sha256(mtext, mlen, h);
    od_err oe = od_verify(c, BK_OD_MANIFEST, h, (int64_t)mlen);
    char what[200];
    snprintf(what, sizeof what, "checking %s", BK_OD_MANIFEST);
    if (oe == OD_OK) {
        bk_odlist l;
        oe = bk_od_list(c, &l);
        if (oe == OD_OK) {
            long long ms = bk_odl_size(&l, BK_MANIFEST), ss = bk_odl_size(&l, snap);
            if (ms < 0 || ss < 0) {
                oe = OD_ENOENT;
                snprintf(what, sizeof what, "catalog/%s is gone after the manifest was written", ms < 0 ? BK_MANIFEST : snap);
            } else if (ms != (long long)mlen || ss != snap_size) {
                oe = OD_EMISMATCH;
                snprintf(what, sizeof what, "catalog/%s has %lld bytes after the manifest was written, want %lld",
                         ms != (long long)mlen ? BK_MANIFEST : snap, ms != (long long)mlen ? ms : ss,
                         ms != (long long)mlen ? (long long)mlen : snap_size);
            }
        }
        free(l.v);
    }
    if (oe == OD_OK)
        return 0;
    if (od_err_class(oe) != OD_CLASS_OFFLINE)
        od_remove(c, BK_OD_MANIFEST);
    return bk_od_fail(e, c, oe, what);
}

/* checkGzipOnRoot: streams a snapshot through a gzip reader to its end (members are read one
 * after the other, as compress/gzip does). */
typedef struct bk_gzc {
    z_stream z;
    int ended, damaged, any;
    unsigned char out[65536];
} bk_gzc;

static int bk_gzc_sink(void *arg, const void *data, size_t len)
{
    bk_gzc *g = arg;
    g->z.next_in = (Bytef *)(uintptr_t)data;
    g->z.avail_in = (uInt)len;
    if (len)
        g->any = 1;
    while (g->z.avail_in && !g->damaged) {
        if (g->ended) {
            inflateReset(&g->z);
            g->ended = 0;
        }
        g->z.next_out = g->out;
        g->z.avail_out = sizeof g->out;
        int zr = inflate(&g->z, Z_NO_FLUSH);
        if (zr == Z_STREAM_END)
            g->ended = 1;
        else if (zr != Z_OK && !(zr == Z_BUF_ERROR && g->z.avail_in == 0))
            g->damaged = 1;
    }
    if (g->damaged) {
        errno = EILSEQ;
        return -1;
    }
    return 0;
}

/* 0 a whole gzip stream, 1 damaged, -1 the root could not be read (*oe). */
static int bk_od_gzcheck(od_client *c, const char *rel, od_err *oe)
{
    bk_gzc *g = calloc(1, sizeof *g);
    if (!g || inflateInit2(&g->z, 15 + 16) != Z_OK) {
        free(g);
        *oe = OD_ENOMEM;
        return -1;
    }
    *oe = od_get_cb(c, rel, bk_gzc_sink, g, NULL, NULL);
    int r;
    if (g->damaged)
        r = 1, *oe = OD_OK;
    else if (*oe != OD_OK)
        r = -1;
    else
        r = g->ended && g->any ? 0 : 1;
    inflateEnd(&g->z);
    free(g);
    return r;
}

static int bk_snap_of(const char *name, long long size, bk_snap *s)
{
    time_t t;
    if (strlen(name) != BK_NAME_LEN || !bk_parse_name(name, &t))
        return 0;
    memcpy(s->name, name, BK_NAME_LEN + 1);
    s->t = t;
    s->size = size;
    return 1;
}

static int bk_name_in(const char *name, const bk_snap *s, int n)
{
    for (int i = 0; i < n; i++)
        if (strcmp(s[i].name, name) == 0)
            return i;
    return -1;
}

static int bk_cmp_name_desc(const void *x, const void *y)
{
    return strcmp(((const bk_snap *)y)->name, ((const bk_snap *)x)->name);
}

/* retain over OKDisk (backup.Service.retain): Prune over the snapshot files protecting the one
 * just committed and the newest verified one; a kept snapshot the catalog does not record as
 * verified with its size is read through gzip first (a damaged one is removed and the choice
 * made again); removals newest first; the catalog rows follow the listing. A failure is
 * reported in warn; the backup stays committed. */
static void bk_od_retain(app *a, od_client *c, sqlite3 *m, const char *root, const char *current, long long cur_size,
                         sb *pruned, char *warn, size_t wcap)
{
    static bk_snap s[BK_MAX_SNAPS], cand[BK_MAX_SNAPS], uni[BK_MAX_SNAPS], drop[BK_MAX_SNAPS];
    static int keep[BK_MAX_SNAPS], bad[BK_MAX_SNAPS], checked[BK_MAX_SNAPS], ukeep[BK_MAX_SNAPS];
    long long lim[3] = {7, 4, 12};
    bk_err e = {{0}, {0}};
    bk_row *rows = NULL;
    bk_odlist l;
    od_err oe = bk_od_list(c, &l);
    int nrows = oe == OD_OK ? bk_rows(a, &rows) : 0;
    if (oe != OD_OK || nrows < 0) {
        if (oe != OD_OK)
            bk_od_fail(&e, c, oe, "retention: listing catalog/");
        snprintf(warn, wcap, "%s", oe != OD_OK ? e.msg : "retention: reading the backups table failed");
        free(l.v);
        return;
    }
    const char *newest_ok = NULL;
    for (int i = 0; i < nrows && !newest_ok; i++)
        if (strcmp(rows[i].state, "ok") == 0)
            newest_ok = rows[i].name;
    int n = 0;
    for (int i = 0; i < l.n && n < BK_MAX_SNAPS; i++)
        n += bk_snap_of(l.v[i].name, l.v[i].size, &s[n]);
    int ci = bk_name_in(current, s, n);
    if (ci < 0 || s[ci].size != cur_size) {
        snprintf(warn, wcap, "retention: %s is missing or has %lld bytes, want %lld; nothing pruned", current,
                 ci < 0 ? 0 : s[ci].size, cur_size);
        goto done;
    }
    pthread_mutex_lock(&a->mu);
    char *cfg = bk_settings_load(a->db, m, root);
    pthread_mutex_unlock(&a->mu);
    if (cfg) {
        jget(m, cfg, "$.backup.retention.daily", NULL, 0, NULL, 0, &lim[0]);
        jget(m, cfg, "$.backup.retention.weekly", NULL, 0, NULL, 0, &lim[1]);
        jget(m, cfg, "$.backup.retention.monthly", NULL, 0, NULL, 0, &lim[2]);
        free(cfg);
    }
    memset(bad, 0, sizeof bad);
    memset(checked, 0, sizeof checked);
    int nc;
    for (;;) {
        nc = 0;
        for (int i = 0; i < n; i++)
            if (!bad[i])
                cand[nc++] = s[i];
        qsort(cand, (size_t)nc, sizeof *cand, bk_cmp_newest);
        bk_prune(cand, nc, lim, current, newest_ok, keep);
        int again = 0;
        for (int i = 0; i < nc; i++) {
            int si = bk_name_in(cand[i].name, s, n);
            if (!keep[i] || strcmp(cand[i].name, current) == 0 || checked[si])
                continue;
            int verified = 0;
            for (int r = 0; r < nrows; r++)
                verified |= strcmp(rows[r].state, "ok") == 0 && strcmp(rows[r].name, cand[i].name) == 0 &&
                            rows[r].size == cand[i].size;
            if (verified)
                continue;
            checked[si] = 1;
            char rel[160];
            snprintf(rel, sizeof rel, "catalog/%.64s", cand[i].name);
            int g = bk_od_gzcheck(c, rel, &oe);
            if (g < 0) {
                bk_od_fail(&e, c, oe, "retention: checking a kept snapshot");
                snprintf(warn, wcap, "%s", e.msg);
                goto done;
            }
            if (g == 1) {
                fprintf(stderr, "backup: snapshot %s is damaged; removing it\n", cand[i].name);
                bad[si] = again = 1;
            }
        }
        if (!again)
            break;
    }
    int nd = 0;
    for (int i = 0; i < nc; i++)
        if (!keep[i])
            drop[nd++] = cand[i];
    for (int i = 0; i < n; i++)
        if (bad[i])
            drop[nd++] = s[i];
    qsort(drop, (size_t)nd, sizeof *drop, bk_cmp_name_desc);
    for (int i = 0; i < nd; i++) {
        char rel[160];
        snprintf(rel, sizeof rel, "catalog/%.64s", drop[i].name);
        oe = od_remove(c, rel);
        if (oe != OD_OK) {
            bk_od_fail(&e, c, oe, "retention: removing a snapshot");
            snprintf(warn, wcap, "%s", e.msg);
            goto done;
        }
        if (pruned->n > 1)
            sb_s(pruned, ",");
        sb_q(pruned, drop[i].name);
        bk_locked_exec(a, "DELETE FROM backups WHERE name = ?1", drop[i].name, NULL);
    }
    /* Rows follow the root: a row whose file is not listed is deleted when the rule would have
     * pruned it anyway, else marked missing; a missing row whose file is back is ok again. */
    int nu = 0;
    for (int i = 0; i < nc; i++)
        if (keep[i])
            uni[nu++] = cand[i];
    int nkeep = nu;
    for (int r = 0; r < nrows && nu < BK_MAX_SNAPS; r++)
        if (bk_name_in(rows[r].name, uni, nkeep) < 0 && strcmp(rows[r].state, "local") != 0 &&
            bk_name_in(rows[r].name, uni, nu) < 0)
            nu += bk_snap_of(rows[r].name, -1, &uni[nu]);
    qsort(uni, (size_t)nu, sizeof *uni, bk_cmp_newest);
    bk_prune(uni, nu, lim, current, newest_ok, ukeep);
    char now[32];
    bk_ts(time(NULL), now);
    pthread_mutex_lock(&a->mu);
    for (int r = 0; r < nrows && a->db; r++) {
        if (strcmp(rows[r].state, "local") == 0)
            continue;
        int k = -1;
        for (int i = 0; i < nc; i++)
            if (keep[i] && strcmp(cand[i].name, rows[r].name) == 0)
                k = i;
        int ui = bk_name_in(rows[r].name, uni, nu);
        const char *sql = NULL;
        if (k < 0 && ui >= 0 && !ukeep[ui])
            sql = "DELETE FROM backups WHERE name = ?1";
        else if (k < 0 && strcmp(rows[r].state, "ok") == 0)
            sql = "UPDATE backups SET state = 'missing', updated_at = ?2 WHERE name = ?1";
        else if (k >= 0 && strcmp(rows[r].state, "missing") == 0 && cand[k].size == rows[r].size)
            sql = "UPDATE backups SET state = 'ok', updated_at = ?2 WHERE name = ?1";
        if (sql) {
            sqlite3_stmt *st = db_prep(a->db, sql, rows[r].name, now, NULL);
            if (!st || sqlite3_step(st) != SQLITE_DONE)
                snprintf(warn, wcap, "retention: updating the backups table failed");
            sqlite3_finalize(st);
        }
    }
    pthread_mutex_unlock(&a->mu);
done:
    free(rows);
    free(l.v);
}

/* guardEmptyCatalogBackup: an empty catalog never replaces backups of a non-empty one, nor
 * snapshots this catalog does not know. 0, or -1 with e set. */
static int bk_od_guard_empty(app *a, od_client *c, sqlite3 *m, bk_err *e)
{
    bk_manifest mf;
    od_err oe;
    int r = bk_od_manifest(c, m, &mf, &oe);
    if (r == -1)
        return bk_od_fail(e, c, oe, "reading " BK_OD_MANIFEST);
    if (r == 1 && mf.assets > 0)
        return bk_fail(e, "conflict", "refusing to back up an empty catalog over existing backups (%lld assets in %s)",
                       mf.assets, mf.snapshot);
    bk_odlist l;
    oe = bk_od_list(c, &l);
    if (oe != OD_OK) {
        free(l.v);
        return bk_od_fail(e, c, oe, "listing catalog/");
    }
    const char *first = NULL;
    bk_snap one;
    for (int i = 0; i < l.n && !first; i++)
        if (bk_snap_of(l.v[i].name, 0, &one))
            first = l.v[i].name;
    int rc = 0;
    if (first) {
        bk_row *rows = NULL;
        int nr = bk_rows(a, &rows);
        for (int i = 0; i < nr && !rc; i++)
            if (rows[i].assets > 0)
                rc = bk_fail(e, "conflict", "refusing to back up an empty catalog over existing backups (%lld assets in %s)",
                             rows[i].assets, rows[i].name);
        if (!rc && nr <= 0)
            rc = bk_fail(e, "conflict", "refusing to back up an empty catalog over existing backup snapshot %s", first);
        free(rows);
    }
    free(l.v);
    return rc;
}

/* repair: leftover temp names are removed, and a manifest that does not parse, names another
 * library, or names a snapshot that is missing or has another size. *l is the listing after it. */
static int bk_od_repair(od_client *c, sqlite3 *m, const char *lib, bk_odlist *l, bk_err *e)
{
    od_err oe = bk_od_list(c, l);
    if (oe != OD_OK)
        return bk_od_fail(e, c, oe, "listing catalog/");
    for (int i = 0; i < l->n; i++) {
        char rel[160];
        snprintf(rel, sizeof rel, "catalog/%s", l->v[i].name);
        if (!od_is_part_name(rel))
            continue;
        if ((oe = od_remove(c, rel)) != OD_OK)
            return bk_od_fail(e, c, oe, "removing a leftover temp file");
        fprintf(stderr, "backup: repaired: removed leftover %s\n", l->v[i].name);
        l->v[i].size = -1; /* gone */
    }
    bk_manifest mf;
    int r = bk_od_manifest(c, m, &mf, &oe);
    char bad[300] = "";
    if (r == -1)
        return bk_od_fail(e, c, oe, "reading " BK_OD_MANIFEST);
    if (r == -2)
        snprintf(bad, sizeof bad, "catalog/latest.json is not a valid manifest");
    else if (r == 1 && strcmp(mf.library_id, lib) != 0)
        snprintf(bad, sizeof bad, "the manifest names library %s", mf.library_id);
    else if (r == 1) {
        long long sz = bk_odl_size(l, mf.snapshot);
        if (sz < 0)
            snprintf(bad, sizeof bad, "snapshot %s named by the manifest is missing", mf.snapshot);
        else if (sz != mf.size)
            snprintf(bad, sizeof bad, "snapshot %s has %lld bytes, the manifest says %lld", mf.snapshot, sz, mf.size);
    }
    if (bad[0]) {
        fprintf(stderr, "backup: removing catalog/latest.json: %s\n", bad);
        if ((oe = od_remove(c, BK_OD_MANIFEST)) != OD_OK)
            return bk_od_fail(e, c, oe, "removing " BK_OD_MANIFEST);
    }
    return 0;
}

static int bk_od_taken(const bk_odlist *l, const bk_row *rows, int nrows, const char *name)
{
    if (bk_odl_size(l, name) >= 0)
        return 1;
    for (int i = 0; i < nrows; i++)
        if (strcmp(rows[i].name, name) == 0)
            return 1;
    return 0;
}

static int bk_run_backup_od(app *a, ok_job *j, const bk_paths *p, sb *res, bk_err *e)
{
    char err[256] = "", lib[33] = "", name[BK_NAME_LEN + 1] = "", at[32], sha[65], staged[PATH_MAX] = "",
         gz[PATH_MAX] = "", rel[96], mtext[1024], warn[400] = "";
    long long size = 0, schema = 0, assets = 0;
    int rc = -1, row_local = 0, mlen = 0;
    bk_odlist l = {0};
    bk_row *rows = NULL;
    sb pruned = {0};
    sqlite3 *m = jmem();
    od_client *c = app_root_okdisk(a, "backup", err, sizeof err);
    od_err oe;
    if (!m) {
        bk_fail(e, "internal_error", "no in-memory SQLite");
        goto out;
    }
    if (!c) {
        bk_fail(e, "root_offline", "the backup root is not online: %s", err);
        goto out;
    }
    bk_clean_dir(p->snaps, BK_CLEAN_STAGING);
    if (bk_locked_exec(a, "DELETE FROM backups WHERE state = 'local'", NULL, NULL)) {
        bk_fail(e, "io_error", "clearing local backup rows");
        goto out;
    }
    /* Offline: nothing is staged, nothing is written. */
    if ((oe = od_online(c)) != OD_OK) {
        bk_od_fail(e, c, oe, "the backup root is not online");
        goto out;
    }
    if (bk_cancelled(j)) {
        bk_fail(e, "cancelled", "the backup was cancelled");
        goto out;
    }
    if (bk_library_id(a, lib, e))
        goto out;
    if (a->library_id[0] && strcmp(lib, a->library_id) != 0) {
        bk_fail(e, "root_foreign", "the catalog belongs to library %s, the backup root to %s", lib, a->library_id);
        goto out;
    }
    long long live_assets = -1;
    pthread_mutex_lock(&a->mu);
    if (a->db)
        db_int(a->db, "SELECT count(*) FROM assets", &live_assets);
    pthread_mutex_unlock(&a->mu);
    if (live_assets < 0) {
        bk_fail(e, "io_error", "counting assets");
        goto out;
    }
    if (live_assets == 0 && bk_od_guard_empty(a, c, m, e))
        goto out;
    bk_progress(j, 0, 6, "repairing");
    if (bk_od_repair(c, m, lib, &l, e))
        goto out;
    int nrows = bk_rows(a, &rows);
    if (nrows < 0) {
        bk_fail(e, "io_error", "reading the backups table");
        goto out;
    }
    time_t t = time(NULL);
    for (bk_snapshot_name(t, name); bk_od_taken(&l, rows, nrows, name); bk_snapshot_name(++t, name)) {
    }
    bk_ts(t, at);
    snprintf(rel, sizeof rel, "catalog/%s", name);

    if (bk_mkdir(p->temp, e) || bk_mkdir(p->snaps, e))
        goto out;
    char sname[64];
    snprintf(sname, sizeof sname, "backup-%.16s.db", name + 9);
    if (bk_join(staged, p->snaps, sname)) {
        bk_fail(e, "internal_error", "path too long");
        goto out;
    }
    snprintf(sname, sizeof sname, "backup-%.16s.db.gz", name + 9);
    if (bk_join(gz, p->snaps, sname)) {
        bk_fail(e, "internal_error", "path too long");
        goto out;
    }
    unlink(staged);
    unlink(gz);
    /* 1-2: snapshot, integrity, gzip and hash (staged locally). */
    if (bk_stage(a, j, staged, gz, 1, sha, &size, &schema, &assets, e))
        goto out;
    unlink(staged);
    pthread_mutex_lock(&a->mu);
    int pr = a->db ? bk_put_row(a->db, name, at, gz, sha, size, schema, assets, "local") : -1;
    pthread_mutex_unlock(&a->mu);
    if (pr) {
        bk_fail(e, "io_error", "recording the snapshot");
        goto out;
    }
    row_local = 1;
    if (bk_cancelled(j)) {
        bk_fail(e, "cancelled", "the backup was cancelled");
        goto out;
    }

    /* 3: Put (no-clobber). */
    bk_progress(j, 2, 6, "upload");
    if ((oe = od_mkdir(c, "catalog")) != OD_OK) {
        bk_od_fail(e, c, oe, "creating catalog/");
        goto out;
    }
    bk_src src = {open(gz, O_RDONLY | O_CLOEXEC), j};
    if (src.fd < 0) {
        bk_fail_errno(e, "opening", gz);
        goto out;
    }
    oe = od_put_cb(c, rel, bk_src_read, &src, size);
    close(src.fd);
    if (oe != OD_OK) {
        bk_od_fail(e, c, oe, "uploading the snapshot");
        goto out;
    }

    /* 4: verify what landed by the server's hash; a damaged copy never stays under the name. */
    bk_progress(j, 3, 6, "verify");
    uint8_t shab[32];
    for (int i = 0; i < 32; i++) {
        unsigned v;
        sscanf(sha + 2 * i, "%2x", &v);
        shab[i] = (uint8_t)v;
    }
    if ((oe = od_verify(c, rel, shab, size)) != OD_OK) {
        if (oe == OD_EMISMATCH)
            od_remove(c, rel);
        bk_od_fail(e, c, oe, "verifying the snapshot");
        goto out;
    }
    pthread_mutex_lock(&a->mu);
    pr = a->db ? bk_put_row(a->db, name, at, "", sha, size, schema, assets, "ok") : -1;
    pthread_mutex_unlock(&a->mu);
    if (pr) {
        bk_fail(e, "io_error", "recording the snapshot");
        goto out;
    }
    row_local = 0;

    /* 5: the manifest, the commit: Remove + Put, then checked. */
    bk_progress(j, 4, 6, "manifest");
    mlen = bk_manifest_text(mtext, sizeof mtext, lib, name, sha, size, schema, assets);
    if (mlen < 0) {
        bk_fail(e, "internal_error", "manifest too long");
        goto out;
    }
    if ((oe = od_remove(c, BK_OD_MANIFEST)) != OD_OK || (oe = od_put_mem(c, BK_OD_MANIFEST, mtext, (size_t)mlen)) != OD_OK) {
        bk_od_fail(e, c, oe, "writing " BK_OD_MANIFEST);
        goto out;
    }
    if (bk_od_committed(c, mtext, (size_t)mlen, name, size, e))
        goto out;

    /* 6: retention (the backup is committed; a failure is reported and retried next run). */
    bk_progress(j, 5, 6, "retention");
    sb_s(&pruned, "[");
    bk_od_retain(a, c, m, p->root, name, size, &pruned, warn, sizeof warn);
    sb_s(&pruned, "]");
    if (warn[0])
        fprintf(stderr, "backup: %s (retried at the next backup)\n", warn);
    /* A last look: the manifest and its snapshot are still there. */
    if (bk_od_committed(c, mtext, (size_t)mlen, name, size, e))
        goto out;
    sb_s(res, "{\"snapshot\":{\"name\":");
    sb_q(res, name);
    sb_s(res, ",\"at\":");
    sb_q(res, at);
    sb_f(res, ",\"size\":%lld,\"sha256\":\"%s\",\"schema\":%lld,\"assets\":%lld,\"state\":\"ok\",\"latest\":true}",
         size, sha, schema, assets);
    sb_s(res, ",\"pruned\":");
    sb_s(res, pruned.p ? pruned.p : "[]");
    if (warn[0]) {
        sb_s(res, ",\"retention_error\":");
        sb_q(res, warn);
    }
    sb_s(res, "}");
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
    bk_progress(j, 6, 6, "done");
out:
    if (staged[0]) {
        char side[PATH_MAX + 16];
        unlink(staged);
        snprintf(side, sizeof side, "%s-journal", staged);
        unlink(side);
    }
    if (gz[0])
        unlink(gz);
    if (rc && row_local) /* not on the root (or not verified): no row for a removed staged file */
        bk_locked_exec(a, "DELETE FROM backups WHERE name = ?1", name, NULL);
    sb_free(&pruned);
    free(rows);
    free(l.v);
    od_close(c);
    sqlite3_close(m);
    return rc;
}

/* GET /api/backup/snapshots of an okdisk:// backup root (backup.ListRoot and ValidateRoot):
 * the root's own listing of catalog/ and its manifest, with the catalog's rows. */
typedef struct bk_lent {
    char name[128], at[40], sha[72], err[480];
    long long size, schema, assets;
    int has_sha, has_meta, latest, valid; /* valid: -1 not validated */
    const char *state;
} bk_lent;

static int bk_cmp_lent(const void *x, const void *y)
{
    const bk_lent *a = x, *b = y;
    int c = strcmp(b->at, a->at); /* the same fixed format: text order is time order */
    return c ? c : strcmp(b->name, a->name);
}

/* validateSnapshotFile: 0 valid (sha, schema, assets set), 1 invalid (why), -1 the root or the
 * temp directory failed (e). */
static int bk_od_validate_one(od_client *c, const char *dir, bk_lent *s, const char *want_sha, long long want_size,
                              long long know, const char *lib, bk_err *e)
{
    char gzp[PATH_MAX], dbp[PATH_MAX], rel[160], side[PATH_MAX + 16];
    if (bk_join(gzp, dir, s->name) || snprintf(dbp, sizeof dbp, "%.*s", (int)(strlen(gzp) - 3), gzp) >= (int)sizeof dbp)
        return bk_fail(e, "internal_error", "path too long");
    snprintf(rel, sizeof rel, "catalog/%s", s->name);
    int fd = open(gzp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return bk_fail_errno(e, "creating", gzp);
    uint8_t h[32];
    int64_t n = 0;
    od_err oe = od_get_fd(c, rel, fd, h, &n);
    close(fd);
    int rc = 0;
    char hex[65];
    if (oe != OD_OK) {
        rc = bk_od_fail(e, c, oe, "reading a snapshot");
        goto done;
    }
    od_hex(h, hex);
    if (want_sha && (strcmp(want_sha, hex) != 0 || want_size != n)) {
        snprintf(s->err, sizeof s->err, "%s: hash mismatch (%lld bytes, expected %lld)", s->name, (long long)n,
                 want_size);
        rc = 1;
        goto done;
    }
    char gsha[65];
    bk_err ge = {{0}, {0}};
    int gr = bk_gunzip(gzp, dbp, gsha, NULL, &ge);
    if (gr == -2) {
        snprintf(s->err, sizeof s->err, "%s: the gzip stream is damaged: %s", s->name, ge.msg);
        rc = 1;
        goto done;
    }
    if (gr) {
        rc = bk_fail(e, ge.code, "%s", ge.msg);
        goto done;
    }
    unlink(gzp);
    sqlite3 *db = NULL;
    char *ic = NULL, *dlib = NULL;
    long long schema = 0, assets = 0;
    int db_open_ok = sqlite3_open_v2(dbp, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK;
    if (db_open_ok) APP_SQLITE_NO_PERSIST_WAL(db);
    if (!db_open_ok ||
        db_text(db, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0)
        snprintf(s->err, sizeof s->err, "%s: the database fails its integrity check: %s", s->name, ic ? ic : "not a database");
    else if (db_int(db, "SELECT ifnull(max(version), 0) FROM schema_migrations", &schema))
        snprintf(s->err, sizeof s->err, "%s: not a valid catalog: schema_migrations: %s", s->name, sqlite3_errmsg(db));
    else if (know > 0 && schema > know)
        snprintf(s->err, sizeof s->err, "%s was written by a newer OKPhotos (catalog schema %lld; this program knows up to %lld)",
                 s->name, schema, know);
    else if (db_int(db, "SELECT count(*) FROM assets", &assets) ||
             db_text(db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &dlib))
        snprintf(s->err, sizeof s->err, "%s: not a valid catalog: %s", s->name, sqlite3_errmsg(db));
    else if (schema < 1)
        snprintf(s->err, sizeof s->err, "%s: not a catalog (no schema version)", s->name);
    else if (dlib && dlib[0] && strcmp(dlib, lib) != 0)
        snprintf(s->err, sizeof s->err, "%s: the snapshot belongs to library %s, the backup root to %s", s->name, dlib, lib);
    else {
        snprintf(s->sha, sizeof s->sha, "%s", hex);
        s->has_sha = s->has_meta = 1;
        s->schema = schema;
        s->assets = assets;
    }
    rc = s->err[0] ? 1 : 0;
    free(ic);
    free(dlib);
    sqlite3_close(db);
done:
    unlink(gzp);
    unlink(dbp);
    static const char *const sfx[] = {"-journal", "-wal", "-shm"};
    for (int i = 0; i < 3; i++) {
        snprintf(side, sizeof side, "%s%s", dbp, sfx[i]);
        unlink(side);
    }
    return rc;
}

struct bk_rsrc;
static int bk_fresh_root(app *a, const char *path, struct bk_rsrc *r, int *status, const char **code, char *msg, size_t mcap);
static int bk_fresh_reply(ok_response *res, int status, const char *code, const char *msg);
static void bk_rsrc_close(struct bk_rsrc *r);

/* given (with its library and the root as the request named it): the client of a backup root
 * named on a new install, owned by this call; NULL: the configured backup root. */
static int bk_get_snapshots_od(app *a, const bk_paths *p, od_client *given, const char *given_lib, const char *given_root,
                               int validate, ok_response *res)
{
    char err[256] = "", lib[33];
    bk_err e = {{0}, {0}};
    bk_odlist l = {0};
    bk_row *rows = NULL;
    bk_lent *v = NULL;
    sb b = {0};
    int rc = -1, nv = 0;
    char work[PATH_MAX] = "";
    sqlite3 *m = jmem();
    od_client *c = given ? given : app_root_okdisk(a, "backup", err, sizeof err);
    if (!m)
        goto out;
    if (!c) {
        rc = app_json(res, 503, "{\"error\":\"root_offline\",\"message\":\"the backup root is not online\",\"root\":\"backup\"}");
        goto out;
    }
    snprintf(lib, sizeof lib, "%s", given ? given_lib : a->library_id);
    od_err oe = od_online(c);
    bk_manifest mf;
    int have_mf = 0;
    if (oe == OD_OK) {
        int r = bk_od_manifest(c, m, &mf, &oe);
        have_mf = r == 1;
        if (r != -1)
            oe = bk_od_list(c, &l);
    }
    if (oe != OD_OK) {
        bk_od_fail(&e, c, oe, "reading the backup root");
        if (strcmp(e.code, "root_offline") == 0) {
            sb_s(&b, "{\"error\":\"root_offline\",\"message\":");
            sb_q(&b, e.msg);
            sb_s(&b, ",\"root\":\"backup\"}");
            rc = b.bad ? -1 : app_json(res, 503, b.p);
        } else {
            rc = app_error(res, 500, "internal_error", e.msg);
        }
        goto out;
    }
    int nrows = given ? 0 : bk_rows(a, &rows); /* a new install has no catalog to compare with */
    if (nrows < 0)
        goto out;
    v = calloc((size_t)l.n + (size_t)nrows + 1, sizeof *v);
    if (!v)
        goto out;
    for (int i = 0; i < l.n; i++) {
        bk_snap sn;
        if (!bk_snap_of(l.v[i].name, l.v[i].size, &sn))
            continue;
        bk_lent *s = &v[nv++];
        snprintf(s->name, sizeof s->name, "%s", sn.name);
        bk_ts(sn.t, s->at);
        s->size = sn.size;
        s->state = "unverified";
        s->valid = -1;
        const bk_row *r = NULL;
        for (int k = 0; k < nrows && !r; k++)
            if ((strcmp(rows[k].state, "ok") == 0 || strcmp(rows[k].state, "missing") == 0) &&
                strcmp(rows[k].name, sn.name) == 0)
                r = &rows[k];
        if (r && r->size == sn.size) {
            snprintf(s->at, sizeof s->at, "%s", r->at);
            s->has_sha = r->sha[0] != 0;
            snprintf(s->sha, sizeof s->sha, "%s", r->sha);
            s->has_meta = 1;
            s->schema = r->schema;
            s->assets = r->assets;
            s->state = "ok";
        } else if (have_mf && strcmp(mf.snapshot, sn.name) == 0 && mf.size == sn.size) {
            s->has_sha = s->has_meta = 1;
            snprintf(s->sha, sizeof s->sha, "%s", mf.sha256);
            s->schema = mf.schema;
            s->assets = mf.assets;
        }
        s->latest = have_mf && strcmp(mf.snapshot, sn.name) == 0;
    }
    for (int k = 0; k < nrows; k++) {
        if (strcmp(rows[k].state, "ok") != 0 && strcmp(rows[k].state, "missing") != 0)
            continue;
        if (bk_odl_size(&l, rows[k].name) >= 0 && bk_parse_name(rows[k].name, NULL))
            continue;
        bk_lent *s = &v[nv++];
        snprintf(s->name, sizeof s->name, "%s", rows[k].name);
        snprintf(s->at, sizeof s->at, "%s", rows[k].at);
        s->size = rows[k].size;
        s->has_sha = rows[k].sha[0] != 0;
        snprintf(s->sha, sizeof s->sha, "%s", rows[k].sha);
        s->has_meta = 1;
        s->schema = rows[k].schema;
        s->assets = rows[k].assets;
        s->state = "missing";
        s->valid = -1;
    }
    qsort(v, (size_t)nv, sizeof *v, bk_cmp_lent);
    if (validate) {
        long long know = 0;
        pthread_mutex_lock(&a->mu);
        if (a->db)
            db_int(a->db, "SELECT ifnull(max(version), 0) FROM schema_migrations", &know);
        pthread_mutex_unlock(&a->mu);
        if (bk_mkdir(p->temp, &e) || bk_join(work, p->temp, "okphotos-validate-XXXXXX") || !mkdtemp(work)) {
            work[0] = 0;
            rc = app_error(res, 500, "internal_error", "cannot make a temporary directory for the validation");
            goto out;
        }
        int marked = 0;
        for (int i = 0; i < nv; i++) {
            bk_lent *s = &v[i];
            s->latest = 0;
            s->valid = 0;
            if (strcmp(s->state, "missing") == 0) {
                snprintf(s->err, sizeof s->err, "snapshot file is missing from the backup root");
                continue;
            }
            const char *want = NULL;
            long long wsize = 0;
            if (have_mf && strcmp(mf.snapshot, s->name) == 0)
                want = mf.sha256, wsize = mf.size;
            else
                for (int k = 0; k < nrows && !want; k++)
                    if (rows[k].sha[0] && (strcmp(rows[k].state, "ok") == 0 || strcmp(rows[k].state, "missing") == 0) &&
                        strcmp(rows[k].name, s->name) == 0)
                        want = rows[k].sha, wsize = rows[k].size;
            int r = bk_od_validate_one(c, work, s, want, wsize, know, lib, &e);
            if (r < 0) {
                rc = strcmp(e.code, "root_offline") == 0
                         ? app_json(res, 503, "{\"error\":\"root_offline\",\"message\":\"the backup root is not online\",\"root\":\"backup\"}")
                         : app_error(res, 500, "internal_error", e.msg);
                goto out;
            }
            if (r == 0) {
                s->valid = 1;
                s->err[0] = 0;
                if (!marked)
                    s->latest = marked = 1;
            }
        }
    }
    sb_s(&b, "{\"root\":");
    sb_q(&b, given ? given_root : p->rpath);
    sb_s(&b, ",\"library_id\":");
    sb_q(&b, lib);
    sb_s(&b, ",\"snapshots\":[");
    for (int i = 0; i < nv; i++) {
        bk_lent *s = &v[i];
        sb_s(&b, i ? ",{\"name\":" : "{\"name\":");
        sb_q(&b, s->name);
        sb_s(&b, ",\"at\":");
        sb_q(&b, s->at);
        sb_f(&b, ",\"size\":%lld,\"sha256\":", s->size);
        sb_q(&b, s->has_sha ? s->sha : NULL);
        if (s->has_meta)
            sb_f(&b, ",\"schema\":%lld,\"assets\":%lld", s->schema, s->assets);
        else
            sb_s(&b, ",\"schema\":null,\"assets\":null");
        sb_f(&b, ",\"state\":\"%s\",\"latest\":%s", s->state, s->latest ? "true" : "false");
        if (s->valid >= 0) {
            sb_f(&b, ",\"valid\":%s", s->valid ? "true" : "false");
            if (!s->valid) {
                sb_s(&b, ",\"error\":");
                sb_q(&b, s->err);
            }
        }
        sb_s(&b, "}");
    }
    sb_s(&b, "]}");
    rc = b.bad ? -1 : app_json(res, 200, b.p);
out:
    if (work[0])
        rmdir(work);
    sb_free(&b);
    free(v);
    free(rows);
    free(l.v);
    od_close(c);
    sqlite3_close(m);
    return rc;
}

/* One backup. On success res holds {"snapshot":…,"pruned":[…]}. */
static int bk_run_backup(app *a, ok_job *j, sb *res, bk_err *e)
{
    bk_paths p;
    char staged[PATH_MAX], gz[PATH_MAX], name[BK_NAME_LEN + 1], at[32], sha[65], lib[33];
    long long size = 0, schema = 0, assets = 0;
    int rc = -1;
    sqlite3 *m = jmem();
    if (!m)
        return bk_fail(e, "internal_error", "no in-memory SQLite");
    staged[0] = gz[0] = name[0] = 0;
    if (bk_paths_init(a, &p)) {
        bk_fail(e, "internal_error", "root path");
        goto out;
    }
    pthread_mutex_lock(&a->mu);
    int have_db = a->db != NULL;
    pthread_mutex_unlock(&a->mu);
    if (!have_db) {
        bk_fail(e, "no_library", "no catalog to back up");
        goto out;
    }
    /* A served Go library's okdisk:// backup root, authorized and online (its marker was read
     * just now): okphotosd's run over OKDisk. Unauthorized ones were never contacted. */
    if (p.go && p.okdisk && p.authorized && p.rstate == APP_ROOT_ONLINE) {
        rc = bk_run_backup_od(a, j, &p, res, e);
        goto out;
    }
    /* 2: the backup root (backup/ inside the root) must exist; nothing is staged otherwise. */
    if (p.go && !p.broot[0]) {
        bk_fail(e, "root_offline", "the backup root is not online: %s", p.why);
        goto out;
    }
    if (!bk_is_dir(p.broot)) {
        bk_fail(e, "root_offline", "the backup root %s is missing", p.broot);
        goto out;
    }
    if ((a->layout == APP_LAYOUT_GO && bk_go_temp(a, p.temp, e)) || bk_mkdir(p.bcat, e) || bk_mkdir(p.snaps, e))
        goto out;
    bk_progress(j, 0, 5, "repairing");
    if (bk_repair(a, j, &p, m, e) || bk_library_id(a, lib, e))
        goto out;
    /* An empty catalog never replaces a backup of a non-empty one. */
    bk_manifest mf;
    int have_mf = bk_read_manifest(&p, m, &mf) == 1;
    pthread_mutex_lock(&a->mu);
    long long live_assets = -1;
    if (a->db)
        db_int(a->db, "SELECT count(*) FROM assets", &live_assets);
    pthread_mutex_unlock(&a->mu);
    if (live_assets < 0) {
        bk_fail(e, "io_error", "counting assets");
        goto out;
    }
    if (live_assets == 0 && have_mf && mf.assets > 0) {
        bk_fail(e, "conflict", "refusing to back up an empty catalog over existing backups (%lld assets in %s)",
                mf.assets, mf.snapshot);
        goto out;
    }
    /* A unique stamp: newer than any snapshot on the root or in the catalog. */
    time_t t = time(NULL);
    {
        static bk_snap ls[BK_MAX_SNAPS];
        char *maxrow = NULL;
        time_t rt;
        int nl = bk_list_root(&p, ls, BK_MAX_SNAPS);
        if (nl > 0 && ls[0].t >= t)
            t = ls[0].t + 1;
        pthread_mutex_lock(&a->mu);
        if (a->db)
            db_text(a->db, "SELECT max(name) FROM backups", NULL, NULL, NULL, &maxrow);
        pthread_mutex_unlock(&a->mu);
        if (maxrow && bk_parse_name(maxrow, &rt) && rt >= t)
            t = rt + 1;
        free(maxrow);
    }
    for (int tries = 0;; tries++, t++) {
        char *row = NULL;
        bk_snapshot_name(t, name);
        pthread_mutex_lock(&a->mu);
        int q = a->db ? db_text(a->db, "SELECT name FROM backups WHERE name = ?1", name, NULL, NULL, &row) : -1;
        pthread_mutex_unlock(&a->mu);
        int taken = q != 0 || row != NULL || bk_file_size(p.bcat, name) >= 0;
        free(row);
        if (!taken)
            break;
        if (tries > 3600) {
            bk_fail(e, "conflict", "no free snapshot name");
            goto out;
        }
    }
    bk_ts(t, at);
    char sname[64];
    snprintf(sname, sizeof sname, "backup-%.16s.db", name + 9);
    if (bk_join(staged, p.snaps, sname)) {
        bk_fail(e, "internal_error", "path too long");
        goto out;
    }
    snprintf(sname, sizeof sname, "backup-%.16s.db.gz", name + 9);
    if (bk_join(gz, p.snaps, sname)) {
        bk_fail(e, "internal_error", "path too long");
        goto out;
    }
    unlink(staged);
    unlink(gz);

    /* 3: SQLite online backup, then gzip and SHA-256; a local row records the staged snapshot. */
    if (bk_stage(a, j, staged, gz, 0, sha, &size, &schema, &assets, e))
        goto out;
    struct stat dbst;
    long long db_bytes = stat(staged, &dbst) == 0 ? (long long)dbst.st_size : 0;
    unlink(staged);
    if (j) /* internal/backup run.go: t.Infof("snapshot %s: %d bytes, %d compressed, sha256 %s") */
        wire_job_log(j, "info", "snapshot %s: %lld bytes, %lld compressed, sha256 %s", name, db_bytes, size, sha);
    pthread_mutex_lock(&a->mu);
    int pr = a->db ? bk_put_row(a->db, name, at, p.broot, sha, size, schema, assets, "local") : -1;
    pthread_mutex_unlock(&a->mu);
    if (pr) {
        bk_fail(e, "io_error", "recording the snapshot");
        goto out;
    }
    if (bk_cancelled(j)) {
        bk_fail(e, "cancelled", "the backup was cancelled");
        goto out;
    }

    /* 4: put without replacing, then verify by hash; a mismatch removes the file. */
    bk_progress(j, 3, 5, "upload");
    if (bk_put_file(gz, p.bcat, name, e))
        goto out;
    bk_crash_point(11);
    char vsha[65], fin[PATH_MAX];
    long long vsize = 0;
    if (bk_join(fin, p.bcat, name) || bk_hash_file(fin, vsha, &vsize) || strcmp(vsha, sha) != 0 || vsize != size) {
        if (fin[0])
            unlink(fin);
        bk_fsync_dir(p.bcat);
        bk_fail(e, "hash_mismatch", "%s on the backup root does not match what was written", name);
        goto out;
    }
    pthread_mutex_lock(&a->mu);
    pr = a->db ? bk_put_row(a->db, name, at, p.broot, sha, size, schema, assets, "ok") : -1;
    pthread_mutex_unlock(&a->mu);
    if (pr) {
        bk_fail(e, "io_error", "recording the snapshot");
        goto out;
    }

    /* 5: the manifest is the commit; read back and checked with its snapshot. */
    bk_progress(j, 4, 5, "manifest");
    if (bk_write_manifest(&p, lib, name, sha, size, schema, assets, e))
        goto out;
    bk_crash_point(12);
    bk_manifest back;
    if (bk_read_manifest(&p, m, &back) != 1 || strcmp(back.snapshot, name) != 0 || strcmp(back.sha256, sha) != 0 ||
        back.size != size || bk_file_size(p.bcat, name) != size) {
        char mp[PATH_MAX];
        if (bk_join(mp, p.bcat, BK_MANIFEST) == 0)
            unlink(mp);
        bk_fsync_dir(p.bcat);
        bk_fail(e, "hash_mismatch", "the manifest did not read back");
        goto out;
    }

    /* 6: retention. */
    sb pruned = {0};
    char warn[300] = "";
    sb_s(&pruned, "[");
    bk_retention(a, &p, m, name, &pruned, warn, sizeof warn);
    sb_s(&pruned, "]");
    int npruned = 0; /* names have no commas: one more than the commas of a non-empty list */
    for (size_t k = 0; pruned.p && k < pruned.n; k++)
        npruned += pruned.p[k] == ',';
    if (pruned.p && pruned.n > 2)
        npruned++;
    sb_s(res, "{\"snapshot\":{\"name\":");
    sb_q(res, name);
    sb_s(res, ",\"at\":");
    sb_q(res, at);
    sb_f(res, ",\"size\":%lld,\"sha256\":\"%s\",\"schema\":%lld,\"assets\":%lld,\"state\":\"ok\",\"latest\":true}",
         size, sha, schema, assets);
    /* Go's Result {"snapshot","pruned"}: Pruned is a nil slice when nothing was pruned (null);
     * a retention error is logged, not part of the result (run.go). */
    sb_s(res, ",\"pruned\":");
    sb_s(res, pruned.p && pruned.n > 2 ? pruned.p : "null");
    sb_s(res, "}");
    sb_free(&pruned);
    if (warn[0] && j)
        wire_job_log(j, "warn", "%s (retried at the next backup)", warn);
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
    bk_progress(j, 5, 5, "done");
    if (!rc && j)
        wire_job_log(j, "info", "backup %s committed; pruned %d", name, npruned);
out:
    if (staged[0])
        unlink(staged);
    if (gz[0])
        unlink(gz);
    if (rc && name[0] && staged[0]) /* a failed run leaves no local row */
        bk_locked_exec(a, "DELETE FROM backups WHERE name = ?1 AND state = 'local'", name, NULL);
    sqlite3_close(m);
    return rc;
}

/* ---- restore ------------------------------------------------------------------------------- */

/* A restore swaps the catalog only while nothing uses it. The restore job fetches and checks the
 * snapshot into state/snapshots/restore-<stamp>.db and writes the journal
 * state/snapshots/restore.json with phase "staged"; then, inside a live maintenance (app.h: no
 * writer, no other job, no reader, the catalog closed), it runs the install below itself and
 * the daemon serves the restored catalog - same process, same endpoint. The install is the one
 * a start runs on a journal a crash left (backup_recover: root locked, catalog not open), which
 * verifies the staged copy again and installs it:
 *   phase "staged"      verify (private regular file, size + SHA-256, integrity, schema,
 *                       library_id = the root marker's); a copy that fails is never installed
 *   phase "installing"  written before the previous catalog is moved aside to `replaced`; the
 *                       staged copy is then renamed into place and the install finished. A crash
 *                       anywhere is completed forward by the next start (or undone when the
 *                       staged copy is gone or fails its verification).
 *   no phase            a journal of the earlier live restore: completed or undone as before. */
typedef struct bk_journal {
    char phase[16];
    char snapshot[BK_NAME_LEN + 1];
    char at[32];
    char sha256[65]; /* of the snapshot file (.db.gz) */
    long long size, schema, assets;
    char staged[PATH_MAX], replaced[PATH_MAX]; /* relative to the root; replaced "" while staged */
    char staged_sha256[65];                    /* of the staged .db */
    long long staged_size;
    char library_id[33];
    char staged_at[32];
    int keep_settings;
    char *prev_config; /* JSON object text or NULL */
} bk_journal;

#define BK_STAGED_PREFIX "state/snapshots/restore-"
#define BK_REPLACED_PREFIX "state/catalog/okphotos.db.replaced-"

static int bk_write_journal(const bk_paths *p, const bk_journal *jn, bk_err *e)
{
    sb b = {0};
    sb_s(&b, "{\"format\":\"okphotos-native-restore\",\"version\":1");
    if (jn->phase[0]) {
        sb_s(&b, ",\"phase\":");
        sb_q(&b, jn->phase);
    }
    sb_s(&b, ",\"snapshot\":");
    sb_q(&b, jn->snapshot);
    sb_s(&b, ",\"at\":");
    sb_q(&b, jn->at);
    sb_s(&b, ",\"sha256\":");
    sb_q(&b, jn->sha256);
    sb_f(&b, ",\"size\":%lld,\"schema\":%lld,\"assets\":%lld,\"staged\":", jn->size, jn->schema, jn->assets);
    sb_q(&b, jn->staged);
    sb_s(&b, ",\"replaced\":");
    sb_q(&b, jn->replaced);
    if (jn->phase[0]) {
        sb_s(&b, ",\"staged_sha256\":");
        sb_q(&b, jn->staged_sha256);
        sb_f(&b, ",\"staged_size\":%lld,\"library_id\":", jn->staged_size);
        sb_q(&b, jn->library_id);
        sb_s(&b, ",\"staged_at\":");
        sb_q(&b, jn->staged_at);
    }
    sb_f(&b, ",\"keep_settings\":%s,\"prev_config\":", jn->keep_settings ? "true" : "false");
    sb_s(&b, jn->prev_config ? jn->prev_config : "null");
    sb_s(&b, "}\n");
    int rc = b.bad ? bk_fail(e, "internal_error", "out of memory")
                   : bk_write_atomic(p->snaps, BK_JOURNAL, b.p, b.n, e);
    sb_free(&b);
    return rc;
}

/* Journal paths are fixed shapes inside state/: PREFIX + one file name, no "..". */
static int bk_rel_is(const char *rel, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(rel, prefix, n) == 0 && rel[n] && !strchr(rel + n, '/') && !strstr(rel, "..");
}

/* Returns 1 read, 0 none, -1 unreadable or invalid (fail closed). */
static int bk_read_journal(const bk_paths *p, sqlite3 *m, bk_journal *jn)
{
    char *raw = NULL, fmt[48], t[16];
    memset(jn, 0, sizeof *jn);
    int r = bk_read_small(p->journal, BK_MAX_MANIFEST, &raw);
    if (r <= 0)
        return r == 0 ? 0 : -1;
    long long ver = 0;
    int ok = jis_object(m, raw) && jget(m, raw, "$.format", NULL, 0, fmt, sizeof fmt, NULL) == 0 &&
             strcmp(fmt, "okphotos-native-restore") == 0 && jget(m, raw, "$.version", NULL, 0, NULL, 0, &ver) == 0 &&
             ver == 1 && jget(m, raw, "$.phase", t, sizeof t, jn->phase, sizeof jn->phase, NULL) == 0 &&
             (t[0] == 0 || (strcmp(t, "text") == 0 && (strcmp(jn->phase, "staged") == 0 ||
                                                       strcmp(jn->phase, "installing") == 0))) &&
             jget(m, raw, "$.snapshot", NULL, 0, jn->snapshot, sizeof jn->snapshot, NULL) == 0 &&
             bk_parse_name(jn->snapshot, NULL) && jget(m, raw, "$.at", NULL, 0, jn->at, sizeof jn->at, NULL) == 0 &&
             jget(m, raw, "$.sha256", NULL, 0, jn->sha256, sizeof jn->sha256, NULL) == 0 &&
             bk_valid_hex(jn->sha256, 64) && jget(m, raw, "$.size", NULL, 0, NULL, 0, &jn->size) == 0 &&
             jget(m, raw, "$.schema", NULL, 0, NULL, 0, &jn->schema) == 0 &&
             jget(m, raw, "$.assets", NULL, 0, NULL, 0, &jn->assets) == 0 &&
             jget(m, raw, "$.staged", NULL, 0, jn->staged, sizeof jn->staged, NULL) == 0 &&
             bk_rel_is(jn->staged, BK_STAGED_PREFIX) &&
             jget(m, raw, "$.replaced", NULL, 0, jn->replaced, sizeof jn->replaced, NULL) == 0 &&
             (bk_rel_is(jn->replaced, BK_REPLACED_PREFIX) || (strcmp(jn->phase, "staged") == 0 && !jn->replaced[0])) &&
             jget(m, raw, "$.keep_settings", t, sizeof t, NULL, 0, NULL) == 0 &&
             (strcmp(t, "true") == 0 || strcmp(t, "false") == 0);
    if (ok) {
        jn->keep_settings = strcmp(t, "true") == 0;
        if (jget(m, raw, "$.prev_config", t, sizeof t, NULL, 0, NULL) == 0 && strcmp(t, "object") == 0)
            ok = db_text(m, "SELECT json_extract(?1, '$.prev_config')", raw, NULL, NULL, &jn->prev_config) == 0;
    }
    if (ok && jn->phase[0])
        ok = jget(m, raw, "$.staged_sha256", NULL, 0, jn->staged_sha256, sizeof jn->staged_sha256, NULL) == 0 &&
             bk_valid_hex(jn->staged_sha256, 64) &&
             jget(m, raw, "$.staged_size", t, sizeof t, NULL, 0, &jn->staged_size) == 0 &&
             strcmp(t, "integer") == 0 && jn->staged_size > 0 &&
             jget(m, raw, "$.library_id", NULL, 0, jn->library_id, sizeof jn->library_id, NULL) == 0 &&
             bk_valid_hex(jn->library_id, 32) &&
             jget(m, raw, "$.staged_at", NULL, 0, jn->staged_at, sizeof jn->staged_at, NULL) == 0;
    free(raw);
    if (!ok) {
        free(jn->prev_config);
        jn->prev_config = NULL;
    }
    return ok ? 1 : -1;
}

static int bk_remove_journal(const bk_paths *p)
{
    if (unlink(p->journal) && errno != ENOENT)
        return -1;
    return bk_fsync_dir(p->snaps);
}

/* Renames a catalog file and its -wal/-shm companions (companions first: the main file never
 * moves without them). */
static int bk_rename_db(const char *from, const char *to)
{
    static const char *const sfx[] = {"-wal", "-shm"};
    char f[PATH_MAX + 8], t[PATH_MAX + 8];
    for (int i = 0; i < 2; i++) {
        snprintf(f, sizeof f, "%s%s", from, sfx[i]);
        snprintf(t, sizeof t, "%s%s", to, sfx[i]);
        if (rename(f, t) && errno != ENOENT)
            return -1;
    }
    return rename(from, to);
}

/* A move aside cut between the companions and the main file: the companions go back to the
 * catalog they belong to (it is still in place). 0, or -1 when that cannot be done. */
static int bk_unsplit(const bk_paths *p, const char *replaced)
{
    static const char *const sfx[] = {"-wal", "-shm"};
    char f[PATH_MAX + 8], t[PATH_MAX + 8];
    if (!replaced[0] || bk_exists(replaced) || !bk_exists(p->cat))
        return 0;
    for (int i = 0; i < 2; i++) {
        snprintf(f, sizeof f, "%s%s", replaced, sfx[i]);
        snprintf(t, sizeof t, "%s%s", p->cat, sfx[i]);
        if (!bk_exists(f))
            continue;
        if (bk_exists(t) || rename(f, t))
            return -1;
    }
    return bk_fsync_dir(p->catdir);
}

/* Inside the new catalog: the snapshot's row ok, no local rows, the reconcile flag, the backup
 * root it came from, and the settings (kept, or the snapshot's when valid). Idempotent. */
static int bk_finish_install(sqlite3 *db, const bk_paths *p, const bk_journal *jn, char *warn, size_t wcap)
{
    sqlite3 *m = jmem();
    char now[32], *info = NULL, param[96];
    if (!m)
        return -1;
    bk_ts(time(NULL), now);
    int rc = db_exec(db, "BEGIN IMMEDIATE");
    if (!rc)
        rc = db_exec(db, "DELETE FROM backups WHERE state = 'local'");
    if (!rc)
        rc = bk_put_row(db, jn->snapshot, jn->at, p->broot, jn->sha256, jn->size, jn->schema, jn->assets, "ok");
    /* The reconcile flag with the restored catalog's largest ids (app.h): what is at or below
     * them was recorded before the restore. Always written afresh (a flag the snapshot itself
     * carried belongs to an earlier restore); a repeated finish computes the same ids, since
     * nothing ran on the restored catalog in between. */
    if (!rc)
        rc = db_text(db,
                     "SELECT json_object('snapshot', ?1, 'restored_at', ?2, 'baseline', json_object("
                     "  'ops', (SELECT ifnull(max(id), 0) FROM ops), 'imports', (SELECT ifnull(max(seq), 0) FROM imports),"
                     "  'verify_runs', (SELECT ifnull(max(id), 0) FROM verify_runs),"
                     "  'assets', (SELECT ifnull(max(id), 0) FROM assets)))",
                     jn->snapshot, now, NULL, &info) || !info;
    if (!rc)
        rc = db_set_setting(db, APP_RECONCILE_KEY, info);
    free(info);
    if (!rc)
        rc = db_set_setting(db, "root.backup", p->broot);
    if (!rc) {
        char *snapcfg = NULL;
        int use_prev = jn->keep_settings;
        if (!use_prev) {
            db_text(db, "SELECT value FROM settings WHERE key = 'config'", NULL, NULL, NULL, &snapcfg);
            if (snapcfg) {
                char defaults[1024];
                bk_settings_defaults(p->root, defaults, sizeof defaults);
                char *merged = jis_object(m, snapcfg) ? bk_merge(m, defaults, snapcfg) : NULL;
                if (!merged || bk_settings_valid(m, merged, param, sizeof param)) {
                    use_prev = 1;
                    snprintf(warn, wcap, "the settings recorded in the snapshot are not valid here; kept the current ones");
                }
                free(merged);
            }
        }
        if (use_prev && jn->prev_config)
            rc = db_set_setting(db, "config", jn->prev_config);
        else if (use_prev && !jn->prev_config && snapcfg && warn[0])
            rc = db_exec(db, "DELETE FROM settings WHERE key = 'config'");
        free(snapcfg);
    }
    if (!rc)
        rc = db_exec(db, "COMMIT");
    if (rc)
        db_exec(db, "ROLLBACK");
    sqlite3_close(m);
    return rc;
}

/* Undo a swap that did not reach the rename of the staged copy: the previous catalog back. */
static int bk_undo_swap(const bk_paths *p, const bk_journal *jn)
{
    char staged[PATH_MAX], replaced[PATH_MAX];
    if (bk_join(staged, p->root, jn->staged) || bk_join(replaced, p->root, jn->replaced))
        return -1;
    if (!bk_exists(p->cat)) {
        if (!bk_exists(replaced))
            return -1; /* neither the previous catalog nor the new one: do not guess */
        if (bk_rename_db(replaced, p->cat))
            return -1;
    } else if (bk_unsplit(p, replaced)) {
        return -1;
    }
    unlink(staged);
    return bk_fsync_dir(p->catdir) || bk_fsync_dir(p->snaps) ? -1 : 0;
}

/* A real private directory of ours (no symlink, owned by us, no group/other access): 1; absent:
 * 0; anything else: -1. */
static int bk_private_dir(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    return S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 077) == 0 ? 1 : -1;
}

/* The checks of a staged copy before it is installed: a private regular file of ours with one
 * link (no symlink is followed), the recorded size and SHA-256, SQLite integrity, the recorded
 * schema, and library_id equal to want_lib (the root marker's) and to the journal's. Returns 0
 * valid, -2 invalid (why says it), -1 when it could not be read (why says it). */
static int bk_verify_staged(const bk_paths *p, const bk_journal *jn, const char *want_lib, char *why, size_t wcap)
{
    char staged[PATH_MAX], sha[65];
    struct stat lst, fst;
    long long size = 0;
    if (bk_join(staged, p->root, jn->staged)) {
        snprintf(why, wcap, "the staged path is too long");
        return -2;
    }
    if (lstat(staged, &lst) != 0) {
        int en = errno;
        snprintf(why, wcap, "%.200s: %s", jn->staged, strerror(en));
        return en == ENOENT ? -2 : -1;
    }
    if (!S_ISREG(lst.st_mode) || lst.st_uid != geteuid() || lst.st_nlink != 1 || (lst.st_mode & 077)) {
        snprintf(why, wcap, "%.200s is not a private regular file of this user (a symlink, a link or another owner)",
                 jn->staged);
        return -2;
    }
    int fd = open(staged, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        int en = errno;
        snprintf(why, wcap, "%.200s: %s", jn->staged, strerror(en));
        return en == ELOOP || en == ENOENT ? -2 : -1;
    }
    if (fstat(fd, &fst) != 0 || fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino) {
        close(fd);
        snprintf(why, wcap, "%.200s changed while it was checked", jn->staged);
        return -2;
    }
    int hr = bk_hash_fd(fd, sha, &size);
    int en = errno;
    close(fd);
    if (hr) {
        snprintf(why, wcap, "reading %.200s: %s", jn->staged, strerror(en));
        return -1;
    }
    if (size != jn->staged_size || strcmp(sha, jn->staged_sha256) != 0) {
        snprintf(why, wcap, "%.200s does not match what was staged (SHA-256 %s, %lld bytes; recorded %s, %lld bytes)",
                 jn->staged, sha, size, jn->staged_sha256, jn->staged_size);
        return -2;
    }
    sqlite3 *db = NULL;
    char *ic = NULL, *lib = NULL;
    long long schema = 0, assets = -1;
    int rc = 0;
    if (sqlite3_open_v2(staged, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK) {
        rc = -2, snprintf(why, wcap, "%.200s does not open as SQLite: %s", jn->staged, db ? sqlite3_errmsg(db) : "?");
    } else if (db_text(db, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0) {
        rc = -2, snprintf(why, wcap, "%.200s: integrity_check: %.200s", jn->staged, ic ? ic : "failed");
    } else if (db_int(db, "PRAGMA user_version", &schema) || schema != jn->schema) {
        rc = -2, snprintf(why, wcap, "%.200s: schema version %lld, recorded %lld", jn->staged, schema, jn->schema);
    } else if (db_int(db, "SELECT count(*) FROM assets", &assets)) {
        rc = -2, snprintf(why, wcap, "%.200s: no assets table", jn->staged);
    } else if (db_text(db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &lib) || !lib ||
               !want_lib || strcmp(lib, want_lib) != 0 || strcmp(lib, jn->library_id) != 0) {
        rc = -2, snprintf(why, wcap, "%.200s belongs to library %s, this root is library %s", jn->staged, lib ? lib : "(none)",
                          want_lib ? want_lib : "(unknown)");
    } else {
        char lw[160];
        long long n = app_live_work(db, NULL, lw, sizeof lw);
        if (n != 0)
            rc = -2, snprintf(why, wcap, "%.200s records %s; installing it would resume that work", jn->staged,
                              n < 0 ? "work in progress that cannot be read" : lw);
    }
    free(ic);
    free(lib);
    sqlite3_close(db);
    return rc;
}

/* A free name state/catalog/okphotos.db.replaced-<stamp>[-k] (no file, no -wal) into rel/abs. */
static int bk_pick_replaced(const bk_paths *p, const char *stamp, char *rel, size_t rcap, char abs[PATH_MAX])
{
    for (int k = 1; k <= 1000; k++) {
        if (k == 1)
            snprintf(rel, rcap, BK_REPLACED_PREFIX "%s", stamp);
        else
            snprintf(rel, rcap, BK_REPLACED_PREFIX "%s-%d", stamp, k);
        if (bk_join(abs, p->root, rel))
            return -1;
        char wal[PATH_MAX + 8];
        snprintf(wal, sizeof wal, "%s-wal", abs);
        if (!bk_exists(abs) && !bk_exists(wal))
            return 0;
    }
    return -1;
}

static int bk_run_restore_go(app *a, ok_job *j, const bk_job *bj, sb *res, bk_err *e);
static int bk_install(const bk_paths *p, bk_journal *jn, const char *want_lib, int *installed);
static int bk_rollback_live(const bk_paths *p, const bk_journal *jn);

/* Go's restoreResult (storageapi/backupapi.go): the full Snapshot (row.snapshot()), library_id,
 * assets and verify_job_id - the quick verify the reconcile of the restored catalog started
 * (storage_recover, when both tier roots are online), else null. */
static void bk_result_json(sb *res, ok_job *j, const char *name, const char *at, long long size, const char *sha,
                           long long schema, long long assets, int latest, const char *lib)
{
    sb_s(res, "{\"snapshot\":{\"name\":");
    sb_q(res, name);
    sb_s(res, ",\"at\":");
    sb_q(res, at);
    sb_f(res, ",\"size\":%lld,\"sha256\":", size);
    sb_q(res, sha);
    sb_f(res, ",\"schema\":%lld,\"assets\":%lld,\"state\":\"ok\",\"latest\":%s},\"library_id\":", schema, assets,
         latest ? "true" : "false");
    sb_q(res, lib);
    /* the verify started after this job (it may have ended already on a small library) */
    long long self = j ? wire_job_seq(j) : -1;
    long long vj = self > 0 ? wire_jobs_newest("storage_verify", self) : 0;
    if (vj > 0)
        sb_f(res, ",\"assets\":%lld,\"verify_job_id\":\"j_%05lld\"}", assets, vj);
    else
        sb_f(res, ",\"assets\":%lld,\"verify_job_id\":null}", assets);
}

/* The restore job of a native root: fetch and check a snapshot into state/snapshots, write the
 * journal, then install it live - the library quiet, the catalog closed, the start's own install
 * (bk_install) - and serve the restored catalog from the same process. */
static int bk_run_restore(app *a, ok_job *j, const bk_job *bj, sb *res, bk_err *e)
{
    if (a->layout == APP_LAYOUT_GO)
        return bk_run_restore_go(a, j, bj, res, e);
    bk_paths p;
    sqlite3 *m = jmem();
    char staged_rel[64], staged[PATH_MAX], stamp[24], merr[400];
    static bk_snap s[BK_MAX_SNAPS];
    bk_journal jn;
    bk_check c;
    int rc = -1, quiet = 0, journaled = 0;
    memset(&jn, 0, sizeof jn);
    staged[0] = 0;
    if (!m)
        return bk_fail(e, "internal_error", "no in-memory SQLite");
    if (bk_paths_init(a, &p) || bk_mkdir(p.snaps, e)) {
        bk_fail(e, "internal_error", "root path");
        goto out;
    }
    if (bk_private_dir(p.snaps) != 1) {
        bk_fail(e, "io_error", "%s is not a private directory of this user", p.snaps);
        goto out;
    }
    if (!bk_valid_hex(a->library_id, 32)) {
        bk_fail(e, "internal_error", "the root has no library_id");
        goto out;
    }
    bk_fmt(time(NULL), "%Y%m%dT%H%M%SZ", stamp, sizeof stamp);
    snprintf(staged_rel, sizeof staged_rel, BK_STAGED_PREFIX "%s.db", stamp);
    if (bk_join(staged, p.root, staged_rel)) {
        bk_fail(e, "internal_error", "path too long");
        goto out;
    }
    long long live_schema = 0;
    pthread_mutex_lock(&a->mu);
    if (a->db)
        db_int(a->db, "PRAGMA user_version", &live_schema);
    pthread_mutex_unlock(&a->mu);
    if (live_schema <= 0) {
        bk_fail(e, "io_error", "reading the current catalog");
        goto out;
    }

    /* 1: candidates, fetched and checked one at a time. */
    bk_manifest mf;
    int have_mf = bk_read_manifest(&p, m, &mf) == 1;
    if (have_mf && strcmp(mf.library_id, a->library_id) != 0) {
        bk_fail(e, "snapshot_invalid", "the backup root belongs to library %s, this root is library %s", mf.library_id,
                a->library_id);
        goto out;
    }
    int n = bk_list_root(&p, s, BK_MAX_SNAPS);
    if (n < 0) {
        bk_fail(e, "io_error", "listing %s", p.bcat);
        goto out;
    }
    const char *cands[BK_MAX_SNAPS + 1];
    int nc = 0;
    if (bj->snapshot[0]) {
        cands[nc++] = bj->snapshot;
    } else {
        if (have_mf && bk_file_size(p.bcat, mf.snapshot) >= 0)
            cands[nc++] = mf.snapshot;
        for (int i = 0; i < n; i++)
            if (!(have_mf && strcmp(s[i].name, mf.snapshot) == 0))
                cands[nc++] = s[i].name;
    }
    if (nc == 0) {
        bk_fail(e, "snapshot_not_found", "no snapshot on the backup root");
        goto out;
    }
    const char *chosen = NULL;
    bk_progress(j, 0, 3, "verify");
    for (int i = 0; i < nc && !chosen; i++) {
        if (bk_cancelled(j)) {
            bk_fail(e, "cancelled", "the restore was cancelled");
            goto out;
        }
        if (bk_file_size(p.bcat, cands[i]) < 0) {
            if (bj->snapshot[0]) {
                bk_fail(e, "snapshot_not_found", "%s is not on the backup root", cands[i]);
                goto out;
            }
            continue;
        }
        /* The expected hash: the manifest's when it names it, else the catalog's ok row. */
        char expect[65] = "", *row = NULL;
        if (have_mf && strcmp(mf.snapshot, cands[i]) == 0) {
            snprintf(expect, sizeof expect, "%s", mf.sha256);
        } else {
            pthread_mutex_lock(&a->mu);
            if (a->db)
                db_text(a->db, "SELECT sha256 FROM backups WHERE name = ?1 AND state IN ('ok', 'missing')",
                        cands[i], NULL, NULL, &row);
            pthread_mutex_unlock(&a->mu);
            if (row && bk_valid_hex(row, 64))
                snprintf(expect, sizeof expect, "%s", row);
            free(row);
        }
        bk_err ce = {{0}, {0}};
        /* library_id: the root marker's, whatever the backup root says. */
        int r = bk_check_snapshot(p.bcat, cands[i], expect, live_schema, a->library_id, staged, &c, &ce, 0);
        if (r == 0) {
            chosen = cands[i];
        } else if (r == -1 || bj->snapshot[0]) {
            *e = ce;
            goto out;
        } else {
            /* internal/backup restore.go: an invalid candidate is skipped with
             * t.Warnf("skipping %s") */
            if (j)
                wire_job_log(j, "warn", "skipping %s", ce.msg);
            if (!e->code[0])
                *e = ce; /* reported when no candidate passes */
        }
    }
    if (!chosen)
        goto out;
    memset(e, 0, sizeof *e);
    if (bk_cancelled(j)) {
        bk_fail(e, "cancelled", "the restore was cancelled");
        goto out;
    }

    /* 2: the library goes quiet (app.h "Live catalog maintenance"): the writer gate closes (new
     * write requests get 503, writer jobs are not submitted, the policy worker stays out), the
     * write requests in progress end, no other job may be queued or running, and the requests
     * that read the catalog end. Any failure below opens everything again with the catalog
     * that was served. */
    bk_hold_point(30);
    app_maint mt = {"restore", j, bk_drain_ms()};
    if (app_maint_begin(a, &mt, merr, sizeof merr)) {
        bk_fail(e, errno == EIO ? "io_error" : "job_running", "%s", merr);
        goto out;
    }
    quiet = 1;
    bk_hold_point(31);
    /* The settings to keep are the ones in force now that no write can follow: a PUT
     * /api/settings that was in flight while the snapshot was checked is in them. */
    pthread_mutex_lock(&a->mu);
    jn.prev_config = a->db ? bk_settings_load(a->db, m, p.root) : NULL;
    pthread_mutex_unlock(&a->mu);
    if (!jn.prev_config) {
        bk_fail(e, "io_error", "reading the current settings");
        goto out;
    }

    /* 3: the journal (phase staged). The staged file's own hash is what the install checks. */
    bk_progress(j, 2, 3, "stage");
    if (bk_hash_file(staged, jn.staged_sha256, &jn.staged_size)) {
        bk_fail_errno(e, "reading", staged);
        goto out;
    }
    time_t st;
    bk_parse_name(chosen, &st);
    snprintf(jn.phase, sizeof jn.phase, "staged");
    snprintf(jn.snapshot, sizeof jn.snapshot, "%s", chosen);
    bk_ts(st, jn.at);
    snprintf(jn.sha256, sizeof jn.sha256, "%s", c.sha256);
    jn.size = c.size, jn.schema = c.schema, jn.assets = c.assets;
    snprintf(jn.staged, sizeof jn.staged, "%s", staged_rel);
    snprintf(jn.library_id, sizeof jn.library_id, "%s", a->library_id);
    bk_ts(time(NULL), jn.staged_at);
    jn.keep_settings = bj->keep_settings;
    if (backup_restore_pending(a) || bk_exists(p.journal)) {
        bk_fail(e, "restore_pending", "a restore journal exists; restart the daemon so that it is completed or undone");
        goto out;
    }
    if (bk_write_journal(&p, &jn, e))
        goto out;
    journaled = 1;
    fprintf(stderr, "backup: restore of %s staged (%lld assets); installing it now\n", jn.snapshot, jn.assets);
    if (j)
        wire_job_log(j, "info", "%s checked and staged (%lld assets, library %s); installing it", jn.snapshot, jn.assets,
                     jn.library_id);
    bk_crash_point(19);
    bk_hold_point(32);

    /* 4: the install, with the catalog closed: exactly what a start does with this journal
     * (bk_install: the staged copy checked again, the previous catalog renamed aside, the copy
     * renamed into place and completed), so a crash anywhere is a state the start resolves. */
    bk_progress(j, 2, 3, "install");
    if (app_maint_catalog_close(a, merr, sizeof merr)) {
        bk_fail(e, "io_error", "the catalog cannot be closed for the install: %s", merr);
        goto out;
    }
    int installed = 0;
    staged[0] = 0; /* the journal owns the staged copy from here on */
    /* The journal as it is on disk, as a start reads it: one install for both. */
    free(jn.prev_config);
    jn.prev_config = NULL;
    if (bk_read_journal(&p, m, &jn) != 1) {
        memset(&jn, 0, sizeof jn);
        snprintf(jn.staged, sizeof jn.staged, "%s", staged_rel);
        if (app_maint_catalog_open(a, merr, sizeof merr)) { /* untouched: the same catalog again */
            bk_fail(e, "internal_error", "the catalog does not open again: %s; restart OkPhotos", merr);
            goto down;
        }
        bk_fail(e, "io_error", "the restore journal cannot be read back; nothing was installed");
        goto out;
    }
    if (bk_install(&p, &jn, a->library_id, &installed) != 0) {
        /* Not certain: the previous catalog back, or nothing is served (the journal stays). */
        fprintf(stderr, "backup: restore: the install of %s could not be completed; putting the previous catalog back\n",
                jn.snapshot);
        if (bk_rollback_live(&p, &jn) != 0) {
            bk_fail(e, "internal_error",
                    "the install of %s failed and the previous catalog could not be put back; restart OkPhotos (its start "
                    "completes or undoes the restore)", jn.snapshot);
            goto down;
        }
        bk_note_restore("failed", jn.snapshot, "the install could not be completed; the previous catalog is back");
    }
    journaled = 0;
    if (app_maint_catalog_open(a, merr, sizeof merr)) {
        bk_fail(e, "internal_error", "the catalog in place does not open after the %s of %s: %s; restart OkPhotos",
                installed ? "install" : "refused install", jn.snapshot, merr);
        goto down;
    }
    if (!installed) {
        /* refused by its checks or rolled back: the catalog that was served is served again */
        pthread_mutex_lock(&bk.mu);
        char why[400];
        snprintf(why, sizeof why, "%s", bk.rs_msg);
        pthread_mutex_unlock(&bk.mu);
        bk_fail(e, "snapshot_invalid", "%s was not installed: %s; the catalog is unchanged", jn.snapshot, why);
        goto out;
    }
    /* A restored catalog: the work it recorded before the restore is never resumed (as a start
     * checks, before anything else uses the catalog). */
    if (backup_reconcile_check(a) != 0) {
        bk_fail(e, "internal_error",
                "the restored catalog of %s records work from before the restore; nothing is served. Restart OkPhotos (the "
                "previous catalog is kept as %s)", jn.snapshot, jn.replaced);
        goto down;
    }
    app_maint_end(a, APP_MAINT_REPLACED);
    quiet = 0;
    fprintf(stderr, "backup: restore of %s installed live (%lld assets); the previous catalog is kept as %s\n", jn.snapshot,
            jn.assets, jn.replaced);
    if (j)
        wire_job_log(j, "info", "restored %s (%lld assets, library %s); the previous catalog is kept as %s", jn.snapshot,
                     jn.assets, jn.library_id, jn.replaced);

    /* Go's restoreResult (storageapi/backupapi.go): the full Snapshot (row.snapshot(), latest
     * when the manifest names it), library_id, assets, verify_job_id (the reconcile's quick
     * verify, when both tier roots are online). */
    bk_result_json(res, j, jn.snapshot, jn.at, jn.size, jn.sha256, jn.schema, jn.assets,
                   have_mf && strcmp(mf.snapshot, jn.snapshot) == 0, jn.library_id);
    bk_progress(j, 3, 3, "restored");
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
    goto out;
down:
    /* No catalog can be served: every gate stays closed until the restart (never a success). */
    app_maint_end(a, APP_MAINT_DOWN);
    quiet = 0;
    if (journaled) {
        pthread_mutex_lock(&bk.mu);
        bk.pending = 1;
        snprintf(bk.pend_snapshot, sizeof bk.pend_snapshot, "%s", jn.snapshot);
        pthread_mutex_unlock(&bk.mu);
    }
out:
    if (staged[0])
        unlink(staged);
    if (quiet) {
        if (journaled) { /* written, nothing installed: the staging goes with the journal */
            char sp[PATH_MAX];
            if (bk_join(sp, p.root, jn.staged) == 0)
                unlink(sp);
            bk_remove_journal(&p);
        }
        app_maint_end(a, APP_MAINT_UNCHANGED); /* nothing replaced: writes, jobs and reads resume */
        fprintf(stderr, "backup: restore not installed (%s); the catalog is served as before\n", e->code[0] ? e->code : "failed");
    }
    free(jn.prev_config);
    sqlite3_close(m);
    return rc;
}

/* ---- restore of a served Go library (bk_restore_go.h) -------------------------------------- */

/* schema_migrations as one text (version:sha256,...), the identity of the shipped schema. */
static char *bk_migrations(sqlite3 *db)
{
    char *v = NULL;
    db_text(db, "SELECT group_concat(version || ':' || sha256, ',') FROM (SELECT version, sha256 FROM schema_migrations "
                "ORDER BY version)",
            NULL, NULL, NULL, &v);
    return v;
}

/* Where the restore of a Go library reads its snapshots: the configured backup root, or on a new
 * install the root the request named (backup.OpenRoot(path, "")); a local directory or an
 * authorized okdisk:// root. The root's marker (role backup) names the library. */
typedef struct bk_rsrc {
    int od;
    od_client *c;        /* okdisk: identity lib, role backup (every call guarded by the marker) */
    char bcat[PATH_MAX]; /* local: <root>/catalog */
    char lib[33];
    bk_odlist l;         /* okdisk: the listing of catalog/ */
} bk_rsrc;

static void bk_rsrc_close(bk_rsrc *r)
{
    if (r->c)
        od_close(r->c);
    free(r->l.v);
    memset(r, 0, sizeof *r);
}

/* A backup root named on a new install: the marker decides. 0 with *r opened; else -1 with the
 * HTTP status, code and message of the refusal (storageapi backupRootFor / backup.OpenRoot). */
static int bk_fresh_root(app *a, const char *path, bk_rsrc *r, int *status, const char **code, char *msg, size_t mcap)
{
    memset(r, 0, sizeof *r);
    *status = 400, *code = "bad_request";
    if (strncmp(path, "okdisk://", 9) == 0) {
        char err[256] = "";
        od_marker mk;
        if (!a->go || !go_store_okdisk_allowed(a->go, path)) {
            *status = 503, *code = "root_offline";
            snprintf(msg, mcap, "the okdisk endpoint of %.300s is not authorized for this daemon (start it with --okdisk URI)", path);
            return -1;
        }
        od_client *probe = go_store_okdisk(a->go, path, -1, err, sizeof err);
        if (!probe) {
            *status = 503, *code = "root_offline";
            snprintf(msg, mcap, "%.300s: %s", path, err);
            return -1;
        }
        od_err oe = od_marker_read(probe, &mk);
        if (oe != OD_OK) {
            const char *d = od_last_detail(probe);
            if (oe == OD_EMARKER_MISSING) {
                *status = 409, *code = "marker_missing";
                snprintf(msg, mcap, "%.300s has no OKPhotos marker", path);
            } else {
                *status = 503, *code = "root_offline";
                snprintf(msg, mcap, "the marker of %.300s cannot be read: %s%s%.120s", path, od_strerror(oe), d && d[0] ? ": " : "",
                         d ? d : "");
            }
            od_close(probe);
            return -1;
        }
        od_close(probe);
        if (strcmp(mk.role, "backup") != 0 || !bk_valid_hex(mk.library_id, 32)) {
            *status = 409, *code = "root_foreign";
            snprintf(msg, mcap, "%.300s is a %.30s root, not a backup root", path, mk.role);
            return -1;
        }
        od_config cfg = {.uri = path, .library_id = mk.library_id, .role = "backup", .stall_ms = 10000, .connect_ms = 3000,
                         .numeric_host_only = !go_store_okdisk_allow_hostnames(a->go)};
        od_client *c = NULL;
        if (od_open(&cfg, &c) != OD_OK || !c) {
            *status = 503, *code = "root_offline";
            snprintf(msg, mcap, "%.300s cannot be opened", path);
            return -1;
        }
        r->od = 1;
        r->c = c;
        snprintf(r->lib, sizeof r->lib, "%s", mk.library_id);
        return 0;
    }
    if (path[0] != '/') {
        snprintf(msg, mcap, "root must be a clean absolute path or an okdisk://host/Share URI");
        return -1;
    }
    char real[PATH_MAX], why[256];
    go_marker mk;
    int gi = go_inspect_local(path, "", "backup", real, &mk, why, sizeof why);
    switch (gi) {
    case GO_INSPECT_NODIR:
        *status = 404, *code = "fs_not_found";
        snprintf(msg, mcap, "the backup root %.3000s does not exist", path);
        return -1;
    case GO_INSPECT_MISSING:
        *status = 409, *code = "marker_missing";
        snprintf(msg, mcap, "%.3000s has no OKPhotos marker", path);
        return -1;
    case GO_INSPECT_FOREIGN:
        if (mk.valid && strcmp(mk.role, "backup") == 0 && bk_valid_hex(mk.library_id, 32))
            break; /* any library's backup root: the marker names the library */
        *status = 409, *code = "root_foreign";
        snprintf(msg, mcap, "%.3000s is a %.30s root, not a backup root", path, mk.role);
        return -1;
    default:
        *status = 503, *code = "root_offline";
        snprintf(msg, mcap, "the marker of %.3000s cannot be read: %s", path, why);
        return -1;
    }
    if (bk_join(r->bcat, real, "catalog")) {
        snprintf(msg, mcap, "path too long");
        return -1;
    }
    snprintf(r->lib, sizeof r->lib, "%s", mk.library_id);
    return 0;
}

static int bk_fresh_reply(ok_response *res, int status, const char *code, const char *msg)
{
    sb b = {0};
    sb_s(&b, "{\"error\":");
    sb_q(&b, code);
    sb_s(&b, ",\"message\":");
    sb_q(&b, msg);
    if (status == 400)
        sb_s(&b, ",\"param\":\"root\"");
    else if (status == 503)
        sb_s(&b, ",\"root\":\"backup\"");
    else if (status == 409)
        sb_s(&b, ",\"roles\":[\"backup\"]");
    sb_s(&b, "}");
    int rc = b.bad ? -1 : app_json(res, status, b.p);
    sb_free(&b);
    return rc;
}

/* The source of this job. 0, or -1 with e (root_offline, root_foreign...). */
static int bk_rsrc_open(app *a, const bk_job *bj, const bk_paths *p, bk_rsrc *r, bk_err *e)
{
    memset(r, 0, sizeof *r);
    if (bj->fresh) {
        int status;
        const char *code;
        char msg[PATH_MAX];
        if (bk_fresh_root(a, bj->from, r, &status, &code, msg, sizeof msg))
            return bk_fail(e, strcmp(code, "bad_request") == 0 ? "root_offline" : code, "%.380s", msg);
        return 0;
    }
    snprintf(r->lib, sizeof r->lib, "%s", a->library_id);
    if (p->okdisk) {
        char err[256] = "";
        if (!p->authorized || p->rstate != APP_ROOT_ONLINE)
            return bk_fail(e, "root_offline", "the backup root is not online: %s", p->why);
        r->c = app_root_okdisk(a, "backup", err, sizeof err);
        if (!r->c)
            return bk_fail(e, "root_offline", "the backup root is not online: %s", err);
        r->od = 1;
        return 0;
    }
    if (!p->broot[0])
        return bk_fail(e, "root_offline", "the backup root is not online: %s", p->why);
    snprintf(r->bcat, sizeof r->bcat, "%s", p->bcat);
    return 0;
}

/* listRoot: the snapshots on the source, newest first. Their number, or -1 with e. */
static int bk_rsrc_list(bk_rsrc *r, bk_snap *s, int max, bk_err *e)
{
    if (!r->od) {
        bk_paths *q = calloc(1, sizeof *q);
        if (!q)
            return bk_fail(e, "internal_error", "out of memory");
        snprintf(q->bcat, sizeof q->bcat, "%s", r->bcat);
        int n = bk_list_root(q, s, max);
        free(q);
        if (n < 0)
            return bk_fail(e, "root_offline", "listing %s", r->bcat);
        return n;
    }
    free(r->l.v);
    od_err oe = od_online(r->c);
    if (oe == OD_OK)
        oe = bk_od_list(r->c, &r->l);
    if (oe != OD_OK) {
        bk_od_fail(e, r->c, oe, "reading the backup root");
        if (strcmp(e->code, "cancelled") == 0 || strcmp(e->code, "internal_error") == 0)
            snprintf(e->code, sizeof e->code, "root_offline");
        return -1;
    }
    int n = 0;
    for (int i = 0; i < r->l.n && n < max; i++)
        if (bk_snap_of(r->l.v[i].name, r->l.v[i].size, &s[n]))
            n++;
    qsort(s, (size_t)n, sizeof *s, bk_cmp_newest);
    return n;
}

/* readManifest: 1 a valid manifest of this root's library, 0 none (or not usable), -1 with e. */
static int bk_rsrc_manifest(bk_rsrc *r, sqlite3 *m, bk_manifest *mf, ok_job *j, bk_err *e)
{
    int have;
    if (!r->od) {
        bk_paths *q = calloc(1, sizeof *q);
        if (!q)
            return bk_fail(e, "internal_error", "out of memory");
        snprintf(q->bcat, sizeof q->bcat, "%s", r->bcat);
        have = bk_read_manifest(q, m, mf);
        free(q);
    } else {
        od_err oe = OD_OK;
        have = bk_od_manifest(r->c, m, mf, &oe);
        if (have == -1) {
            bk_od_fail(e, r->c, oe, "reading the manifest of the backup root");
            if (strcmp(e->code, "internal_error") == 0)
                snprintf(e->code, sizeof e->code, "root_offline");
            return -1;
        }
    }
    if (have == -2 && j)
        wire_job_log(j, "warn", "catalog/" BK_MANIFEST " is not a valid manifest; choosing among the snapshot files");
    /* a manifest of another library names nothing here (restore.go checks each file) */
    return have == 1 && strcmp(mf->library_id, r->lib) == 0;
}

static long long bk_rsrc_size(const bk_rsrc *r, const char *name)
{
    return r->od ? bk_odl_size(&r->l, name) : bk_file_size(r->bcat, name);
}

/* Service.stage: one snapshot fetched and checked into `staged` (kept on success): the transport
 * (okdisk: the download verified against the server's hash, under the marker guard), the
 * recorded SHA-256 and size when one is known, the gzip stream (CRC-32, length), integrity_check,
 * the root's library, no work in progress; left in WAL mode. Returns as bk_check_snapshot (0, -1
 * the root or the disk failed, -2 invalid, -3 invalid whatever the other snapshots are). */
static int bk_rsrc_check(bk_rsrc *r, const char *snaps, const char *name, const char *expect_sha, long long expect_size,
                         const char *staged, bk_check *c, bk_err *e)
{
    int rc;
    if (!r->od) {
        rc = bk_check_snapshot(r->bcat, name, expect_sha, 0, r->lib, staged, c, e, 1);
    } else {
        char gzn[BK_NAME_LEN + 16], gzp[PATH_MAX], rel[BK_NAME_LEN + 16], hex[65];
        snprintf(gzn, sizeof gzn, "restore-%s", name); /* restorePrefix + name (st.gz) */
        snprintf(rel, sizeof rel, "catalog/%s", name);
        if (bk_join(gzp, snaps, gzn))
            return bk_fail(e, "internal_error", "path too long");
        unlink(gzp);
        int fd = open(gzp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0)
            return bk_fail_errno(e, "creating", gzp);
        uint8_t h[32];
        int64_t n = 0;
        od_err oe = od_get_fd(r->c, rel, fd, h, &n);
        if (oe == OD_OK && fsync(fd) != 0)
            oe = OD_ELOCAL;
        close(fd);
        if (oe != OD_OK) {
            unlink(gzp);
            if (oe == OD_ENOENT) {
                bk_fail(e, "snapshot_not_found", "snapshot \"%s\" is not on the backup root", name);
                return -1;
            }
            if (oe == OD_EMISMATCH) { /* the bytes received are not the file the server hashed */
                bk_fail(e, "snapshot_invalid", "%s: hash mismatch while reading it from the backup root", name);
                return -2;
            }
            bk_od_fail(e, r->c, oe, "reading a snapshot");
            if (strcmp(e->code, "cancelled") == 0)
                snprintf(e->code, sizeof e->code, "io_error");
            return -1;
        }
        od_hex(h, hex);
        if (expect_sha && expect_sha[0] && (strcmp(expect_sha, hex) != 0 || (expect_size > 0 && expect_size != n))) {
            unlink(gzp);
            bk_fail(e, "snapshot_invalid", "%s: hash mismatch: %lld bytes, sha256 %s; expected %lld bytes, %s", name, (long long)n,
                    hex, expect_size, expect_sha);
            return -2;
        }
        rc = bk_check_snapshot(snaps, gzn, expect_sha, 0, r->lib, staged, c, e, 1);
        unlink(gzp);
        if (rc == 0 && strcmp(c->sha256, hex) != 0) { /* the file read back is not what was received */
            unlink(staged);
            bk_fail(e, "io_error", "%s: the downloaded copy changed on disk", name);
            return -1;
        }
    }
    if (rc == 0 && expect_sha && expect_sha[0] && expect_size > 0 && c->size != expect_size) {
        unlink(staged);
        bk_fail(e, "snapshot_invalid", "%s: %lld bytes, the recorded size is %lld", name, c->size, expect_size);
        return -2;
    }
    return rc;
}

/* The staged copy's schema against the shipped one (catalog.Open on the staged copy): equal - 0;
 * older - a closed, standalone copy that passed its hash, integrity_check and library identity
 * (bk_check_snapshot) is migrated by go_catalog_upgrade_staged (go_migrate.c: its own read-only
 * checks of the older schema - structure, foreign keys, no work in progress -, the migration on
 * a private copy, an atomic install over the staged file without leaving a rollback copy in
 * STATE/snapshots/), then checked again: sound, exactly the shipped migrations, no work in
 * progress, the same library, and *assets as it counts now; newer or another history - refused.
 * There is no other way an older snapshot is accepted. 0, -3 (e: snapshot_invalid), -1. */
static int bk_stage_schema(const char *staged, const char *name, const char *shipped, const char *lib, long long *assets,
                           ok_job *j, bk_err *e)
{
    for (int pass = 0; pass < 2; pass++) {
        sqlite3 *sdb = NULL;
        char *mig = NULL, *ic = NULL, *slib = NULL, lw[160] = "";
        long long live = 0, n = -1;
        /* read-write: the last connection's close removes the -wal/-shm it made */
        if (sqlite3_open_v2(staged, &sdb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK) {
            APP_SQLITE_NO_PERSIST_WAL(sdb);
            mig = bk_migrations(sdb);
            if (pass == 1) {
                db_text(sdb, "PRAGMA integrity_check", NULL, NULL, NULL, &ic);
                db_text(sdb, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &slib);
                db_int(sdb, "SELECT count(*) FROM assets", &n);
                live = app_live_work(sdb, NULL, lw, sizeof lw);
            }
        }
        int closed = sqlite3_close(sdb) == SQLITE_OK;
        int same = closed && mig && strcmp(mig, shipped) == 0;
        size_t ml = mig ? strlen(mig) : 0;
        int older = closed && mig && ml > 0 && ml < strlen(shipped) && strncmp(shipped, mig, ml) == 0 && shipped[ml] == ',';
        int sound = pass == 0 || (ic && strcmp(ic, "ok") == 0 && slib && strcmp(slib, lib) == 0 && n >= 0);
        free(mig);
        free(ic);
        free(slib);
        if (same && sound && live != 0) {
            bk_fail(e, "snapshot_invalid", "%s: %s; restoring it would resume that work", name,
                    live < 0 ? "its work in progress cannot be read" : lw);
            return -3;
        }
        if (same && sound) {
            if (pass == 1)
                *assets = n;
            return 0;
        }
        if (pass == 1 || !older) {
            bk_fail(e, "snapshot_invalid",
                    pass == 1 ? "%s: migrating it to this program's catalog schema did not give a sound catalog of this library"
                    : !closed || !mig ? "%s: not a catalog (no schema_migrations)"
                                      : "%s was written by another OKPhotos (its catalog schema is not one this program "
                                        "knows or can migrate); update OKPhotos to restore it",
                    name);
            return -3;
        }
        char uerr[400] = "";
        if (j)
            wire_job_log(j, "info", "migrating the staged copy of %s to this program's catalog schema", name);
        if (go_catalog_upgrade_staged(staged, uerr, sizeof uerr) != 0) {
            bk_fail(e, "snapshot_invalid", "%s: migrating it: %.300s", name, uerr);
            return -3;
        }
        fprintf(stderr, "backup: restore: the staged copy of %s was migrated to this program's catalog schema\n", name);
    }
    return -1;
}

/* applyConfig's companion in runRestore: the backup root the restore came from, when none was
 * configured (a new install). */
static int bk_cfg_set_backup(go_file *f, void *arg)
{
    const char *from = arg;
    f->root_set[GO_BACKUP] = 1;
    snprintf(f->root[GO_BACKUP], sizeof f->root[GO_BACKUP], "%s", from);
    return 0;
}

/* The restore job of a Go library: okphotosd's Restore, live. Candidates as restore.go (the
 * manifest's snapshot, then the others newest first; a named one only), each fetched and checked
 * into STATE/snapshots/restore-<name without .gz> (okphotosd's staging path): hash against the
 * manifest or the catalog's row, gunzip (CRC, length), integrity_check, the library of the root
 * marker = this catalog's (catalog identity), exactly the shipped schema_migrations (an older
 * snapshot is migrated on the staged copy when the build can), no work in progress, WAL. Then the
 * library goes quiet (app.h "Live catalog maintenance"), okphotosd's journal is written with the
 * "native" member, the catalog is closed and backup_go_install_live swaps the files and
 * completes the restore exactly as a start would; the restored catalog is opened and served by
 * the same process. Any refusal or failure leaves (or puts back) the catalog that was served. */
static int bk_run_restore_go(app *a, ok_job *j, const bk_job *bj, sb *res, bk_err *e)
{
    bk_paths p;
    sqlite3 *m = jmem();
    static bk_snap s[BK_MAX_SNAPS];
    char staged[PATH_MAX] = "", jpath[PATH_MAX + 16], err[1024], merr[400], why[800] = "";
    const char *snaps = a->backup_dir; /* STATE/snapshots (go_prepare) */
    bk_check c;
    bkg_journal *jn = calloc(1, sizeof *jn);
    bk_rsrc src;
    char *shipped = bkg_shipped_migrations();
    const go_layout *L = a->go ? go_store_layout(a->go) : NULL;
    int rc = -1, quiet = 0, journaled = 0, have_mf = 0;
    bk_manifest mf;
    memset(&src, 0, sizeof src);
    if (!m || !jn || !shipped || !L) {
        bk_fail(e, "internal_error", !L ? "config.json is not loaded" : "out of memory");
        goto out;
    }
    if (bk_paths_init(a, &p) || !snaps || !a->catalog_path) {
        bk_fail(e, "internal_error", "paths");
        goto out;
    }
    if (bj->fresh != app_go_no_library()) {
        bk_fail(e, "internal_error", "the library changed while the restore was queued; try again");
        goto out;
    }
    if (!bj->fresh && !bk_valid_hex(a->library_id, 32)) {
        bk_fail(e, "internal_error", "the catalog has no library_id");
        goto out;
    }
    if (bk_rsrc_open(a, bj, &p, &src, e))
        goto out;
    /* restore.go: MkdirAll(STATE/snapshots, 0700); an earlier journal is never overwritten. */
    if (bk_mkdir(snaps, e))
        goto out;
    if (bk_private_dir(snaps) != 1) {
        bk_fail(e, "io_error", "%s is not a private directory of this user", snaps);
        goto out;
    }
    snprintf(jpath, sizeof jpath, "%s/restore.json", snaps);
    if (bk_exists(jpath) || backup_restore_pending(a)) {
        bk_fail(e, "restore_pending", "a restore journal exists (%s); restart OkPhotos so that it is completed or undone", jpath);
        goto out;
    }
    bkg_clean_staging(snaps);

    have_mf = bk_rsrc_manifest(&src, m, &mf, j, e);
    if (have_mf < 0)
        goto out;
    int n = bk_rsrc_list(&src, s, BK_MAX_SNAPS, e);
    if (n < 0)
        goto out;
    const char *cands[BK_MAX_SNAPS + 1];
    int nc = 0;
    if (bj->snapshot[0]) {
        cands[nc++] = bj->snapshot;
    } else {
        if (have_mf && bk_rsrc_size(&src, mf.snapshot) >= 0)
            cands[nc++] = mf.snapshot;
        else if (have_mf && j)
            wire_job_log(j, "warn", "the manifest names %s, which is not on the backup root", mf.snapshot);
        for (int i = 0; i < n; i++)
            if (!(have_mf && strcmp(s[i].name, mf.snapshot) == 0))
                cands[nc++] = s[i].name;
    }
    if (nc == 0) {
        bk_fail(e, "snapshot_not_found", "the backup root holds no snapshot");
        goto out;
    }
    const char *chosen = NULL;
    for (int i = 0; i < nc && !chosen; i++) {
        bk_progress(j, (unsigned)i, (unsigned)nc, cands[i]);
        if (bk_cancelled(j)) {
            bk_fail(e, "cancelled", "the restore was cancelled");
            goto out;
        }
        if (bk_rsrc_size(&src, cands[i]) < 0) {
            bk_fail(e, "snapshot_not_found", "snapshot \"%s\" is not on the backup root", cands[i]);
            goto out;
        }
        /* expect(): the manifest's hash and size when it names the snapshot, else the row of the
         * catalog that is served (a new install has none). */
        char expect[65] = "", *row = NULL;
        long long expect_size = 0;
        if (have_mf && strcmp(mf.snapshot, cands[i]) == 0) {
            snprintf(expect, sizeof expect, "%s", mf.sha256);
            expect_size = mf.size;
        } else if (!bj->fresh) {
            pthread_mutex_lock(&a->mu);
            if (a->db) {
                db_text(a->db, "SELECT sha256 FROM backups WHERE name = ?1 AND state IN ('ok', 'missing') AND sha256 <> ''",
                        cands[i], NULL, NULL, &row);
                if (row) {
                    sqlite3_stmt *q = db_prep(a->db, "SELECT ifnull(size, 0) FROM backups WHERE name = ?1", cands[i], NULL, NULL);
                    if (q && sqlite3_step(q) == SQLITE_ROW)
                        expect_size = sqlite3_column_int64(q, 0);
                    sqlite3_finalize(q);
                }
            }
            pthread_mutex_unlock(&a->mu);
            if (row && bk_valid_hex(row, 64))
                snprintf(expect, sizeof expect, "%s", row);
            else
                expect_size = 0;
            free(row);
        }
        /* restorePrefix + name without .gz, in STATE/snapshots (as stagedForSwap) */
        if (snprintf(staged, sizeof staged, "%s/restore-%.*s", snaps, (int)(strlen(cands[i]) - 3), cands[i]) >=
            (int)sizeof staged) {
            staged[0] = 0;
            bk_fail(e, "internal_error", "path too long");
            goto out;
        }
        bk_err ce = {{0}, {0}};
        int r = bk_rsrc_check(&src, snaps, cands[i], expect, expect_size, staged, &c, &ce);
        if (r == 0 && !c.library_id[0]) {
            r = -2;
            bk_fail(&ce, "snapshot_invalid", "%s records no library_id", cands[i]);
            unlink(staged);
        }
        if (r == 0) {
            /* hash, integrity and identity passed: only now may an older copy be migrated */
            r = bk_stage_schema(staged, cands[i], shipped, c.library_id, &c.assets, j, &ce);
            if (r != 0)
                bkg_clean_staging(snaps);
        }
        if (r == 0) {
            chosen = cands[i];
            break;
        }
        staged[0] = 0;
        if (r == -1 || r == -3 || bj->snapshot[0]) {
            *e = ce;
            goto out;
        }
        if (j)
            wire_job_log(j, "warn", "skipping %s", ce.msg);
        if (!e->code[0])
            *e = ce;
    }
    if (!chosen) {
        char last[400];
        snprintf(last, sizeof last, "%s", e->msg);
        bk_fail(e, "snapshot_invalid", "no snapshot on the backup root passes its checks (last: %.300s)", last);
        goto out;
    }
    memset(e, 0, sizeof *e);
    if (bk_cancelled(j)) {
        bk_fail(e, "cancelled", "the restore was cancelled");
        goto out;
    }

    /* The library goes quiet, as for a native root (bk_run_restore step 2). */
    bk_hold_point(30);
    app_maint mt = {"restore", j, bk_drain_ms()};
    if (app_maint_begin(a, &mt, merr, sizeof merr)) {
        bk_fail(e, errno == EIO ? "io_error" : "job_running", "%s", merr);
        goto out;
    }
    quiet = 1;
    bk_hold_point(31);
    if (bj->fresh != app_go_no_library()) {
        bk_fail(e, "library_exists", "a library was created while the restore was checked; restore with \"replace\": true");
        goto out;
    }

    /* The journal, as restore.go writes it before Detach (plus "native"). */
    time_t at;
    bk_parse_name(chosen, &at);
    snprintf(jn->staged, sizeof jn->staged, "%s", staged);
    snprintf(jn->catalog, sizeof jn->catalog, "%s", a->catalog_path);
    if (!bj->fresh) {
        char stamp[24];
        bkg_stamp((long long)time(NULL), stamp);
        if (snprintf(jn->replaced, sizeof jn->replaced, "%s.replaced-%s", a->catalog_path, stamp) >= (int)sizeof jn->replaced - 8) {
            bk_fail(e, "internal_error", "path too long");
            goto out;
        }
        for (;;) {
            char wal[PATH_MAX + 16];
            snprintf(wal, sizeof wal, "%s-wal", jn->replaced);
            if (!bk_exists(jn->replaced) && !bk_exists(wal))
                break;
            size_t l = strlen(jn->replaced);
            if (l + 2 >= sizeof jn->replaced) {
                bk_fail(e, "internal_error", "no free name for the previous catalog");
                goto out;
            }
            jn->replaced[l] = 'x', jn->replaced[l + 1] = 0; /* restore.go: j.Replaced += "x" */
        }
    } else {
        /* A new install: no previous catalog ("replaced": ""), and STATE/catalog as restore.go
         * makes it (MkdirAll 0700) before the staged copy moves in. */
        if (bk_exists(a->catalog_path)) {
            bk_fail(e, "library_exists", "a catalog exists; restore with \"replace\": true to replace it");
            goto out;
        }
        if (bk_mkdir(p.catdir, e))
            goto out;
        if (bk_private_dir(p.catdir) != 1) {
            bk_fail(e, "io_error", "%s is not a private directory of this user", p.catdir);
            goto out;
        }
    }
    snprintf(jn->name, sizeof jn->name, "%s", chosen);
    bk_ts(at, jn->at);
    snprintf(jn->sha256, sizeof jn->sha256, "%s", c.sha256);
    snprintf(jn->state, sizeof jn->state, "ok");
    jn->size = c.size, jn->schema = c.schema, jn->assets = c.assets;
    snprintf(jn->library_id, sizeof jn->library_id, "%s", bj->fresh ? src.lib : a->library_id);
    jn->keep_settings = bj->keep_settings;
    jn->native = 1;
    if (bk_hash_file(staged, jn->staged_sha256, &jn->staged_size)) {
        bk_fail_errno(e, "reading", staged);
        goto out;
    }
    bk_ts(time(NULL), jn->staged_at);
    if (bk_exists(jpath)) {
        bk_fail(e, "restore_pending", "a restore journal exists (%s); restart OkPhotos so that it is completed or undone", jpath);
        goto out;
    }
    /* Whether a backup root was configured before (runRestore: hadBackupRoot). */
    go_file *before = malloc(sizeof *before);
    int had_backup_root = 1;
    if (before) {
        go_store_get(a->go, before);
        had_backup_root = before->root_set[GO_BACKUP] && before->root[GO_BACKUP][0];
        free(before);
    }
    bk_crash_point(40);
    if (bkg_journal_write(snaps, jn, err, sizeof err)) {
        bk_fail(e, "io_error", "%s", err);
        goto out;
    }
    journaled = 1;
    staged[0] = 0; /* the journal owns the staged copy from here on */
    fprintf(stderr, "backup: restore of %s staged in okphotosd's journal (%lld assets); installing it now\n", jn->name,
            jn->assets);
    if (j)
        wire_job_log(j, "info", "%s checked and staged (%lld assets, library %s); installing it", jn->name, jn->assets,
                     jn->library_id);
    bk_crash_point(41);
    bk_hold_point(32);

    /* Detach, swap, complete, Attach. */
    bk_progress(j, (unsigned)nc, (unsigned)nc + 1, "install");
    if (app_maint_catalog_close(a, merr, sizeof merr)) {
        bk_fail(e, "io_error", "the catalog cannot be closed for the install: %s", merr);
        goto out;
    }
    int outcome = BKG_NOTHING;
    if (backup_go_install_live(L, a->go, &outcome, why, sizeof why, err, sizeof err) != 0) {
        bk_fail(e, "internal_error", "%.300s; restart OkPhotos (its start completes or undoes the restore)", err);
        goto down;
    }
    journaled = 0; /* gone (refused, undone), or the install's own until it is committed below */
    if (outcome == BKG_INSTALLED) {
        merr[0] = 0;
        if (bk_fail_point(46) || app_maint_catalog_open(a, merr, sizeof merr)) {
            /* The restored catalog does not open here: as okphotosd's Restore, the previous
             * catalog comes back, and with it the settings config.json had before. */
            if (!merr[0])
                snprintf(merr, sizeof merr, "test: the restored catalog is treated as one that does not open");
            fprintf(stderr, "backup: restore: the installed catalog of %s does not open (%s); taking it out again\n", jn->name, merr);
            if (backup_go_install_revert(L, a->go, err, sizeof err) != 0) {
                bk_fail(e, "internal_error", "the restored catalog of %s does not open (%.150s) and the previous one could not be "
                                             "put back: %.200s; restart OkPhotos", jn->name, merr, err);
                goto down;
            }
            if (!bj->fresh && app_maint_catalog_open(a, err, sizeof err)) {
                bk_fail(e, "internal_error", "the previous catalog does not open after the restore of %s was undone: %.300s; "
                                             "restart OkPhotos", jn->name, err);
                goto down;
            }
            snprintf(why, sizeof why, "the restored catalog did not open (%.300s); the previous catalog and settings were put back", merr);
            bk_note_restore("failed", jn->name, "%s", why);
            bk_fail(e, "snapshot_invalid", "%s was not installed: %.300s", jn->name, why);
            goto out;
        }
        if (backup_go_install_commit(L, err, sizeof err) != 0) {
            bk_fail(e, "internal_error", "%.300s; restart OkPhotos (its start completes the restore of %s)", err, jn->name);
            goto down;
        }
    } else if (!bj->fresh && app_maint_catalog_open(a, merr, sizeof merr)) {
        bk_fail(e, "internal_error", "the catalog in place does not open after the refused install of %s: %.300s; restart OkPhotos",
                jn->name, merr);
        goto down;
    }
    if (outcome != BKG_INSTALLED) {
        /* refused by its checks, or rolled back: what was served is served again */
        bk_note_restore(outcome == BKG_REJECTED ? "rejected" : "failed", jn->name, "%s", why);
        bk_fail(e, outcome == BKG_REJECTED ? "snapshot_invalid" : "io_error", "%s was not installed: %.300s; the catalog is unchanged",
                jn->name, why);
        goto out;
    }
    /* runRestore: the backup root the restore came from, when none was configured or the
     * settings were taken from the snapshot; then the catalog copies of config.json. */
    if (bj->fresh && bj->from[0] && (!had_backup_root || !bj->keep_settings)) {
        char param[96], cerr[600] = "";
        char *from = strdup(bj->from);
        int u = from ? go_store_update(a->go, bk_cfg_set_backup, from, a->db, &a->mu, param, sizeof param, cerr, sizeof cerr) : -1;
        free(from);
        if (u != 0 && j)
            wire_job_log(j, "warn", "keeping the backup root recorded in the snapshot: %s", cerr[0] ? cerr : "out of memory");
    }
    if (backup_reconcile_check(a) != 0) {
        bk_fail(e, "internal_error",
                "the restored catalog of %s records work from before the restore; nothing is served. Restart OkPhotos (the "
                "previous catalog is kept as %s)", jn->name, jn->replaced[0] ? jn->replaced : "none");
        goto down;
    }
    app_maint_end(a, APP_MAINT_REPLACED);
    quiet = 0;
    fprintf(stderr, "backup: restore of %s installed live (%lld assets, library %s); %s\n", jn->name, jn->assets,
            jn->library_id, why);
    if (j)
        wire_job_log(j, "info", "restored %s (%lld assets, library %s)", jn->name, jn->assets, jn->library_id);
    bk_result_json(res, j, jn->name, jn->at, jn->size, jn->sha256, jn->schema, jn->assets,
                   have_mf && strcmp(mf.snapshot, jn->name) == 0, jn->library_id);
    bk_progress(j, (unsigned)nc + 1, (unsigned)nc + 1, "restored");
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
    goto out;
down:
    /* No catalog can be served: every gate stays closed until the restart (never a success). */
    app_maint_end(a, APP_MAINT_DOWN);
    quiet = 0;
    pthread_mutex_lock(&bk.mu);
    bk.pending = 1;
    snprintf(bk.pend_snapshot, sizeof bk.pend_snapshot, "%.*s", BK_NAME_LEN, jn->name);
    pthread_mutex_unlock(&bk.mu);
out:
    if (staged[0])
        unlink(staged);
    if (quiet) {
        if (journaled) { /* written, nothing swapped: the staging goes with the journal */
            unlink(jpath);
            bk_fsync_dir(snaps);
            bkg_clean_staging(snaps);
        }
        app_maint_end(a, APP_MAINT_UNCHANGED); /* nothing replaced: writes, jobs and reads resume */
        fprintf(stderr, "backup: restore not installed (%s); the catalog is served as before\n", e->code[0] ? e->code : "failed");
    }
    bk_rsrc_close(&src);
    free(shipped);
    free(jn);
    sqlite3_close(m);
    return rc;
}

/* What the start did with a staged restore of a Go library (bk_restore_go.c). */
void backup_note_restore(const char *state, const char *snapshot, const char *msg)
{
    bk_note_restore(state, snapshot, "%s", msg ? msg : "");
}

const int backup_go_restore = 1; /* main.c: backup_go_recover at start */

/* ---- recovery at start --------------------------------------------------------------------- */

/* Opens the catalog now in place (no symlink), checks it is this root's library and finishes the
 * install in it. 0, or -1. */
static int bk_complete(const bk_paths *p, const bk_journal *jn, const char *want_lib)
{
    struct stat st;
    char warn[200] = "", *lib = NULL;
    sqlite3 *db = NULL;
    if (lstat(p->cat, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        fprintf(stderr, "backup: recover: %s is not a regular file of this user\n", p->cat);
        return -1;
    }
    if (bk_open_catalog(p->cat, &db)) {
        fprintf(stderr, "backup: recover: the restored catalog %s does not open\n", p->cat);
        sqlite3_close(db);
        return -1;
    }
    int rc = 0;
    if (want_lib && (db_text(db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &lib) || !lib ||
                     strcmp(lib, want_lib) != 0)) {
        fprintf(stderr, "backup: recover: the catalog in place belongs to library %s, this root is %s; refusing\n",
                lib ? lib : "(none)", want_lib);
        rc = -1;
    } else if (bk_finish_install(db, p, jn, warn, sizeof warn)) {
        fprintf(stderr, "backup: recover: finishing the install of %s failed: %s\n", jn->snapshot, sqlite3_errmsg(db));
        rc = -1;
    }
    free(lib);
    if (sqlite3_close(db) != SQLITE_OK && rc == 0)
        rc = -1;
    if (rc == 0 && warn[0])
        fprintf(stderr, "backup: recover: %s\n", warn);
    return rc;
}

/* A staged restore the start does not install: the previous catalog stays (or comes back from
 * `replaced`), the staged copy and the journal go. 0, or -1 when the catalog cannot be made
 * whole. */
static int bk_reject(const bk_paths *p, const bk_journal *jn, const char *state, const char *why)
{
    char staged[PATH_MAX], replaced[PATH_MAX] = "";
    if (bk_join(staged, p->root, jn->staged) || (jn->replaced[0] && bk_join(replaced, p->root, jn->replaced)))
        return -1;
    if (!bk_exists(p->cat)) {
        if (!replaced[0] || !bk_exists(replaced) || bk_rename_db(replaced, p->cat) || bk_fsync_dir(p->catdir)) {
            fprintf(stderr, "backup: recover: the previous catalog cannot be put back; refusing to start\n");
            return -1;
        }
    } else if (bk_unsplit(p, replaced)) {
        fprintf(stderr, "backup: recover: the previous catalog's -wal/-shm cannot be put back; refusing to start\n");
        return -1;
    }
    if ((unlink(staged) && errno != ENOENT) || bk_remove_journal(p)) {
        fprintf(stderr, "backup: recover: cannot remove the rejected restore of %s; refusing to start\n", jn->snapshot);
        return -1;
    }
    fprintf(stderr, "backup: recover: the staged restore of %s was NOT installed: %s; the current catalog stays\n",
            jn->snapshot, why);
    bk_note_restore(state, jn->snapshot, "%s", why);
    return 0;
}

/* Installs (or finishes installing) the restore of a staged or installing journal. a->db is
 * NULL and the root is locked. 0 when the catalog in place is consistent (the restored one, or
 * the previous one after a rejection); -1 when it is not certain (the daemon must not start). */
static int bk_install(const bk_paths *p, bk_journal *jn, const char *want_lib, int *installed)
{
    char staged[PATH_MAX], replaced[PATH_MAX] = "", why[600] = "";
    bk_err e = {{0}, {0}};
    if (installed)
        *installed = 0;
    if (bk_join(staged, p->root, jn->staged) || (jn->replaced[0] && bk_join(replaced, p->root, jn->replaced)))
        return -1;
    if (!want_lib) {
        fprintf(stderr, "backup: recover: the root has no library_id; refusing to install a restore\n");
        return -1;
    }
    int have_staged = bk_exists(staged), have_cat = bk_exists(p->cat), have_repl = replaced[0] && bk_exists(replaced);
    if (!have_staged) {
        if (have_cat && have_repl)
            goto complete; /* renamed into place before the crash */
        snprintf(why, sizeof why, "the staged copy %.200s is gone", jn->staged);
        return bk_reject(p, jn, "failed", why);
    }
    int v = bk_verify_staged(p, jn, want_lib, why, sizeof why);
    if (v == -1) {
        fprintf(stderr, "backup: recover: cannot check the staged restore of %s: %s; refusing to start\n", jn->snapshot,
                why);
        return -1;
    }
    if (v == -2)
        return bk_reject(p, jn, "rejected", why);
    if (have_cat && have_repl) {
        fprintf(stderr, "backup: recover: both %s and %s exist beside the staged copy; refusing to guess\n", p->cat,
                replaced);
        return -1;
    }
    if (!have_cat && !have_repl) {
        fprintf(stderr, "backup: recover: neither the catalog nor the replaced one exists; refusing to guess\n");
        return -1;
    }
    if (have_cat) {
        if (!jn->replaced[0]) {
            char stamp[24];
            bk_fmt(time(NULL), "%Y%m%dT%H%M%SZ", stamp, sizeof stamp);
            if (bk_pick_replaced(p, stamp, jn->replaced, sizeof jn->replaced, replaced)) {
                fprintf(stderr, "backup: recover: no free name for the replaced catalog\n");
                return -1;
            }
        }
        snprintf(jn->phase, sizeof jn->phase, "installing");
        if (bk_write_journal(p, jn, &e)) {
            fprintf(stderr, "backup: recover: writing the journal: %s\n", e.msg);
            return -1;
        }
        bk_crash_point(20);
        /* Best effort: a clean open and close checkpoints the previous catalog's WAL into it,
         * so the file moved aside stands alone. */
        sqlite3 *old = NULL;
        if (sqlite3_open_v2(p->cat, &old, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK) {
            APP_SQLITE_NO_PERSIST_WAL(old);
            sqlite3_exec(old, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL);
        }
        sqlite3_close(old);
        if (bk_rename_db(p->cat, replaced) || bk_fsync_dir(p->catdir)) {
            fprintf(stderr, "backup: recover: moving %s aside: %s\n", p->cat, strerror(errno));
            if (!bk_exists(p->cat) && bk_exists(replaced))
                bk_rename_db(replaced, p->cat);
            bk_unsplit(p, replaced);
            return -1; /* the journal stays; the next start decides again */
        }
        bk_crash_point(21);
    }
    if (rename(staged, p->cat) || bk_fsync_dir(p->catdir) || bk_fsync_dir(p->snaps)) {
        fprintf(stderr, "backup: recover: installing %s: %s\n", p->cat, strerror(errno));
        return -1; /* the journal stays: staged and replaced are both kept */
    }
    bk_crash_point(22);
complete:
    if (bk_complete(p, jn, want_lib))
        return -1;
    bk_crash_point(23);
    if (bk_remove_journal(p)) {
        fprintf(stderr, "backup: recover: removing the journal: %s\n", strerror(errno));
        return -1;
    }
    fprintf(stderr, "backup: recover: the restore of %s was installed (%lld assets); the previous catalog is %s\n",
            jn->snapshot, jn->assets, jn->replaced);
    bk_note_restore("installed", jn->snapshot, "installed; the previous catalog is kept as %s", jn->replaced);
    if (installed)
        *installed = 1;
    return 0;
}

/* A live install that bk_install could not make certain: the previous catalog back, as a start
 * would have to refuse otherwise. The staged copy gone and the previous catalog aside: the
 * installed copy was not completed - it is removed and the previous one renamed back. Anything
 * else: nothing was installed (bk_reject puts back what a move aside left). 0 with the journal
 * and the staging gone, or -1: not certain, the journal stays for the next start. */
static int bk_rollback_live(const bk_paths *p, const bk_journal *jn)
{
    char staged[PATH_MAX], replaced[PATH_MAX] = "";
    if (bk_join(staged, p->root, jn->staged) || (jn->replaced[0] && bk_join(replaced, p->root, jn->replaced)))
        return -1;
    if (!bk_exists(staged) && replaced[0] && bk_exists(replaced) && bk_exists(p->cat)) {
        static const char *const sfx[] = {"", "-wal", "-shm", "-journal"};
        char f[PATH_MAX + 16];
        for (int i = 0; i < 4; i++) {
            snprintf(f, sizeof f, "%s%s", p->cat, sfx[i]);
            if (unlink(f) != 0 && errno != ENOENT)
                return -1;
        }
        if (bk_fsync_dir(p->catdir))
            return -1;
    }
    return bk_reject(p, jn, "failed", "the install could not be completed; the previous catalog is back");
}

/* A journal of the earlier live restore (no phase): completed or undone as it was. */
static int bk_recover_legacy(const bk_paths *p, bk_journal *jn)
{
    char staged[PATH_MAX], replaced[PATH_MAX], warn[200] = "";
    int rc = 0;
    if (bk_join(staged, p->root, jn->staged)) {
        rc = -1;
    } else if (bk_exists(staged) || !bk_exists(p->cat)) {
        rc = bk_undo_swap(p, jn);
        fprintf(stderr, rc ? "backup: recover: undoing the interrupted restore of %s failed\n"
                           : "backup: recover: an interrupted restore of %s was undone; the previous catalog is back\n",
                jn->snapshot);
    } else if (bk_join(replaced, p->root, jn->replaced) || !bk_exists(replaced)) {
        if (bk_unsplit(p, replaced))
            rc = -1;
        fprintf(stderr, "backup: recover: the restore of %s did not happen; the catalog is unchanged\n", jn->snapshot);
    } else {
        sqlite3 *db = NULL;
        rc = bk_open_catalog(p->cat, &db) || bk_finish_install(db, p, jn, warn, sizeof warn) ? -1 : 0;
        sqlite3_close(db);
        fprintf(stderr, rc ? "backup: recover: completing the interrupted restore of %s failed\n"
                           : "backup: recover: an interrupted restore of %s was completed\n",
                jn->snapshot);
    }
    if (rc == 0 && bk_remove_journal(p))
        rc = -1;
    return rc;
}

int backup_recover(app *a)
{
    bk_paths p;
    bk_journal jn;
    if (!a || bk_paths_init(a, &p)) {
        fprintf(stderr, "backup: recover: no usable root\n");
        return -1;
    }
    if (a->db) {
        fprintf(stderr, "backup: recover: must run before the catalog is opened\n");
        return -1;
    }
    pthread_mutex_lock(&bk.mu);
    bk.pending = 0;
    pthread_mutex_unlock(&bk.mu);
    if (bk_private_dir(p.catdir) != 1) {
        fprintf(stderr, "backup: recover: %s is not a private directory of this user; refusing\n", p.catdir);
        return -1;
    }
    int sd = bk_private_dir(p.snaps);
    if (sd < 0) {
        fprintf(stderr, "backup: recover: %s is not a private directory of this user (a symlink?); refusing\n", p.snaps);
        return -1;
    }
    int r = 0;
    if (sd == 1) {
        sqlite3 *m = jmem();
        if (!m)
            return -1;
        r = bk_read_journal(&p, m, &jn);
        sqlite3_close(m);
    }
    if (r < 0) {
        fprintf(stderr, "backup: recover: %s is unreadable or invalid; refusing to guess\n", p.journal);
        return -1;
    }
    int rc = 0;
    if (r == 1) {
        rc = jn.phase[0] ? bk_install(&p, &jn, bk_valid_hex(a->library_id, 32) ? a->library_id : NULL, NULL)
                         : bk_recover_legacy(&p, &jn);
        free(jn.prev_config);
    }
    if (rc == 0) {
        bk_clean_dir(p.snaps, BK_CLEAN_STAGING);
        bk_clean_dir(p.bcat, BK_CLEAN_ROOT);
        bk_clean_dir(p.temp, BK_CLEAN_TEMP);
    }
    return rc;
}

int backup_reconcile_check(app *a)
{
    if (!a || !a->db)
        return -1;
    char why[160] = "";
    app_reconcile r;
    pthread_mutex_lock(&a->mu);
    int rc = app_reconcile_locked(a->db, &r);
    long long n = 0;
    if (rc == 0 && r.needed && !r.baseline) {
        /* Installed by an earlier build (or the Go daemon): no baseline was recorded, so every
         * piece of work in the catalog may be from before the restore. With none, the current
         * largest ids become the baseline (the flag itself stays). */
        n = app_live_work(a->db, NULL, why, sizeof why);
        if (n == 0) {
            char *info = NULL;
            rc = db_text(a->db,
                         "SELECT json_set(CASE WHEN json_valid(value) AND json_type(value) = 'object' THEN value"
                         " ELSE json_object('recorded', value) END, '$.baseline', json_object("
                         "  'ops', (SELECT ifnull(max(id), 0) FROM ops), 'imports', (SELECT ifnull(max(seq), 0) FROM imports),"
                         "  'verify_runs', (SELECT ifnull(max(id), 0) FROM verify_runs),"
                         "  'assets', (SELECT ifnull(max(id), 0) FROM assets)))"
                         " FROM settings WHERE key = '" APP_RECONCILE_KEY "'",
                         NULL, NULL, NULL, &info) || !info || db_set_setting(a->db, APP_RECONCILE_KEY, info)
                     ? -1
                     : 0;
            free(info);
            if (rc == 0)
                fprintf(stderr, "backup: reconcile: recorded the restored catalog's baseline\n");
        }
    } else if (rc == 0 && r.needed) {
        n = app_live_work(a->db, &r, why, sizeof why);
    }
    pthread_mutex_unlock(&a->mu);
    if (rc != 0 || n < 0) {
        fprintf(stderr, "backup: reconcile: cannot read the restore's reconcile state from the catalog; refusing to start\n");
        return -1;
    }
    if (n > 0) {
        fprintf(stderr,
                "backup: reconcile: the restored catalog records %s from before the restore; it is not resumed against "
                "newer files and nothing was cleared. Put back the previous catalog (state/catalog/okphotos.db.replaced-*) "
                "with the daemon stopped, or restore a snapshot taken while the library was idle.\n",
                why);
        return -1;
    }
    if (r.needed)
        fprintf(stderr, "backup: reconcile: a restore installed this catalog; storage actions are held until a complete "
                        "verify of both tier roots finds nothing\n");
    return 0;
}

int backup_restore_pending(app *a)
{
    (void)a;
    pthread_mutex_lock(&bk.mu);
    int p = bk.pending;
    pthread_mutex_unlock(&bk.mu);
    return p;
}

/* ---- jobs ---------------------------------------------------------------------------------- */

/* The `backup` event (internal/backup Service.publish): the state of GET /api/backup with its
 * newest ok snapshot as "last"; next_at the scheduler's (policy.c; null without one). Call with
 * no lock held, after the change is recorded. */
static void bk_publish(app *a)
{
    time_t next_at = 0;
    if (policy_backup_times && !policy_backup_times(NULL, &next_at))
        next_at = 0;
    int busy, failed;
    char code[40], msg[400];
    pthread_mutex_lock(&bk.mu);
    busy = bk.busy == BK_BACKUP;
    failed = bk.failed;
    snprintf(code, sizeof code, "%s", bk.err_code);
    snprintf(msg, sizeof msg, "%s", bk.err_msg);
    pthread_mutex_unlock(&bk.mu);
    sb last = {0};
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = a->db ? db_prep(a->db,
                                       "SELECT name, at, size, sha256, schema_version, asset_count, state FROM backups "
                                       "WHERE state = 'ok' ORDER BY at DESC, name DESC LIMIT 1",
                                       NULL, NULL, NULL)
                             : NULL;
    if (st && sqlite3_step(st) == SQLITE_ROW)
        bk_snapshot_json(&last, st, 1);
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    int err = failed && !busy;
    if (!last.bad)
        wire_ev_backup(busy ? "running" : failed ? "failed" : "idle", last.p, next_at, err ? code : NULL, err ? msg : NULL);
    sb_free(&last);
}

static void bk_release(bk_job *bj)
{
    pthread_mutex_lock(&bk.mu);
    if (bk.busy == bj->kind) {
        bk.busy = BK_IDLE;
        bk.job_id = 0;
    }
    pthread_mutex_unlock(&bk.mu);
}

static int bk_job_fn(ok_job *j, void *arg)
{
    bk_job *bj = arg;
    bk_err e = {{0}, {0}};
    sb res = {0};
    char now[32];
    bj->ran = 1;
    wire_job_unit(j, "steps"); /* run.go / restore.go: t.SetUnit("steps") */
    bk_ts(time(NULL), now);
    if (bj->kind == BK_BACKUP) {
        pthread_mutex_lock(&bk.mu);
        snprintf(bk.last_attempt, sizeof bk.last_attempt, "%s", now);
        pthread_mutex_unlock(&bk.mu);
        if (policy_backup_begin)
            policy_backup_begin(); /* beginRun: a pending after_apply backup is this one */
        bk_publish(bj->a); /* run.go beginRun: state running */
    }
    int rc = bj->kind == BK_BACKUP ? bk_run_backup(bj->a, j, &res, &e) : bk_run_restore(bj->a, j, bj, &res, &e);
    if (bj->kind == BK_BACKUP) {
        pthread_mutex_lock(&bk.mu);
        bk.failed = rc != 0;
        snprintf(bk.err_code, sizeof bk.err_code, "%s", rc ? e.code : "");
        snprintf(bk.err_msg, sizeof bk.err_msg, "%s", rc ? e.msg : "");
        pthread_mutex_unlock(&bk.mu);
    }
    if (rc) {
        /* internal/backup *Error: the job's error is its code (docs/API.md 11) and message */
        const char *code = e.code[0] ? e.code : "internal_error";
        wire_job_fail(j, code, "%s", e.msg);
        char msg[480];
        snprintf(msg, sizeof msg, "%s: %s", code, e.msg);
        bk_progress(j, 0, 0, msg);
        fprintf(stderr, "backup: %s job failed: %s\n", bj->kind == BK_BACKUP ? "backup" : "restore", msg);
    } else {
        /* The whole result object (Go's Result / restoreResult); the final message stays short. */
        if (!res.p || wire_job_result(j, res.p) != 0)
            fprintf(stderr, "backup: %s job: cannot record the result\n", bj->kind == BK_BACKUP ? "backup" : "restore");
        bk_progress(j, 1, 1, bj->kind == BK_BACKUP ? "done" : "restored");
    }
    sb_free(&res);
    bk_release(bj);
    if (bj->kind == BK_BACKUP && policy_backup_end) /* endRun: last attempt, retry, generation */
        policy_backup_end(bj->a, rc == 0, rc ? (e.code[0] ? e.code : "internal_error") : NULL);
    if (bj->kind == BK_BACKUP)
        bk_publish(bj->a); /* run.go endRun: idle or failed */
    return rc ? -1 : 0;
}

static void bk_job_destroy(void *arg)
{
    bk_job *bj = arg;
    if (!bj->ran)
        bk_release(bj);
    free(bj);
}

/* ---- HTTP ---------------------------------------------------------------------------------- */

static int bk_bad_request(ok_response *res, const char *param, const char *msg)
{
    sb b = {0};
    sb_s(&b, "{\"error\":\"bad_request\",\"message\":");
    sb_q(&b, msg);
    sb_s(&b, ",\"param\":");
    sb_q(&b, param);
    sb_s(&b, "}");
    int rc = b.bad ? -1 : app_json(res, 400, b.p);
    sb_free(&b);
    return rc;
}

static int bk_job_running(ok_response *res)
{
    char buf[160];
    pthread_mutex_lock(&bk.mu);
    long long id = bk.job_id;
    int kind = bk.busy;
    pthread_mutex_unlock(&bk.mu);
    /* between the reservation and the submission's return the number is not recorded yet */
    if (id <= 0)
        id = wire_jobs_unfinished(kind == BK_RESTORE ? "restore" : "backup");
    snprintf(buf, sizeof buf, "{\"error\":\"job_running\",\"message\":\"a backup or restore is running\",\"job_id\":\"j_%05lld\"}",
             id);
    return app_json(res, 409, buf);
}

static int bk_restore_pending(ok_response *res)
{
    char buf[400];
    pthread_mutex_lock(&bk.mu);
    snprintf(buf, sizeof buf,
             "{\"error\":\"restore_pending\",\"message\":\"the restore of %s was interrupted; restart OkPhotos so that it is completed or undone\","
             "\"snapshot\":\"%s\"}",
             bk.pend_snapshot, bk.pend_snapshot);
    pthread_mutex_unlock(&bk.mu);
    return app_json(res, 409, buf);
}

/* Writes while a restore journal waits for the next start: 503 unavailable. */
static int bk_writes_frozen(ok_response *res)
{
    return app_error(res, 503, "unavailable", "a restore was interrupted; restart OkPhotos so that it is completed or undone");
}

static int bk_root_offline(ok_response *res)
{
    return app_json(res, 503,
                    "{\"error\":\"root_offline\",\"message\":\"the backup root is missing\",\"root\":\"backup\"}");
}

/* Reserves the module for bj and submits its job (bj is the job's, or freed): the job id, 0 when
 * a backup or restore is reserved or runs, -1 when the job could not be started. */
static long long bk_start(app *a, bk_job *bj)
{
    pthread_mutex_lock(&bk.mu);
    if (bk.busy) {
        pthread_mutex_unlock(&bk.mu);
        free(bj);
        return 0;
    }
    /* Once submitted, bj is the job's: a job that ends at once (an offline root) has freed it
     * before the submission returns. Nothing of bj is read after that. */
    int kind = bj->kind;
    bk.busy = kind;
    bk.job_id = 0;
    pthread_mutex_unlock(&bk.mu);
    long long id = a->jobs ? app_jobs_submit(a->jobs, kind == BK_BACKUP ? "backup" : "restore", bk_job_fn, bj, bk_job_destroy)
                           : -1;
    if (id <= 0) {
        /* (a refused submission destroys nothing: wire_jobs_submit's ownership rule) */
        bj->ran = 1;
        bk_release(bj);
        free(bj);
        return -1;
    }
    pthread_mutex_lock(&bk.mu);
    if (bk.busy == kind && bk.job_id == 0)
        bk.job_id = id;
    pthread_mutex_unlock(&bk.mu);
    return id;
}

static int bk_submit(app *a, ok_response *res, bk_job *bj)
{
    long long id = bk_start(a, bj);
    if (id == 0)
        return bk_job_running(res);
    if (id < 0)
        return app_error(res, 503, "unavailable", "the job could not be started");
    char buf[64];
    snprintf(buf, sizeof buf, "{\"job_id\":\"j_%05lld\"}", id); /* docs/API.md 2.3 */
    return app_json(res, 202, buf);
}

static int bk_get_settings(app *a, ok_response *res)
{
    bk_paths p;
    sqlite3 *m = jmem();
    if (!m || bk_paths_init(a, &p)) {
        sqlite3_close(m);
        return -1;
    }
    pthread_mutex_lock(&a->mu);
    char *cur = bk_settings_load(a->db, m, p.root);
    pthread_mutex_unlock(&a->mu);
    sqlite3_close(m);
    if (!cur)
        return -1;
    int rc = app_json(res, 200, cur);
    free(cur);
    return rc;
}

static int bk_put_settings(app *a, const ok_request *req, ok_response *res)
{
    char *body = NULL, param[96] = "";
    bk_paths p;
    if (app_body(req, &body, BK_MAX_BODY) != 0) {
        free(body);
        return app_error(res, 400, "invalid_json", "body is not one JSON object");
    }
    sqlite3 *m = jmem();
    if (!m || bk_paths_init(a, &p)) {
        sqlite3_close(m);
        free(body);
        return -1;
    }
    int rc;
    if (!body || !jis_object(m, body)) {
        rc = app_error(res, 400, "invalid_json", "body is not one JSON object");
    } else if (bk_check_keys(m, body, param, sizeof param)) {
        rc = bk_bad_request(res, param, "unknown key or invalid value");
    } else {
        pthread_mutex_lock(&a->mu);
        char *cur = bk_settings_load(a->db, m, p.root);
        char *merged = cur ? bk_merge(m, cur, body) : NULL;
        int valid = merged && bk_settings_valid(m, merged, param, sizeof param) == 0;
        int saved = valid && a->db && db_set_setting(a->db, "config", merged) == 0;
        pthread_mutex_unlock(&a->mu);
        if (!merged)
            rc = -1;
        else if (!valid)
            rc = bk_bad_request(res, param, "invalid value");
        else if (!saved)
            rc = a->db ? -1 : app_error(res, 409, "no_library", "no catalog yet");
        else {
            /* storageapi/settings.go: backup.Reload publishes `backup` when the backup settings
             * changed, then `settings` always (the `cache` event is storage's). */
            char *ob = NULL, *nb = NULL;
            db_text(m, "SELECT json_extract(?1, '$.backup')", cur, NULL, NULL, &ob);
            db_text(m, "SELECT json_extract(?1, '$.backup')", merged, NULL, NULL, &nb);
            if (!ob || !nb || strcmp(ob, nb) != 0)
                bk_publish(a);
            free(ob);
            free(nb);
            if (storage_publish_plan) storage_publish_plan(a); /* settings.go PlanChanged (auto_demote) */
            wire_ev_settings();
            if (storage_publish_cache) storage_publish_cache(a); /* settings.go publishCache (the caps) */
            rc = app_json(res, 200, merged);
        }
        free(cur);
        free(merged);
    }
    sqlite3_close(m);
    free(body);
    return rc;
}

static int bk_get_status(app *a, ok_response *res)
{
    bk_paths p;
    sqlite3 *m = jmem();
    if (!m || bk_paths_init(a, &p)) {
        sqlite3_close(m);
        return -1;
    }
    sb b = {0};
    int busy, failed;
    char code[40], msg[400], attempt[32];
    pthread_mutex_lock(&bk.mu);
    busy = bk.busy == BK_BACKUP;
    failed = bk.failed;
    snprintf(code, sizeof code, "%s", bk.err_code);
    snprintf(msg, sizeof msg, "%s", bk.err_msg);
    snprintf(attempt, sizeof attempt, "%s", bk.last_attempt);
    pthread_mutex_unlock(&bk.mu);
    /* With the scheduler (policy.c): its last attempt (Service.lastTry: the newest backups row at
     * start, then every run or skip) and its next due time, as okphotosd reports them. */
    time_t sched_last = 0, sched_next = 0;
    if (policy_backup_times && policy_backup_times(&sched_last, &sched_next)) {
        attempt[0] = 0;
        if (sched_last > 0)
            bk_ts(sched_last, attempt);
    }
    sb_s(&b, busy ? "{\"state\":\"running\"" : failed ? "{\"state\":\"failed\"" : "{\"state\":\"idle\"");
    if (failed && !busy) {
        sb_s(&b, ",\"error\":{\"error\":");
        sb_q(&b, code);
        sb_s(&b, ",\"message\":");
        sb_q(&b, msg);
        sb_s(&b, "}");
    } else {
        sb_s(&b, ",\"error\":null");
    }
    pthread_mutex_lock(&bk.mu);
    sb_s(&b, ",\"restore_pending\":");
    if (bk.pending) {
        sb_s(&b, "{\"snapshot\":");
        sb_q(&b, bk.pend_snapshot);
        sb_s(&b, ",\"at\":");
        sb_q(&b, bk.pend_at);
        sb_s(&b, ",\"staged_at\":");
        sb_q(&b, bk.pend_staged_at);
        sb_f(&b, ",\"assets\":%lld,\"restart_required\":true}", bk.pend_assets);
    } else {
        sb_s(&b, "null");
    }
    sb_s(&b, ",\"last_restore\":");
    if (bk.rs_state[0]) {
        sb_s(&b, "{\"state\":");
        sb_q(&b, bk.rs_state);
        sb_s(&b, ",\"snapshot\":");
        sb_q(&b, bk.rs_snapshot);
        sb_s(&b, ",\"at\":");
        sb_q(&b, bk.rs_at);
        sb_s(&b, ",\"message\":");
        sb_q(&b, bk.rs_msg);
        sb_s(&b, "}");
    } else {
        sb_s(&b, "null");
    }
    pthread_mutex_unlock(&bk.mu);
    sb_s(&b, ",\"root\":{\"role\":\"backup\",\"path\":");
    if (p.go) { /* the configured root (null when unset) and its live state */
        static const char *const st[] = {"unset", "online", "offline", "foreign"};
        sb_q(&b, p.rpath[0] ? p.rpath : NULL);
        sb_f(&b, ",\"state\":\"%s\"}", p.rstate >= 0 && p.rstate <= 3 ? st[p.rstate] : "offline");
    } else {
        sb_q(&b, p.broot);
        sb_f(&b, ",\"state\":\"%s\"}", bk_is_dir(p.broot) ? "online" : "offline");
    }

    pthread_mutex_lock(&a->mu);
    char *cur = bk_settings_load(a->db, m, p.root);
    char *sched = NULL, *ret = NULL;
    if (cur) {
        db_text(m, "SELECT json_extract(?1, '$.backup.schedule')", cur, NULL, NULL, &sched);
        db_text(m, "SELECT json_extract(?1, '$.backup.retention')", cur, NULL, NULL, &ret);
    }
    sb_s(&b, ",\"schedule\":");
    sb_s(&b, sched ? sched : "null");
    sb_s(&b, ",\"retention\":");
    sb_s(&b, ret ? ret : "null");
    free(cur);
    free(sched);
    free(ret);
    /* The reconcile a restore needs (app.h): its record, or null once a clean verify cleared it. */
    char *rec = NULL;
    if (a->db)
        db_text(a->db,
                "SELECT CASE WHEN json_valid(value) AND json_type(value) = 'object' THEN value"
                " ELSE json_object('invalid', json('true')) END FROM settings WHERE key = '" APP_RECONCILE_KEY "'",
                NULL, NULL, NULL, &rec);
    sb_s(&b, ",\"reconcile_needed\":");
    sb_s(&b, rec ? rec : "null");
    free(rec);
    const char *cols = "SELECT name, at, size, sha256, schema_version, asset_count, state FROM backups ";
    char sql[256];
    snprintf(sql, sizeof sql, "%sWHERE state = 'ok' ORDER BY at DESC, name DESC LIMIT 1", cols);
    sqlite3_stmt *st = a->db ? db_prep(a->db, sql, NULL, NULL, NULL) : NULL;
    char last[BK_NAME_LEN + 1] = "";
    sb_s(&b, ",\"last\":");
    if (st && sqlite3_step(st) == SQLITE_ROW) {
        snprintf(last, sizeof last, "%s", (const char *)sqlite3_column_text(st, 0));
        bk_snapshot_json(&b, st, 1);
    } else {
        sb_s(&b, "null");
    }
    sqlite3_finalize(st);
    sb_s(&b, ",\"last_attempt_at\":");
    sb_q(&b, attempt[0] ? attempt : NULL);
    sb_s(&b, ",\"next_at\":");
    char next[32] = "";
    if (sched_next > 0)
        bk_ts(sched_next, next);
    sb_q(&b, next[0] ? next : NULL);
    sb_s(&b, ",\"snapshots\":[");
    snprintf(sql, sizeof sql, "%sORDER BY at DESC, name DESC LIMIT %d", cols, BK_MAX_SNAPS);
    st = a->db ? db_prep(a->db, sql, NULL, NULL, NULL) : NULL;
    for (int i = 0; st && sqlite3_step(st) == SQLITE_ROW; i++) {
        if (i)
            sb_s(&b, ",");
        const char *nm = (const char *)sqlite3_column_text(st, 0);
        bk_snapshot_json(&b, st, nm && last[0] && strcmp(nm, last) == 0);
    }
    sqlite3_finalize(st);
    int have_db = a->db != NULL;
    pthread_mutex_unlock(&a->mu);
    sb_s(&b, "]}");
    sqlite3_close(m);
    int rc = b.bad ? -1 : have_db ? app_json(res, 200, b.p) : app_error(res, 409, "no_library", "no catalog yet");
    sb_free(&b);
    return rc;
}

/* ?root= may only name the configured backup root (no arbitrary paths over HTTP). */
static int bk_check_root_param(const char *v, const bk_paths *p)
{
    return v[0] == 0 || (p->broot[0] && strcmp(v, p->broot) == 0) || (p->go && p->rpath[0] && strcmp(v, p->rpath) == 0);
}

static int bk_get_snapshots(app *a, const ok_request *req, ok_response *res)
{
    bk_paths p;
    char root[PATH_MAX], val[8], fresh_lib[33] = "";
    if (bk_paths_init(a, &p))
        return -1;
    int fresh = p.go && app_go_no_library();
    int pr = ok_req_param(req, "root", root, sizeof root, NULL);
    if (pr == OK_PARAM_INVALID || pr == OK_PARAM_TOO_LONG || (!fresh && pr == OK_PARAM_OK && !bk_check_root_param(root, &p)))
        return bk_bad_request(res, "root", "only the configured backup root can be listed");
    int vr = ok_req_param(req, "validate", val, sizeof val, NULL);
    if (vr == OK_PARAM_INVALID || vr == OK_PARAM_TOO_LONG ||
        (vr == OK_PARAM_OK && strcmp(val, "0") && strcmp(val, "1") && strcmp(val, "true") && strcmp(val, "false")))
        return bk_bad_request(res, "validate", "validate must be 0 or 1");
    int validate = vr == OK_PARAM_OK && (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
    if (fresh) {
        /* A new install lists the backup root it is about to restore from (?root=): a marked
         * backup root of any library, read only. */
        if (pr != OK_PARAM_OK || !root[0])
            return app_error(res, 409, "no_library", "there is no library yet: name the backup root (?root=) to list it");
        bk_rsrc src;
        int status;
        const char *code;
        char fmsg[PATH_MAX];
        if (bk_fresh_root(a, root, &src, &status, &code, fmsg, sizeof fmsg))
            return bk_fresh_reply(res, status, code, fmsg);
        if (src.od) {
            od_client *c = src.c;
            src.c = NULL;
            snprintf(fresh_lib, sizeof fresh_lib, "%s", src.lib);
            bk_rsrc_close(&src);
            return bk_get_snapshots_od(a, &p, c, fresh_lib, root, validate, res);
        }
        snprintf(fresh_lib, sizeof fresh_lib, "%s", src.lib);
        snprintf(p.bcat, sizeof p.bcat, "%s", src.bcat);
        snprintf(p.broot, sizeof p.broot, "%.*s", (int)(strlen(src.bcat) - strlen("/catalog")), src.bcat);
        bk_rsrc_close(&src);
    } else if (p.go && p.okdisk && p.authorized && p.rstate == APP_ROOT_ONLINE) {
        return bk_get_snapshots_od(a, &p, NULL, NULL, NULL, validate, res);
    }
    if (!bk_is_dir(p.broot))
        return bk_root_offline(res);
    sqlite3 *m = jmem();
    if (!m)
        return -1;
    static bk_snap s[BK_MAX_SNAPS];
    static pthread_mutex_t list_mu = PTHREAD_MUTEX_INITIALIZER; /* s is shared */
    pthread_mutex_lock(&list_mu);
    bk_manifest mf;
    int have_mf = bk_read_manifest(&p, m, &mf) == 1;
    int n = bk_list_root(&p, s, BK_MAX_SNAPS);
    long long live_schema = 0;
    char *catlib = NULL;
    pthread_mutex_lock(&a->mu);
    if (a->db) {
        db_int(a->db, "PRAGMA user_version", &live_schema);
        db_text(a->db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, NULL, NULL, &catlib);
    }
    pthread_mutex_unlock(&a->mu);
    const char *lib = fresh_lib[0] ? fresh_lib : have_mf ? mf.library_id : (catlib && bk_valid_hex(catlib, 32) ? catlib : NULL);
    sb b = {0};
    sb_s(&b, "{\"root\":");
    sb_q(&b, fresh ? root : p.broot);
    sb_s(&b, ",\"library_id\":");
    sb_q(&b, lib);
    sb_s(&b, ",\"snapshots\":[");
    int first = 1, latest_done = 0;
    for (int i = 0; n > 0 && i < n; i++) {
        char rsha[65] = "", rstate[16] = "";
        long long rschema = -1, rassets = -1;
        pthread_mutex_lock(&a->mu);
        sqlite3_stmt *st = a->db ? db_prep(a->db,
                                           "SELECT sha256, schema_version, asset_count, state FROM backups WHERE name = ?1",
                                           s[i].name, NULL, NULL)
                                 : NULL;
        if (st && sqlite3_step(st) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(st, 0);
            snprintf(rsha, sizeof rsha, "%s", t ? t : "");
            rschema = sqlite3_column_int64(st, 1);
            rassets = sqlite3_column_int64(st, 2);
            t = (const char *)sqlite3_column_text(st, 3);
            snprintf(rstate, sizeof rstate, "%s", t ? t : "");
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&a->mu);
        int recorded = strcmp(rstate, "ok") == 0 || strcmp(rstate, "missing") == 0;
        int named = have_mf && strcmp(mf.snapshot, s[i].name) == 0;
        const char *sha = recorded && rsha[0] ? rsha : named ? mf.sha256 : NULL;
        long long schema = recorded ? rschema : named ? mf.schema : -1;
        long long assets = recorded ? rassets : named ? mf.assets : -1;
        int valid = -1;
        bk_err ve = {{0}, {0}};
        if (validate) {
            char tmpn[64], tmpp[PATH_MAX];
            bk_check c;
            snprintf(tmpn, sizeof tmpn, "validate-%ld-%d.db", (long)getpid(), i);
            if ((a->layout == APP_LAYOUT_GO ? bk_go_temp(a, p.temp, &ve) : bk_mkdir(p.temp, &ve)) == 0 &&
                bk_join(tmpp, p.temp, tmpn) == 0) {
                int r = bk_check_snapshot(p.bcat, s[i].name, sha, live_schema, have_mf ? mf.library_id : NULL,
                                          tmpp, &c, &ve, 0);
                unlink(tmpp);
                valid = r == 0;
                if (r == 0) {
                    schema = c.schema;
                    assets = c.assets;
                    snprintf(rsha, sizeof rsha, "%s", c.sha256);
                    sha = rsha;
                }
            } else {
                valid = 0;
            }
        }
        char at[32];
        bk_ts(s[i].t, at);
        if (!first)
            sb_s(&b, ",");
        first = 0;
        sb_s(&b, "{\"name\":");
        sb_q(&b, s[i].name);
        sb_s(&b, ",\"at\":");
        sb_q(&b, at);
        sb_f(&b, ",\"size\":%lld,\"sha256\":", s[i].size);
        sb_q(&b, sha);
        if (schema >= 0)
            sb_f(&b, ",\"schema\":%lld", schema);
        else
            sb_s(&b, ",\"schema\":null");
        if (assets >= 0)
            sb_f(&b, ",\"assets\":%lld", assets);
        else
            sb_s(&b, ",\"assets\":null");
        sb_f(&b, ",\"state\":\"%s\"", strcmp(rstate, "ok") == 0 ? "ok" : "unverified");
        int latest = validate ? (valid == 1 && !latest_done) : named;
        if (latest)
            latest_done = 1;
        sb_f(&b, ",\"latest\":%s", latest ? "true" : "false");
        if (validate) {
            sb_f(&b, ",\"valid\":%s", valid == 1 ? "true" : "false");
            if (valid != 1) {
                sb_s(&b, ",\"error\":{\"error\":");
                sb_q(&b, ve.code[0] ? ve.code : "snapshot_invalid");
                sb_s(&b, ",\"message\":");
                sb_q(&b, ve.msg);
                sb_s(&b, "}");
            }
        }
        sb_s(&b, "}");
    }
    /* Recorded in the catalog but not on the root. */
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = a->db ? db_prep(a->db,
                                       "SELECT name, at, size, sha256, schema_version, asset_count, 'missing' "
                                       "FROM backups WHERE state IN ('ok', 'missing') ORDER BY at DESC, name DESC",
                                       NULL, NULL, NULL)
                             : NULL;
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        const char *nm = (const char *)sqlite3_column_text(st, 0);
        if (!nm || bk_file_size(p.bcat, nm) >= 0)
            continue;
        if (!first)
            sb_s(&b, ",");
        first = 0;
        bk_snapshot_json(&b, st, 0);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_unlock(&list_mu);
    sb_s(&b, "]}");
    free(catlib);
    sqlite3_close(m);
    int rc = n < 0 || b.bad ? -1 : app_json(res, 200, b.p);
    sb_free(&b);
    return rc;
}

/* A Go library's restore naming a root path other than the configured backup root
 * (storageapi backupRootFor: backup.OpenRoot(path, library_id)): its marker decides the answer;
 * another backup root of this library is refused too (only the configured root is read). */
static int bk_go_other_root(app *a, ok_response *res, const char *path)
{
    char real[PATH_MAX], why[256], msg[PATH_MAX + 200];
    go_marker mk;
    if (path[0] != '/') {
        return app_error(res, 400, "bad_request",
                         strncmp(path, "okdisk://", 9) == 0 ? "only the configured backup root can be restored from"
                                                            : "root must be a clean absolute path or an okdisk://host/Share URI");
    }
    int r = go_inspect_local(path, a->library_id, "backup", real, &mk, why, sizeof why);
    sb b = {0};
    int status = 400;
    const char *code = "bad_request";
    switch (r) {
    case GO_INSPECT_NODIR:
        status = 404, code = "fs_not_found";
        snprintf(msg, sizeof msg, "the backup root %.4000s does not exist", path);
        break;
    case GO_INSPECT_MISSING:
        status = 409, code = "marker_missing";
        snprintf(msg, sizeof msg, "%.4000s has no OKPhotos marker", path);
        break;
    case GO_INSPECT_FOREIGN:
        status = 409, code = "root_foreign";
        if (strcmp(mk.role, "backup") != 0)
            snprintf(msg, sizeof msg, "%.4000s is a %s root, not a backup root", path, mk.role);
        else
            snprintf(msg, sizeof msg, "%.4000s belongs to library %s", path, mk.library_id);
        break;
    case GO_INSPECT_BAD:
        status = 503, code = "root_offline";
        snprintf(msg, sizeof msg, "the marker of %.4000s cannot be read: %s", path, why);
        break;
    default:
        snprintf(msg, sizeof msg, "%.4000s is a backup root of this library, but only the configured backup root can be "
                                  "restored from here (set it as the backup root first)", path);
        break;
    }
    sb_s(&b, "{\"error\":");
    sb_q(&b, code);
    sb_s(&b, ",\"message\":");
    sb_q(&b, msg);
    if (status == 400)
        sb_s(&b, ",\"param\":\"root\"");
    else if (status == 503)
        sb_s(&b, ",\"root\":\"backup\"");
    else if (status == 409)
        sb_s(&b, ",\"roles\":[\"backup\"]");
    sb_s(&b, "}");
    int rc = b.bad ? -1 : app_json(res, status, b.p);
    sb_free(&b);
    return rc;
}

static int bk_post_restore(app *a, const ok_request *req, ok_response *res)
{
    char *body = NULL, t[16], v[PATH_MAX], param[96];
    bk_paths p;
    if (app_body(req, &body, BK_MAX_BODY) != 0) {
        free(body);
        return app_error(res, 400, "invalid_json", "body is not one JSON object");
    }
    sqlite3 *m = jmem();
    if (!m || bk_paths_init(a, &p)) {
        sqlite3_close(m);
        free(body);
        return -1;
    }
    bk_job *bj = calloc(1, sizeof *bj);
    int rc = 1;
    if (!bj) {
        rc = -1;
        goto done;
    }
    bj->a = a;
    bj->kind = BK_RESTORE;
    bj->keep_settings = 1;
    if (!body || !jis_object(m, body)) {
        rc = app_error(res, 400, "invalid_json", "body is not one JSON object");
        goto done;
    }
    /* Only the documented members. */
    char *unknown = NULL;
    db_text(m, "SELECT key FROM json_each(?1) WHERE key NOT IN ('root', 'snapshot', 'replace', 'keep_settings') LIMIT 1",
            body, NULL, NULL, &unknown);
    if (unknown) {
        snprintf(param, sizeof param, "%s", unknown);
        free(unknown);
        rc = bk_bad_request(res, param, "unknown member");
        goto done;
    }
    jget(m, body, "$.root", t, sizeof t, v, sizeof v, NULL);
    int fresh = p.go && app_go_no_library();
    if (fresh) {
        /* A new install (no catalog): the request names the backup root, a marked backup root
         * of any library (backup.OpenRoot(path, "")); checked again by the job. */
        if (strcmp(t, "text") != 0 || !v[0]) {
            rc = bk_bad_request(res, "root", "there is no library yet: name the backup root to restore from");
            goto done;
        }
        bk_rsrc probe;
        int status;
        const char *code;
        char fmsg[PATH_MAX];
        if (bk_fresh_root(a, v, &probe, &status, &code, fmsg, sizeof fmsg)) {
            rc = bk_fresh_reply(res, status, code, fmsg);
            goto done;
        }
        bk_rsrc_close(&probe);
        bj->fresh = 1;
        snprintf(bj->from, sizeof bj->from, "%s", v);
    } else if (p.go && strcmp(t, "text") == 0 && !bk_check_root_param(v, &p)) {
        rc = bk_go_other_root(a, res, v);
        goto done;
    }
    if (!fresh && !(t[0] == 0 || strcmp(t, "null") == 0 || (strcmp(t, "text") == 0 && bk_check_root_param(v, &p)))) {
        rc = bk_bad_request(res, "root", "only the configured backup root can be restored from");
        goto done;
    }
    jget(m, body, "$.snapshot", t, sizeof t, v, sizeof v, NULL);
    if (strcmp(t, "text") == 0) {
        if (!bk_parse_name(v, NULL)) {
            /* storageapi postRestore: a name that is not a snapshot's is not on the root */
            rc = p.go ? app_error(res, 404, "snapshot_not_found", "no snapshot with that name")
                      : bk_bad_request(res, "snapshot", "not a snapshot name");
            goto done;
        }
        memcpy(bj->snapshot, v, BK_NAME_LEN + 1); /* length checked by bk_parse_name */
    } else if (!(t[0] == 0 || strcmp(t, "null") == 0)) {
        rc = bk_bad_request(res, "snapshot", "snapshot must be a name or null");
        goto done;
    }
    static const char *const bools[2] = {"replace", "keep_settings"};
    for (int i = 0; i < 2; i++) {
        char path[32];
        snprintf(path, sizeof path, "$.%s", bools[i]);
        jget(m, body, path, t, sizeof t, NULL, 0, NULL);
        if (t[0] && strcmp(t, "true") && strcmp(t, "false")) {
            rc = bk_bad_request(res, bools[i], "must be a boolean");
            goto done;
        }
        if (t[0])
            *(i ? &bj->keep_settings : &bj->replace) = strcmp(t, "true") == 0;
    }
    pthread_mutex_lock(&bk.mu);
    int busy = bk.busy, pending = bk.pending;
    pthread_mutex_unlock(&bk.mu);
    if (pending) {
        rc = bk_restore_pending(res);
        goto done;
    }
    if (busy) {
        rc = bk_job_running(res);
        goto done;
    }
    /* docs/API.md 9: also refused while a job that writes the library runs. */
    int active = app_jobs_active(a, app_writer_kinds);
    if (active < 0) {
        rc = app_error(res, 503, "unavailable", "cannot read the job runner; try again");
        goto done;
    }
    if (active > 0) {
        rc = app_error(res, 409, "job_running",
                       "an import, storage or backup job is running; restore when it has ended");
        goto done;
    }
    long long exists = fresh ? 0 : -1;
    pthread_mutex_lock(&a->mu);
    if (a->db)
        db_int(a->db,
               "SELECT (SELECT count(*) FROM assets) + (SELECT count(*) FROM settings WHERE key = 'library_id')",
               &exists);
    pthread_mutex_unlock(&a->mu);
    if (exists < 0) {
        rc = app_error(res, 503, "unavailable", "the catalog is not open");
        goto done;
    }
    if (exists > 0 && !bj->replace) {
        rc = app_error(res, 409, "library_exists", "a library exists; send \"replace\": true to replace its catalog");
        goto done;
    }
    /* storageapi postRestore: the root is online and holds the snapshot (ListRoot) before the
     * job starts. Local, or an okdisk:// root whose endpoint the operator authorized. */
    {
        bk_rsrc src;
        bk_err se = {{0}, {0}};
        static bk_snap lst[BK_MAX_SNAPS];
        static pthread_mutex_t lst_mu = PTHREAD_MUTEX_INITIALIZER; /* lst is shared */
        if (!fresh && !p.go && !bk_is_dir(p.broot)) {
            rc = bk_root_offline(res);
            goto done;
        }
        if (!p.go) { /* a native root: its one backup directory */
            memset(&src, 0, sizeof src);
            snprintf(src.bcat, sizeof src.bcat, "%s", p.bcat);
        } else if (bk_rsrc_open(a, bj, &p, &src, &se)) {
            rc = bk_root_offline(res);
            goto done;
        }
        pthread_mutex_lock(&lst_mu);
        int n = bk_rsrc_list(&src, lst, BK_MAX_SNAPS, &se), found = 0;
        for (int i = 0; i < n && !found; i++)
            found = !bj->snapshot[0] || strcmp(lst[i].name, bj->snapshot) == 0;
        pthread_mutex_unlock(&lst_mu);
        bk_rsrc_close(&src);
        if (n < 0) {
            rc = bk_root_offline(res);
            goto done;
        }
        if (!found) {
            rc = app_error(res, 404, "snapshot_not_found",
                           bj->snapshot[0] ? "no such snapshot on the backup root" : "no snapshot on the backup root");
            goto done;
        }
    }
    sqlite3_close(m);
    free(body);
    return bk_submit(a, res, bj);
done:
    free(bj);
    sqlite3_close(m);
    free(body);
    return rc;
}

/* ---- the scheduler's calls (policy.h) ------------------------------------------------------ */

long long backup_auto_start(app *a, char *why, size_t cap)
{
    bk_paths p;
    if (!a)
        return -1;
    if (a->layout == APP_LAYOUT_GO)
        bk_go_app = a; /* bk_settings_load reads config.json (retention) */
    if (backup_restore_pending(a) || backup_busy())
        return 0;
    if (bk_paths_init(a, &p)) {
        snprintf(why, cap, "cannot resolve the backup paths");
        return -1;
    }
    int online = p.go ? p.rstate == APP_ROOT_ONLINE && (p.broot[0] || (p.okdisk && p.authorized)) : bk_is_dir(p.broot);
    if (!online) {
        /* schedule.go trigger: no job, nothing staged; the status and event say why */
        snprintf(why, cap, "%s", p.go ? (p.why[0] ? p.why : "the backup root is offline") : "the backup root is missing");
        pthread_mutex_lock(&bk.mu);
        bk.failed = 1;
        snprintf(bk.err_code, sizeof bk.err_code, "root_offline");
        snprintf(bk.err_msg, sizeof bk.err_msg, "skipped: the backup root is not online: %.300s", why);
        pthread_mutex_unlock(&bk.mu);
        return -2;
    }
    bk_job *bj = calloc(1, sizeof *bj);
    if (!bj) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    bj->a = a;
    bj->kind = BK_BACKUP;
    long long id = bk_start(a, bj);
    if (id < 0)
        snprintf(why, cap, "the job could not be started");
    return id;
}

int backup_busy(void)
{
    pthread_mutex_lock(&bk.mu);
    int b = bk.busy != BK_IDLE;
    pthread_mutex_unlock(&bk.mu);
    return b;
}

void backup_publish(app *a) { bk_publish(a); }

/* app.h "Layouts": backups and restores of a served Go library (bk_paths_go, bk_run_restore_go). */
const int backup_go_layout = 1;

int backup_handle(app *a, const ok_request *req, ok_response *res)
{
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!a || !path || !method)
        return -1;
    int get = strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0;
    if (a->layout == APP_LAYOUT_GO) {
        bk_go_app = a;
        /* Shared previews of the previews root (pv_publish.c): served here for a Go library. */
        if (strncmp(path, "/api/storage/previews/", 22) == 0)
            return pv_handle(a, req, res);
        /* Settings are go_api.c's (config.json). A restore is installed live under okphotosd's
         * journal (bk_run_restore_go, bk_restore_go.h). */
        if (strcmp(path, "/api/settings") == 0)
            return 1;
    }
    if (strcmp(path, "/api/settings") == 0) {
        if (get)
            return bk_get_settings(a, res);
        if (strcmp(method, "PUT") == 0)
            return backup_restore_pending(a) ? bk_writes_frozen(res) : bk_put_settings(a, req, res);
    } else if (strcmp(path, "/api/backup") == 0) {
        if (get)
            return bk_get_status(a, res);
    } else if (strcmp(path, "/api/backup/run") == 0) {
        if (strcmp(method, "POST") == 0) {
            if (backup_restore_pending(a))
                return bk_writes_frozen(res);
            /* No body or {}: anything else is refused. */
            char *body = NULL, *k = NULL;
            int br = app_body(req, &body, BK_MAX_BODY), bad = 0;
            if (br == 0 && body && body[0]) {
                sqlite3 *m = jmem();
                bad = !m || !jis_object(m, body) ||
                      db_text(m, "SELECT key FROM json_each(?1) LIMIT 1", body, NULL, NULL, &k) || k != NULL;
                free(k);
                sqlite3_close(m);
            }
            free(body);
            if (bad)
                return app_error(res, 400, "invalid_json", "the body must be empty or {}");
            bk_paths p;
            if (bk_paths_init(a, &p))
                return -1;
            pthread_mutex_lock(&a->mu);
            int have = a->db != NULL;
            pthread_mutex_unlock(&a->mu);
            if (!have)
                return app_error(res, 409, "no_library", "no catalog yet");
            bk_job *bj = calloc(1, sizeof *bj);
            if (!bj)
                return -1;
            bj->a = a;
            bj->kind = BK_BACKUP;
            return bk_submit(a, res, bj);
        }
    } else if (strcmp(path, "/api/backup/snapshots") == 0) {
        if (get)
            return bk_get_snapshots(a, req, res);
    } else if (strcmp(path, "/api/backup/restore") == 0) {
        if (strcmp(method, "POST") == 0)
            return bk_post_restore(a, req, res);
    } else {
        return 1;
    }
    return app_error(res, 405, "method_not_allowed", "wrong method for the path");
}
