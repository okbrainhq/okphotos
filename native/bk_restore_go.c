/* bk_restore_go.c - okphotosd's restore journal for a served Go library, and its start-up
 * recovery (bk_restore_go.h; internal/backup/restore.go writeJournal, readJournal, undoSwap,
 * finishInstall, applyConfig, Recover, cleanRestoreStaging). */
#define _DEFAULT_SOURCE 1

#include "bk_restore_go.h"

#include "app.h"
#include "go_config.h"
#include "st_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <sqlite3.h>

#define BKG_JOURNAL "restore.json"
#define BKG_PREFIX "restore-"
#define BKG_MAX_JOURNAL (256 * 1024)
#define BKG_NATIVE_FORMAT "okphotos-native-staged-restore"

#ifdef APP_TEST_HOOKS
/* Test builds only: BK_CRASH_AT=N ends the process at crash point N (a power cut). */
static void bkg_crash_point(int n)
{
    const char *s = getenv("BK_CRASH_AT");
    if (s && atoi(s) == n) _exit(77);
}
/* BK_FAIL_AT=N: step N of a live install fails without ending the process (45: completing the
 * restore, after config.json took the snapshot's settings). */
static int bkg_fail_point(int n)
{
    const char *s = getenv("BK_FAIL_AT");
    return s && atoi(s) == n;
}
#else
#define bkg_crash_point(n) ((void)0)
#define bkg_fail_point(n) 0
#endif

