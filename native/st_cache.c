/* st_cache.c - GET /api/storage/cache, POST /api/storage/cache/evict (API.md 8.5, STORAGE.md 6)
 * and GET/PUT /api/storage/temp. The files under ROOT/cache are the truth (as in
 * internal/cache: an entry's LRU clock is its mtime); cache_entries supplies pins. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const kinds[5] = {"thumbs", "previews", "embedded", "originals", "proxies"};

typedef struct centry { char *rel; int64_t size; time_t mtime; } centry;
typedef struct cwalk { centry *e; size_t n, cap; long long bytes, count; int collect; } cwalk;

static int cw_add(const char *rel, int64_t size, time_t mtime, void *user) {
    cwalk *w = user;
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    if (base[0] == '.' || !strncmp(base, "st-", 3)) return 0; /* temp and staging files are not entries */
    w->bytes += size;
    w->count++;
    if (!w->collect) return 0;
    if (w->n == w->cap) {
        size_t nc = w->cap ? w->cap * 2 : 256;
        centry *ne = realloc(w->e, nc * sizeof *ne);
        if (!ne) return -ENOMEM;
        w->e = ne;
        w->cap = nc;
    }
    if (!(w->e[w->n].rel = strdup(rel))) return -ENOMEM;
    w->e[w->n].size = size;
    w->e[w->n].mtime = mtime;
    w->n++;
    return 0;
}

static void cw_free(cwalk *w) {
    for (size_t i = 0; i < w->n; i++) free(w->e[i].rel);
    free(w->e);
    memset(w, 0, sizeof *w);
}

/* Walks ROOT/cache/<kind> (a missing directory is an empty kind). rel paths include the kind. */
static int walk_kind(int cachefd, const char *kind, cwalk *w) {
    if (cachefd < 0) return 0;
    int64_t sz;
    int dfd = st_open_dir(cachefd, kind);
    if (dfd == -ENOENT) return 0;
    if (dfd < 0) return dfd;
    close(dfd);
    (void)sz;
    return st_walk(cachefd, kind, 0, cw_add, NULL, w);
}

static int dir_walk_total(int fd, long long *bytes, long long *count) {
    cwalk w;
    memset(&w, 0, sizeof w);
    int r = fd >= 0 ? st_walk(fd, "", 0, cw_add, NULL, &w) : 0;
    *bytes = w.bytes;
    *count = w.count;
    return r;
}

static void disk_json(st_state *st, sb *b, const char *name, const char *rel) {
    int fd = st_sub_dir(st, rel, 0);
    int64_t fr = 0, tot = 0;
    sb_printf(b, "\"%s\":{\"path\":", name);
    char *path = NULL;
    if (asprintf(&path, "%s/%s", st->root, rel) < 0) path = NULL;
    sb_jstr(b, path);
    free(path);
    if (fd >= 0 && st_free_space(fd, &fr, &tot) == 0) sb_printf(b, ",\"free_bytes\":%lld,\"total_bytes\":%lld}", (long long)fr, (long long)tot);
    else sb_puts(b, ",\"free_bytes\":null,\"total_bytes\":null}");
    if (fd >= 0) close(fd);
}

