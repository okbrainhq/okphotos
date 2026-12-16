/* common.c - shared helpers of the native daemon: request bodies and JSON replies (app.h). */
#include "app.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Strict UTF-8 (no overlongs, no surrogates, at most U+10FFFF) and no NUL byte. */
static int utf8_ok(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c == 0) return 0;
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len;
        unsigned min, cp;
        if (c >= 0xC2 && c <= 0xDF) len = 2, min = 0x80, cp = c & 0x1F;
        else if (c >= 0xE0 && c <= 0xEF) len = 3, min = 0x800, cp = c & 0x0F;
        else if (c >= 0xF0 && c <= 0xF4) len = 4, min = 0x10000, cp = c & 0x07;
        else return 0;
        if (n - i < len) return 0;
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += len;
    }
    return 1;
}

/* "application/json", optionally followed by parameters (";charset=utf-8"), case-insensitive. */
static int json_media_type(const char *ct)
{
    static const char want[] = "application/json";
    size_t n = sizeof want - 1;
    if (strncasecmp(ct, want, n) != 0) return 0;
    ct += n;
    while (*ct == ' ' || *ct == '\t') ct++;
    return *ct == '\0' || *ct == ';';
}

/* 1 when `json` is one well-formed JSON object (RFC 8259, SQLite JSON1), 0 when not, -1 on an
 * SQLite failure. A private in-memory connection: no shared state, no lock. */
static int json_is_object(const char *json, size_t len)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK)
        goto done;
    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1) AND json_type(?1) = 'object'", -1, &st, NULL) != SQLITE_OK)
        goto done;
    if (sqlite3_bind_text(st, 1, json, (int)len, SQLITE_STATIC) != SQLITE_OK) goto done;
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) ok = sqlite3_column_int(st, 0) ? 1 : 0;
    else if (rc == SQLITE_ERROR) ok = 0; /* json_type raises "malformed JSON" */
done:
    sqlite3_finalize(st);
    sqlite3_close(db);
    return ok;
}

int app_body(const ok_request *req, char **out, size_t limit)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    *out = NULL;
    if (!req) {
        errno = EINVAL;
        return -1;
    }
    if (limit == 0) limit = APP_MAX_BODY;
    int fd = ok_req_body_fd(req); /* borrowed, seekable; -1 when there is no body */
    size_t size = fd < 0 ? 0 : ok_req_body_size(req);
    if (fd < 0 || size == 0) {
        errno = ENODATA;
        return -1;
    }
    char ct[256];
    int hc = ok_req_header(req, "Content-Type", ct, sizeof ct);
    if (hc != OK_PARAM_OK || !json_media_type(ct)) {
        errno = ENOTSUP;
        return -1;
    }
    if (size > limit || size > (size_t)0x7fffffff) {
        errno = EFBIG;
        return -1;
    }
    char *buf = malloc(size + 1);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }
    size_t got = 0;
    while (got < size) { /* pread: the fd's offset is not ours to rely on or move */
        ssize_t n = pread(fd, buf + got, size - got, (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            errno = EIO;
            return -1;
        }
        got += (size_t)n;
    }
    buf[size] = '\0';
    if (!utf8_ok((const unsigned char *)buf, size)) {
        free(buf);
        errno = EINVAL;
        return -1;
    }
    int ok = json_is_object(buf, size);
    if (ok != 1) {
        free(buf);
        errno = ok == 0 ? EINVAL : ENOMEM;
        return -1;
    }
    *out = buf;
    return 0;
}

int app_body_error(ok_response *res, int err)
{
    switch (err) {
    case ENOTSUP:
        return app_error(res, 415, "unsupported_media_type", "the request body must be sent with Content-Type: application/json");
    case EFBIG:
        return app_error(res, 413, "too_large", "request body is larger than 1 MiB");
    case ENODATA:
        return app_error(res, 400, "invalid_json", "the request needs a JSON object body");
    case EINVAL:
        return app_error(res, 400, "invalid_json", "the request body must be one JSON object");
    case ENOMEM:
        return app_error(res, 503, "unavailable", "out of memory; try again");
    default:
        return app_error(res, 400, "invalid_json", "cannot read the request body");
    }
}

char *app_json_str(const char *s)
{
    if (!s) return strdup("null");
    size_t len = strlen(s);
    size_t need = ok_json_escape(NULL, 0, s, len);
    if (need == (size_t)-1 || need > ((size_t)-1) / 2) {
        errno = EINVAL;
        return NULL;
    }
    char *out = malloc(need + 3);
    if (!out) return NULL;
    out[0] = '"';
    ok_json_escape(out + 1, need + 1, s, len);
    out[need + 1] = '"';
    out[need + 2] = '\0';
    return out;
}