static int bkg_fail(char *err, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int bkg_fail(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
    return -1;
}

static int bkg_exists(const char *p)
{
    struct stat st;
    return lstat(p, &st) == 0;
}

static int bkg_fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static int bkg_join(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s/%s", a, b);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

void bkg_stamp(long long t, char out[24])
{
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    strftime(out, 24, "%Y%m%dT%H%M%SZ", &tm);
}

static void bkg_ts(time_t t, char out[32])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---- JSON as encoding/json writes it ------------------------------------------------------- */

typedef struct bkg_buf {
    char *p;
    size_t n, cap;
    int bad;
} bkg_buf;

static void bb_put(bkg_buf *b, const char *s, size_t n)
{
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) {
            b->bad = 1;
            return;
        }
        b->p = q, b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void bb_s(bkg_buf *b, const char *s) { bb_put(b, s, strlen(s)); }
static void bb_f(bkg_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bb_f(bkg_buf *b, const char *fmt, ...)
{
    char t[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof t) b->bad = 1;
    else bb_put(b, t, (size_t)n);
}

/* A UTF-8 sequence length at s (1-4), or 0 when it is not valid UTF-8 (overlong, surrogate,
 * beyond U+10FFFF), as Go's utf8.DecodeRuneInString accepts. *cp gets the code point. */
static int bkg_utf8(const unsigned char *s, unsigned *cp)
{
    unsigned c = s[0];
    if (c < 0x80) return *cp = c, 1;
    int n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (!n) return 0;
    unsigned v = c & (0xFF >> (n + 1));
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        v = (v << 6) | (s[i] & 0x3F);
    }
    if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    *cp = v;
    return n;
}

/* A string as json.Marshal writes it (HTML-safe: < > & as < > &, U+2028 and
 * U+2029 escaped). Control characters and invalid UTF-8 are refused (-1): such a path is never
 * written into a journal that okphotosd would read differently. */
static int bb_q(bkg_buf *b, const char *s)
{
    bb_put(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        unsigned cp;
        int n = bkg_utf8(p, &cp);
        if (!n || cp < 0x20 || cp == 0x7F) return -1;
        if (cp == '"') bb_s(b, "\\\"");
        else if (cp == '\\') bb_s(b, "\\\\");
        else if (cp == '<') bb_s(b, "\\u003c");
        else if (cp == '>') bb_s(b, "\\u003e");
        else if (cp == '&') bb_s(b, "\\u0026");
        else if (cp == 0x2028) bb_s(b, "\\u2028");
        else if (cp == 0x2029) bb_s(b, "\\u2029");
        else bb_put(b, (const char *)p, (size_t)n);
        p += n;
    }
    bb_put(b, "\"", 1);
    return 0;
}

static int bkg_write_file(const char *dir, const char *name, const char *data, size_t n, char *err, size_t errcap)
{
    char path[PATH_MAX], tmp[PATH_MAX];
    if (bkg_join(path, sizeof path, dir, name) || snprintf(tmp, sizeof tmp, "%s/.%s.tmp-XXXXXX", dir, name) >= (int)sizeof tmp)
        return bkg_fail(err, errcap, "%s: path too long", dir);
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return bkg_fail(err, errcap, "cannot write %s: %s", path, strerror(errno));
    int e = fchmod(fd, 0600) ? errno : 0;
    for (size_t off = 0; !e && off < n;) {
        ssize_t k = write(fd, data + off, n - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) e = k < 0 ? errno : EIO;
        else off += (size_t)k;
    }
    if (!e && fsync(fd) != 0) e = errno;
    if (close(fd) != 0 && !e) e = errno;
    if (!e && rename(tmp, path) != 0) e = errno;
    if (e) {
        unlink(tmp);
        return bkg_fail(err, errcap, "cannot write %s: %s", path, strerror(e));
    }
    if (bkg_fsync_dir(dir)) return bkg_fail(err, errcap, "cannot sync %s: %s", dir, strerror(errno));
    return 0;
}

int bkg_journal_write(const char *snapshots_dir, const bkg_journal *j, char *err, size_t errcap)
{
    bkg_buf b = {0};
    int bad = 0;
    bb_s(&b, "{\n  \"staged\": ");
    bad |= bb_q(&b, j->staged);
    bb_s(&b, ",\n  \"catalog\": ");
    bad |= bb_q(&b, j->catalog);
    bb_s(&b, ",\n  \"replaced\": ");
    bad |= bb_q(&b, j->replaced);
    bb_s(&b, ",\n  \"snapshot\": {\n    \"Name\": ");
    bad |= bb_q(&b, j->name);
    bb_s(&b, ",\n    \"At\": ");
    bad |= bb_q(&b, j->at);
    bb_s(&b, ",\n    \"Path\": ");
    bad |= bb_q(&b, j->path);
    bb_s(&b, ",\n    \"SHA256\": ");
    bad |= bb_q(&b, j->sha256);
    bb_f(&b, ",\n    \"Size\": %lld,\n    \"Schema\": %lld,\n    \"Assets\": %lld,\n    \"State\": ", j->size, j->schema,
         j->assets);
    bad |= bb_q(&b, j->state);
    bb_s(&b, "\n  },\n  \"library_id\": ");
    bad |= bb_q(&b, j->library_id);
    if (j->keep_settings) bb_s(&b, ",\n  \"keep_settings\": true");
    if (j->native) {
        bb_s(&b, ",\n  \"native\": {\n    \"format\": \"" BKG_NATIVE_FORMAT "\",\n    \"version\": 1,\n    \"staged_sha256\": ");
        bad |= bb_q(&b, j->staged_sha256);
        bb_f(&b, ",\n    \"staged_size\": %lld,\n    \"staged_at\": ", j->staged_size);
        bad |= bb_q(&b, j->staged_at);
        bb_s(&b, "\n  }");
    }
    bb_s(&b, "\n}\n");
    int rc;
    if (bad) rc = bkg_fail(err, errcap, "a journal path is not valid UTF-8 or has control characters");
    else if (b.bad) rc = bkg_fail(err, errcap, "out of memory");
    else rc = bkg_write_file(snapshots_dir, BKG_JOURNAL, b.p, b.n, err, errcap);
    free(b.p);
    return rc;
}

/* ---- reading it back (strictly) ------------------------------------------------------------ */

/* json_type and the value (text or integer) at path; type "" when absent. */
static int jv(sqlite3 *m, const char *json, const char *path, char *type, size_t tcap, char *text, size_t xcap, long long *iv)
{
    sqlite3_stmt *st = NULL;
    type[0] = 0;
    if (text && xcap) text[0] = 0;
    if (sqlite3_prepare_v2(m, "SELECT json_type(?1, ?2), json_extract(?1, ?2)", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    int rc = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        snprintf(type, tcap, "%s", t ? t : "");
        if (text && xcap && t && strcmp(t, "text") == 0) {
            const char *v = (const char *)sqlite3_column_text(st, 1);
            size_t n = v ? strlen(v) : 0;
            if (n < xcap) {
                memcpy(text, v ? v : "", n + 1);
                rc = 0;
            }
        } else {
            if (iv) *iv = sqlite3_column_int64(st, 1);
            rc = 0;
        }
    }
    sqlite3_finalize(st);
    return rc;
}

/* The object at path has exactly the keys of `keys` (each once), required ones present. */
static int keys_ok(sqlite3 *m, const char *json, const char *path, const char *const *keys, const int *required)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(m, "SELECT key FROM json_each(?1, ?2)", -1, &st, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    int seen[16] = {0}, ok = 1, n = 0;
    while (keys[n]) n++;
    while (ok && sqlite3_step(st) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(st, 0);
        int i = 0;
        while (i < n && (!k || strcmp(k, keys[i]) != 0)) i++;
        if (i == n || seen[i]++) ok = 0;
    }
    sqlite3_finalize(st);
    for (int i = 0; ok && i < n; i++)
        if (required[i] && !seen[i]) ok = 0;
    return ok;
}

static int is_hex(const char *s, size_t n)
{
    if (strlen(s) != n) return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

/* okphotos-YYYYmmddTHHMMSSZ.db.gz (backup.ParseSnapshotName) */
static int snap_name_ok(const char *n)
{
    if (strlen(n) != 9 + 16 + 6 || strncmp(n, "okphotos-", 9) != 0 || strcmp(n + 25, ".db.gz") != 0) return 0;
    for (int i = 9; i < 25; i++) {
        char c = n[i];
        if (i == 17 ? c != 'T' : i == 24 ? c != 'Z' : !(c >= '0' && c <= '9')) return 0;
    }
    return 1;
}

/* p is the directory dir_real plus one plain file name starting with prefix: base gets it. */
static int path_in(const char *p, const char *dir_real, const char *prefix, char base[NAME_MAX + 1])
{
    const char *sl = strrchr(p, '/');
    if (!sl || p[0] != '/') return 0;
    const char *b = sl + 1;
    if (!b[0] || strlen(b) > NAME_MAX || strncmp(b, prefix, strlen(prefix)) != 0 || strcmp(b, ".") == 0 || strcmp(b, "..") == 0)
        return 0;
    char dir[PATH_MAX], real[PATH_MAX];
    size_t dn = (size_t)(sl - p);
    if (dn == 0 || dn >= sizeof dir) return 0;
    memcpy(dir, p, dn);
    dir[dn] = 0;
    if (!realpath(dir, real) || strcmp(real, dir_real) != 0) return 0;
    snprintf(base, NAME_MAX + 1, "%s", b);
    return 1;
}

int bkg_journal_read(const go_layout *L, bkg_journal *j, char *err, size_t errcap)
{
    char path[PATH_MAX], snaps_real[PATH_MAX], cat_real[PATH_MAX], catdir[PATH_MAX], base[NAME_MAX + 1];
    memset(j, 0, sizeof *j);
    if (bkg_join(path, sizeof path, L->snapshots, BKG_JOURNAL)) return bkg_fail(err, errcap, "path too long");
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        return bkg_fail(err, errcap, "%s: %s", path, strerror(errno));
    }
    struct stat st;
    char *raw = NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > BKG_MAX_JOURNAL ||
        !(raw = malloc((size_t)st.st_size + 1))) {
        close(fd);
        return bkg_fail(err, errcap, "%s: not a regular file of a sensible size", path);
    }
    ssize_t got = 0;
    while (got < st.st_size) {
        ssize_t k = read(fd, raw + got, (size_t)(st.st_size - got));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += k;
    }
    close(fd);
    if (got != st.st_size) {
        free(raw);
        return bkg_fail(err, errcap, "%s: short read", path);
    }
    raw[got] = 0;
    snprintf(catdir, sizeof catdir, "%s", L->catalog);
    char *sl = strrchr(catdir, '/');
    if (sl) *sl = 0;
    if (!realpath(L->snapshots, snaps_real) || !realpath(catdir, cat_real)) {
        free(raw);
        return bkg_fail(err, errcap, "%s: STATE/snapshots or STATE/catalog cannot be resolved", path);
    }
    sqlite3 *m = NULL;
    if (sqlite3_open(":memory:", &m) != SQLITE_OK) {
        sqlite3_close(m);
        free(raw);
        return bkg_fail(err, errcap, "no in-memory SQLite");
    }
    static const char *const top[] = {"staged", "catalog", "replaced", "snapshot", "library_id", "keep_settings", "native", NULL};
    static const int top_req[] = {1, 1, 1, 1, 1, 0, 0};
    static const char *const row[] = {"Name", "At", "Path", "SHA256", "Size", "Schema", "Assets", "State", NULL};
    static const int row_req[] = {1, 1, 1, 1, 1, 1, 1, 1};
    static const char *const nat[] = {"format", "version", "staged_sha256", "staged_size", "staged_at", NULL};
    static const int nat_req[] = {1, 1, 1, 1, 1};
    char t[16], fmt[64], why[160] = "";
    long long ver = 0;
    int ok = sqlite3_libversion_number() > 0;
    sqlite3_stmt *vs = NULL;
    if (sqlite3_prepare_v2(m, "SELECT json_valid(?1) AND json_type(?1) = 'object'", -1, &vs, NULL) == SQLITE_OK) {
        sqlite3_bind_text(vs, 1, raw, -1, SQLITE_STATIC);
        ok = sqlite3_step(vs) == SQLITE_ROW && sqlite3_column_int(vs, 0) == 1;
    } else {
        ok = 0;
    }
    sqlite3_finalize(vs);
    if (!ok) snprintf(why, sizeof why, "not one JSON object");
#define NEED(cond, msg) \
    do { \
        if (ok && !(cond)) ok = 0, snprintf(why, sizeof why, "%.300s", msg); \
    } while (0)
    NEED(keys_ok(m, raw, "$", top, top_req), "unexpected, repeated or missing members");
    NEED(jv(m, raw, "$.staged", t, sizeof t, j->staged, sizeof j->staged, NULL) == 0 && strcmp(t, "text") == 0, "staged");
    NEED(jv(m, raw, "$.catalog", t, sizeof t, j->catalog, sizeof j->catalog, NULL) == 0 && strcmp(t, "text") == 0, "catalog");
    NEED(jv(m, raw, "$.replaced", t, sizeof t, j->replaced, sizeof j->replaced, NULL) == 0 && strcmp(t, "text") == 0, "replaced");
    NEED(jv(m, raw, "$.library_id", t, sizeof t, j->library_id, sizeof j->library_id, NULL) == 0 && strcmp(t, "text") == 0 &&
             is_hex(j->library_id, 32),
         "library_id");
    if (ok && jv(m, raw, "$.keep_settings", t, sizeof t, NULL, 0, NULL) == 0 && t[0]) {
        NEED(strcmp(t, "true") == 0 || strcmp(t, "false") == 0, "keep_settings");
        j->keep_settings = strcmp(t, "true") == 0;
    }
    NEED(jv(m, raw, "$.snapshot", t, sizeof t, NULL, 0, NULL) == 0 && strcmp(t, "object") == 0 &&
             keys_ok(m, raw, "$.snapshot", row, row_req),
         "snapshot");
    NEED(jv(m, raw, "$.snapshot.Name", t, sizeof t, j->name, sizeof j->name, NULL) == 0 && strcmp(t, "text") == 0 &&
             snap_name_ok(j->name),
         "snapshot.Name");
    NEED(jv(m, raw, "$.snapshot.At", t, sizeof t, j->at, sizeof j->at, NULL) == 0 && strcmp(t, "text") == 0, "snapshot.At");
    NEED(jv(m, raw, "$.snapshot.Path", t, sizeof t, j->path, sizeof j->path, NULL) == 0 && strcmp(t, "text") == 0,
         "snapshot.Path");
    NEED(jv(m, raw, "$.snapshot.SHA256", t, sizeof t, j->sha256, sizeof j->sha256, NULL) == 0 && strcmp(t, "text") == 0 &&
             (j->sha256[0] == 0 || is_hex(j->sha256, 64)),
         "snapshot.SHA256");
    NEED(jv(m, raw, "$.snapshot.Size", t, sizeof t, NULL, 0, &j->size) == 0 && strcmp(t, "integer") == 0, "snapshot.Size");
    NEED(jv(m, raw, "$.snapshot.Schema", t, sizeof t, NULL, 0, &j->schema) == 0 && strcmp(t, "integer") == 0,
         "snapshot.Schema");
    NEED(jv(m, raw, "$.snapshot.Assets", t, sizeof t, NULL, 0, &j->assets) == 0 && strcmp(t, "integer") == 0,
         "snapshot.Assets");
    NEED(jv(m, raw, "$.snapshot.State", t, sizeof t, j->state, sizeof j->state, NULL) == 0 && strcmp(t, "text") == 0,
         "snapshot.State");
    if (ok && jv(m, raw, "$.native", t, sizeof t, NULL, 0, NULL) == 0 && t[0]) {
        j->native = 1;
        NEED(strcmp(t, "object") == 0 && keys_ok(m, raw, "$.native", nat, nat_req), "native");
        NEED(jv(m, raw, "$.native.format", t, sizeof t, fmt, sizeof fmt, NULL) == 0 && strcmp(fmt, BKG_NATIVE_FORMAT) == 0 &&
                 jv(m, raw, "$.native.version", t, sizeof t, NULL, 0, &ver) == 0 && strcmp(t, "integer") == 0 && ver == 1,
             "native.format");
        NEED(jv(m, raw, "$.native.staged_sha256", t, sizeof t, j->staged_sha256, sizeof j->staged_sha256, NULL) == 0 &&
                 is_hex(j->staged_sha256, 64),
             "native.staged_sha256");
        NEED(jv(m, raw, "$.native.staged_size", t, sizeof t, NULL, 0, &j->staged_size) == 0 && strcmp(t, "integer") == 0 &&
                 j->staged_size > 0,
             "native.staged_size");
        NEED(jv(m, raw, "$.native.staged_at", t, sizeof t, j->staged_at, sizeof j->staged_at, NULL) == 0 &&
                 strcmp(t, "text") == 0,
             "native.staged_at");
    }
    /* The paths: the staged copy in STATE/snapshots (restore-*), the catalog itself, the
     * previous catalog beside it (okphotos.db.replaced-*, or "" on a new install). The
     * journal's own spellings are replaced by L's (the same files). */
    char sbase[NAME_MAX + 1];
    NEED(path_in(j->staged, snaps_real, BKG_PREFIX, sbase), "staged is not a restore-* file of STATE/snapshots");
    NEED(path_in(j->catalog, cat_real, "okphotos.db", base) && strcmp(base, "okphotos.db") == 0,
         "catalog is not STATE/catalog/okphotos.db");
    if (ok && j->replaced[0]) {
        NEED(path_in(j->replaced, cat_real, "okphotos.db.replaced-", base), "replaced is not STATE/catalog/okphotos.db.replaced-*");
        if (ok && bkg_join(j->replaced, sizeof j->replaced, cat_real, base)) ok = 0, snprintf(why, sizeof why, "path too long");
    }
    if (ok && (bkg_join(j->staged, sizeof j->staged, snaps_real, sbase) ||
               bkg_join(j->catalog, sizeof j->catalog, cat_real, "okphotos.db")))
        ok = 0, snprintf(why, sizeof why, "path too long");
#undef NEED
    sqlite3_close(m);
    free(raw);
    if (!ok)
        return bkg_fail(err, errcap,
                        "%s: okphotosd was interrupted during a restore and this journal is not one the native daemon "
                        "completes (%s); start okphotosd to complete or undo it first",
                        path, why);
    return 1;
}

void bkg_clean_staging(const char *snapshots_dir)
{
    DIR *d = opendir(snapshots_dir);
    if (!d) return;
    struct dirent *e;
    int dfd = dirfd(d), any = 0;
    while ((e = readdir(d)) != NULL) {
        struct stat st;
        if (strncmp(e->d_name, BKG_PREFIX, strlen(BKG_PREFIX)) != 0) continue;
        if (fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(st.st_mode) && unlinkat(dfd, e->d_name, 0) == 0)
            any = 1;
    }
    closedir(d);
    if (any) bkg_fsync_dir(snapshots_dir);
}

/* ---- the swap ------------------------------------------------------------------------------- */

static const char *const bkg_sfx[] = {"", "-wal", "-shm", "-journal"};

static void remove_db(const char *p)
{
    char q[PATH_MAX + 16];
    for (int i = 0; i < 4; i++) {
        snprintf(q, sizeof q, "%s%s", p, bkg_sfx[i]);
        unlink(q);
    }
}

static int has_companions(const char *p)
{
    char q[PATH_MAX + 16];
    for (int i = 1; i < 4; i++) {
        snprintf(q, sizeof q, "%s%s", p, bkg_sfx[i]);
        if (bkg_exists(q)) return 1;
    }
    return 0;
}

/* moveDB: the file and each side file present, refusing to overwrite; then fsync of the
 * destination directory. */
static int move_db(const char *from, const char *to, const char *dir)
{
    char f[PATH_MAX + 16], t[PATH_MAX + 16];
    for (int i = 0; i < 4; i++) {
        snprintf(f, sizeof f, "%s%s", from, bkg_sfx[i]);
        snprintf(t, sizeof t, "%s%s", to, bkg_sfx[i]);
        if (!bkg_exists(f)) continue;
        if (bkg_exists(t)) {
            errno = EEXIST;
            return -1;
        }
        if (rename(f, t) != 0) return -1;
    }
    return bkg_fsync_dir(dir);
}

/* undoSwap: the previous catalog back (or, on a new install, no catalog). */
static int undo_swap(const bkg_journal *j, const char *catdir, const char *snaps, char *err, size_t errcap)
{
    if (bkg_exists(j->staged)) {
        remove_db(j->staged);
        bkg_fsync_dir(snaps);
        if (j->replaced[0] && bkg_exists(j->replaced) && !bkg_exists(j->catalog) && move_db(j->replaced, j->catalog, catdir))
            return bkg_fail(err, errcap, "putting back %s: %s", j->replaced, strerror(errno));
        return 0;
    }
    if (!j->replaced[0]) {
        remove_db(j->catalog);
        return bkg_fsync_dir(catdir) ? bkg_fail(err, errcap, "syncing %s: %s", catdir, strerror(errno)) : 0;
    }
    if (!bkg_exists(j->replaced)) return bkg_fail(err, errcap, "the previous catalog %s is gone", j->replaced);
    remove_db(j->catalog);
    if (move_db(j->replaced, j->catalog, catdir)) return bkg_fail(err, errcap, "putting back %s: %s", j->replaced, strerror(errno));
    return 0;
}

static int sha_file(const char *path, char out[65], long long *size, struct stat *lst)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || (lst && (st.st_dev != lst->st_dev || st.st_ino != lst->st_ino))) {
        close(fd);
        errno = ESTALE;
        return -1;
    }
    st_sha256 c;
    st_sha256_init(&c);
    static __thread unsigned char buf[1 << 16];
    long long n = 0;
    for (;;) {
        ssize_t k = read(fd, buf, sizeof buf);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) {
            close(fd);
            return -1;
        }
        if (k == 0) break;
        st_sha256_update(&c, buf, (size_t)k);
        n += k;
    }
    close(fd);
    uint8_t d[32];
    st_sha256_final(&c, d);
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
    *size = n;
    return 0;
}

