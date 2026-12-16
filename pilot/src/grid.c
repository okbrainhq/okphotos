/* grid: see grid.h and pilot/README.md. */
#define _DEFAULT_SOURCE /* syscall(2) for openat2 */
#include "grid.h"

#include <ok/ok.h>
#include <sqlite3.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define JSON_MIME "application/json"
#define JPEG_MIME "image/jpeg"
#define MAX_CONNS 64

/* ---- catalog connections --------------------------------------------------------------- */

enum { Q_BY_SHA, Q_PAGE_FIRST, Q_PAGE_AFTER, Q_CURSOR, Q_COUNT, Q_STATUS, Q_COUNT_ALL };

/* The summary columns (docs/API.md 4.1, the subset listed in pilot/README.md), in the order
 * put_asset reads them. Scope and order are the API defaults: trashed=0, stacks=collapse,
 * sort=captured_at:asc then id (3.3), served by the assets_sort_captured index. */
#define SUMMARY_COLS                                                                              \
    "a.id, a.sha256, a.kind, a.name, a.folder_id, a.size, a.captured_at, a.imported_at, a.model, " \
    "a.lens, a.iso, a.shutter, a.aperture, a.focal, a.width, a.height, a.orientation, a.rating, "  \
    "a.flag, a.label, a.damaged, a.edited, a.edit_rev, a.meta_rev, ifnull(a.stack_id, 0), "        \
    "a.stack_top, CASE WHEN a.stack_id IS NULL THEN 0 ELSE "                                       \
    "(SELECT count(*) FROM assets s WHERE s.stack_id = a.stack_id) END, "                          \
    "ifnull(a.embedded_width, 0), ifnull(a.embedded_height, 0), ifnull(a.develop_reason, ''), "    \
    "ifnull(a.trashed_at, '')"
#define SCOPE "a.trashed = 0 AND a.stack_top = 1"
#define ORDER " ORDER BY a.capture_day, a.captured_at, a.id LIMIT ?4"

static const char *const QUERIES[Q_COUNT_ALL] = {
    [Q_BY_SHA] = "SELECT kind, ifnull(develop_reason, ''), edit_rev, tier FROM assets WHERE sha256 = ?1",
    [Q_PAGE_FIRST] = "SELECT " SUMMARY_COLS " FROM assets a WHERE " SCOPE
                     ORDER,
    [Q_PAGE_AFTER] = "SELECT " SUMMARY_COLS " FROM assets a WHERE " SCOPE
                     " AND (a.capture_day, a.captured_at, a.id) > (?1, ?2, ?3)" ORDER,
    [Q_CURSOR] = "SELECT a.capture_day, a.captured_at FROM assets a WHERE a.id = ?1 AND " SCOPE,
    [Q_COUNT] = "SELECT count(*) FROM assets a WHERE " SCOPE,
    /* The counts of GET /api/status "library" (internal/server/libraryapi/library.go). */
    [Q_STATUS] = "SELECT (SELECT count(*) FROM assets), "
                 "(SELECT count(*) FROM assets WHERE trashed = 1), "
                 "(SELECT count(*) FROM assets WHERE tier = 'picked' AND trashed = 0), "
                 "(SELECT count(*) FROM assets WHERE copy_of IS NULL AND tier = ''), "
                 "(SELECT ifnull(sum(size), 0) FROM assets WHERE copy_of IS NULL AND tier = '')",
};

typedef struct conn {
    sqlite3 *db;
    sqlite3_stmt *st[Q_COUNT_ALL];
    unsigned used; /* bit i: st[i] stepped or bound since conn_get (conn_put resets only those) */
    int busy;
} conn;

struct grid {
    int root_fd, db_fd, thumbs_fd;
    char version[64], okcore[32], library_id[33], started_at[24];
    unsigned port;
    long pid;
    int schema;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned nconns;
    conn conns[MAX_CONNS];
};

static void conn_close(conn *c)
{
    for (int i = 0; i < Q_COUNT_ALL; i++) sqlite3_finalize(c->st[i]);
    sqlite3_close(c->db);
    memset(c, 0, sizeof *c);
}