int st_h_cache_get(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    int cachefd = st_sub_dir(st, "cache", 0);
    st_settings set;
    pthread_mutex_lock(&st->a->mu);
    st_settings_locked(st->a->db, &set);
    long long pinned[5] = {0};
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(st->a->db, "SELECT kind, ifnull(sum(bytes),0) FROM cache_entries WHERE pins > 0 GROUP BY kind", -1, &s, NULL) == SQLITE_OK)
        while (sqlite3_step(s) == SQLITE_ROW)
            for (int i = 0; i < 5; i++)
                if (!strcmp(kinds[i], (const char *)sqlite3_column_text(s, 0))) pinned[i] = sqlite3_column_int64(s, 1);
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"kinds\":[");
    int err = 0;
    for (int i = 0; i < 5 && !err; i++) {
        cwalk w;
        memset(&w, 0, sizeof w);
        err = walk_kind(cachefd, kinds[i], &w);
        sb_printf(&b, "%s{\"kind\":\"%s\",\"bytes\":%lld,\"count\":%lld,\"cap_bytes\":", i ? "," : "", kinds[i], w.bytes, w.count);
        if (i == 0) sb_puts(&b, "null");
        else sb_printf(&b, "%lld", set.cap[i]);
        sb_printf(&b, ",\"pinned_bytes\":%lld,\"evictable\":%s}", pinned[i], i ? "true" : "false");
    }
    if (cachefd >= 0) close(cachefd);
    long long ib = 0, ic = 0;
    int inboxfd = st_sub_dir(st, "inbox", 0);
    if (!err) err = dir_walk_total(inboxfd, &ib, &ic);
    if (inboxfd >= 0) close(inboxfd);
    if (err) { sb_free(&b); return st_internal(res, "cache: walking"); }
    /* paused belongs to the importer (not visible to the storage engine): reported false */
    sb_printf(&b, "],\"inbox\":{\"bytes\":%lld,\"count\":%lld,\"min_free_bytes\":%lld,\"paused\":false},\"disks\":{", ib, ic, set.inbox_min_free);
    disk_json(st, &b, "state", "state");
    sb_puts(&b, ",");
    disk_json(st, &b, "cache", "cache");
    sb_puts(&b, "}}");
    return st_send(res, 200, &b);
}

static int cmp_lru(const void *x, const void *y) {
    const centry *a = x, *b = y;
    if (a->mtime != b->mtime) return a->mtime < b->mtime ? -1 : 1;
    return strcmp(a->rel, b->rel);
}