/* The catalog at path opened as go_catalog_open opens STATE's (WAL, quick_check, exactly the
 * shipped migrations, a valid library_id), or NULL with err. lib gets its library_id. */
static int bkg_count; /* the shipped migrations (backup_go_recover) */

static sqlite3 *open_strict(const go_layout *L, const char *path, const char *(*sha_of)(int), char lib[33], char *err,
                            size_t errcap)
{
    go_layout *t = malloc(sizeof *t);
    if (!t) {
        bkg_fail(err, errcap, "out of memory");
        return NULL;
    }
    *t = *L;
    snprintf(t->catalog, sizeof t->catalog, "%s", path);
    t->library_id[0] = 0;
    int schema = 0;
    sqlite3 *db = go_catalog_open(t, bkg_count, sha_of, &schema, err, errcap);
    if (db) memcpy(lib, t->library_id, 33);
    free(t);
    return db;
}

/* The checks of a staged copy before it is installed: 0 valid, -2 not (why), -1 unreadable. */
static int verify_staged(const go_layout *L, const bkg_journal *j, const char *(*sha_of)(int), char *why, size_t cap)
{
    struct stat st;
    if (lstat(j->staged, &st) != 0) {
        snprintf(why, cap, "%.300s: %.300s", j->staged, strerror(errno));
        return errno == ENOENT ? -2 : -1;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 077)) {
        snprintf(why, cap, "%.300s is not a private regular file of this user", j->staged);
        return -2;
    }
    if (has_companions(j->staged)) {
        snprintf(why, cap, "%.300s has -wal/-shm/-journal files beside it", j->staged);
        return -2;
    }
    char sha[65];
    long long size = 0;
    if (sha_file(j->staged, sha, &size, &st) != 0) {
        snprintf(why, cap, "reading %.300s: %.300s", j->staged, strerror(errno));
        return errno == ESTALE ? -2 : -1;
    }
    if (size != j->staged_size || strcmp(sha, j->staged_sha256) != 0) {
        snprintf(why, cap, "%.300s does not match what was staged (SHA-256 %.300s, %lld bytes; recorded %.300s, %lld bytes)", j->staged, sha,
                 size, j->staged_sha256, j->staged_size);
        return -2;
    }
    char lib[33] = "", e[600];
    sqlite3 *db = open_strict(L, j->staged, sha_of, lib, e, sizeof e);
    if (!db) {
        snprintf(why, cap, "%.300s", e);
        return -2;
    }
    int rc = 0;
    long long assets = -1;
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM assets", -1, &q, NULL) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
        assets = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    char lw[160];
    long long live;
    if (strcmp(lib, j->library_id) != 0) {
        rc = -2, snprintf(why, cap, "%.300s belongs to library %.300s, the journal names %.300s", j->staged, lib, j->library_id);
    } else if (assets != j->assets) {
        rc = -2, snprintf(why, cap, "%.300s has %lld assets, the journal records %lld", j->staged, assets, j->assets);
    } else if ((live = app_live_work(db, NULL, lw, sizeof lw)) != 0) {
        rc = -2, snprintf(why, cap, "%.300s records %.300s; installing it would resume that work", j->staged,
                          live < 0 ? "work in progress that cannot be read" : lw);
    }
    sqlite3_close(db); /* the last connection: its -wal and -shm go */
    if (rc == 0 && has_companions(j->staged)) {
        rc = -2;
        snprintf(why, cap, "%.300s keeps -wal/-shm files after a clean close", j->staged);
    }
    return rc;
}