static int conn_open(conn *c, int db_fd, char *err, size_t errcap)
{
    char uri[64];
    /* The validated descriptor, not the path again: the file checked is the file opened.
     * immutable=1: no locks, no journal, no WAL; the fixture never changes (README). */
    snprintf(uri, sizeof uri, "file:/proc/self/fd/%d?mode=ro&immutable=1", db_fd);
    memset(c, 0, sizeof *c);
    int rc = sqlite3_open_v2(uri, &c->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOMUTEX, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_exec(c->db, "PRAGMA query_only = ON", NULL, NULL, NULL);
    for (int i = 0; rc == SQLITE_OK && i < Q_COUNT_ALL; i++)
        rc = sqlite3_prepare_v3(c->db, QUERIES[i], -1, SQLITE_PREPARE_PERSISTENT, &c->st[i], NULL);
    if (rc != SQLITE_OK) {
        snprintf(err, errcap, "catalog: %s", c->db ? sqlite3_errmsg(c->db) : sqlite3_errstr(rc));
        conn_close(c);
        return -1;
    }
    return 0;
}

/* Statement q of c for this request; conn_put resets it. */
static sqlite3_stmt *conn_st(conn *c, int q)
{
    c->used |= 1u << q;
    return c->st[q];
}

static conn *conn_get(grid *g)
{
    pthread_mutex_lock(&g->mu);
    for (;;) {
        for (unsigned i = 0; i < g->nconns; i++) {
            if (!g->conns[i].busy) {
                g->conns[i].busy = 1;
                pthread_mutex_unlock(&g->mu);
                return &g->conns[i];
            }
        }
        pthread_cond_wait(&g->cv, &g->mu);
    }
}

static void conn_put(grid *g, conn *c)
{
    for (int i = 0; i < Q_COUNT_ALL; i++) {
        if (!(c->used & 1u << i)) continue;
        sqlite3_reset(c->st[i]);
        sqlite3_clear_bindings(c->st[i]);
    }
    c->used = 0;
    pthread_mutex_lock(&g->mu);
    c->busy = 0;
    pthread_cond_signal(&g->cv);
    pthread_mutex_unlock(&g->mu);
}

/* ---- opening a pilot root ---------------------------------------------------------------- */

static int fail(char *err, size_t errcap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errcap, fmt, ap);
    va_end(ap);
    return -1;
}

/* openat that refuses a symlink as the last component and anything of the wrong type. */
static int open_below(int dirfd, const char *name, int dir, int *out)
{
    int fd = openat(dirfd, name, (dir ? O_DIRECTORY : 0) | O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    struct stat st;
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || (dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode))) {
        close(fd);
        errno = dir ? ENOTDIR : EINVAL;
        return -1;
    }
    *out = fd;
    return 0;
}

/* Walk a relative path one component at a time with open_below (no symlinks anywhere). */
static int open_path(int dirfd, const char *rel, int dir, int *out)
{
    char part[256];
    int cur = dirfd;
    for (;;) {
        const char *slash = strchr(rel, '/');
        size_t n = slash ? (size_t)(slash - rel) : strlen(rel);
        int fd;
        if (n == 0 || n >= sizeof part) {
            errno = EINVAL;
            goto bad;
        }
        memcpy(part, rel, n);
        part[n] = 0;
        if (open_below(cur, part, slash ? 1 : dir, &fd) != 0) goto bad;
        if (cur != dirfd) close(cur);
        cur = fd;
        if (!slash) break;
        rel = slash + 1;
    }
    *out = cur;
    return 0;
bad:
    if (cur != dirfd) {
        int e = errno;
        close(cur);
        errno = e;
    }
    return -1;
}

static int check_marker(int root_fd, char *err, size_t errcap)
{
    char buf[sizeof GRID_MARKER_LINE + 1];
    size_t want = strlen(GRID_MARKER_LINE) + 1;
    int fd;
    if (open_below(root_fd, GRID_MARKER_NAME, 0, &fd) != 0)
        return fail(err, errcap, "not a pilot root: no regular file %s (%s); create one with "
                    "pilot/fixture/seed.sh", GRID_MARKER_NAME, strerror(errno));
    ssize_t n = pread(fd, buf, want, 0);
    close(fd);
    if (n != (ssize_t)want || memcmp(buf, GRID_MARKER_LINE "\n", want) != 0)
        return fail(err, errcap, "not a pilot root: %s does not start with \"%s\"", GRID_MARKER_NAME,
                    GRID_MARKER_LINE);
    return 0;
}

static int read_library(grid *g, char *err, size_t errcap)
{
    sqlite3 *db = g->conns[0].db;
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT (SELECT user_version FROM pragma_user_version), "
                                    "(SELECT value FROM settings WHERE key = 'library_id')", -1, &st, NULL);
    if (rc != SQLITE_OK || sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        return fail(err, errcap, "catalog: %s", sqlite3_errmsg(db));
    }
    g->schema = sqlite3_column_int(st, 0);
    const unsigned char *id = sqlite3_column_text(st, 1);
    size_t n = id ? strlen((const char *)id) : 0;
    int ok = n == 32 && strspn((const char *)id, "0123456789abcdef") == 32;
    if (ok) memcpy(g->library_id, id, 33);
    sqlite3_finalize(st);
    if (g->schema < GRID_MIN_SCHEMA) return fail(err, errcap, "catalog schema %d is older than %d", g->schema, GRID_MIN_SCHEMA);
    if (!ok) return fail(err, errcap, "catalog has no valid library_id setting");
    return 0;
}

