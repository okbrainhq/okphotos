/* go_config.c - config.json as the authority for the roots and settings of a served Go library
 * (go_config.h, native/EXISTING.md). Mirrors internal/server/config (config.go Store.Update,
 * AtomicWrite, settings.go), storageapi.syncCatalogConfig and fsx.InspectRoot.
 */
#include "go_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

struct go_store {
    pthread_mutex_t mu; /* cur; never held while waiting for the network or a->mu */
    const go_layout *L;
    go_file cur;
    int nallow;
    od_uri allow[GO_MAX_OKDISK + GO_ROLES]; /* --okdisk, then --okdisk-from-config */
};

int go_role_index(const char *name)
{
    for (int i = 0; name && i < GO_ROLES; i++)
        if (strcmp(name, go_role_names[i]) == 0) return i;
    return -1;
}

/* ---- growing buffer ----------------------------------------------------------------------- */

typedef struct gbuf {
    char *p;
    size_t n, cap;
    int oom;
} gbuf;

static void g_put(gbuf *b, const char *s, size_t n)
{
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) {
            b->oom = 1;
            return;
        }
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void g_s(gbuf *b, const char *s) { g_put(b, s, strlen(s)); }

static void g_f(gbuf *b, const char *fmt, ...)
{
    char tmp[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof tmp) g_put(b, tmp, (size_t)n);
    else b->oom = 1;
}

/* encoding/json string encoding (HTML-safe, Go 1.22+): \" \\ \b \f \n \r \t, other controls
 * \u00xx, < > & as < > &, U+2028/U+2029 escaped, invalid UTF-8 as �. */
static void g_str(gbuf *b, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)s;
    g_put(b, "\"", 1);
    while (*p) {
        unsigned c = *p;
        if (c < 0x80) {
            char e[8];
            switch (c) {
            case '"': g_s(b, "\\\""); break;
            case '\\': g_s(b, "\\\\"); break;
            case '\b': g_s(b, "\\b"); break;
            case '\f': g_s(b, "\\f"); break;
            case '\n': g_s(b, "\\n"); break;
            case '\r': g_s(b, "\\r"); break;
            case '\t': g_s(b, "\\t"); break;
            default:
                if (c < 0x20 || c == '<' || c == '>' || c == '&') {
                    snprintf(e, sizeof e, "\\u00%c%c", hex[c >> 4], hex[c & 15]);
                    g_s(b, e);
                } else {
                    g_put(b, (const char *)p, 1);
                }
            }
            p++;
            continue;
        }
        /* A UTF-8 sequence: copy when valid, else U+FFFD for its first byte. */
        int len = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c <= 0xDF ? 2 : 0;
        int ok = len > 0;
        unsigned cp = len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
        for (int i = 1; ok && i < len; i++) {
            if ((p[i] & 0xC0) != 0x80) ok = 0;
            else cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (ok && ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))))
            ok = 0;
        if (!ok) {
            g_s(b, "\\ufffd");
            p++;
        } else if (cp == 0x2028 || cp == 0x2029) {
            g_s(b, cp == 0x2028 ? "\\u2028" : "\\u2029");
            p += len;
        } else {
            g_put(b, (const char *)p, (size_t)len);
            p += len;
        }
    }
    g_put(b, "\"", 1);
}

/* One JSON writer for json.Marshal (ind < 0) and json.MarshalIndent(.., "", "  ") (ind >= 0). */
typedef struct gw {
    gbuf *b;
    int ind;   /* current depth, or -1: compact */
    int first; /* the next member is the first of its object */
} gw;

static void w_nl(gw *w)
{
    if (w->ind < 0) return;
    g_s(w->b, "\n");
    for (int i = 0; i < w->ind; i++) g_s(w->b, "  ");
}

static void w_key(gw *w, const char *k)
{
    if (!w->first) g_s(w->b, ",");
    w->first = 0;
    w_nl(w);
    g_str(w->b, k);
    g_s(w->b, w->ind < 0 ? ":" : ": ");
}