int app_error_param(ok_response *res, int status, const char *code, const char *msg,
                    const char *param)
{
    char *c = app_json_str(code ? code : "internal_error");
    char *m = app_json_str(msg ? msg : "");
    char *p = param ? app_json_str(param) : NULL;
    int rc = -1;
    if (c && m && (!param || p)) {
        size_t n = strlen(c) + strlen(m) + (p ? strlen(p) : 0) + 64;
        char *body = malloc(n);
        if (body) {
            if (p) snprintf(body, n, "{\"error\":%s,\"message\":%s,\"param\":%s}", c, m, p);
            else snprintf(body, n, "{\"error\":%s,\"message\":%s}", c, m);
            rc = app_json(res, status, body);
            free(body);
        }
    }
    free(c);
    free(m);
    free(p);
    return rc;
}

int app_error(ok_response *res, int status, const char *code, const char *msg)
{
    return app_error_param(res, status, code, msg, NULL);
}

int app_json(ok_response *res, int status, const char *json)
{
    if (!res || !json) {
        errno = EINVAL;
        return -1;
    }
    return ok_res_bytes(res, status, "application/json", json, strlen(json));
}

/* ---- tier files (app.h "Tier files") --------------------------------------------------------- */

int app_open_beneath(const char *root, const char *rel, int want)
{
    if (!root || !rel || rel[0] == '/' || (want != 'd' && want != 'f')) return -EINVAL;
    int dfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -errno;
    if (!rel[0]) {
        if (want == 'd') return dfd;
        close(dfd);
        return -EISDIR;
    }
    const char *p = rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        char comp[NAME_MAX + 1];
        if (n == 0 || n > NAME_MAX || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) {
            close(dfd);
            return -EINVAL;
        }
        memcpy(comp, p, n);
        comp[n] = '\0';
        int last = slash == NULL;
        int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | ((last && want == 'f') ? O_NONBLOCK : O_DIRECTORY);
        int fd = openat(dfd, comp, flags);
        int e = errno;
        if (fd < 0 && (e == ENOTDIR || e == ELOOP)) {
            struct stat lst;
            if (fstatat(dfd, comp, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode)) e = ELOOP;
        }
        close(dfd);
        if (fd < 0) return -e;
        dfd = fd;
        if (last) break;
        p = slash + 1;
    }
    if (want == 'f') {
        struct stat st;
        if (fstat(dfd, &st) != 0) {
            int e = errno;
            close(dfd);
            return -e;
        }
        if (!S_ISREG(st.st_mode)) {
            close(dfd);
            return S_ISDIR(st.st_mode) ? -EISDIR : -EINVAL;
        }
        int fl = fcntl(dfd, F_GETFL);
        if (fl >= 0) fcntl(dfd, F_SETFL, fl & ~O_NONBLOCK);
    }
    return dfd;
}

/* A clean relative path: no "", "." or ".." component, no leading or trailing '/'. */
static int rel_clean(const char *s)
{
    if (!s || !s[0] || s[0] == '/') return 0;
    for (const char *p = s;;) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!slash) return 1;
        p = slash + 1;
    }
}

int app_tier_rel_locked(app *a, const char *tier, char *out, size_t cap)
{
    if (!a || !a->db || !tier || (strcmp(tier, "working") != 0 && strcmp(tier, "picked") != 0) || cap == 0) return -1;
    out[0] = '\0';
    char key[32];
    snprintf(key, sizeof key, "root.%s", tier);
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(a->db, "SELECT value FROM settings WHERE key = ?1", -1, &st, NULL) != SQLITE_OK ||
        sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC) != SQLITE_OK)
        goto done;
    int s = sqlite3_step(st);
    if (s == SQLITE_DONE) {
        rc = 1;
        goto done;
    }
    if (s != SQLITE_ROW) goto done;
    const char *v = (const char *)sqlite3_column_text(st, 0);
    if (!v || !v[0]) {
        rc = 1;
        goto done;
    }
    size_t rl = strlen(a->root);
    if (strncmp(v, a->root, rl) != 0 || strncmp(v + rl, "/originals/", 11) != 0) goto done;
    const char *rel = v + rl + 1;
    if (!rel_clean(rel) || strlen(rel) >= cap) goto done;
    snprintf(out, cap, "%s", rel);
    rc = 0;
done:
    sqlite3_finalize(st);
    return rc;
}

int app_tier_rel(app *a, const char *tier, char *out, size_t cap)
{
    pthread_mutex_lock(&a->mu);
    int rc = app_tier_rel_locked(a, tier, out, cap);
    pthread_mutex_unlock(&a->mu);
    return rc;
}