grid *grid_open(const char *root, const grid_info *info, char *err, size_t errcap)
{
    grid *g = calloc(1, sizeof *g);
    int cat_fd = -1, cache_fd = -1;
    struct stat st;
    if (!g) {
        fail(err, errcap, "out of memory");
        return NULL;
    }
    g->root_fd = g->db_fd = g->thumbs_fd = -1;
    pthread_mutex_init(&g->mu, NULL);
    pthread_cond_init(&g->cv, NULL);
    snprintf(g->version, sizeof g->version, "%s", info && info->version ? info->version : "");
    snprintf(g->okcore, sizeof g->okcore, "%s", info && info->okcore ? info->okcore : "");
    g->port = info ? info->port : 0;
    unsigned want = info && info->conns ? info->conns : 4;
    g->pid = (long)getpid();
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(g->started_at, sizeof g->started_at, "%Y-%m-%dT%H:%M:%SZ", &tm);

    /* g->nconns counts only opened connections (grid_close walks them), so it stays 0 until
     * then and a refused count never reaches it. */
    if (want > MAX_CONNS) {
        fail(err, errcap, "too many connections (max %d)", MAX_CONNS);
        goto bad;
    }
    g->root_fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (g->root_fd < 0) {
        int e = errno;
        if (lstat(root, &st) == 0 && S_ISLNK(st.st_mode)) e = ELOOP;
        fail(err, errcap, "%s: %s", root, e == ELOOP ? "is a symbolic link (pass the real directory)" : strerror(e));
        goto bad;
    }
    if (check_marker(g->root_fd, err, errcap) != 0) goto bad;
    if (open_path(g->root_fd, "state/catalog", 1, &cat_fd) != 0) {
        fail(err, errcap, "state/catalog: %s", strerror(errno));
        goto bad;
    }
    if (open_below(cat_fd, "okphotos.db", 0, &g->db_fd) != 0) {
        fail(err, errcap, "state/catalog/okphotos.db: %s", strerror(errno));
        goto bad;
    }
    /* immutable=1 would ignore a WAL; a catalog with one is live, not a sealed fixture. */
    if (fstatat(cat_fd, "okphotos.db-wal", &st, AT_SYMLINK_NOFOLLOW) == 0) {
        fail(err, errcap, "state/catalog/okphotos.db-wal exists: the catalog is in use, not a sealed pilot root");
        goto bad;
    }
    if (open_path(g->root_fd, "cache", 1, &cache_fd) != 0 || open_below(cache_fd, "thumbs", 1, &g->thumbs_fd) != 0) {
        fail(err, errcap, "cache/thumbs: %s", strerror(errno));
        goto bad;
    }
    for (; g->nconns < want; g->nconns++)
        if (conn_open(&g->conns[g->nconns], g->db_fd, err, errcap) != 0) goto bad;
    if (read_library(g, err, errcap) != 0) goto bad;
    close(cat_fd);
    close(cache_fd);
    return g;
bad:
    if (cat_fd >= 0) close(cat_fd);
    if (cache_fd >= 0) close(cache_fd);
    grid_close(g);
    return NULL;
}

void grid_set_port(grid *g, unsigned port) { g->port = port; }

void grid_close(grid *g)
{
    if (!g) return;
    for (unsigned i = 0; i < g->nconns; i++) conn_close(&g->conns[i]);
    if (g->thumbs_fd >= 0) close(g->thumbs_fd);
    if (g->db_fd >= 0) close(g->db_fd);
    if (g->root_fd >= 0) close(g->root_fd);
    pthread_cond_destroy(&g->cv);
    pthread_mutex_destroy(&g->mu);
    free(g);
}

/* ---- JSON ---------------------------------------------------------------------------------- */

typedef struct jbuf {
    char *p;
    size_t len, cap;
    int err; /* 1: out of memory or over GRID_MAX_BODY, 2: invalid UTF-8 */
} jbuf;

static void jb_put(jbuf *b, const char *s, size_t n)
{
    if (b->err) return;
    if (b->len + n > GRID_MAX_BODY) {
        b->err = 1;
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) {
            b->err = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void jb_raw(jbuf *b, const char *s) { jb_put(b, s, strlen(s)); }

static void jb_fmt(jbuf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) b->err = 1;
    else jb_put(b, tmp, (size_t)n);
}

static void jb_str(jbuf *b, const char *s, size_t n)
{
    char small[256];
    size_t need = ok_json_escape(small, sizeof small, s, n);
    if (need == (size_t)-1) {
        if (!b->err) b->err = 2;
        return;
    }
    jb_put(b, "\"", 1);
    if (need < sizeof small) {
        jb_put(b, small, need);
    } else {
        char *big = malloc(need + 1);
        if (!big) {
            b->err = 1;
            return;
        }
        ok_json_escape(big, need + 1, s, n);
        jb_put(b, big, need);
        free(big);
    }
    jb_put(b, "\"", 1);
}

static void jb_cstr(jbuf *b, const char *s) { jb_str(b, s, strlen(s)); }

/* Shortest text that reads back as the same double (Go's encoding/json does the same). */
static void jb_double(jbuf *b, double v)
{
    char tmp[40];
    if (!isfinite(v)) v = 0;
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(tmp, sizeof tmp, "%.*g", prec, v);
        if (strtod(tmp, NULL) == v) break;
    }
    jb_raw(b, tmp);
}

static const char *col_text(sqlite3_stmt *st, int i, size_t *n)
{
    const char *s = (const char *)sqlite3_column_text(st, i);
    *n = s ? (size_t)sqlite3_column_bytes(st, i) : 0;
    return s ? s : "";
}