static void w_open(gw *w)
{
    g_s(w->b, "{");
    if (w->ind >= 0) w->ind++;
    w->first = 1;
}

static void w_close(gw *w)
{
    if (w->ind >= 0) w->ind--;
    if (!w->first) w_nl(w);
    g_s(w->b, "}");
    w->first = 0;
}

static void w_kstr(gw *w, const char *k, const char *v)
{
    w_key(w, k);
    if (v) g_str(w->b, v);
    else g_s(w->b, "null");
}
static void w_kint(gw *w, const char *k, long long v)
{
    w_key(w, k);
    g_f(w->b, "%lld", v);
}
static void w_kbool(gw *w, const char *k, int v)
{
    w_key(w, k);
    g_s(w->b, v ? "true" : "false");
}

static void w_settings(gw *w, const go_settings *s)
{
    w_open(w);
    w_key(w, "apply");
    w_open(w);
    w_kstr(w, "policy", s->apply_policy);
    w_kstr(w, "at", s->apply_at);
    w_kint(w, "idle_minutes", s->apply_idle_minutes);
    w_close(w);
    w_kbool(w, "auto_demote", s->auto_demote);
    w_kstr(w, "verify", s->verify);
    w_kint(w, "transfers_per_root", s->transfers_per_root);
    w_kint(w, "watchdog_seconds", s->watchdog_seconds);
    w_key(w, "cache");
    w_open(w);
    w_kint(w, "originals_cap_bytes", s->originals_cap);
    w_kint(w, "previews_cap_bytes", s->previews_cap);
    w_kint(w, "embedded_cap_bytes", s->embedded_cap);
    w_kint(w, "proxies_cap_bytes", s->proxies_cap);
    w_kint(w, "inbox_min_free_bytes", s->inbox_min_free);
    w_close(w);
    w_key(w, "backup");
    w_open(w);
    w_key(w, "schedule");
    w_open(w);
    w_kstr(w, "mode", s->backup_mode);
    w_kstr(w, "at", s->backup_at);
    w_key(w, "interval_minutes");
    if (s->backup_interval_set) g_f(w->b, "%lld", s->backup_interval);
    else g_s(w->b, "null");
    w_kbool(w, "after_apply", s->backup_after_apply);
    w_close(w);
    w_key(w, "retention");
    w_open(w);
    w_kint(w, "daily", s->ret_daily);
    w_kint(w, "weekly", s->ret_weekly);
    w_kint(w, "monthly", s->ret_monthly);
    w_close(w);
    w_close(w);
    w_key(w, "deep_verify");
    w_open(w);
    w_kstr(w, "mode", s->dv_mode);
    w_kstr(w, "at", s->dv_at);
    w_kint(w, "slice_minutes", s->dv_slice);
    w_close(w);
    w_close(w);
}

char *go_settings_json(const go_settings *s)
{
    gbuf b = {0};
    gw w = {&b, -1, 1};
    w_settings(&w, s);
    if (b.oom) {
        free(b.p);
        return NULL;
    }
    return b.p;
}

char *go_file_marshal(const go_file *f)
{
    gbuf b = {0};
    gw w = {&b, 0, 1};
    w_open(&w);
    w_kint(&w, "version", 1);
    w_key(&w, "roots");
    w_open(&w);
    for (int r = 0; r < GO_ROLES; r++) {
        if (r == GO_PREVIEWS && !f->root_set[r]) continue; /* omitempty */
        w_kstr(&w, go_role_names[r], f->root_set[r] ? f->root[r] : NULL);
    }
    w_close(&w);
    w_key(&w, "settings");
    w_settings(&w, &f->s);
    if (f->temp_set) w_kstr(&w, "temp_dir", f->temp_dir);
    w_close(&w);
    g_s(&b, "\n");
    if (b.oom) {
        free(b.p);
        return NULL;
    }
    return b.p;
}

/* ---- parse --------------------------------------------------------------------------------- */