/* The catalog in place, closed cleanly so that it stands alone (its WAL checkpointed into it and
 * removed): 0, -2 when it cannot be made so or is not the journal's library (why), -1 error. */
static int settle_current(const go_layout *L, const bkg_journal *j, const char *(*sha_of)(int), char *why, size_t cap)
{
    char lib[33] = "", e[600];
    sqlite3 *db = open_strict(L, j->catalog, sha_of, lib, e, sizeof e);
    if (!db) {
        snprintf(why, cap, "the current catalog: %.300s", e);
        return -2;
    }
    int rc = 0;
    if (strcmp(lib, j->library_id) != 0) {
        rc = -2, snprintf(why, cap, "the current catalog is library %.300s, the staged restore is of %.300s", lib, j->library_id);
    } else if (sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL) != SQLITE_OK) {
        rc = -1, snprintf(why, cap, "checkpointing the current catalog: %.300s", sqlite3_errmsg(db));
    }
    if (sqlite3_close(db) != SQLITE_OK && rc == 0) rc = -1, snprintf(why, cap, "closing the current catalog");
    if (rc == 0 && has_companions(j->catalog)) rc = -2, snprintf(why, cap, "the current catalog keeps -wal/-shm files");
    return rc;
}

/* ---- completing (finishInstall, applyConfig) ------------------------------------------------ */