/* "key": "text", or "key": null when the text is empty (strOrNull in libraryapi/shapes.go). */
static void jb_kv_text(jbuf *b, const char *key, sqlite3_stmt *st, int i, int empty_is_null)
{
    size_t n;
    const char *s = col_text(st, i, &n);
    jb_fmt(b, ",\"%s\":", key);
    if (n == 0 && empty_is_null) jb_raw(b, "null");
    else jb_str(b, s, n);
}

static void hex32(char out[65], const void *blob)
{
    static const char HEX[] = "0123456789abcdef";
    const unsigned char *p = blob;
    for (int i = 0; i < 32; i++) {
        out[2 * i] = HEX[p[i] >> 4];
        out[2 * i + 1] = HEX[p[i] & 15];
    }
    out[64] = 0;
}

/* ---- replies ------------------------------------------------------------------------------- */

void grid_reply_free(grid_reply *r)
{
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->len = 0;
}

static int reply_json(grid_reply *out, int status, jbuf *b)
{
    if (b->err) {
        free(b->p);
        if (b->err == 2 || b->len) { /* a value we cannot encode, or the body cap */
            static const char E[] = "{\"error\":\"internal\",\"message\":\"the response could not be encoded\"}";
            char *p = malloc(sizeof E);
            if (!p) return -1;
            memcpy(p, E, sizeof E);
            *out = (grid_reply){.status = 500, .mime = JSON_MIME, .body = p, .len = sizeof E - 1};
            return 0;
        }
        return -1;
    }
    *out = (grid_reply){.status = status, .mime = JSON_MIME, .body = b->p, .len = b->len};
    return 0;
}

/* The error body of docs/API.md 1.5: {"error": code, "message": text} plus at most one extra
 * string member (`param`, or `root` with JSON null when extra_val is NULL). */
static int reply_error(grid_reply *out, int status, const char *code, const char *message,
                       const char *extra_key, const char *extra_val)
{
    jbuf b = {0};
    jb_raw(&b, "{\"error\":");
    jb_cstr(&b, code);
    jb_raw(&b, ",\"message\":");
    jb_cstr(&b, message);
    if (extra_key) {
        jb_fmt(&b, ",\"%s\":", extra_key);
        if (extra_val) jb_cstr(&b, extra_val);
        else jb_raw(&b, "null");
    }
    jb_raw(&b, "}");
    return reply_json(out, status, &b);
}

static int reply_db_error(grid_reply *out, conn *c)
{
    fprintf(stderr, "okphotos-grid: catalog: %s\n", sqlite3_errmsg(c->db));
    return reply_error(out, 500, "internal", "the catalog could not be read", NULL, NULL);
}

/* 404 not_found, naming the raw path when it is short, valid UTF-8 (as the Go router does). */
static int not_found(grid_reply *out, const char *path)
{
    char msg[256], esc[8];
    size_t n = strlen(path);
    if (n > 200 || ok_json_escape(esc, sizeof esc, path, n) == (size_t)-1) path = "?";
    snprintf(msg, sizeof msg, "no such path: %s", path);
    return reply_error(out, 404, "not_found", msg, NULL, NULL);
}

/* ---- query strings ------------------------------------------------------------------------ */

/* The first parameter whose (raw) name is not in allowed[], copied into name[cap]; 0 when every
 * name is allowed. Empty segments ("a=1&&b=2") are skipped, as Go's url.ParseQuery does. */
static int unknown_param(const char *query, const char *const *allowed, char *name, size_t cap)
{
    for (const char *p = query; *p;) {
        size_t seg = strcspn(p, "&");
        size_t klen = strcspn(p, "=&");
        if (klen > 0) {
            int ok = 0;
            for (const char *const *a = allowed; *a; a++)
                if (strlen(*a) == klen && memcmp(*a, p, klen) == 0) ok = 1;
            if (!ok) {
                size_t n = klen < cap - 1 ? klen : cap - 1;
                memcpy(name, p, n);
                name[n] = 0;
                return 1;
            }
        }
        p += seg;
        if (*p == '&') p++;
    }
    return 0;
}

static int reject_unknown(grid_reply *out, const char *query, const char *const *allowed)
{
    char name[65], esc[8], msg[96];
    if (!unknown_param(query, allowed, name, sizeof name)) return 0;
    /* A raw name that is not valid UTF-8 is reported without it. (The pilot accepts no filter
     * parameters: README "Supported".) */
    int valid = ok_json_escape(esc, sizeof esc, name, strlen(name)) != (size_t)-1;
    snprintf(msg, sizeof msg, "unknown query parameter \"%s\"", valid ? name : "?");
    return reply_error(out, 400, "bad_request", msg, valid ? "param" : NULL, valid ? name : NULL) == 0 ? 1 : -1;
}

/* Strict decimal: 1..maxdigits digits, no sign, no spaces; value into *v. */
static int parse_uint(const char *s, size_t maxdigits, long long max, long long *v)
{
    size_t n = strlen(s);
    long long x = 0;
    if (n == 0 || n > maxdigits || strspn(s, "0123456789") != n) return -1;
    for (size_t i = 0; i < n; i++) {
        if (x > (max - (s[i] - '0')) / 10) return -1;
        x = x * 10 + (s[i] - '0');
    }
    *v = x;
    return 0;
}