static int jx(sqlite3 *db, const char *raw, const char *path, char *out, size_t cap, int *isnull)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, raw, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        if (isnull) *isnull = t == NULL;
        /* a string with an escaped NUL is refused, never cut at the NUL */
        if ((!t || strlen(t) == (size_t)sqlite3_column_bytes(st, 0)) && snprintf(out, cap, "%s", t ? t : "") < (int)cap) rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

/* encoding/json into int/int64: an integer literal that fits int64 (a REAL from SQLite, a
 * fraction or exponent, or an overflow is refused); true/false read as 1/0. */
static int jint(sqlite3 *db, const char *raw, const char *path, long long *out, int *isnull)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, raw, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        int ty = sqlite3_column_type(st, 0);
        if (isnull) *isnull = ty == SQLITE_NULL;
        if (ty == SQLITE_INTEGER) {
            *out = sqlite3_column_int64(st, 0);
            rc = 0;
        } else if (ty == SQLITE_NULL && isnull) {
            *out = 0;
            rc = 0;
        }
    }
    sqlite3_finalize(st);
    return rc;
}

int go_file_parse(const char *raw, go_file *f)
{
    sqlite3 *db = NULL;
    memset(f, 0, sizeof *f);
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    int isnull = 0, bad = 0;
    for (int r = 0; r < GO_ROLES && !bad; r++) {
        char path[48];
        snprintf(path, sizeof path, "$.roots.%s", go_role_names[r]);
        if (jx(db, raw, path, f->root[r], sizeof f->root[r], &isnull)) bad = 1;
        f->root_set[r] = !isnull && f->root[r][0];
        if (!f->root_set[r]) f->root[r][0] = '\0';
    }
    if (!bad && jx(db, raw, "$.temp_dir", f->temp_dir, sizeof f->temp_dir, &isnull)) bad = 1;
    f->temp_set = !isnull;
    go_settings *s = &f->s;
#define TXT(p, dst) do { if (!bad && jx(db, raw, p, dst, sizeof dst, NULL)) bad = 1; } while (0)
#define INT(p, dst) do { long long x_ = 0; if (!bad && jint(db, raw, p, &x_, NULL)) bad = 1; else dst = x_; } while (0)
    TXT("$.settings.apply.policy", s->apply_policy);
    TXT("$.settings.apply.at", s->apply_at);
    INT("$.settings.apply.idle_minutes", s->apply_idle_minutes);
    INT("$.settings.auto_demote", s->auto_demote);
    TXT("$.settings.verify", s->verify);
    INT("$.settings.transfers_per_root", s->transfers_per_root);
    INT("$.settings.watchdog_seconds", s->watchdog_seconds);
    INT("$.settings.cache.originals_cap_bytes", s->originals_cap);
    INT("$.settings.cache.previews_cap_bytes", s->previews_cap);
    INT("$.settings.cache.embedded_cap_bytes", s->embedded_cap);
    INT("$.settings.cache.proxies_cap_bytes", s->proxies_cap);
    INT("$.settings.cache.inbox_min_free_bytes", s->inbox_min_free);
    TXT("$.settings.backup.schedule.mode", s->backup_mode);
    TXT("$.settings.backup.schedule.at", s->backup_at);
    long long iv = 0;
    if (!bad && jint(db, raw, "$.settings.backup.schedule.interval_minutes", &iv, &isnull)) bad = 1;
    s->backup_interval_set = !isnull;
    s->backup_interval = isnull ? 0 : iv;
    INT("$.settings.backup.schedule.after_apply", s->backup_after_apply);
    INT("$.settings.backup.retention.daily", s->ret_daily);
    INT("$.settings.backup.retention.weekly", s->ret_weekly);
    INT("$.settings.backup.retention.monthly", s->ret_monthly);
    TXT("$.settings.deep_verify.mode", s->dv_mode);
    TXT("$.settings.deep_verify.at", s->dv_at);
    INT("$.settings.deep_verify.slice_minutes", s->dv_slice);
#undef TXT
#undef INT
    sqlite3_close(db);
    return bad ? -1 : 0;
}