static int exec1(sqlite3 *db, const char *sql, const char *const *p, int np, const long long *ip, int ni)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    for (int i = 0; i < np; i++) sqlite3_bind_text(st, i + 1, p[i], -1, SQLITE_STATIC);
    for (int i = 0; i < ni; i++) sqlite3_bind_int64(st, np + i + 1, ip[i]);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE || rc == SQLITE_ROW ? 0 : -1;
}

/* finishInstall: no `local` backups rows, the snapshot's row (ok), the reconcile flag
 * {"snapshot", "restored_at"} (ReconcileInfo); one transaction. */
static int finish_install(sqlite3 *db, const bkg_journal *j)
{
    char now[32], at[32], info[200];
    bkg_ts(time(NULL), now);
    /* backupRow.At is a time.Time: FormatTime writes it as TimeLayout (UTC seconds). */
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    const char *e = strptime(j->at, "%Y-%m-%dT%H:%M:%S", &tm);
    if (e && strcmp(e, "Z") == 0) strftime(at, sizeof at, "%Y-%m-%dT%H:%M:%SZ", &tm);
    else snprintf(at, sizeof at, "%s", j->at);
    snprintf(info, sizeof info, "{\"snapshot\":\"%s\",\"restored_at\":\"%s\"}", j->name, now);
    const char *row[] = {j->name, at, j->path, j->sha256, j->state, now, now};
    const long long nums[] = {j->size, j->schema, j->assets};
    const char *kv[] = {APP_RECONCILE_KEY, info};
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
    if (!rc) rc = exec1(db, "DELETE FROM backups WHERE state = 'local'", NULL, 0, NULL, 0);
    if (!rc)
        rc = exec1(db,
                   "INSERT INTO backups(name, at, path, sha256, size, schema_version, asset_count, state, created_at, updated_at)"
                   " VALUES(?1, ?2, ?3, ?4, ?8, ?9, ?10, ?5, ?6, ?7)"
                   " ON CONFLICT(name) DO UPDATE SET at = excluded.at, path = excluded.path, sha256 = excluded.sha256,"
                   " size = excluded.size, schema_version = excluded.schema_version, asset_count = excluded.asset_count,"
                   " state = excluded.state, updated_at = excluded.updated_at",
                   row, 7, nums, 3);
    if (!rc)
        rc = exec1(db, "INSERT INTO settings(key, value) VALUES(?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
                   kv, 2, NULL, 0);
    if (!rc && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) rc = -1;
    if (rc) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return rc;
}

typedef struct cfg_arg {
    const go_layout *L;
    char root[GO_ROLES][PATH_MAX]; /* root.<role> recorded in the restored catalog ("" none) */
    char *settings;                /* the restored catalog's "config" (NULL: keep the current) */
    int with_roots;
    int took_settings; /* out: the settings were replaced */
} cfg_arg;

/* applyConfig's edit: unset root paths from the snapshot; the snapshot's settings when they are
 * a complete valid settings object here (okphotosd fills missing members with its defaults;
 * such an object is left alone here, with a warning). */
static int cfg_edit(go_file *f, void *arg)
{
    cfg_arg *c = arg;
    c->took_settings = 0;
    if (c->with_roots)
        for (int r = 0; r < GO_ROLES; r++)
            if (!f->root_set[r] && c->root[r][0]) {
                f->root_set[r] = 1;
                snprintf(f->root[r], sizeof f->root[r], "%s", c->root[r]);
            }
    if (!c->settings) return 0;
    char *file = go_file_marshal(f), *cand = NULL, perr[600], param[96];
    sqlite3 *m = NULL;
    sqlite3_stmt *st = NULL;
    int ok = file && sqlite3_open(":memory:", &m) == SQLITE_OK &&
             sqlite3_prepare_v2(m, "SELECT CASE WHEN json_valid(?2) AND json_type(?2) = 'object' THEN json_set(?1, '$.settings', json(?2)) END",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, file, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, c->settings, -1, SQLITE_STATIC);
        const char *v = sqlite3_step(st) == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 0) : NULL;
        cand = v ? strdup(v) : NULL;
    }
    sqlite3_finalize(st);
    sqlite3_close(m);
    go_file *next = cand ? malloc(sizeof *next) : NULL;
    if (next && go_config_validate(c->L, cand, param, sizeof param, perr, sizeof perr) == 0 && go_file_parse(cand, next) == 0) {
        memcpy(&f->s, &next->s, sizeof f->s);
        c->took_settings = 1;
    } else {
        fprintf(stderr, "backup: restore: the settings recorded in the snapshot are not a complete valid settings object here; "
                        "kept the current ones\n");
    }
    free(next);
    free(cand);
    free(file);
    return 0;
}