/* ---- GET /api/status ------------------------------------------------------------------------ */

static int serve_status(grid *g, const char *query, grid_reply *out)
{
    static const char *const NONE[] = {NULL};
    int r = reject_unknown(out, query, NONE);
    if (r) return r < 0 ? -1 : 0;
    conn *c = conn_get(g);
    sqlite3_stmt *st = conn_st(c, Q_STATUS);
    if (sqlite3_step(st) != SQLITE_ROW) {
        r = reply_db_error(out, c);
        conn_put(g, c);
        return r;
    }
    long long all = sqlite3_column_int64(st, 0), trashed = sqlite3_column_int64(st, 1);
    jbuf b = {0};
    jb_raw(&b, "{\"app\":\"okphotos\",\"version\":");
    jb_cstr(&b, g->version);
    jb_fmt(&b, ",\"api\":1,\"pid\":%ld,\"started_at\":\"%s\",\"port\":%u", g->pid, g->started_at, g->port);
    jb_raw(&b, ",\"server\":\"okcore-pilot\",\"okcore\":");
    jb_cstr(&b, g->okcore);
    jb_fmt(&b, ",\"library\":{\"library_id\":\"%s\",\"schema\":%d,\"assets\":%lld,\"picked\":%lld,"
               "\"trashed\":%lld,\"inbox\":{\"count\":%lld,\"bytes\":%lld}}}",
           g->library_id, g->schema, all - trashed, (long long)sqlite3_column_int64(st, 2), trashed,
           (long long)sqlite3_column_int64(st, 3), (long long)sqlite3_column_int64(st, 4));
    conn_put(g, c);
    return reply_json(out, 200, &b);
}

/* ---- GET /api/assets ------------------------------------------------------------------------ */

static void put_asset(jbuf *b, sqlite3_stmt *st)
{
    char sha[65] = "";
    size_t n;
    const char *s;
    if (sqlite3_column_bytes(st, 1) == 32) hex32(sha, sqlite3_column_blob(st, 1));
    jb_fmt(b, "{\"id\":%lld,\"sha\":\"%s\"", (long long)sqlite3_column_int64(st, 0), sha);
    jb_kv_text(b, "kind", st, 2, 0);
    jb_kv_text(b, "name", st, 3, 0);
    jb_fmt(b, ",\"folder_id\":%lld,\"size\":%lld", (long long)sqlite3_column_int64(st, 4),
           (long long)sqlite3_column_int64(st, 5));
    jb_kv_text(b, "captured_at", st, 6, 1);
    jb_kv_text(b, "imported_at", st, 7, 0);
    jb_kv_text(b, "model", st, 8, 0);
    jb_kv_text(b, "lens", st, 9, 0);
    jb_fmt(b, ",\"iso\":%lld,\"shutter\":", (long long)sqlite3_column_int64(st, 10));
    jb_double(b, sqlite3_column_double(st, 11));
    jb_raw(b, ",\"aperture\":");
    jb_double(b, sqlite3_column_double(st, 12));
    jb_raw(b, ",\"focal\":");
    jb_double(b, sqlite3_column_double(st, 13));
    int orientation = sqlite3_column_int(st, 16);
    jb_fmt(b, ",\"width\":%lld,\"height\":%lld,\"orientation\":%d,\"rating\":%d",
           (long long)sqlite3_column_int64(st, 14), (long long)sqlite3_column_int64(st, 15),
           orientation ? orientation : 1, sqlite3_column_int(st, 17));
    jb_kv_text(b, "flag", st, 18, 0);
    jb_kv_text(b, "label", st, 19, 0);
    jb_fmt(b, ",\"damaged\":%s,\"edited\":%s,\"edit_rev\":%lld,\"meta_rev\":%lld",
           sqlite3_column_int(st, 20) ? "\"truncated\"" : "null", sqlite3_column_int(st, 21) ? "true" : "false",
           (long long)sqlite3_column_int64(st, 22), (long long)sqlite3_column_int64(st, 23));
    long long stack = sqlite3_column_int64(st, 24);
    if (stack) jb_fmt(b, ",\"stack\":{\"id\":%lld,\"top\":%s,\"count\":%lld}", stack,
                      sqlite3_column_int(st, 25) ? "true" : "false", (long long)sqlite3_column_int64(st, 26));
    else jb_raw(b, ",\"stack\":null");
    long long ew = sqlite3_column_int64(st, 27), eh = sqlite3_column_int64(st, 28);
    if (ew > 0) jb_fmt(b, ",\"embedded\":{\"width\":%lld,\"height\":%lld}", ew, eh);
    else jb_raw(b, ",\"embedded\":null");
    s = col_text(st, 29, &n);
    if (n) {
        jb_raw(b, ",\"develop\":{\"ok\":false,\"reason\":");
        jb_str(b, s, n);
        jb_raw(b, "}");
    } else {
        jb_raw(b, ",\"develop\":{\"ok\":true,\"reason\":null}");
    }
    jb_kv_text(b, "trashed_at", st, 30, 1);
    jb_raw(b, "}");
}