int app_open_original(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name)
{
    int rc = -ENOENT;
    char rel[PATH_MAX], troot[PATH_MAX];
    if (tier && (strcmp(tier, "working") == 0 || strcmp(tier, "picked") == 0) && stored_path && rel_clean(stored_path) &&
        app_tier_rel(a, tier, troot, sizeof troot) == 0 &&
        snprintf(rel, sizeof rel, "%s/%s", troot, stored_path) < (int)sizeof rel) {
        int fd = app_open_beneath(a->root, rel, 'f');
        if (fd >= 0) return fd;
        if (fd != -ENOENT) rc = fd; /* unreadable is not missing: remember it */
    }
    if (sha_hex && strlen(sha_hex) == 64) {
        /* storage.c st_ext_of + st_cache_rel("originals", ...) */
        char ext[16];
        const char *dot = name ? strrchr(name, '.') : NULL;
        size_t n = dot ? strlen(dot + 1) : 0;
        if (!dot || dot == name || n == 0 || n > 10) {
            strcpy(ext, "bin");
        } else {
            for (size_t i = 0; i < n; i++) {
                char c = dot[1 + i];
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
                    strcpy(ext, "bin");
                    break;
                }
                ext[i] = c;
                ext[i + 1] = '\0';
            }
        }
        snprintf(rel, sizeof rel, "cache/originals/%.2s/%.2s/%s.%s", sha_hex, sha_hex + 2, sha_hex, ext);
        int fd = app_open_beneath(a->root, rel, 'f');
        if (fd >= 0) return fd;
        if (fd != -ENOENT && rc == -ENOENT) rc = fd;
    }
    return rc;
}

/* ---- restore reconcile (app.h) ------------------------------------------------------------- */

int app_reconcile_locked(sqlite3 *db, app_reconcile *r)
{
    memset(r, 0, sizeof *r);
    r->ops = r->imports = r->verify_runs = r->assets = -1;
    if (!db) return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT CASE WHEN json_valid(value) AND json_type(value) = 'object' THEN 1 ELSE 0 END,"
                           " CASE WHEN json_valid(value) AND json_type(value, '$.baseline.ops') = 'integer'"
                           "  AND json_type(value, '$.baseline.imports') = 'integer'"
                           "  AND json_type(value, '$.baseline.verify_runs') = 'integer'"
                           "  AND json_type(value, '$.baseline.assets') = 'integer' THEN 1 ELSE 0 END,"
                           " CASE WHEN json_valid(value) THEN json_extract(value, '$.baseline.ops') END,"
                           " CASE WHEN json_valid(value) THEN json_extract(value, '$.baseline.imports') END,"
                           " CASE WHEN json_valid(value) THEN json_extract(value, '$.baseline.verify_runs') END,"
                           " CASE WHEN json_valid(value) THEN json_extract(value, '$.baseline.assets') END"
                           " FROM settings WHERE key = '" APP_RECONCILE_KEY "'",
                           -1, &st, NULL) != SQLITE_OK) {
        r->needed = 1; /* fail closed */
        return -1;
    }
    int s = sqlite3_step(st), rc = 0;
    if (s == SQLITE_ROW) {
        r->needed = 1;
        if (sqlite3_column_int(st, 1)) {
            r->baseline = 1;
            r->ops = sqlite3_column_int64(st, 2);
            r->imports = sqlite3_column_int64(st, 3);
            r->verify_runs = sqlite3_column_int64(st, 4);
            r->assets = sqlite3_column_int64(st, 5);
        }
    } else if (s != SQLITE_DONE) {
        r->needed = 1;
        rc = -1;
    }
    sqlite3_finalize(st);
    return rc;
}

long long app_live_work(sqlite3 *db, const app_reconcile *b, char *why, size_t cap)
{
    if (why && cap) why[0] = '\0';
    if (!db) return -1;
    sqlite3_stmt *st = NULL;
    /* imports.seq, ops.id, verify_runs.id and assets.id only grow (INTEGER PRIMARY KEY of rows
     * that are never renumbered): work at or below a baseline was recorded before it. */
    if (sqlite3_prepare_v2(db,
                           "SELECT (SELECT count(*) FROM imports WHERE state = 'running' AND seq <= ?1),"
                           " (SELECT count(*) FROM ops WHERE state IN ('queued', 'running', 'retrying', 'blocked') AND id <= ?2),"
                           " (SELECT count(*) FROM verify_runs WHERE state IN ('running', 'paused') AND id <= ?3),"
                           " (SELECT count(*) FROM assets WHERE copy_of IS NULL AND tier = '' AND import_id IS NOT NULL"
                           "   AND id <= ?4)",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    const long long all = 0x7fffffffffffffffLL;
    int has = b && b->baseline;
    sqlite3_bind_int64(st, 1, has ? b->imports : all);
    sqlite3_bind_int64(st, 2, has ? b->ops : all);
    sqlite3_bind_int64(st, 3, has ? b->verify_runs : all);
    sqlite3_bind_int64(st, 4, has ? b->assets : all);
    long long n = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        long long im = sqlite3_column_int64(st, 0), op = sqlite3_column_int64(st, 1);
        long long vr = sqlite3_column_int64(st, 2), un = sqlite3_column_int64(st, 3);
        n = im + op + vr + un;
        if (n > 0 && why && cap)
            snprintf(why, cap, "work in progress (imports %lld, storage ops %lld, verify runs %lld, unstored %lld)",
                     im, op, vr, un);
    }
    sqlite3_finalize(st);
    return n;
}