static char *setting(sqlite3 *db, const char *key)
{
    sqlite3_stmt *st = NULL;
    char *v = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) v = strdup((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return v;
}

/* The completion of Recover with the catalog now in place: 1 (config.json written), -1. */
static int complete(const go_layout *L, go_store *live, const bkg_journal *j, const char *(*sha_of)(int), char *err,
                    size_t errcap)
{
    char lib[33] = "", e[600];
    sqlite3 *db = open_strict(L, j->catalog, sha_of, lib, e, sizeof e);
    if (!db)
        return bkg_fail(err, errcap, "completing the restore of %s: %s; start okphotosd to complete it", j->name, e);
    if (strcmp(lib, j->library_id) != 0) {
        sqlite3_close(db);
        return bkg_fail(err, errcap, "completing the restore of %s: the catalog in place is library %s, the journal names %s; "
                                     "refusing (start okphotosd to decide)", j->name, lib, j->library_id);
    }
    if (finish_install(db, j) != 0) {
        bkg_fail(err, errcap, "completing the restore of %s: %s", j->name, sqlite3_errmsg(db));
        sqlite3_close(db);
        return -1;
    }
    bkg_crash_point(44);
    cfg_arg *c = calloc(1, sizeof *c);
    /* The running daemon's own store when there is one (live install): config.json and what the
     * daemon holds of it change together. At start: a store of this call's own. */
    go_store *s = !c ? NULL : live ? live : go_store_open(L, NULL, 0, e, sizeof e);
    int rc = -1;
    if (!s) {
        bkg_fail(err, errcap, "completing the restore of %s: config.json: %s", j->name, c ? e : "out of memory");
        goto out;
    }
    c->L = L;
    c->with_roots = 1;
    /* syncCatalogConfig records working, picked and backup (never previews): only those come
     * from the snapshot. */
    static const int roles[3] = {GO_WORKING, GO_PICKED, GO_BACKUP};
    static const char *const keys[3] = {"root.working", "root.picked", "root.backup"};
    for (int k = 0; k < 3; k++) {
        char *v = setting(db, keys[k]);
        if (v) snprintf(c->root[roles[k]], sizeof c->root[roles[k]], "%s", v);
        free(v);
    }
    if (!j->keep_settings) c->settings = setting(db, "config");
    char param[96];
    int u = go_store_update(s, cfg_edit, c, db, NULL, param, sizeof param, e, sizeof e);
    if (u == 1) {
        /* applyConfig: root paths that are not valid here are left as they are (reported); the
         * snapshot's settings still go. */
        fprintf(stderr, "backup: restore: the root paths recorded in the snapshot are not valid here; set them in Settings: %s\n", e);
        c->with_roots = 0;
        u = c->settings ? go_store_update(s, cfg_edit, c, db, NULL, param, sizeof param, e, sizeof e) : 0;
        if (u == 1) u = 0;
    }
    if (u != 0) {
        bkg_fail(err, errcap, "completing the restore of %s: config.json: %s", j->name, e);
        goto out;
    }
    /* syncCatalogConfig (runRestore): the catalog copies of config.json as it is now. */
    if (go_store_sync_catalog_locked(s, db) != 0) {
        bkg_fail(err, errcap, "completing the restore of %s: copying config.json into the catalog: %s", j->name, sqlite3_errmsg(db));
        goto out;
    }
    bkg_crash_point(45);
    if (live && bkg_fail_point(45)) {
        bkg_fail(err, errcap, "completing the restore of %s: test failure after config.json was written", j->name);
        goto out;
    }
    rc = 1;
out:
    if (s != live) go_store_free(s);
    if (c) free(c->settings);
    free(c);
    if (sqlite3_close(db) != SQLITE_OK && rc == 1) rc = bkg_fail(err, errcap, "closing the restored catalog");
    return rc;
}

/* ---- start-up ----------------------------------------------------------------------------- */

/* okphotos.db.replaced-* names that are the catalog itself (a second hard link: an install of
 * this daemon interrupted between its link and its rename, then undone by okphotosd). They are
 * not a previous catalog and only mislead: removed (the catalog keeps its own name). */
static void drop_stray_links(const char *catalog)
{
    char dir[PATH_MAX];
    struct stat cs;
    snprintf(dir, sizeof dir, "%s", catalog);
    char *sl = strrchr(dir, '/');
    if (!sl || lstat(catalog, &cs) != 0 || !S_ISREG(cs.st_mode) || cs.st_nlink < 2) return;
    *sl = 0;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    int any = 0;
    while ((e = readdir(d)) != NULL) {
        struct stat st;
        if (strncmp(e->d_name, "okphotos.db.replaced-", 21) != 0) continue;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_dev == cs.st_dev &&
            st.st_ino == cs.st_ino && unlinkat(dirfd(d), e->d_name, 0) == 0) {
            fprintf(stderr, "backup: recover: removed %s/%s, a second name of the catalog itself\n", dir, e->d_name);
            any = 1;
        }
    }
    closedir(d);
    if (any) bkg_fsync_dir(dir);
}

static int end_journal(const go_layout *L, char *err, size_t errcap)
{
    char p[PATH_MAX];
    if (bkg_join(p, sizeof p, L->snapshots, BKG_JOURNAL)) return bkg_fail(err, errcap, "path too long");
    if (unlink(p) != 0 && errno != ENOENT) return bkg_fail(err, errcap, "removing %s: %s", p, strerror(errno));
    bkg_fsync_dir(L->snapshots);
    bkg_clean_staging(L->snapshots);
    return 0;
}

static const char *(*bkg_sha_of)(int); /* the shipped migrations' hashes (backup_go_recover) */

char *bkg_shipped_migrations(void)
{
    bkg_buf b = {0};
    if (!bkg_sha_of || bkg_count <= 0) return NULL;
    for (int v = 1; v <= bkg_count; v++) bb_f(&b, "%s%d:%s", v > 1 ? "," : "", v, bkg_sha_of(v));
    if (b.bad) {
        free(b.p);
        return NULL;
    }
    return b.p;
}

/* The journal handled as bk_restore_go.h says. live: the running daemon's store, during a live
 * install (the catalog closed by app_maint_catalog_close); NULL at start. *outcome: BKG_*; why:
 * what happened, for the job and GET /api/backup. */
