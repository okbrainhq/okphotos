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
#else
#define bk_crash_point(n) ((void)0)
#define bk_hold_point(n) ((void)0)
#define bk_drain_ms() BK_DRAIN_MS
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
} bk_paths;

static int bk_join(char *out, const char *a, const char *b)
{
    int n = snprintf(out, PATH_MAX, "%s/%s", a, b);
    return n > 0 && n < PATH_MAX ? 0 : -1;
}

static int bk_paths_init(const app *a, bk_paths *p)
{
    memset(p, 0, sizeof *p);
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
            SQLITE_OK ||
        sqlite3_busy_timeout(db, 5000) != SQLITE_OK || db_exec(db, "PRAGMA journal_mode=WAL") ||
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
    int rc = -2;
    char fmt[40], t[16];
    long long ver = 0;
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
    free(raw);
    if (rc != 1)
        memset(mf, 0, sizeof *mf);
    return rc;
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
 * integrity_check, schema == want_schema (when > 0), library_id == want_lib (when given).
 * Returns 0, -1 I/O error, -2 invalid (e->code snapshot_invalid). */
static int bk_check_snapshot(const char *dir, const char *name, const char *expect_sha, long long want_schema,
                             const char *want_lib, const char *staged, bk_check *c, bk_err *e)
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
    if (sqlite3_open_v2(staged, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: not an SQLite database", name);
    } else if (db_text(db, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: integrity_check: %s", name, ic ? ic : "failed");
    } else if (db_int(db, "PRAGMA user_version", &c->schema) || c->schema <= 0) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: no schema version", name);
    } else if (want_schema > 0 && c->schema != want_schema) {
        rc = -2, bk_fail(e, "snapshot_invalid", "%s: schema version %lld, this build uses %lld%s", name, c->schema,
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
         * moved on since (app.h "restore reconcile"): such a snapshot is never restored. */
        else if ((lw = app_live_work(db, NULL, why, sizeof why)) != 0)
            rc = -2, bk_fail(e, "snapshot_invalid", "%s: %s; restoring it would resume that work", name,
                             lw < 0 ? "its work in progress cannot be read" : why);
        /* A self-contained file for the rename into place: no WAL beside it. */
        else if (db_exec(db, "PRAGMA journal_mode=DELETE"))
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
static int bk_repair(app *a, const bk_paths *p, sqlite3 *m, bk_err *e)
{
    if (bk_exists(p->journal)) /* a staged restore: its copy stays until the next start */
        return bk_fail(e, "restore_pending", "a restore is staged; restart the daemon to install it");
    bk_clean_dir(p->snaps, BK_CLEAN_STAGING);
    bk_clean_dir(p->bcat, BK_CLEAN_ROOT);
    if (bk_locked_exec(a, "DELETE FROM backups WHERE state = 'local'", NULL, NULL))
        return bk_fail(e, "io_error", "clearing local backup rows");
    bk_manifest mf;
    int r = bk_read_manifest(p, m, &mf);
    if (r == -1)
        return bk_fail(e, "io_error", "reading %s/" BK_MANIFEST, p->bcat);
    if (r == -2 || (r == 1 && bk_file_size(p->bcat, mf.snapshot) != mf.size)) {
        char path[PATH_MAX];
        if (bk_join(path, p->bcat, BK_MANIFEST) || (unlink(path) && errno != ENOENT) || bk_fsync_dir(p->bcat))
            return bk_fail(e, "io_error", "removing a manifest that names no usable snapshot");
    }
    return 0;
}

static int bk_write_manifest(const bk_paths *p, const char *lib, const char *name, const char *sha, long long size,
                             long long schema, long long assets, bk_err *e)
{
    char now[32], buf[1024];
    bk_ts(time(NULL), now);
    int n = snprintf(buf, sizeof buf,
                     "{\n  \"format\": \"okphotos-backup\",\n  \"version\": 1,\n  \"library_id\": \"%s\",\n"
                     "  \"snapshot\": \"%s\",\n  \"sha256\": \"%s\",\n  \"size\": %lld,\n  \"schema_version\": %lld,\n"
                     "  \"asset_count\": %lld,\n  \"created_at\": \"%s\"\n}\n",
                     lib, name, sha, size, schema, assets, now);
    if (n <= 0 || (size_t)n >= sizeof buf)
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
    /* 2: the backup root (backup/ inside the root) must exist; nothing is staged otherwise. */
    if (!bk_is_dir(p.broot)) {
        bk_fail(e, "root_offline", "the backup root %s is missing", p.broot);
        goto out;
    }
    if (bk_mkdir(p.bcat, e) || bk_mkdir(p.snaps, e))
        goto out;
    bk_progress(j, 0, 5, "repairing");
    if (bk_repair(a, &p, m, e) || bk_library_id(a, lib, e))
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

    /* 3: SQLite online backup in steps; a->mu is released between steps. */
    bk_progress(j, 1, 5, "snapshot");
    sqlite3 *dst = NULL;
    if (sqlite3_open_v2(staged, &dst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
        sqlite3_close(dst);
        bk_fail(e, "io_error", "creating %s", staged);
        goto out;
    }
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
            bk_fail(e, "cancelled", "the backup was cancelled");
        else
            bk_fail(e, br == SQLITE_FULL ? "no_space" : "io_error", "SQLite backup: %s", sqlite3_errstr(br));
        goto out;
    }
    char *ic = NULL;
    int bad = db_text(dst, "PRAGMA integrity_check", NULL, NULL, NULL, &ic) || !ic || strcmp(ic, "ok") != 0 ||
              db_int(dst, "PRAGMA user_version", &schema) || schema <= 0 ||
              db_int(dst, "SELECT count(*) FROM assets", &assets) || db_exec(dst, "PRAGMA journal_mode=DELETE");
    free(ic);
    if (sqlite3_close(dst) != SQLITE_OK || bad) {
        bk_fail(e, "io_error", "the snapshot copy failed its integrity check");
        goto out;
    }
    bk_crash_point(10);

    /* gzip and SHA-256 in one pass; a local row records the staged snapshot. */
    bk_progress(j, 2, 5, "compress");
    if (bk_gzip(staged, gz, sha, &size, e))
        goto out;
    unlink(staged);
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
    sb_free(&pruned);
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
    bk_progress(j, 5, 5, "done");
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

/* A restore never swaps the catalog while the daemon uses it. The restore job only fetches and
 * checks the snapshot into state/snapshots/restore-<stamp>.db and writes the journal
 * state/snapshots/restore.json with phase "staged"; from then on backup_restore_pending is 1
 * and writes are refused, so nothing is written that the restore would silently discard. The
 * next start (backup_recover, root locked, catalog not open, no job runner, no listener)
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

/* The restore job: fetch and check a snapshot into state/snapshots, then stage it for the next
 * start (journal phase "staged"). a->db is only read; the catalog is never closed or moved. */
static int bk_run_restore(app *a, ok_job *j, const bk_job *bj, sb *res, bk_err *e)
{
    bk_paths p;
    sqlite3 *m = jmem();
    char staged_rel[64], staged[PATH_MAX], stamp[24];
    static bk_snap s[BK_MAX_SNAPS];
    bk_journal jn;
    bk_check c;
    int rc = -1, gated = 0;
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
    char *prev = a->db ? bk_settings_load(a->db, m, p.root) : NULL;
    if (a->db)
        db_int(a->db, "PRAGMA user_version", &live_schema);
    pthread_mutex_unlock(&a->mu);
    if (!prev || live_schema <= 0) {
        free(prev);
        bk_fail(e, "io_error", "reading the current catalog");
        goto out;
    }
    jn.prev_config = prev;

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
        int r = bk_check_snapshot(p.bcat, cands[i], expect, live_schema, a->library_id, staged, &c, &ce);
        if (r == 0) {
            chosen = cands[i];
        } else if (r == -1 || bj->snapshot[0]) {
            *e = ce;
            goto out;
        } else if (!e->code[0]) {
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

    /* 2: from here on nothing may write the library (its work would be discarded by the install,
     * or act on files the restored catalog does not know): the writer gate closes (new write
     * requests get 503 and writer jobs are not submitted), the write requests in progress end,
     * and then no writer job may be queued or running. Any failure below opens the gate again;
     * once staged it stays closed until the restart. */
    bk_hold_point(30);
    if (app_writes_quiesce(bk_drain_ms())) {
        bk_fail(e, "job_running", errno == ETIMEDOUT ? "write requests did not finish in time; try again"
                                                     : "another restore is being staged");
        goto out;
    }
    gated = 1;
    bk_hold_point(31);
    int active = app_jobs_active(a, app_writer_kinds);
    if (active != 0) {
        bk_fail(e, active < 0 ? "io_error" : "job_running",
                active < 0 ? "cannot read the job runner" : "an import, storage or backup job is queued or running; try again when it ends");
        goto out;
    }

    /* 3: the journal (phase staged). The staged file's own hash is what the start checks. */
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
    pthread_mutex_lock(&bk.mu);
    int already = bk.pending;
    pthread_mutex_unlock(&bk.mu);
    if (already || bk_exists(p.journal)) {
        bk_fail(e, "restore_pending", "a restore is already staged; restart the daemon to install it");
        goto out;
    }
    if (bk_write_journal(&p, &jn, e))
        goto out;
    pthread_mutex_lock(&bk.mu);
    bk.pending = 1;
    gated = 0; /* staged: the gate stays closed until the restart */
    snprintf(bk.pend_snapshot, sizeof bk.pend_snapshot, "%s", jn.snapshot);
    snprintf(bk.pend_at, sizeof bk.pend_at, "%s", jn.at);
    snprintf(bk.pend_staged_at, sizeof bk.pend_staged_at, "%s", jn.staged_at);
    bk.pend_assets = jn.assets;
    pthread_mutex_unlock(&bk.mu);
    staged[0] = 0; /* the staged copy stays for the next start */
    fprintf(stderr, "backup: restore of %s staged (%lld assets); restart the daemon to install it\n", jn.snapshot,
            jn.assets);
    bk_crash_point(19);

    /* The result fits ok/jobs.h's 255-byte progress message. */
    sb_s(res, "{\"snapshot\":{\"name\":");
    sb_q(res, jn.snapshot);
    sb_s(res, ",\"at\":");
    sb_q(res, jn.at);
    sb_f(res, ",\"assets\":%lld},\"library_id\":", jn.assets);
    sb_q(res, jn.library_id);
    sb_f(res, ",\"assets\":%lld,\"verify_job_id\":null,\"restart_required\":true}", jn.assets);
    bk_progress(j, 3, 3, "staged");
    rc = res->bad ? bk_fail(e, "internal_error", "out of memory") : 0;
out:
    if (staged[0])
        unlink(staged);
    if (gated) {
        app_writes_reopen(a); /* not staged: writes and writer jobs resume */
        fprintf(stderr, "backup: restore not staged (%s); writes resume\n", e->code[0] ? e->code : "failed");
    }
    free(jn.prev_config);
    sqlite3_close(m);
    return rc;
}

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
static int bk_install(const bk_paths *p, bk_journal *jn, const char *want_lib)
{
    char staged[PATH_MAX], replaced[PATH_MAX] = "", why[600] = "";
    bk_err e = {{0}, {0}};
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
        if (sqlite3_open_v2(p->cat, &old, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK)
            sqlite3_exec(old, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL);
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
    return 0;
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
        rc = jn.phase[0] ? bk_install(&p, &jn, bk_valid_hex(a->library_id, 32) ? a->library_id : NULL)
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
    bk_ts(time(NULL), now);
    if (bj->kind == BK_BACKUP) {
        pthread_mutex_lock(&bk.mu);
        snprintf(bk.last_attempt, sizeof bk.last_attempt, "%s", now);
        pthread_mutex_unlock(&bk.mu);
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
        char msg[480];
        snprintf(msg, sizeof msg, "%s: %s", e.code[0] ? e.code : "internal_error", e.msg);
        bk_progress(j, 0, 0, msg);
        fprintf(stderr, "backup: %s job failed: %s\n", bj->kind == BK_BACKUP ? "backup" : "restore", msg);
    } else {
        /* The final progress message is the result; ok/jobs.h keeps OK_JOBS_MAX_MESSAGE bytes,
         * so a longer one is summarised (still JSON, "truncated": true). */
        char *shortr = NULL;
        if (res.p && strlen(res.p) > OK_JOBS_MAX_MESSAGE) {
            sqlite3 *m = jmem();
            if (m)
                db_text(m,
                        "SELECT json_object('snapshot', json_object('name', json_extract(?1, '$.snapshot.name'),"
                        " 'assets', json_extract(?1, '$.snapshot.assets'), 'state', json_extract(?1, '$.snapshot.state')),"
                        " 'pruned', json_array_length(?1, '$.pruned'), 'truncated', json('true'))",
                        res.p, NULL, NULL, &shortr);
            sqlite3_close(m);
        }
        bk_progress(j, 1, 1, shortr ? shortr : res.p ? res.p : "done");
        free(shortr);
    }
    sb_free(&res);
    bk_release(bj);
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
    snprintf(buf, sizeof buf, "{\"error\":\"job_running\",\"message\":\"a backup or restore is running\",\"job_id\":\"j_%05lld\"}",
             bk.job_id);
    pthread_mutex_unlock(&bk.mu);
    return app_json(res, 409, buf);
}

static int bk_restore_pending(ok_response *res)
{
    char buf[400];
    pthread_mutex_lock(&bk.mu);
    snprintf(buf, sizeof buf,
             "{\"error\":\"restore_pending\",\"message\":\"the restore of %s is staged; restart the daemon to install it\","
             "\"snapshot\":\"%s\"}",
             bk.pend_snapshot, bk.pend_snapshot);
    pthread_mutex_unlock(&bk.mu);
    return app_json(res, 409, buf);
}

/* Writes while a restore is staged would be discarded by it: 503 unavailable. */
static int bk_writes_frozen(ok_response *res)
{
    return app_error(res, 503, "unavailable", "a restore is staged; restart the daemon to install it");
}

static int bk_root_offline(ok_response *res)
{
    return app_json(res, 503,
                    "{\"error\":\"root_offline\",\"message\":\"the backup root is missing\",\"root\":\"backup\"}");
}

static int bk_submit(app *a, ok_response *res, bk_job *bj)
{
    pthread_mutex_lock(&bk.mu);
    if (bk.busy) {
        pthread_mutex_unlock(&bk.mu);
        free(bj);
        return bk_job_running(res);
    }
    bk.busy = bj->kind;
    bk.job_id = 0;
    pthread_mutex_unlock(&bk.mu);
    long long id = a->jobs ? app_jobs_submit(a->jobs, bj->kind == BK_BACKUP ? "backup" : "restore", bk_job_fn, bj,
                                            bk_job_destroy)
                           : -1;
    if (id <= 0) {
        bj->ran = 1;
        bk_release(bj);
        free(bj);
        return app_error(res, 503, "unavailable", "the job could not be started");
    }
    pthread_mutex_lock(&bk.mu);
    if (bk.busy == bj->kind && bk.job_id == 0)
        bk.job_id = id;
    pthread_mutex_unlock(&bk.mu);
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
        else
            rc = app_json(res, 200, merged);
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
    sb_q(&b, p.broot);
    sb_f(&b, ",\"state\":\"%s\"}", bk_is_dir(p.broot) ? "online" : "offline");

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
    sb_s(&b, ",\"next_at\":null,\"snapshots\":[");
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
    return v[0] == 0 || strcmp(v, p->broot) == 0;
}

static int bk_get_snapshots(app *a, const ok_request *req, ok_response *res)
{
    bk_paths p;
    char root[PATH_MAX], val[8];
    if (bk_paths_init(a, &p))
        return -1;
    int pr = ok_req_param(req, "root", root, sizeof root, NULL);
    if (pr == OK_PARAM_INVALID || pr == OK_PARAM_TOO_LONG || (pr == OK_PARAM_OK && !bk_check_root_param(root, &p)))
        return bk_bad_request(res, "root", "only the configured backup root can be listed");
    int vr = ok_req_param(req, "validate", val, sizeof val, NULL);
    if (vr == OK_PARAM_INVALID || vr == OK_PARAM_TOO_LONG ||
        (vr == OK_PARAM_OK && strcmp(val, "0") && strcmp(val, "1") && strcmp(val, "true") && strcmp(val, "false")))
        return bk_bad_request(res, "validate", "validate must be 0 or 1");
    int validate = vr == OK_PARAM_OK && (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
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
    const char *lib = have_mf ? mf.library_id : (catlib && bk_valid_hex(catlib, 32) ? catlib : NULL);
    sb b = {0};
    sb_s(&b, "{\"root\":");
    sb_q(&b, p.broot);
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
            if (bk_mkdir(p.temp, &ve) == 0 && bk_join(tmpp, p.temp, tmpn) == 0) {
                int r = bk_check_snapshot(p.bcat, s[i].name, sha, live_schema, have_mf ? mf.library_id : NULL,
                                          tmpp, &c, &ve);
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
    if (!(t[0] == 0 || strcmp(t, "null") == 0 || (strcmp(t, "text") == 0 && bk_check_root_param(v, &p)))) {
        rc = bk_bad_request(res, "root", "only the configured backup root can be restored from");
        goto done;
    }
    jget(m, body, "$.snapshot", t, sizeof t, v, sizeof v, NULL);
    if (strcmp(t, "text") == 0) {
        if (!bk_parse_name(v, NULL)) {
            rc = bk_bad_request(res, "snapshot", "not a snapshot name");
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
    long long exists = -1;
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
    if (!bk_is_dir(p.broot)) {
        rc = bk_root_offline(res);
        goto done;
    }
    if (bj->snapshot[0] && bk_file_size(p.bcat, bj->snapshot) < 0) {
        rc = app_error(res, 404, "snapshot_not_found", "no such snapshot on the backup root");
        goto done;
    }
    if (!bj->snapshot[0]) {
        bk_snap one[1];
        if (bk_list_root(&p, one, 1) <= 0) {
            rc = app_error(res, 404, "snapshot_not_found", "no snapshot on the backup root");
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

int backup_handle(app *a, const ok_request *req, ok_response *res)
{
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!a || !path || !method)
        return -1;
    int get = strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0;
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