/* ---- the store ----------------------------------------------------------------------------- */

go_store *go_store_open(const go_layout *L, const char *const *allow, int nallow, char *err, size_t errcap)
{
    if (nallow > GO_MAX_OKDISK + GO_ROLES) {
        snprintf(err, errcap, "at most %d --okdisk endpoints", GO_MAX_OKDISK);
        return NULL;
    }
    go_store *s = calloc(1, sizeof *s);
    char *raw = NULL, param[64];
    if (!s) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    pthread_mutex_init(&s->mu, NULL);
    s->L = L;
    for (int i = 0; i < nallow; i++) {
        od_uri u;
        if (od_uri_parse(allow[i], &u) != 0 || !u.numeric) {
            snprintf(err, errcap, "--okdisk %s: not an okdisk://IP[:PORT]/Share URI with a numeric host", allow[i]);
            goto fail;
        }
        s->allow[s->nallow++] = u;
    }
    if (go_config_text(L, &raw, err, errcap) != 0) goto fail;
    if (go_config_validate(L, raw, param, sizeof param, err, errcap) != 0 || go_file_parse(raw, &s->cur) != 0) {
        if (!err[0]) snprintf(err, errcap, "%s: cannot be parsed", L->config);
        goto fail;
    }
    free(raw);
    return s;
fail:
    free(raw);
    go_store_free(s);
    return NULL;
}

void go_store_free(go_store *s)
{
    if (!s) return;
    pthread_mutex_destroy(&s->mu);
    free(s);
}

const go_layout *go_store_layout(const go_store *s) { return s->L; }

void go_store_get(go_store *s, go_file *out)
{
    pthread_mutex_lock(&s->mu);
    *out = s->cur;
    pthread_mutex_unlock(&s->mu);
}

/* config.AtomicWrite(path, data, 0o600). */
static int atomic_write(const char *path, const char *data, size_t n, char *err, size_t errcap)
{
    char dir[PATH_MAX], tmp[PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) >= sizeof dir) {
        snprintf(err, errcap, "%s: bad path", path);
        return -1;
    }
    snprintf(dir, sizeof dir, "%.*s", slash == path ? 1 : (int)(slash - path), path);
    if (snprintf(tmp, sizeof tmp, "%s/.%s.tmp-XXXXXX", dir, slash + 1) >= (int)sizeof tmp) {
        snprintf(err, errcap, "%s: path too long", path);
        return -1;
    }
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errcap, "cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    int e = 0;
    if (fchmod(fd, 0600) != 0) e = errno;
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
        snprintf(err, errcap, "cannot write %s: %s", path, strerror(e));
        return -1;
    }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0 || fsync(dfd) != 0) {
        e = errno;
        if (dfd >= 0) close(dfd);
        snprintf(err, errcap, "cannot sync %s: %s", dir, strerror(e));
        return -1;
    }
    close(dfd);
    return 0;
}

void go_file_default(go_file *f, long long state_free)
{
    const long long GB = 1000000000LL, GiB = 1LL << 30, reserve = 20 * GB;
    memset(f, 0, sizeof *f);
    go_settings *s = &f->s;
    snprintf(s->apply_policy, sizeof s->apply_policy, "manual");
    snprintf(s->apply_at, sizeof s->apply_at, "02:00");
    s->apply_idle_minutes = 15;
    snprintf(s->verify, sizeof s->verify, "hash");
    s->transfers_per_root = 2;
    s->watchdog_seconds = 30;
    s->originals_cap = 0;
    s->previews_cap = GB;
    s->embedded_cap = 0;
    s->proxies_cap = GB;
    s->inbox_min_free = reserve;
    if (state_free >= 0) {
        long long q = state_free / 4 < reserve ? state_free / 4 : reserve;
        s->inbox_min_free = q > GiB ? q : GiB;
    }
    snprintf(s->backup_mode, sizeof s->backup_mode, "daily");
    snprintf(s->backup_at, sizeof s->backup_at, "03:00");
    s->ret_daily = 7;
    s->ret_weekly = 4;
    s->ret_monthly = 12;
    snprintf(s->dv_mode, sizeof s->dv_mode, "off");
    snprintf(s->dv_at, sizeof s->dv_at, "01:00");
    s->dv_slice = 60;
}