static int serve_assets(grid *g, const char *query, grid_reply *out)
{
    static const char *const ALLOWED[] = {"limit", "after", NULL};
    char val[32];
    long long limit = GRID_LIMIT_DEFAULT, after = 0;
    int r = reject_unknown(out, query, ALLOWED);
    if (r) return r < 0 ? -1 : 0;

    r = ok_query_param(query, "limit", val, sizeof val, NULL);
    if (r == OK_PARAM_OK && (parse_uint(val, 4, GRID_LIMIT_MAX, &limit) != 0 || limit < 1))
        r = OK_PARAM_INVALID;
    if (r != OK_PARAM_OK && r != OK_PARAM_MISSING)
        return reply_error(out, 400, "bad_request", "limit must be an integer from 1 to 1000", "param", "limit");
    r = ok_query_param(query, "after", val, sizeof val, NULL);
    if (r == OK_PARAM_OK && (parse_uint(val, 19, INT64_MAX, &after) != 0 || after < 1)) r = OK_PARAM_INVALID;
    if (r != OK_PARAM_OK && r != OK_PARAM_MISSING)
        return reply_error(out, 400, "bad_request", "after is not a cursor of this endpoint, filter and sort", "param", "after");

    conn *c = conn_get(g);
    sqlite3_stmt *page = conn_st(c, Q_PAGE_FIRST);
    jbuf b = {0};
    long long matched = -1;
    if (after) {
        sqlite3_stmt *cur = conn_st(c, Q_CURSOR);
        sqlite3_bind_int64(cur, 1, after);
        int rc = sqlite3_step(cur);
        if (rc != SQLITE_ROW) {
            r = rc == SQLITE_DONE ? reply_error(out, 400, "bad_request", "after is not a cursor of this endpoint, filter and sort",
                                                "param", "after")
                                  : reply_db_error(out, c);
            conn_put(g, c);
            return r;
        }
        page = conn_st(c, Q_PAGE_AFTER);
        sqlite3_bind_value(page, 1, sqlite3_column_value(cur, 0));
        sqlite3_bind_value(page, 2, sqlite3_column_value(cur, 1));
        sqlite3_bind_int64(page, 3, after);
    } else {
        sqlite3_stmt *cnt = conn_st(c, Q_COUNT);
        if (sqlite3_step(cnt) != SQLITE_ROW) {
            r = reply_db_error(out, c);
            conn_put(g, c);
            return r;
        }
        matched = sqlite3_column_int64(cnt, 0);
    }
    sqlite3_bind_int64(page, 4, limit + 1); /* one more row tells whether there is a next page */

    jb_raw(&b, "{\"items\":[");
    long long n = 0, last = 0;
    int rc;
    while ((rc = sqlite3_step(page)) == SQLITE_ROW) {
        if (n == limit) break;
        if (n++) jb_raw(&b, ",");
        put_asset(&b, page);
        last = sqlite3_column_int64(page, 0);
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        free(b.p);
        r = reply_db_error(out, c);
        conn_put(g, c);
        return r;
    }
    conn_put(g, c);
    if (rc == SQLITE_ROW) jb_fmt(&b, "],\"next\":\"%lld\"", last);
    else jb_raw(&b, "],\"next\":null");
    /* matched = total: the pilot has no filters (scope only). Both null on later pages. */
    if (matched >= 0) jb_fmt(&b, ",\"matched\":%lld,\"total\":%lld", matched, matched);
    else jb_raw(&b, ",\"matched\":null,\"total\":null");
    jb_raw(&b, ",\"query\":\"\"}");
    return reply_json(out, 200, &b);
}

/* ---- GET /img/thumb/{sha}/{rev} --------------------------------------------------------- */