static int recover(const go_layout *L, go_store *live, int is_live, int *outcome, char *why, size_t whycap, char *err,
                   size_t errcap)
{
    const char *(*sha_of)(int) = bkg_sha_of;
    struct stat st;
    char catdir[PATH_MAX];
    err[0] = 0;
    why[0] = 0;
    *outcome = BKG_NOTHING;
    if (lstat(L->snapshots, &st) != 0) {
        if (errno == ENOENT) return 0; /* okphotosd makes it with its first restore */
        return bkg_fail(err, errcap, "%s: %s", L->snapshots, strerror(errno));
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return bkg_fail(err, errcap, "%s is not a directory of this user; refusing", L->snapshots);
    bkg_journal *j = malloc(sizeof *j);
    if (!j) return bkg_fail(err, errcap, "out of memory");
    int r = bkg_journal_read(L, j, err, errcap);
    if (r <= 0) {
        if (r == 0) {
            bkg_clean_staging(L->snapshots);
            drop_stray_links(L->catalog);
        }
        free(j);
        return r;
    }
    snprintf(catdir, sizeof catdir, "%s", j->catalog);
    *strrchr(catdir, '/') = 0;
    int rc = -1;
    int have_staged = bkg_exists(j->staged), have_cat = bkg_exists(j->catalog);
    int have_repl = j->replaced[0] && bkg_exists(j->replaced);
    /* A restore on a new install (no catalog before, "replaced": "") is installed only by the
     * job that staged it; at start it is undone below, as okphotosd's Recover undoes it (no
     * library; the owner restores again). */
    int fresh = !j->replaced[0] && !have_cat;
    if (j->native && have_staged && (is_live || !fresh)) {
        /* Staged by this daemon: install it when it still checks out. */
        int v = verify_staged(L, j, sha_of, why, whycap);
        if (v == -1) {
            bkg_fail(err, errcap, "cannot check the staged restore of %s: %s; refusing to start", j->name, why);
            goto out;
        }
        /* The previous catalog is kept by a hard link (okphotos.db.replaced-*) and the staged copy
         * renamed over the catalog: the catalog file exists at every instant (go_select needs it),
         * and each state between is one Recover reads as okphotosd would (staged copy present:
         * undo; gone: complete). A link left by an earlier attempt is the same file. */
        int linked = 0;
        if (v == 0 && have_cat && have_repl) {
            struct stat sc, sr;
            linked = stat(j->catalog, &sc) == 0 && lstat(j->replaced, &sr) == 0 && S_ISREG(sr.st_mode) &&
                     sc.st_dev == sr.st_dev && sc.st_ino == sr.st_ino;
            if (!linked) {
                v = -2;
                snprintf(why, whycap, "the name for the previous catalog (%.300s) is taken", j->replaced);
            }
        }
        if (v == 0 && have_cat && !j->replaced[0]) {
            v = -2;
            snprintf(why, whycap, "the journal names no file for the previous catalog");
        }
        if (v == 0 && have_cat) {
            v = settle_current(L, j, sha_of, why, whycap);
            if (v == -1) {
                bkg_fail(err, errcap, "the staged restore of %s: %s; refusing to start", j->name, why);
                goto out;
            }
        }
        if (v == 0 && !have_cat && !have_repl && !(is_live && fresh)) {
            bkg_fail(err, errcap, "the staged restore of %s: neither the catalog nor %s exists; refusing to guess", j->name,
                     j->replaced[0] ? j->replaced : "a previous one");
            goto out;
        }
        if (v != 0) {
            if (linked && unlink(j->replaced) == 0) bkg_fsync_dir(catdir); /* our own link, not a catalog of its own */
            if (undo_swap(j, catdir, L->snapshots, err, errcap) != 0 || end_journal(L, err, errcap) != 0) goto out;
            fprintf(stderr, "backup: recover: the staged restore of %s was NOT installed: %s; the current catalog stays\n",
                    j->name, why);
            backup_note_restore("rejected", j->name, why);
            *outcome = BKG_REJECTED;
            rc = 0;
            goto out;
        }
        if (have_cat) {
            if (!linked && (link(j->catalog, j->replaced) != 0 || bkg_fsync_dir(catdir) != 0)) {
                bkg_fail(err, errcap, "keeping %s as %s: %s", j->catalog, j->replaced, strerror(errno));
                goto out; /* the journal stays: the next start decides again */
            }
            bkg_crash_point(42);
            if (rename(j->staged, j->catalog) != 0 || bkg_fsync_dir(catdir) != 0 || bkg_fsync_dir(L->snapshots) != 0) {
                bkg_fail(err, errcap, "installing %s: %s", j->catalog, strerror(errno));
                goto out;
            }
        } else if (move_db(j->staged, j->catalog, catdir) != 0 || bkg_fsync_dir(L->snapshots) != 0) {
            /* the catalog was moved aside by an earlier swap (not this daemon's way): finish it */
            bkg_fail(err, errcap, "installing %s: %s", j->catalog, strerror(errno));
            goto out;
        }
        bkg_crash_point(43);
        have_staged = 0, have_cat = 1;
    } else if (j->native && !have_staged && have_cat && !have_repl && j->replaced[0]) {
        /* Staged by this daemon, the copy gone before the swap began (the hard link for the
         * previous catalog is made before the rename): the restore did not happen (never
         * "complete" it on the catalog it was to replace). Not so on a new install ("replaced":
         * ""): there the catalog in place can only be the staged copy, moved in - completed
         * below, as okphotosd's Recover completes it. */
        if (end_journal(L, err, errcap) != 0) goto out;
        snprintf(why, whycap, "the staged copy %.300s is gone; the current catalog stays", j->staged);
        fprintf(stderr, "backup: recover: the staged restore of %s was NOT installed: %s\n", j->name, why);
        backup_note_restore("failed", j->name, why);
        *outcome = BKG_UNDONE;
        rc = 0;
        goto out;
    }
    if (have_staged || !have_cat) {
        /* Recover: the swap did not get to the rename of the staged copy. */
        if (undo_swap(j, catdir, L->snapshots, err, errcap) != 0 || end_journal(L, err, errcap) != 0) goto out;
        fprintf(stderr, "backup: recover: an interrupted restore of %s was undone; the previous catalog is back\n", j->name);
        snprintf(why, whycap, "an interrupted restore was undone; the previous catalog is back");
        backup_note_restore("failed", j->name, why);
        *outcome = BKG_UNDONE;
        rc = 0;
        goto out;
    }
    rc = complete(L, live, j, sha_of, err, errcap);
    if (rc < 0) goto out;
    /* A live install keeps the journal until the daemon serves the restored catalog
     * (backup_go_install_commit): a crash before that is completed again by the next start, and
     * a catalog that does not open is undone with the journal still saying what there is. */
    if (!is_live && end_journal(L, err, errcap) != 0) {
        rc = -1;
        goto out;
    }
    char msg[PATH_MAX + 80];
    snprintf(msg, sizeof msg, "installed; the previous catalog is kept as %s", j->replaced[0] ? j->replaced : "(none)");
    fprintf(stderr, "backup: recover: the restore of %s was installed (%lld assets); %s\n", j->name, j->assets, msg);
    backup_note_restore("installed", j->name, msg);
    snprintf(why, whycap, "%s", msg);
    *outcome = BKG_INSTALLED;
out:
    free(j);
    return rc;
}

int backup_go_recover(const go_layout *L, int count, const char *(*sha_of)(int), char *err, size_t errcap)
{
    char why[800];
    int outcome = BKG_NOTHING;
    bkg_count = count;
    bkg_sha_of = sha_of;
    return recover(L, NULL, 0, &outcome, why, sizeof why, err, errcap);
}

/* ---- the live install: what comes back when it cannot be finished ------------------------- */

/* config.json as the running daemon held it when the live install began (one maintenance at a
 * time, app.h): what complete() may change, kept to be put back. */
static go_file *bkg_before;

static int cfg_put(go_file *f, void *arg)
{
    memcpy(f, arg, sizeof *f);
    return 0;
}

/* config.json and the daemon's copy of it as they were before the install. 0, or -1 with err. */
static int config_back(go_store *live, char *err, size_t errcap)
{
    if (!live || !bkg_before) return 0;
    go_file *now = malloc(sizeof *now);
    if (!now) return bkg_fail(err, errcap, "out of memory");
    go_store_get(live, now);
    char *a = go_file_marshal(now), *b = go_file_marshal(bkg_before);
    int same = a && b && strcmp(a, b) == 0;
    free(a);
    free(b);
    free(now);
    if (same) return 0;
    char param[96] = "", e[600] = "";
    if (go_store_update(live, cfg_put, bkg_before, NULL, NULL, param, sizeof param, e, sizeof e) != 0)
        return bkg_fail(err, errcap, "putting config.json back as it was before the restore: %s", e[0] ? e : "refused");
    fprintf(stderr, "backup: restore: config.json is again what it was before the restore\n");
    return 0;
}

/* The catalog a live install put in place goes and the previous one takes its name again in one
 * rename (there is a catalog file at every instant); on a new install there was none, so there
 * is none again. The side files beside the catalog are the installed file's own and go first. */
static int put_back(const bkg_journal *j, const char *catdir, char *err, size_t errcap)
{
    char q[PATH_MAX + 16];
    for (int i = 1; i < 4; i++) {
        snprintf(q, sizeof q, "%s%s", j->catalog, bkg_sfx[i]);
        if (unlink(q) != 0 && errno != ENOENT) return bkg_fail(err, errcap, "removing %s: %s", q, strerror(errno));
    }
    if (!j->replaced[0]) {
        if (unlink(j->catalog) != 0 && errno != ENOENT) return bkg_fail(err, errcap, "removing %s: %s", j->catalog, strerror(errno));
    } else {
        struct stat sr, sc;
        if (lstat(j->replaced, &sr) != 0 || !S_ISREG(sr.st_mode))
            return bkg_fail(err, errcap, "the previous catalog %s is gone", j->replaced);
        if (stat(j->catalog, &sc) == 0 && sc.st_dev == sr.st_dev && sc.st_ino == sr.st_ino) {
            /* a second name of the catalog in place: nothing was installed over it */
            if (unlink(j->replaced) != 0) return bkg_fail(err, errcap, "removing %s: %s", j->replaced, strerror(errno));
        } else if (rename(j->replaced, j->catalog) != 0) {
            return bkg_fail(err, errcap, "putting back %s: %s", j->replaced, strerror(errno));
        }
    }
    return bkg_fsync_dir(catdir) ? bkg_fail(err, errcap, "syncing %s: %s", catdir, strerror(errno)) : 0;
}

/* A live install that could not be made certain, or whose catalog the daemon cannot open: the
 * previous catalog back in place, as okphotosd's Restore rolls back when the restored catalog
 * does not open or cannot be completed. The journal says which files there are:
 *   the staged copy still there - nothing was installed: the copy goes (a hard link made for the
 *     previous catalog is dropped), then the journal;
 *   gone, the catalog in place - installed: the journal goes FIRST (a kill right after it leaves
 *     an installed restore with the previous catalog kept as replaced-*, a state every start
 *     serves; never a journal over the previous catalog, which okphotosd's Recover would
 *     "complete"), then the previous catalog takes the name back in one rename (none on a new
 *     install: the installed file is removed);
 *   gone, no catalog (a swap of okphotosd's kind) - Recover's undo, then the journal.
 * 0 (journal and staging gone too), or -1: nothing certain, the journal stays. */
static int rollback_live(const go_layout *L, char *err, size_t errcap)
{
    bkg_journal *j = malloc(sizeof *j);
    char catdir[PATH_MAX];
    if (!j) return bkg_fail(err, errcap, "out of memory");
    int r = bkg_journal_read(L, j, err, errcap), rc = -1;
    if (r <= 0) {
        free(j);
        return r; /* no journal: nothing was begun (0); unreadable: -1 */
    }
    snprintf(catdir, sizeof catdir, "%s", j->catalog);
    *strrchr(catdir, '/') = 0;
    struct stat sc, sr;
    if (bkg_exists(j->staged)) {
        if (j->replaced[0] && stat(j->catalog, &sc) == 0 && lstat(j->replaced, &sr) == 0 && S_ISREG(sr.st_mode) &&
            sc.st_dev == sr.st_dev && sc.st_ino == sr.st_ino) {
            if (unlink(j->replaced) != 0) {
                bkg_fail(err, errcap, "removing %s: %s", j->replaced, strerror(errno));
                goto out;
            }
            bkg_fsync_dir(catdir);
        }
        if (undo_swap(j, catdir, L->snapshots, err, errcap) != 0 || end_journal(L, err, errcap) != 0) goto out;
    } else if (bkg_exists(j->catalog)) {
        if (j->replaced[0] && !bkg_exists(j->replaced)) {
            bkg_fail(err, errcap, "the previous catalog %s is gone", j->replaced);
            goto out;
        }
        if (end_journal(L, err, errcap) != 0) goto out;
        bkg_crash_point(47);
        if (put_back(j, catdir, err, errcap) != 0) goto out;
    } else if (undo_swap(j, catdir, L->snapshots, err, errcap) != 0 || end_journal(L, err, errcap) != 0) {
        goto out;
    }
    rc = 0;
out:
    free(j);
    return rc;
}

int backup_go_install_live(const go_layout *L, go_store *live, int *outcome, char *why, size_t whycap, char *err, size_t errcap)
{
    *outcome = BKG_NOTHING;
    if (!bkg_sha_of || bkg_count <= 0) return bkg_fail(err, errcap, "the shipped schema is not known to the restore");
    if (!live) return bkg_fail(err, errcap, "a live install needs the daemon's config store");
    free(bkg_before);
    bkg_before = malloc(sizeof *bkg_before);
    int rc = -1;
    if (!bkg_before) {
        bkg_fail(err, errcap, "out of memory");
    } else {
        go_store_get(live, bkg_before);
        rc = recover(L, live, 1, outcome, why, whycap, err, errcap);
    }
    if (rc >= 0) {
        if (*outcome != BKG_INSTALLED) { /* refused or undone before anything of config.json changed */
            free(bkg_before);
            bkg_before = NULL;
        }
        return 0;
    }
    /* Not certain: the settings first (a kill in between leaves the journal, which the next start
     * completes with the snapshot's settings again), then the previous catalog; never a
     * half-installed catalog served, never the previous catalog under the snapshot's settings. */
    char rerr[600] = "";
    fprintf(stderr, "backup: restore: the install could not be completed: %s; putting the previous catalog and settings back\n", err);
    if (config_back(live, rerr, sizeof rerr) != 0 || rollback_live(L, rerr, sizeof rerr) != 0) {
        char first[600];
        snprintf(first, sizeof first, "%s", err);
        return bkg_fail(err, errcap, "%.500s; and the previous catalog could not be put back: %.300s", first, rerr);
    }
    free(bkg_before);
    bkg_before = NULL;
    snprintf(why, whycap, "%s", err);
    backup_note_restore("failed", "", why);
    *outcome = BKG_UNDONE;
    fprintf(stderr, "backup: restore: the previous catalog is back in place\n");
    return 0;
}

int backup_go_install_commit(const go_layout *L, char *err, size_t errcap)
{
    free(bkg_before);
    bkg_before = NULL;
    return end_journal(L, err, errcap);
}

int backup_go_install_revert(const go_layout *L, go_store *live, char *err, size_t errcap)
{
    bkg_crash_point(46);
    if (config_back(live, err, errcap) != 0 || rollback_live(L, err, errcap) != 0) return -1;
    free(bkg_before);
    bkg_before = NULL;
    fprintf(stderr, "backup: restore: the installed catalog was taken out again; the previous catalog and settings are back\n");
    return 0;
}