int go_config_write_new(const char *path, const go_file *f, char *err, size_t errcap)
{
    struct stat st;
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        snprintf(err, errcap, "%s already exists; not replaced", path);
        return -1;
    }
    char *raw = go_file_marshal(f);
    if (!raw) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    int rc = atomic_write(path, raw, strlen(raw), err, errcap);
    free(raw);
    return rc;
}

static int set_setting(sqlite3 *db, const char *key, const char *value)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO settings(key, value) VALUES(?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, value, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    return rc;
}

/* catalog.SetSettings: one transaction. */
static int sync_catalog(const go_file *f, sqlite3 *db)
{
    char *cfg = go_settings_json(&f->s);
    if (!cfg) return -1;
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
    if (rc == 0) {
        rc = set_setting(db, "root.working", f->root_set[GO_WORKING] ? f->root[GO_WORKING] : "") ||
             set_setting(db, "root.picked", f->root_set[GO_PICKED] ? f->root[GO_PICKED] : "") ||
             set_setting(db, "root.backup", f->root_set[GO_BACKUP] ? f->root[GO_BACKUP] : "") ||
             set_setting(db, "config", cfg);
        if (rc == 0 && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) rc = -1;
        if (rc != 0) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    }
    free(cfg);
    return rc;
}

int go_store_sync_catalog_locked(go_store *s, sqlite3 *db)
{
    go_file f;
    go_store_get(s, &f);
    return sync_catalog(&f, db);
}

int go_store_update(go_store *s, int (*fn)(go_file *f, void *arg), void *arg, sqlite3 *db, pthread_mutex_t *dbmu,
                    char *param, size_t pcap, char *err, size_t errcap)
{
    go_file *next = malloc(sizeof *next);
    if (param && pcap) param[0] = '\0';
    err[0] = '\0';
    if (!next) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    pthread_mutex_lock(&s->mu);
    *next = s->cur;
    int rc = fn ? fn(next, arg) : 0;
    char *raw = NULL;
    if (rc == 0) {
        raw = go_file_marshal(next);
        if (!raw) {
            snprintf(err, errcap, "out of memory");
            rc = -1;
        } else if (go_config_validate(s->L, raw, param, pcap, err, errcap) != 0) {
            rc = 1;
        } else if (atomic_write(s->L->config, raw, strlen(raw), err, errcap) != 0) {
            rc = -1;
        } else {
            s->cur = *next;
        }
    }
    pthread_mutex_unlock(&s->mu);
    if (rc == 0 && db) {
        if (dbmu) pthread_mutex_lock(dbmu);
        int e = sync_catalog(next, db);
        if (dbmu) pthread_mutex_unlock(dbmu);
        if (e) fprintf(stderr, "okphotos-native: copying config.json into the catalog: %s\n", sqlite3_errmsg(db));
    }
    free(raw);
    free(next);
    return rc;
}

/* ---- roots --------------------------------------------------------------------------------- */

int go_store_okdisk_allowed(const go_store *s, const char *uri)
{
    od_uri u;
    if (!uri || od_uri_parse(uri, &u) != 0 || !u.numeric) return 0;
    for (int i = 0; i < s->nallow; i++) {
        const od_uri *a = &s->allow[i];
        size_t n = strlen(a->share);
        if (strcmp(a->host, u.host) == 0 && a->port == u.port && strncmp(a->share, u.share, n) == 0 &&
            (u.share[n] == '\0' || u.share[n] == '/'))
            return 1;
    }
    return 0;
}