/* v as "%lld" into out, without a terminator; returns the length (at most 20). */
static size_t put_dec(char *out, long long v)
{
    char tmp[20];
    size_t n = 0, k = 0;
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do {
        tmp[n++] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (v < 0) out[k++] = '-';
    while (n) out[k++] = tmp[--n];
    return k;
}

/* The column text as snprintf("%s") would copy it into dst[cap] (truncated, terminated). */
static void copy_col(char *dst, size_t cap, sqlite3_stmt *st, int i)
{
    size_t n;
    const char *s = col_text(st, i, &n);
    n = strnlen(s, n); /* snprintf stops at an embedded NUL too */
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

/* openat2(2) availability: 0 unknown, 1 works, -1 not in this kernel or refused by a filter
 * (the component walk is used instead). grid_test_resolve may force the walk. */
static atomic_int resolve_state;

int grid_test_resolve(int walk) { return atomic_exchange(&resolve_state, walk ? -1 : 0); }

/* Open rel ("ab/cd/name") below thumbs_fd without following any symlink: one openat2 with
 * RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH where the kernel has it, otherwise open_path's walk
 * (O_NOFOLLOW per component). Both refuse a symlink anywhere (ELOOP), a non-directory on the
 * way (ENOTDIR) and anything but a regular file at the end (EINVAL), and fstat the result. */
static int open_thumb(int thumbs_fd, const char *rel, struct stat *st, int *out)
{
    if (atomic_load_explicit(&resolve_state, memory_order_relaxed) >= 0) {
        struct open_how how = {
            .flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY,
            .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS,
        };
        long fd = syscall(SYS_openat2, thumbs_fd, rel, &how, sizeof how);
        if (fd >= 0) {
            atomic_store_explicit(&resolve_state, 1, memory_order_relaxed);
            int e = fstat((int)fd, st) != 0 ? errno : !S_ISREG(st->st_mode) ? EINVAL : 0;
            if (e) {
                close((int)fd);
                errno = e;
                return -1;
            }
            *out = (int)fd;
            return 0;
        }
        /* ENOSYS: an older kernel; EPERM: a seccomp filter (as in some containers). Only
         * before openat2 ever worked; after that EPERM is a real answer. E2BIG/EINVAL would
         * mean an unknown open_how: also fall back. */
        int e = errno;
        if (!((e == ENOSYS || e == EPERM || e == E2BIG || e == EINVAL) &&
              atomic_load_explicit(&resolve_state, memory_order_relaxed) == 0))
            return -1;
        atomic_store_explicit(&resolve_state, -1, memory_order_relaxed);
    }
    if (open_path(thumbs_fd, rel, 0, out) != 0) return -1;
    if (fstat(*out, st) != 0) {
        int e = errno;
        close(*out);
        errno = e;
        return -1;
    }
    return 0;
}

/* Read thumbs/ab/cd/<sha>-<rev>.jpg below the thumbs directory. The name is built from the
 * catalog's sha and edit_rev only, never from the request. Returns 1 with the bytes, 0 on a
 * cache miss (absent, a symlink or not a regular file: the Go cache does not index those
 * either), -1 when the entry exists but cannot be served (read error, over GRID_MAX_BODY). */
static int read_thumb(grid *g, const char sha[65], long long rev, char **data, size_t *len)
{
    char rel[6 + 64 + 1 + 20 + 4 + 1]; /* ab/cd/<sha>-<rev>.jpg */
    int fd = -1;
    struct stat st;
    memcpy(rel, sha, 2);
    rel[2] = '/';
    memcpy(rel + 3, sha + 2, 2);
    rel[5] = '/';
    memcpy(rel + 6, sha, 64);
    rel[70] = '-';
    size_t n = 71 + put_dec(rel + 71, rev);
    memcpy(rel + n, ".jpg", 5);
    if (open_thumb(g->thumbs_fd, rel, &st, &fd) != 0)
        return errno == ENOENT || errno == ELOOP || errno == EINVAL || errno == ENOTDIR ? 0 : -1;
    if (st.st_size < 0 || (unsigned long long)st.st_size > GRID_MAX_BODY) {
        close(fd);
        return -1;
    }
    size_t size = (size_t)st.st_size, got = 0;
    char *p = malloc(size ? size : 1);
    if (!p) {
        close(fd);
        return -1;
    }
    while (got < size) {
        ssize_t r = pread(fd, p + got, size - got, (off_t)got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != size) {
        free(p);
        return -1;
    }
    *data = p;
    *len = size;
    return 1;
}

/* Go's notModified: some comma-separated member of If-None-Match, without a W/ prefix, is the
 * quoted tag or "*". */
static int not_modified(const char *inm, const char *tag)
{
    size_t tl = strlen(tag);
    while (inm && *inm) {
        const char *end = strchr(inm, ',');
        if (!end) end = inm + strlen(inm);
        const char *a = inm, *b = end;
        while (a < b && (*a == ' ' || *a == '\t')) a++;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
        if (b - a >= 2 && a[0] == 'W' && a[1] == '/') a += 2;
        size_t n = (size_t)(b - a);
        if ((n == 1 && *a == '*') || (n == tl + 2 && a[0] == '"' && memcmp(a + 1, tag, tl) == 0 && a[n - 1] == '"'))
            return 1;
        inm = *end ? end + 1 : end;
    }
    return 0;
}

static int serve_thumb(grid *g, const grid_request *req, const char *rest, grid_reply *out)
{
    const char *path = req->path, *query = req->query;
    static const char *const NONE[] = {NULL};
    const char *slash = strchr(rest, '/');
    char sha[65], tier[16], reason[16], kind[16];
    long long rev;
    unsigned char sum[32];

    /* Two non-empty segments, nothing after: anything else is not this endpoint. */
    if (!slash || slash == rest || slash[1] == 0 || strchr(slash + 1, '/'))
        return not_found(out, path);
    int r = reject_unknown(out, query, NONE);
    if (r) return r < 0 ? -1 : 0;
    size_t shalen = (size_t)(slash - rest);
    if (shalen != 64 || strspn(rest, "0123456789abcdef") < 64)
        return reply_error(out, 400, "bad_request", "sha must be 64 lowercase hex characters", "param", "sha");
    memcpy(sha, rest, 64);
    sha[64] = 0;
    for (int i = 0; i < 32; i++) {
        unsigned hi = (unsigned)(sha[2 * i] <= '9' ? sha[2 * i] - '0' : sha[2 * i] - 'a' + 10);
        unsigned lo = (unsigned)(sha[2 * i + 1] <= '9' ? sha[2 * i + 1] - '0' : sha[2 * i + 1] - 'a' + 10);
        sum[i] = (unsigned char)(hi << 4 | lo);
    }
    /* strconv.ParseInt(s, 10, 64), non-negative, first character a digit (libraryapi). */
    if (parse_uint(slash + 1, 19, INT64_MAX, &rev) != 0)
        return reply_error(out, 400, "bad_request", "rev must be a non-negative integer", "param", "rev");

    conn *c = conn_get(g);
    sqlite3_stmt *st = conn_st(c, Q_BY_SHA);
    sqlite3_bind_blob(st, 1, sum, 32, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    if (rc != SQLITE_ROW) {
        r = rc == SQLITE_DONE ? reply_error(out, 404, "asset_not_found", "no asset has this sha", NULL, NULL)
                              : reply_db_error(out, c);
        conn_put(g, c);
        return r;
    }
    copy_col(kind, sizeof kind, st, 0);
    copy_col(reason, sizeof reason, st, 1);
    long long cur = sqlite3_column_int64(st, 2);
    copy_col(tier, sizeof tier, st, 3);
    conn_put(g, c);

    /* As in Go (README "Revisions"): the URL of the current rev is immutable under the tag
     * t-<sha>-<rev> and answers a matching If-None-Match with 304 without touching the cache;
     * any other rev gets the current rendition, no-store, with X-OKPhotos-Rev. */
    char tag[67 + 20 + 1]; /* t-<sha>-<cur>, as snprintf "t-%s-%lld" into GRID_ETAG_MAX + 1 */
    memcpy(tag, "t-", 2);
    memcpy(tag + 2, sha, 64);
    tag[66] = '-';
    size_t tl = 67 + put_dec(tag + 67, cur);
    tag[tl < GRID_ETAG_MAX ? tl : GRID_ETAG_MAX] = 0;
    if (rev == cur && not_modified(req->if_none_match, tag)) {
        *out = (grid_reply){.status = 304, .immutable = 1};
        memcpy(out->etag, tag, sizeof out->etag);
        return 0;
    }
    char *data = NULL;
    size_t len = 0;
    switch (read_thumb(g, sha, cur, &data, &len)) {
    case 1:
        *out = (grid_reply){.status = 200, .mime = JPEG_MIME, .body = data, .len = len, .immutable = rev == cur};
        memcpy(out->etag, tag, sizeof out->etag);
        if (rev != cur) out->cur_rev[put_dec(out->cur_rev, cur)] = 0;
        return 0;
    case 0:
        break;
    default:
        fprintf(stderr, "okphotos-grid: thumbs/%.2s/%.2s/%s-%lld.jpg: cannot be served\n", sha, sha + 2, sha, cur);
        return reply_error(out, 503, "unavailable", "the rendition could not be read from the cache", NULL, NULL);
    }
    /* hasNoPreview: videos and "other" files that are not TIFF scans. */
    if (strcmp(kind, "video") == 0 || (strcmp(kind, "other") == 0 && strcmp(reason, "tiff") != 0))
        return reply_error(out, 404, "no_preview", "this asset has no thumbnail", NULL, NULL);
    return reply_error(out, 503, "unavailable", "the thumbnail is not in the cache and cannot be produced now",
                       "root", tier[0] ? tier : NULL);
}

/* ---- dispatch -------------------------------------------------------------------------------- */

/* docs/API.md 1.2 after Host (which OkCore checks): a browser request from another site is refused
 * before anything else. OkCore checks Origin too; the grid repeats it so its own answer does not
 * depend on that. */
static int cross_site(grid *g, const grid_request *req, grid_reply *out)
{
    if (req->origin) {
        char a[40], b[40];
        snprintf(a, sizeof a, "http://127.0.0.1:%u", g->port);
        snprintf(b, sizeof b, "http://localhost:%u", g->port);
        if (strcmp(req->origin, a) != 0 && strcmp(req->origin, b) != 0)
            return reply_error(out, 403, "origin_not_allowed", "requests from another origin are refused", NULL, NULL);
    }
    if (req->fetch_site && strcmp(req->fetch_site, "same-origin") != 0 && strcmp(req->fetch_site, "none") != 0)
        return reply_error(out, 403, "cross_site_request", "cross-site requests are refused", NULL, NULL);
    return 1;
}

int grid_serve(grid *g, const grid_request *in, grid_reply *out)
{
    static const char THUMB[] = "/img/thumb/";
    grid_request req = *in;
    const char *path = req.path, *query = req.query ? req.query : "";
    req.query = query;
    memset(out, 0, sizeof *out);
    int r = cross_site(g, &req, out);
    if (r != 1) return r;
    if (strcmp(path, "/api/status") == 0) return serve_status(g, query, out);
    if (strcmp(path, "/api/assets") == 0) return serve_assets(g, query, out);
    if (strncmp(path, THUMB, sizeof THUMB - 1) == 0) return serve_thumb(g, &req, path + sizeof THUMB - 1, out);
    if (strncmp(path, "/img/preview/", 13) == 0 || strncmp(path, "/img/embedded/", 14) == 0)
        return reply_error(out, 501, "not_implemented", "the okcore pilot serves thumbnails only", NULL, NULL);
    return not_found(out, path);
}