int st_h_cache_evict(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"kinds", "target_bytes", NULL};
    const char *bad = NULL;
    const sj *ks = sj_get(b, "kinds"), *tb = sj_get(b, "target_bytes");
    int rc = 0, sel[5] = {0};
    long long target = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    if (!ks || ks->t != SJ_ARR || !ks->n) { rc = st_bad(res, "kinds", "kinds must be a non-empty list"); goto out; }
    for (size_t i = 0; i < ks->n; i++) {
        int k = -1;
        for (int j = 0; j < 5 && ks->v[i].t == SJ_STR; j++)
            if (!strcmp(kinds[j], ks->v[i].s)) k = j;
        if (k <= 0) { rc = st_bad(res, "kinds", k == 0 ? "thumbnails are never evicted" : "unknown cache kind"); goto out; }
        sel[k] = 1;
    }
    if (tb && tb->t != SJ_NULL) {
        if (tb->t != SJ_NUM || !tb->is_int || tb->i < 0) { rc = st_bad(res, "target_bytes", "target_bytes must be >= 0"); goto out; }
        target = tb->i;
    }
    int cachefd = st_sub_dir(st, "cache", 0);
    long long freed[5] = {0}, total = 0;
    int err = 0;
    for (int k = 1; k < 5 && !err; k++) {
        if (!sel[k] || cachefd < 0) continue;
        cwalk w;
        memset(&w, 0, sizeof w);
        w.collect = 1;
        err = walk_kind(cachefd, kinds[k], &w);
        if (!err && w.n) qsort(w.e, w.n, sizeof *w.e, cmp_lru);
        long long usage = w.bytes;
        for (size_t i = 0; i < w.n && !err && usage > target; i++) {
            const char *base = strrchr(w.e[i].rel, '/');
            base = base ? base + 1 : w.e[i].rel;
            pthread_mutex_lock(&st->a->mu);
            sqlite3_stmt *s = NULL;
            long long pins = 0;
            if (sqlite3_prepare_v2(st->a->db, "SELECT pins FROM cache_entries WHERE kind = ? AND key = ?", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_text(s, 1, kinds[k], -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 2, base, -1, SQLITE_STATIC);
                if (sqlite3_step(s) == SQLITE_ROW) pins = sqlite3_column_int64(s, 0);
            }
            sqlite3_finalize(s);
            if (pins > 0) { pthread_mutex_unlock(&st->a->mu); continue; } /* a pinned entry is never evicted (I5) */
            int r = st_remove(cachefd, w.e[i].rel);
            if (!r) {
                s = NULL;
                if (sqlite3_prepare_v2(st->a->db, "DELETE FROM cache_entries WHERE kind = ? AND key = ?", -1, &s, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(s, 1, kinds[k], -1, SQLITE_STATIC);
                    sqlite3_bind_text(s, 2, base, -1, SQLITE_STATIC);
                    sqlite3_step(s);
                }
                sqlite3_finalize(s);
                if (k == 3) { /* an evicted original: the asset has no local copy any more */
                    s = NULL;
                    char sha[65];
                    snprintf(sha, sizeof sha, "%.64s", base);
                    uint8_t raw[32];
                    if (st_unhex(sha, raw, 32) == 0 &&
                        sqlite3_prepare_v2(st->a->db, "UPDATE assets SET local_state = 'none' WHERE sha256 = ? AND local_state = 'cached'",
                                           -1, &s, NULL) == SQLITE_OK) {
                        sqlite3_bind_blob(s, 1, raw, 32, SQLITE_TRANSIENT);
                        sqlite3_step(s);
                    }
                    sqlite3_finalize(s);
                }
                usage -= w.e[i].size;
                freed[k] += w.e[i].size;
                total += w.e[i].size;
            } else if (r != -ENOENT) {
                err = r;
            }
            pthread_mutex_unlock(&st->a->mu);
        }
        cw_free(&w);
    }
    if (cachefd >= 0) close(cachefd);
    if (err) { rc = st_internal(res, "cache evict"); goto out; }
    sb o;
    sb_init(&o);
    sb_printf(&o, "{\"freed_bytes\":%lld,\"by_kind\":{", total);
    for (int k = 1, n = 0; k < 5; k++)
        if (sel[k]) sb_printf(&o, "%s\"%s\":%lld", n++ ? "," : "", kinds[k], freed[k]);
    sb_puts(&o, "}}");
    rc = st_send(res, 200, &o);
out:
    sj_free(b);
    return rc;
}

/* ---- temporary directory ------------------------------------------------------------------- */

static const char scope[] =
    "Effective runtime directory for temporary var files (backup/restore staging and validation, cache staging, "
    "RAW preview renders, scan thumbnails, and metadata staging). Durable state (catalog, config, jobs, inbox) stays "
    "in STATE and cached renditions stay in CACHE; changing this does not delete or move existing files. The native "
    "engine accepts only ROOT/temp or a folder below it.";

/* Checks a temp path: 0 ok, else a reason in why. Opens nothing outside ROOT/temp. */
static int temp_check(st_state *st, const char *path, char *why, size_t cap, int *fd_out) {
    if (fd_out) *fd_out = -1;
    if (!path || path[0] != '/' || !path[1] || !st_rel_ok(path + 1, 1)) { snprintf(why, cap, "path must be a clean absolute path"); return -1; }
    size_t rl = strlen(st->root);
    if (strncmp(path, st->root, rl) || path[rl] != '/' ||
        (strcmp(path + rl + 1, "temp") && strncmp(path + rl + 1, "temp/", 5)) || !st_rel_ok(path + rl + 1, 0)) {
        snprintf(why, cap, "path must be ROOT/temp or a folder below it (no external trees)");
        return -1;
    }
    int fd = st_sub_dir(st, path + rl + 1, 0);
    if (fd < 0) { snprintf(why, cap, "path is not an existing directory (%s)", st_strerror(fd)); return -1; }
    if (faccessat(fd, ".", W_OK, AT_EACCESS) < 0) { close(fd); snprintf(why, cap, "path is not writable"); return -1; }
    if (fd_out) *fd_out = fd;
    else close(fd);
    return 0;
}

static int temp_body(st_state *st, sb *b) {
    char def[PATH_MAX + 8], why[160] = "";
    snprintf(def, sizeof def, "%s/temp", st->root);
    pthread_mutex_lock(&st->a->mu);
    char *conf = st_setting_locked(st->a->db, "native.temp_dir");
    pthread_mutex_unlock(&st->a->mu);
    const char *env = getenv("OKPHOTOS_TEMP");
    const char *eff = def, *src = "default";
    int overridden = 0, restart = 0, fd = -1;
    char fallback[200] = "";
    if (env && *env) {
        if (temp_check(st, env, why, sizeof why, &fd) == 0) {
            eff = env;
            src = "env";
            overridden = 1;
            restart = strcmp(conf ? conf : def, env) != 0;
        } else {
            snprintf(fallback, sizeof fallback, "OKPHOTOS_TEMP ignored: %s", why);
        }
    }
    if (!overridden && conf) {
        if (temp_check(st, conf, why, sizeof why, &fd) == 0) {
            eff = conf;
            src = "config";
        } else {
            snprintf(fallback, sizeof fallback, "%s", why);
        }
    }
    if (fd < 0) {
        int dfd = st_sub_dir(st, "temp", 1);
        if (dfd >= 0) {
            if (faccessat(dfd, ".", W_OK, AT_EACCESS) == 0) fd = dfd;
            else close(dfd);
        }
        if (strcmp(src, "env") && strcmp(src, "config")) eff = def;
    }
    sb_puts(b, "{\"effective_path\":");
    sb_jstr(b, eff);
    sb_puts(b, ",\"configured_path\":");
    sb_jstr(b, conf);
    sb_puts(b, ",\"default_path\":");
    sb_jstr(b, def);
    sb_printf(b, ",\"source\":\"%s\",\"override_env\":\"OKPHOTOS_TEMP\",\"override_flag\":\"--temp\",\"overridden\":%s,"
                 "\"restart_required\":%s,\"writable\":%s,\"fallback_reason\":",
              src, overridden ? "true" : "false", restart ? "true" : "false", fd >= 0 ? "true" : "false");
    sb_jstr(b, fallback[0] ? fallback : NULL);
    int64_t fr, tot;
    if (fd >= 0 && st_free_space(fd, &fr, &tot) == 0) sb_printf(b, ",\"free_bytes\":%lld,\"total_bytes\":%lld", (long long)fr, (long long)tot);
    else sb_puts(b, ",\"free_bytes\":null,\"total_bytes\":null");
    sb_puts(b, ",\"scope\":");
    sb_jstr(b, scope);
    sb_puts(b, "}");
    if (fd >= 0) close(fd);
    free(conf);
    return 0;
}

int st_h_temp_get(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sb b;
    sb_init(&b);
    temp_body(st, &b);
    return st_send(res, 200, &b);
}

int st_h_temp_put(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"path", NULL};
    const char *bad = NULL;
    const sj *p = sj_get(b, "path");
    int rc;
    char why[160];
    if (!sj_has_only(b, keys, &bad)) rc = st_bad(res, bad, "unknown field");
    else if (!p) rc = st_bad(res, "path", "path is required (string or null)");
    else if (p->t != SJ_NULL && p->t != SJ_STR) rc = st_bad(res, "path", "path must be a string or null");
    else if (p->t == SJ_STR && temp_check(st, p->s, why, sizeof why, NULL)) rc = st_bad(res, "path", why);
    else {
        pthread_mutex_lock(&st->a->mu);
        int e = st_setting_put_locked(st->a->db, "native.temp_dir", p->t == SJ_STR ? p->s : NULL);
        pthread_mutex_unlock(&st->a->mu);
        if (e) rc = st_internal(res, "temp: saving");
        else {
            sb o;
            sb_init(&o);
            temp_body(st, &o);
            rc = st_send(res, 200, &o);
        }
    }
    sj_free(b);
    return rc;
}