od_client *go_store_okdisk(go_store *s, const char *path, int role, char *err, size_t errcap)
{
    if (!go_store_okdisk_allowed(s, path)) {
        snprintf(err, errcap, "the okdisk endpoint is not authorized for this daemon (--okdisk)");
        return NULL;
    }
    od_config cfg = {.uri = path,
                     .library_id = s->L->library_id,
                     .role = role >= 0 ? go_role_names[role] : NULL,
                     .stall_ms = 10000,
                     .connect_ms = 3000,
                     .numeric_host_only = 1};
    if (role < 0) cfg.library_id = NULL;
    od_client *c = NULL;
    od_err e = od_open(&cfg, &c);
    if (e != OD_OK) {
        snprintf(err, errcap, "okdisk: %s", od_strerror(e));
        return NULL;
    }
    return c;
}

void go_root_check(go_store *s, int role, const char *path, go_root_view *v)
{
    memset(v, 0, sizeof *v);
    v->free_bytes = -1;
    if (!path || !path[0]) {
        v->state = GO_RV_UNSET;
        return;
    }
    snprintf(v->path, sizeof v->path, "%s", path);
    v->state = GO_RV_OFFLINE;
    v->okdisk = strncmp(path, "okdisk://", 9) == 0;
    if (!v->okdisk) {
        int r = go_inspect_local(path, s->L->library_id, go_role_names[role], v->real, &v->marker, v->why, sizeof v->why);
        v->marker_missing = r == GO_INSPECT_MISSING;
        if (r == GO_INSPECT_OK) {
            v->state = GO_RV_ONLINE;
            struct statvfs vf;
            if (statvfs(v->real, &vf) == 0) v->free_bytes = (long long)vf.f_bavail * (long long)vf.f_frsize;
        } else {
            if (r == GO_INSPECT_FOREIGN) v->state = GO_RV_FOREIGN;
            v->real[0] = '\0';
        }
        return;
    }
    v->authorized = go_store_okdisk_allowed(s, path);
    if (!v->authorized) {
        snprintf(v->why, sizeof v->why, "okdisk endpoint not authorized for the native daemon (start it with --okdisk URI)");
        return;
    }
    char err[160];
    od_client *c = go_store_okdisk(s, path, -1, err, sizeof err);
    if (!c) {
        snprintf(v->why, sizeof v->why, "%s", err);
        return;
    }
    od_marker m;
    od_err e = od_marker_read(c, &m);
    if (e == OD_OK) {
        v->marker.valid = 1;
        snprintf(v->marker.library_id, sizeof v->marker.library_id, "%s", m.library_id);
        snprintf(v->marker.role, sizeof v->marker.role, "%s", m.role);
        snprintf(v->marker.created_at, sizeof v->marker.created_at, "%s", m.created_at);
        if (strcmp(m.library_id, s->L->library_id) == 0 && strcmp(m.role, go_role_names[role]) == 0) {
            v->state = GO_RV_ONLINE;
        } else {
            v->state = GO_RV_FOREIGN;
            snprintf(v->why, sizeof v->why, "%s", strcmp(m.library_id, s->L->library_id) ? "marker of another library"
                                                                                       : "marker for another role");
        }
    } else if (e == OD_EMARKER_MISSING) {
        v->marker_missing = 1;
        snprintf(v->why, sizeof v->why, "marker missing");
    } else {
        const char *d = od_last_detail(c);
        snprintf(v->why, sizeof v->why, "%s%s%.120s", od_strerror(e), d && d[0] ? ": " : "", d ? d : "");
    }
    od_close(c);
}

void go_store_root(go_store *s, int role, go_root_view *v)
{
    char path[PATH_MAX];
    pthread_mutex_lock(&s->mu);
    snprintf(path, sizeof path, "%s", s->cur.root_set[role] ? s->cur.root[role] : "");
    pthread_mutex_unlock(&s->mu);
    go_root_check(s, role, path, v);
}
