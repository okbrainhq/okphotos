/* st_rebuild.c - POST /api/storage/rebuild and /rebuild/install (st_rebuild.h; docs/API.md 8.8,
 * internal/reconcile/rebuild.go, internal/server/storageapi/rebuild.go).
 *
 * The rebuild reads every original under the two tier roots once (hashing it and describing it
 * with the import's first decode; renditions go to ROOT/cache), reads its sidecar, and builds a
 * candidate catalog in ROOT/state/catalog/rebuild/candidate.db with one asset per SHA-256: the copy
 * in the tier its sidecar's flag asks for, else the one with a sidecar, else the first. Nothing on
 * a root is written; the library keeps working meanwhile and is not changed. The candidate's
 * schema is the running catalog's (every migration applied; checked equal after the copy). */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_rebuild_int.h"
#include "go_setup.h"
#include "wire_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int st_rebuild_stage(int rbfd, const char *rebuild_id, const char *library_id, const char *sha, long long size, long long assets);

#define RB_DIR "state/catalog/rebuild"
#define RB_DIR_GO "catalog/rebuild" /* below STATE (storageapi RebuildDir) */

/* reconcile.NotRecovered, verbatim */
static const char *const not_recovered[] = {
    "collections and collection membership (sidecars do not carry them)",
    "saved filters and develop presets",
    "edit history: only the current edit of each photo comes back, as the one entry of its history",
    "marks, keywords and edits changed after the last apply (sidecars are written when a plan is applied)",
    "the marks and edit of a photo whose sidecar is missing, unreadable, of a newer format, or for other bytes: it comes "
    "back with no stars, no label, no edit, flagged pick when it is in the picked root and unflagged otherwise",
    "photos in the trash (the roots' trash directories are not read): they are not in the rebuilt catalog, and Empty "
    "trash still removes their files",
    "photos imported but not yet stored on the working root (they are only in STATE/inbox, without their names): import "
    "them again from their source",
    "where each photo was imported from (source_path, import_id) and the import history",
    "asset ids: the rebuilt catalog numbers the photos anew, so links to /api/assets/{id} change",
    "storage operations, batches, backup records and verify runs",
    "the settings stored in the catalog (root paths and config come from config.json instead)",
    "which of two copies of the same photo in both tiers was the catalog's: the copy in the tier its flag asks for is "
    "kept, the other is reported for verify",
    NULL};

/* the jobs a rebuild or its install waits for (storageapi catalogJobs; storage's own share slot 0) */
static const char *const other_catalog_jobs[] = {"import", "import_in_place", "backup", "restore", "catalog_rebuild", NULL};

/* ---- the rebuild directory ------------------------------------------------------------------- */

static int open_rbdir(st_state *st, int create) {
    if (st->go) return st_rbgo_open_dir(st, create);
    int fd = st_sub_dir(st, RB_DIR, create);
    if (fd >= 0 && create) fchmod(fd, 0700);
    return fd;
}
int st_rb_open_dir(st_state *st, int create) { return open_rbdir(st, create); }

/* the candidate's absolute path */
static void cand_path(st_state *st, char *out, size_t cap) {
    if (st->go) snprintf(out, cap, "%s/" RB_DIR_GO "/candidate.db", st->a->state_dir ? st->a->state_dir : "");
    else snprintf(out, cap, "%s/" RB_DIR "/candidate.db", st->root);
}
void st_rb_cand_path(st_state *st, char *out, size_t cap) { cand_path(st, out, cap); }

/* Removes what an earlier rebuild left: only the names a rebuild writes, never anything else. */
static void reset_rbdir(int rbfd) {
    /* rebuild.json first: a candidate without it is never installed */
    static const char *const names[] = {"rebuild.json", "rebuild.json.tmp", "candidate.db", "candidate.db-journal",
                                        "candidate.db-wal", "candidate.db-shm", "report.json", "report.json.tmp", NULL};
    for (int i = 0; names[i]; i++) unlinkat(rbfd, names[i], 0);
    fsync(rbfd);
}

static int staged(int rbfd) {
    struct stat fst;
    return fstatat(rbfd, "install.json", &fst, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT;
}
int st_rb_staged(int rbfd) { return staged(rbfd); }

/* rebuild.json: the complete candidate. 0 with the fields, 1 none, -1 unreadable (also one
 * okphotosd built: it records no SHA-256, size or count to check the file against). */
typedef st_rb_meta rbmeta;

static int meta_read(int rbfd, rbmeta *m) {
    memset(m, 0, sizeof *m);
    char buf[3 * PATH_MAX];
    size_t n = 0;
    int r = st_read_small(rbfd, "rebuild.json", buf, sizeof buf, &n);
    if (r == -ENOENT) return 1;
    if (r) return -1;
    sj *o = sj_parse(buf, n);
    const char *keys[] = {"rebuild_id", "library_id", "working", "picked", "sha256"};
    char *dst[] = {m->rebuild_id, m->library_id, m->working, m->picked, m->sha};
    size_t caps[] = {sizeof m->rebuild_id, sizeof m->library_id, sizeof m->working, sizeof m->picked, sizeof m->sha};
    int ok = o && o->t == SJ_OBJ;
    for (int i = 0; i < 5 && ok; i++) {
        const sj *v = sj_get(o, keys[i]);
        ok = v && v->t == SJ_STR && strlen(v->s) < caps[i];
        if (ok) snprintf(dst[i], caps[i], "%s", v->s);
    }
    const sj *sz = ok ? sj_get(o, "size") : NULL, *as = ok ? sj_get(o, "assets") : NULL;
    ok = ok && sz && sz->t == SJ_NUM && sz->is_int && as && as->t == SJ_NUM && as->is_int;
    if (ok) m->size = sz->i, m->assets = as->i;
    /* How much of the roots the candidate does not cover. A candidate that records no count (or
     * not a whole number >= 0) is never taken for a complete scan: -1, unknown. */
    const sj *ur = ok ? sj_get(o, "unread") : NULL;
    m->unread = ur && ur->t == SJ_NUM && ur->is_int && ur->i >= 0 ? ur->i : -1;
    sj_free(o);
    return ok ? 0 : -1;
}
int st_rb_meta_read(int rbfd, st_rb_meta *m) { return meta_read(rbfd, m); }

/* ---- the candidate's schema: a copy of the running catalog's ---------------------------------- */

static char *schema_text_locked(sqlite3 *db) {
    sb b;
    sb_init(&b);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT type, name, tbl_name, ifnull(sql, '') FROM sqlite_master WHERE name NOT LIKE 'sqlite\\_%' "
                               "ESCAPE '\\' ORDER BY type, name", -1, &s, NULL) != SQLITE_OK) return NULL;
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW)
        for (int i = 0; i < 4; i++) {
            sb_puts(&b, (const char *)sqlite3_column_text(s, i));
            sb_putn(&b, "\x1f", 1);
        }
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) { sb_free(&b); return NULL; }
    return sb_take(&b);
}

typedef struct strs { char **v; size_t n, cap; } strs;
static int strs_add(strs *l, const char *s) {
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 64;
        char **nv = realloc(l->v, nc * sizeof *nv);
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    return (l->v[l->n++] = st_dup(s ? s : "")) ? 0 : -1;
}
static void strs_free(strs *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    memset(l, 0, sizeof *l);
}

static int exec1(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL); }

/* Creates the candidate at path (which must not exist) with the running catalog's schema,
 * migrations rows, user_version and the settings of a rebuilt catalog. NULL with why on error. */
static sqlite3 *make_candidate(st_state *st, int rbfd, const char *path, const char *working, const char *picked, char *why,
                               size_t cap) {
    app *a = st->a;
    strs sql = {0}, mig = {0};
    char *live_schema = NULL, *config = NULL, *backup = NULL;
    long long uv = -1;
    int err = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(a->db, "SELECT sql FROM sqlite_master WHERE sql IS NOT NULL AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' "
                                  "ORDER BY rowid", -1, &s, NULL) == SQLITE_OK) {
        while (!err && sqlite3_step(s) == SQLITE_ROW) err = strs_add(&sql, (const char *)sqlite3_column_text(s, 0));
    } else err = -1;
    sqlite3_finalize(s);
    s = NULL;
    if (!err && sqlite3_prepare_v2(a->db, "SELECT version, name, sha256, applied_at FROM schema_migrations ORDER BY version", -1, &s, NULL) == SQLITE_OK) {
        while (!err && sqlite3_step(s) == SQLITE_ROW)
            for (int i = 0; i < 4 && !err; i++) err = strs_add(&mig, (const char *)sqlite3_column_text(s, i));
    } else err = -1;
    sqlite3_finalize(s);
    int ok;
    if (!err) uv = st_scalar_locked(a->db, "PRAGMA user_version", 0, &ok);
    if (!err) live_schema = schema_text_locked(a->db);
    config = st_setting_locked(a->db, "config");
    backup = st_setting_locked(a->db, "root.backup");
    pthread_mutex_unlock(&a->mu);
    sqlite3 *db = NULL;
    if (err || !live_schema || uv < 0) { snprintf(why, cap, "reading the catalog's schema"); goto fail; }
    struct stat fst;
    if (fstatat(rbfd, "candidate.db", &fst, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) {
        snprintf(why, cap, "the candidate exists already");
        goto fail;
    }
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        snprintf(why, cap, "creating the candidate");
        goto fail;
    }
    APP_SQLITE_NO_PERSIST_WAL(db);
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 5000);
    /* the file exists once a statement ran; make it private before anything is in it */
    if (exec1(db, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; PRAGMA foreign_keys=OFF; PRAGMA legacy_alter_table=ON; "
                  "CREATE TABLE okphotos_rebuild_probe(x); DROP TABLE okphotos_rebuild_probe;") != SQLITE_OK) {
        snprintf(why, cap, "creating the candidate: %s", sqlite3_errmsg(db));
        goto fail;
    }
    int fd = openat(rbfd, "candidate.db", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || fchmod(fd, 0600) < 0) {
        if (fd >= 0) close(fd);
        snprintf(why, cap, "making the candidate private");
        goto fail;
    }
    close(fd);
    int rc = exec1(db, "BEGIN IMMEDIATE");
    for (size_t i = 0; i < sql.n && rc == SQLITE_OK; i++) rc = exec1(db, sql.v[i]);
    for (size_t i = 0; i + 3 < mig.n && rc == SQLITE_OK; i += 4) {
        rc = sqlite3_prepare_v2(db, "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?,?,?,?)", -1, &s, NULL);
        if (rc != SQLITE_OK) break;
        sqlite3_bind_int64(s, 1, atoll(mig.v[i]));
        for (int k = 1; k < 4; k++) sqlite3_bind_text(s, k + 1, mig.v[i + (size_t)k], -1, SQLITE_STATIC);
        rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
        sqlite3_finalize(s);
    }
    char pv[64];
    snprintf(pv, sizeof pv, "PRAGMA user_version=%lld", uv);
    if (rc == SQLITE_OK) rc = exec1(db, pv);
    const char *keys[] = {"library_id", "root.working", "root.picked", "root.backup", "config"};
    const char *vals[] = {st->a->library_id, working, picked, backup, config};
    for (int i = 0; i < 5 && rc == SQLITE_OK; i++) {
        if (!vals[i]) continue;
        rc = sqlite3_prepare_v2(db, "INSERT INTO settings(key, value) VALUES(?, ?)", -1, &s, NULL);
        if (rc != SQLITE_OK) break;
        sqlite3_bind_text(s, 1, keys[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(s, 2, vals[i], -1, SQLITE_STATIC);
        rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
        sqlite3_finalize(s);
    }
    if (rc == SQLITE_OK) rc = exec1(db, "COMMIT");
    if (rc != SQLITE_OK) {
        snprintf(why, cap, "copying the schema: %s", sqlite3_errmsg(db));
        exec1(db, "ROLLBACK");
        goto fail;
    }
    exec1(db, "PRAGMA legacy_alter_table=OFF; PRAGMA foreign_keys=ON;");
    char *cand_schema = schema_text_locked(db);
    int same = cand_schema && !strcmp(cand_schema, live_schema);
    free(cand_schema);
    s = NULL;
    int fk_ok = sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    if (!same || !fk_ok) {
        snprintf(why, cap, "the candidate's schema is not the catalog's");
        goto fail;
    }
    strs_free(&sql);
    strs_free(&mig);
    free(live_schema);
    free(config);
    free(backup);
    return db;
fail:
    sqlite3_close(db);
    strs_free(&sql);
    strs_free(&mig);
    free(live_schema);
    free(config);
    free(backup);
    return NULL;
}

/* ---- the job -------------------------------------------------------------------------------- */

typedef st_rb_arg rbarg;

static void rbarg_destroy(void *p) {
    rbarg *r = p;
    if (!r) return;
    st_slot_release(r->st, 0, r->token);
    free(r);
}
void st_rb_arg_destroy(void *p) { rbarg_destroy(p); }

/* The root is still the library's (an unmounted root reads as empty): 0, else not. */
static int root_lost(const st_root *r, const char *library_id, const char *role) {
    if (r->od) return st_rbgo_root_lost(r);
    return st_marker_check(r->fd, library_id, role, NULL);
}

typedef struct rfile {
    int role; /* 0 working, 1 picked */
    char *rel;
    int64_t size;
} rfile;

typedef struct rlist { rfile *v; size_t n, cap; int bad; } rlist;

typedef struct walkctx { rlist *l; int role; ok_job *job; strs *failed_rel; strs *failed_why; int walk_err; int quiet; } walkctx;
/* (an okdisk:// root lists regular files only: the server never follows or reports a link) */

static int rl_add(rlist *l, int role, const char *rel, int64_t size) {
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 256;
        rfile *nv = realloc(l->v, nc * sizeof *nv);
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    rfile *f = &l->v[l->n];
    f->role = role;
    f->size = size;
    if (!(f->rel = st_dup(rel))) return -1;
    l->n++;
    return 0;
}

static int is_part_rel(const char *rel) {
    const char *b = strrchr(rel, '/');
    b = b ? b + 1 : rel;
    return b[0] == '.' && strstr(b, ".part-") != NULL;
}

static int walk_cb(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    walkctx *w = user;
    if (w->job && ok_job_cancelled(w->job)) return ST_E_CANCEL;
    if (is_part_rel(rel) || st_ignored_rel(rel) || st_is_sidecar_rel(rel)) return 0;
    return rl_add(w->l, w->role, rel, size) ? -ENOMEM : 0;
}

/* an entry that could not be examined ends the rebuild (as fsx's Walk error does in Go); a
 * symbolic link or special file is listed as failed and never followed */
static int walk_bad(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    walkctx *w = user;
    if (size < 0) { w->walk_err = 1; return 0; }
    /* a Go library: fsx's Walk passes regular files only, so okphotosd's report has no such entry */
    if (w->quiet || st_ignored_rel(rel) || st_is_sidecar_rel(rel)) return 0;
    if (strs_add(w->failed_rel, rel) || strs_add(w->failed_why, w->role ? "picked" : "working")) return -ENOMEM;
    return 0;
}

/* report entries */
typedef struct rent { int role; char *path, *reason; long long asset_id; } rent;
typedef struct rents { rent *v; size_t n, cap; } rents;
static int re_add(rents *l, int role, const char *path, const char *reason, long long id) {
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 16;
        rent *nv = realloc(l->v, nc * sizeof *nv);
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    rent *e = &l->v[l->n++];
    e->role = role;
    e->path = st_dup(path);
    e->reason = st_dup(reason);
    e->asset_id = id;
    return e->path && e->reason ? 0 : -1;
}
static void re_free(rents *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i].path), free(l->v[i].reason);
    free(l->v);
    memset(l, 0, sizeof *l);
}
static int re_cmp_path(const void *x, const void *y) { return strcmp(((const rent *)x)->path, ((const rent *)y)->path); }

/* Go marshals the report through a map: keys sorted, file entries {"asset_id"?, "path", "reason"?, "root"} */
static void re_json(sb *b, const rents *l) {
    sb_puts(b, "[");
    for (size_t i = 0; i < l->n; i++) {
        const rent *e = &l->v[i];
        sb_puts(b, i ? ",{" : "{");
        if (e->asset_id) sb_printf(b, "\"asset_id\":%lld,", e->asset_id);
        sb_puts(b, "\"path\":");
        sb_jstr(b, e->path);
        if (e->reason[0]) {
            sb_puts(b, ",\"reason\":");
            sb_jstr(b, e->reason);
        }
        sb_printf(b, ",\"root\":\"%s\"}", e->role ? "picked" : "working");
    }
    sb_puts(b, "]");
}

/* The report (reconcile.RebuildReport as RebuildResult marshals it: keys sorted). max 0: whole;
 * else every list is cut to its first max entries ((size_t)-1: none) and "truncated" gives the
 * full counts. malloc'd or NULL. */
typedef struct rbrep {
    long long assets, by_tier[2], edited, folders, used, stacks, unread;
    const rents *damaged, *dups, *failed, *no_sidecar, *renamed;
    const char *lib, *picked, *working, *rid;
    int go;
} rbrep;

static void re_json_cut(sb *b, const rents *l, size_t max) {
    rents part = *l;
    if (max == (size_t)-1) part.n = 0;
    else if (max && part.n > max) part.n = max;
    re_json(b, &part);
}

static char *report_json(const rbrep *r, size_t max) {
    static const char *const roles[2] = {"working", "picked"};
    sb rep;
    sb_init(&rep);
    sb_printf(&rep, "{\"assets\":%lld,\"by_tier\":{", r->assets);
    int nt = 0;
    for (int i = 1; i >= 0; i--) /* sorted keys: picked, working */
        if (r->by_tier[i]) sb_printf(&rep, "%s\"%s\":%lld", nt++ ? "," : "", roles[i], r->by_tier[i]);
    sb_puts(&rep, "},\"damaged\":");
    re_json_cut(&rep, r->damaged, max);
    sb_puts(&rep, ",\"duplicates\":");
    re_json_cut(&rep, r->dups, max);
    sb_printf(&rep, ",\"edited\":%lld,\"failed\":", r->edited);
    re_json_cut(&rep, r->failed, max);
    sb_printf(&rep, ",\"folders\":%lld,\"library_id\":\"%s\",\"no_sidecar\":", r->folders, r->lib);
    re_json_cut(&rep, r->no_sidecar, max);
    sb_puts(&rep, ",\"not_recovered\":[");
    for (int i = 0; not_recovered[i]; i++) {
        if (i) sb_puts(&rep, ",");
        sb_jstr(&rep, not_recovered[i]);
    }
    sb_puts(&rep, "],\"picked\":");
    sb_jstr(&rep, r->picked);
    sb_printf(&rep, ",\"rebuild_id\":\"%s\",\"renamed\":", r->rid);
    re_json_cut(&rep, r->renamed, max);
    sb_printf(&rep, ",\"sidecars_used\":%lld,\"stacks\":%lld,", r->used, r->stacks);
    if (max)
        sb_printf(&rep, "\"truncated\":{\"damaged\":%zu,\"duplicates\":%zu,\"failed\":%zu,\"no_sidecar\":%zu,\"renamed\":%zu},",
                  r->damaged->n, r->dups->n, r->failed->n, r->no_sidecar->n, r->renamed->n);
    if (r->go) sb_printf(&rep, "\"unread\":%lld,", r->unread); /* (native addition: 0 = every file was read and catalogued) */
    sb_puts(&rep, "\"working\":");
    sb_jstr(&rep, r->working);
    sb_puts(&rep, "}");
    return sb_take(&rep);
}

/* a set of folded names */
typedef struct nset { char **t; size_t cap, n; } nset;
static uint64_t nfnv(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}
static int nset_has(nset *s, const char *k) {
    if (!s->cap) return 0;
    for (size_t j = nfnv(k) & (s->cap - 1); s->t[j]; j = (j + 1) & (s->cap - 1))
        if (!strcmp(s->t[j], k)) return 1;
    return 0;
}
static int nset_put(nset *s, const char *k) {
    if ((s->n + 1) * 2 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        char **nt = calloc(nc, sizeof *nt);
        if (!nt) return -1;
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->t[i]) continue;
            size_t j = nfnv(s->t[i]) & (nc - 1);
            while (nt[j]) j = (j + 1) & (nc - 1);
            nt[j] = s->t[i];
        }
        free(s->t);
        s->t = nt;
        s->cap = nc;
    }
    size_t j = nfnv(k) & (s->cap - 1);
    while (s->t[j]) j = (j + 1) & (s->cap - 1);
    if (!(s->t[j] = st_dup(k))) return -1;
    s->n++;
    return 0;
}
static void nset_free(nset *s) {
    for (size_t i = 0; i < s->cap; i++) free(s->t[i]);
    free(s->t);
    memset(s, 0, sizeof *s);
}

/* one original read in phase 2 */
typedef struct rread {
    st_found f;
    st_scread sr;
    size_t first;  /* index of the first read with these bytes (grouping) */
    size_t gs, ge; /* for that first read: its group in the sorted order, [gs, ge) */
} rread;

static int rread_cmp(const void *x, const void *y) {
    const rread *a = *(rread *const *)x, *b = *(rread *const *)y;
    int c = memcmp(a->f.sha, b->f.sha, 32);
    if (c) return c;
    return (a > b) - (a < b);
}

/* the score of a copy: the tier its sidecar's flag asks for, then a sidecar, then the picked root */
static int score(const rread *x) {
    int s = 0;
    if (x->sr.usable) {
        s += 2;
        int want = !strcmp(x->sr.sc.flag, "pick");
        if ((!strcmp(x->f.role, "picked")) == want) s += 4;
    } else if (!strcmp(x->f.role, "picked")) {
        s++;
    }
    return s;
}

static void progress(ok_job *job, size_t done, size_t total, const char *role, const char *rel) {
    char m[200];
    snprintf(m, sizeof m, "%s:%s", role, rel ? rel : "");
    ok_job_progress(job, (unsigned)done, (unsigned)total, m);
}

/* ends the job: a failure ("code: text") or cancelled; the candidate never survives either */
static int rb_end(ok_job *job, int rbfd, const char *code, const char *msg) {
    if (rbfd >= 0) reset_rbdir(rbfd);
    if (!code) return 1; /* cancelled */
    char m[256];
    snprintf(m, sizeof m, "%s: %s", code, msg);
    wire_job_fail(job, code, "%s", msg);
    ok_job_progress(job, 0, 0, m);
    fprintf(stderr, "storage: rebuild: %s\n", m);
    return -1;
}

static int rebuild_fn(ok_job *job, void *arg) {
    rbarg *ra = arg;
    st_state *st = ra->st;
    const char *roles[2] = {"working", "picked"};
    const char *paths[2] = {ra->working, ra->picked};
    wire_job_unit(job, "files"); /* reconcile Rebuild */
    st_root roots[2];
    memset(roots, 0, sizeof roots);
    roots[0].fd = roots[1].fd = -1;
    int rbfd = -1, rc = -1;
    sqlite3 *db = NULL;
    rlist files = {0};
    strs bad_rel = {0}, bad_role = {0};
    rread *reads = NULL, **order = NULL;
    size_t nreads = 0;
    rents no_sidecar = {0}, damaged = {0}, dups = {0}, renamed = {0}, failed = {0};
    nset taken = {0};
    char why[256] = "";
    const char *lib = ra->library_id; /* the library of the roots' markers (the catalog's, when there is one) */
    long long unread = 0;             /* files that could not be read or judged: the candidate is partial */
    for (int i = 0; i < 2; i++) {
        if (st->go) st_rbgo_open_root(st, roles[i], paths[i], lib, &roots[i]);
        else st_root_resolve(st, roles[i], paths[i], lib, &roots[i]);
        if (roots[i].state != ST_ONLINE) {
            snprintf(why, sizeof why, "the %s root is not online", roles[i]);
            rc = rb_end(job, -1, "root_offline", why);
            goto out;
        }
    }
    if ((rbfd = open_rbdir(st, 1)) < 0) { rc = rb_end(job, -1, "io_error", "cannot open state/catalog/rebuild"); goto out; }
    if (staged(rbfd)) {
        close(rbfd);
        rbfd = -1;
        rc = rb_end(job, -1, "conflict", "a rebuilt catalog is staged for install; restart the daemon to install it");
        goto out;
    }
    reset_rbdir(rbfd);
    char cand[PATH_MAX + 64];
    cand_path(st, cand, sizeof cand);
    db = st->go ? st_rbgo_make_candidate(st, rbfd, cand, lib, ra->working, ra->picked, why, sizeof why)
                : make_candidate(st, rbfd, cand, ra->working, ra->picked, why, sizeof why);
    if (!db) {
        rc = rb_end(job, rbfd, "internal_error", why);
        goto out;
    }
    /* 1. list both roots */
    for (int i = 0; i < 2; i++) {
        walkctx w = {&files, i, job, &bad_rel, &bad_role, 0, st->go};
        int r = st_t_walk(&roots[i], "", 1, walk_cb, walk_bad, &w);
        if (r == ST_E_CANCEL) { rc = rb_end(job, rbfd, NULL, NULL); goto out; }
        if (r || w.walk_err) {
            snprintf(why, sizeof why, "the %s root cannot be listed to the end", roles[i]);
            rc = rb_end(job, rbfd, r == ST_E_OFFLINE || root_lost(&roots[i], lib, roles[i]) ? "root_offline" : "io_error", why);
            goto out;
        }
    }
    for (size_t i = 0; i < bad_rel.n; i++)
        if (re_add(&failed, !strcmp(bad_role.v[i], "picked"), bad_rel.v[i], "not a regular file (a symbolic link or a special file); not read", 0)) {
            rc = rb_end(job, rbfd, "internal_error", "out of memory");
            goto out;
        }
    size_t total = files.n;
    st_cat cat = {db, NULL, NULL, NULL, job, 0};
    /* 2. read every original once, with its sidecar */
    reads = calloc(total ? total : 1, sizeof *reads);
    if (!reads) { rc = rb_end(job, rbfd, "internal_error", "out of memory"); goto out; }
    for (size_t i = 0; i < total; i++) {
        rfile *fl = &files.v[i];
        const char *role = roles[fl->role];
        if (ok_job_cancelled(job)) { rc = rb_end(job, rbfd, NULL, NULL); goto out; }
        progress(job, i, total * 2, role, fl->rel);
        if (!strchr(fl->rel, '/')) {
            re_add(&failed, fl->role, fl->rel, "at the top of the root; photos live in folders", 0);
            continue;
        }
        rread *x = &reads[nreads];
        int r = st->go ? st_rbgo_fetch(st, job, &roots[fl->role], fl->rel, &x->f)
                       : st_cat_fetch(&cat, roots[fl->role].fd, role, fl->rel, 1, &x->f);
        if (r == ST_E_CANCEL) { st_found_free(&x->f); rc = rb_end(job, rbfd, NULL, NULL); goto out; }
        if (r) {
            st_found_free(&x->f);
            if (r == ST_E_OFFLINE || root_lost(&roots[fl->role], lib, role)) {
                snprintf(why, sizeof why, "the %s root went offline", role);
                rc = rb_end(job, rbfd, "root_offline", why);
                goto out;
            }
            re_add(&failed, fl->role, fl->rel, st_strerror(r), 0);
            unread++;
            continue;
        }
        if (x->f.size == 0) {
            st_found_free(&x->f);
            re_add(&damaged, fl->role, fl->rel, "empty: not catalogued", 0);
            continue;
        }
        r = st_sc_read_root(&roots[fl->role], fl->rel, x->f.sha, &x->sr);
        if (r) {
            char m[160];
            snprintf(m, sizeof m, "reading its sidecar: %s", st_strerror(r));
            st_found_free(&x->f);
            if (r == ST_E_OFFLINE || root_lost(&roots[fl->role], lib, role)) {
                snprintf(why, sizeof why, "the %s root went offline", role);
                rc = rb_end(job, rbfd, "root_offline", why);
                goto out;
            }
            re_add(&failed, fl->role, fl->rel, m, 0);
            unread++;
            continue;
        }
        /* renditions now, while the bytes are known (keyed by the file's hash: a new catalog has
         * no trash, so the rendition key is the file's own) */
        if (x->f.pv && x->f.th) {
            char hex[65];
            st_hex(x->f.sha, 32, hex);
            if (im_put_rendition(st->root, "previews", hex, x->f.pv, x->f.pn) || im_put_rendition(st->root, "thumbs", hex, x->f.th, x->f.tn))
                fprintf(stderr, "storage: rebuild: renditions of %s could not be written\n", hex);
        }
        free(x->f.pv);
        free(x->f.th);
        x->f.pv = x->f.th = NULL;
        nreads++;
    }
    /* 3. one asset per hash, in the order the bytes were first seen */
    order = calloc(nreads ? nreads : 1, sizeof *order);
    if (!order) { rc = rb_end(job, rbfd, "internal_error", "out of memory"); goto out; }
    for (size_t i = 0; i < nreads; i++) order[i] = &reads[i];
    qsort(order, nreads, sizeof *order, rread_cmp);
    for (size_t i = 0; i < nreads;) {
        size_t j = i;
        while (j < nreads && !memcmp(order[j]->f.sha, order[i]->f.sha, 32)) j++;
        for (size_t k = i; k < j; k++) order[k]->first = (size_t)(order[i] - reads); /* sorted by index within */
        order[i]->gs = i;
        order[i]->ge = j;
        i = j;
    }
    long long n_assets = 0, by_tier[2] = {0, 0}, used = 0, edited = 0;
    size_t step = 0;
    for (size_t g = 0; g < nreads; g++) {
        rread *lead = &reads[g];
        if (lead->first != g) continue; /* not the first copy of its bytes */
        if (ok_job_cancelled(job)) { rc = rb_end(job, rbfd, NULL, NULL); goto out; }
        rread *best = lead;
        for (size_t k = lead->gs + 1; k < lead->ge; k++)
            if (score(order[k]) > score(best)) best = order[k];
        for (size_t k = lead->gs; k < lead->ge; k++) {
            if (order[k] == best) continue;
            char m[PATH_MAX + 64];
            snprintf(m, sizeof m, "same bytes as %s:%s", best->f.role, best->f.rel);
            re_add(&dups, !strcmp(order[k]->f.role, "picked"), order[k]->f.rel, m, 0);
        }
        int bi = !strcmp(best->f.role, "picked");
        progress(job, total + step++, total * 2, best->f.role, best->f.rel);
        const char *slash = strrchr(best->f.rel, '/');
        char *dir = strndup(best->f.rel, (size_t)(slash - best->f.rel));
        const char *name = slash + 1;
        char *final = st_dup(name), *key = NULL;
        for (int k = 2; dir && final; k++) {
            free(key);
            key = NULL;
            char *dn = NULL;
            if (asprintf(&dn, "%s/%s", dir, final) < 0) break;
            key = im_fold(dn);
            free(dn);
            if (!key || !nset_has(&taken, key)) break;
            size_t ep = im_ext_pos(name);
            free(final);
            if (asprintf(&final, "%.*s-%d%s", (int)ep, name, k, name + ep) < 0) final = NULL;
        }
        if (!dir || !final || !key || nset_put(&taken, key)) {
            free(dir); free(final); free(key);
            rc = rb_end(job, rbfd, "internal_error", "out of memory");
            goto out;
        }
        free(key);
        st_cat_out o;
        int r = st->go ? st_rbgo_insert(db, &best->f, final, &best->sr, &o) : st_cat_insert(&cat, -1, &best->f, final, &best->sr, &o, NULL, NULL);
        if (r) {
            re_add(&failed, bi, best->f.rel, "the candidate catalog refused it", 0);
            unread++;
        } else if (o.status != ST_CAT_ADDED) {
            char m[300];
            snprintf(m, sizeof m, "%s %s", st_cat_status_name(o.status), o.message);
            re_add(&failed, bi, best->f.rel, m, 0);
            unread++;
        } else {
            n_assets++;
            by_tier[bi]++;
            if (strcmp(final, name)) {
                char m[PATH_MAX];
                snprintf(m, sizeof m, "catalogued as %s", final);
                re_add(&renamed, bi, best->f.rel, m, o.asset_id);
            }
            if (best->sr.usable) {
                used++;
                if (best->sr.sc.edit) edited++;
            } else {
                char m[64];
                snprintf(m, sizeof m, best->sr.present ? "the sidecar is %s" : "no sidecar", best->sr.problem ? best->sr.problem : "");
                re_add(&no_sidecar, bi, best->f.rel, m, o.asset_id);
            }
            if (o.damaged) re_add(&damaged, bi, best->f.rel, "truncated: catalogued, never promoted", o.asset_id);
        }
        free(dir);
        free(final);
    }
    int ok;
    long long n_folders = st_scalar_locked(db, "SELECT count(*) FROM folders", 0, &ok);
    long long n_stacks = st_scalar_locked(db, "SELECT count(DISTINCT stack_id) FROM assets WHERE stack_id IS NOT NULL", 0, &ok);
    if (dups.n > 1) qsort(dups.v, dups.n, sizeof *dups.v, re_cmp_path);
    /* the roots must still be the library's (an unmounted root reads as empty) */
    for (int i = 0; i < 2; i++)
        if (root_lost(&roots[i], lib, roles[i])) {
            snprintf(why, sizeof why, "the %s root went offline", roles[i]);
            rc = rb_end(job, rbfd, "root_offline", why);
            goto out;
        }
    /* a Go catalog is a WAL database: everything into the file, so the close leaves no -wal */
    if (st->go && exec1(db, "PRAGMA wal_checkpoint(TRUNCATE)") != SQLITE_OK) { rc = rb_end(job, rbfd, "io_error", "writing the candidate"); goto out; }
    if (sqlite3_close(db) != SQLITE_OK) { db = NULL; rc = rb_end(job, rbfd, "io_error", "closing the candidate"); goto out; }
    db = NULL;
    if (st->go && st_rbgo_sync_candidate(rbfd)) { rc = rb_end(job, rbfd, "io_error", "syncing the candidate"); goto out; }
    char sha[65];
    long long size = 0, cassets = 0;
    if (st_rebuild_check_candidate(rbfd, cand, lib, NULL, -1, sha, &size, &cassets, why, sizeof why) || cassets != n_assets) {
        rc = rb_end(job, rbfd, "internal_error", why[0] ? why : "the candidate does not hold what was catalogued");
        goto out;
    }
    /* the record: rebuild_id names the complete candidate */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    char rid[64], stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%dT%H%M%S", &tm);
    snprintf(rid, sizeof rid, "rb_%s.%03ldZ", stamp, ts.tv_nsec / 1000000);
    rbrep rr = {n_assets, {by_tier[0], by_tier[1]}, edited, n_folders, used, n_stacks, unread, &damaged, &dups, &failed, &no_sidecar,
                &renamed, lib, ra->picked, ra->working, rid, st->go};
    char *report = report_json(&rr, 0); /* the whole report: report.json */
    sb mb;
    sb_init(&mb);
    sb_printf(&mb, "{\n  \"rebuild_id\": \"%s\",\n  \"library_id\": \"%s\",\n  \"working\": ", rid, lib);
    sb_jstr(&mb, ra->working);
    sb_puts(&mb, ",\n  \"picked\": ");
    sb_jstr(&mb, ra->picked);
    char built[32];
    st_fmt_time(ts.tv_sec, built);
    sb_printf(&mb, ",\n  \"built_at\": \"%s\",\n  \"sha256\": \"%s\",\n  \"size\": %lld,\n  \"assets\": %lld,\n  \"unread\": %lld\n}\n",
              built, sha, size, n_assets, unread);
    char *meta = sb_take(&mb);
    if (!report || !meta || st_rebuild_write_file(rbfd, "report.json", report) || st_rebuild_write_file(rbfd, "rebuild.json", meta)) {
        free(report);
        free(meta);
        rc = rb_end(job, rbfd, "io_error", "recording the candidate");
        goto out;
    }
    fprintf(stderr, "storage: rebuild %s: %lld photos (%lld working, %lld picked), %lld with their sidecar, %zu without; "
                    "%zu duplicates, %zu failed; the whole report is state/catalog/rebuild/report.json\n",
            rid, n_assets, by_tier[0], by_tier[1], used, no_sidecar.n, dups.n, failed.n);
    /* the job's result: the whole report (storageapi RebuildResult: the report's members with
     * rebuild_id, working and picked, keys sorted as Go marshals a map) */
    wire_job_log(job, "info", "rebuild: %lld photos (%lld working, %lld picked), %lld with their sidecar, %zu without; "
                              "%zu duplicates, %zu failed", n_assets, by_tier[0], by_tier[1], used, no_sidecar.n, dups.n, failed.n);
    if (unread)
        wire_job_log(job, "warn", "%lld files could not be read or catalogued (see \"failed\"): the candidate is partial and is "
                                  "never installed over an existing catalog", unread);
    wire_job_log(job, "info", "candidate %s built; install it with POST /api/storage/rebuild/install", rid);
    /* a report too long for a job result (a large library lists every photo without a sidecar) is
     * cut there, never the reason to fail: the whole one is report.json */
    int res_ok = strlen(report) <= WIRE_JOBS_MAX_RESULT && wire_job_result(job, report) == 0;
    static const size_t cuts[] = {200, 20, (size_t)-1};
    for (size_t c = 0; !res_ok && c < sizeof cuts / sizeof cuts[0]; c++) {
        char *cut = report_json(&rr, cuts[c]);
        res_ok = cut && strlen(cut) <= WIRE_JOBS_MAX_RESULT && wire_job_result(job, cut) == 0;
        free(cut);
        if (res_ok) wire_job_log(job, "info", "the lists of this result are cut; the whole report is state/catalog/rebuild/report.json");
    }
    if (!res_ok) {
        free(report);
        free(meta);
        rc = rb_end(job, rbfd, "internal_error", "cannot encode the job result");
        goto out;
    }
    char msg[96];
    snprintf(msg, sizeof msg, "candidate %s built", rid);
    ok_job_progress(job, (unsigned)(total * 2), (unsigned)(total * 2), msg);
    free(report);
    free(meta);
    rc = 0;
out:
    if (db) sqlite3_close(db);
    if (rbfd >= 0) close(rbfd);
    st_root_close(&roots[0]);
    st_root_close(&roots[1]);
    for (size_t i = 0; i < files.n; i++) free(files.v[i].rel);
    free(files.v);
    for (size_t i = 0; i < nreads; i++) { st_found_free(&reads[i].f); st_scread_free(&reads[i].sr); }
    free(reads);
    free(order);
    strs_free(&bad_rel);
    strs_free(&bad_role);
    re_free(&no_sidecar); re_free(&damaged); re_free(&dups); re_free(&renamed); re_free(&failed);
    nset_free(&taken);
    return rc;
}

/* ---- the install job: stages the candidate for the next start ---------------------------------- */

static int install_fn(ok_job *job, void *arg) {
    rbarg *ra = arg;
    st_state *st = ra->st;
    app *a = st->a;
    char why[256] = "";
    if (app_writes_quiesce(30000)) {
        wire_job_fail(job, "job_running", "write requests did not finish within 30 s; nothing was staged");
        ok_job_progress(job, 0, 0, "job_running: write requests did not finish within 30 s; nothing was staged");
        return -1;
    }
    /* from here on nothing writes the catalog; staging keeps it so until the restart */
    static const char *const writers[] = {"import", "import_in_place", "storage_apply", "storage_ops", "storage_verify",
                                          "trash_empty", "backup", "restore", NULL};
    int busy = app_jobs_active(a, writers);
    const char *code = NULL;
    if (busy != 0) code = "job_running", snprintf(why, sizeof why, "another job that writes the catalog is queued or running; nothing was staged");
    else if (backup_restore_pending(a)) code = "restore_pending", snprintf(why, sizeof why, "a restore is staged; nothing was staged");
    int rbfd = code ? -1 : open_rbdir(st, 0);
    rbmeta m;
    if (!code && (rbfd < 0 || meta_read(rbfd, &m) != 0 || strcmp(m.rebuild_id, ra->rebuild_id)))
        code = "rebuild_not_found", snprintf(why, sizeof why, "no complete rebuilt catalog %s", ra->rebuild_id);
    if (!code && staged(rbfd)) code = "conflict", snprintf(why, sizeof why, "a rebuilt catalog is staged already");
    char cand[PATH_MAX + 64];
    snprintf(cand, sizeof cand, "%s/" RB_DIR "/candidate.db", st->root);
    long long assets = 0;
    if (!code && (strcmp(m.library_id, a->library_id) ||
                  st_rebuild_check_candidate(rbfd, cand, a->library_id, m.sha, m.size, NULL, NULL, &assets, why, sizeof why)))
        code = "snapshot_invalid", (why[0] ? 0 : snprintf(why, sizeof why, "the candidate is of another library"));
    if (!code && st_rebuild_stage(rbfd, m.rebuild_id, a->library_id, m.sha, m.size, assets))
        code = "io_error", snprintf(why, sizeof why, "writing state/catalog/rebuild/install.json failed");
    if (rbfd >= 0) close(rbfd);
    if (code) {
        app_writes_reopen(a);
        char msg[300];
        snprintf(msg, sizeof msg, "%s: %s", code, why);
        wire_job_fail(job, code, "%s", why);
        ok_job_progress(job, 0, 0, msg);
        fprintf(stderr, "storage: rebuild install: %s\n", msg);
        return -1;
    }
    fprintf(stderr, "storage: rebuild install: %s staged (%lld photos); write requests are refused until the restart, which "
                    "installs it\n", m.rebuild_id, assets);
    /* storageapi rebuildInstallResult (rebuild_id, library_id, assets, replaced), then the
     * native daemon's own staged / restart_required: the install happens at the next start */
    char res[256];
    snprintf(res, sizeof res, "{\"rebuild_id\":\"%s\",\"library_id\":\"%s\",\"assets\":%lld,\"replaced\":null,"
                              "\"staged\":true,\"restart_required\":true}", m.rebuild_id, a->library_id, assets);
    wire_job_result(job, res);
    wire_job_log(job, "info", "%s staged (%lld photos); write requests are refused until the restart, which installs it",
                 m.rebuild_id, assets);
    ok_job_progress(job, 1, 1, "staged");
    return 0;
}

/* ---- the endpoints ----------------------------------------------------------------------------- */

static int body_or_empty(const ok_request *req, ok_response *res, sj **out) {
    char *raw = NULL;
    *out = NULL;
    if (app_body(req, &raw, 1 << 20) != 0) {
        int e = errno;
        free(raw);
        if (e != ENODATA) return app_body_error(res, e) < 0 ? -1 : 1;
        raw = st_dup("{}");
    }
    sj *v = raw ? sj_parse(raw, strlen(raw)) : NULL;
    free(raw);
    if (!v || v->t != SJ_OBJ) {
        sj_free(v);
        return st_err(res, 400, "invalid_json", "body is not one JSON object", NULL) < 0 ? -1 : 1;
    }
    *out = v;
    return 0;
}

/* 409 job_running when a catalog job runs: slot 0 (storage) is taken by the caller */
/* storageapi runningCatalogJob: "a KIND job is running; WHAT waits until it has ended" + job_id */
static int other_job_running(st_state *st, ok_response *res, const char *what);
int st_rb_other_job_running(st_state *st, ok_response *res, const char *what) { return other_job_running(st, res, what); }
static int other_job_running(st_state *st, ok_response *res, const char *what) {
    int n = app_jobs_active(st->a, other_catalog_jobs);
    if (n == 0) return 0;
    char m[160], extra[64] = "";
    snprintf(m, sizeof m, "a catalog job is running; %s waits until it has ended", what);
    for (int i = 0; other_catalog_jobs[i]; i++) {
        long long id = wire_jobs_unfinished(other_catalog_jobs[i]);
        if (id <= 0) continue;
        char jid[32];
        st_job_id(id, jid);
        snprintf(m, sizeof m, "a %s job is running; %s waits until it has ended", other_catalog_jobs[i], what);
        snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
        break;
    }
    st_err(res, 409, "job_running", m, extra[0] ? extra : NULL);
    return 1;
}

static int busy_slot(st_state *st, ok_response *res, long long busy, const char *what);
int st_rb_busy_slot(st_state *st, ok_response *res, long long busy, const char *what) { return busy_slot(st, res, busy, what); }
static int busy_slot(st_state *st, ok_response *res, long long busy, const char *what) {
    char extra[64], jid[32], m[160], kind[24];
    pthread_mutex_lock(&st->mu);
    snprintf(kind, sizeof kind, "%s", st->excl_kind[0] ? st->excl_kind : "storage");
    pthread_mutex_unlock(&st->mu);
    st_job_id(busy, jid);
    snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
    snprintf(m, sizeof m, "a %s job is running; %s waits until it has ended", kind, what);
    return st_err(res, 409, "job_running", m, extra);
}

static int root_err(ok_response *res, int status, const char *code, const char *msg, const char *role, const char *reason) {
    char extra[128];
    if (reason) snprintf(extra, sizeof extra, "\"param\":\"%s\",\"reason\":\"%s\"", role, reason);
    else if (!strcmp(code, "root_offline")) snprintf(extra, sizeof extra, "\"root\":\"%s\"", role);
    else snprintf(extra, sizeof extra, "\"roles\":[%s]", role);
    return st_err(res, status, code, msg, extra);
}

int st_h_rebuild(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    int br = body_or_empty(req, res, &b);
    if (br) return br < 0 ? -1 : 0;
    static const char *const keys[] = {"working", "picked", NULL};
    const char *bad = NULL;
    int rc = 0;
    char *paths[2] = {NULL, NULL};
    const char *roles[2] = {"working", "picked"};
    st_root r[2];
    memset(r, 0, sizeof r);
    r[0].fd = r[1].fd = -1;
    unsigned tok = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    for (int i = 0; i < 2; i++) {
        const sj *v = sj_get(b, roles[i]);
        if (v && v->t != SJ_NULL && v->t != SJ_STR) { rc = st_bad(res, roles[i], "must be a path"); goto out; }
        if (v && v->t == SJ_STR) paths[i] = st_dup(v->s);
        else if (st->go) paths[i] = st_rbgo_config_root(st, i); /* config.json is the authority (it outlives the catalog) */
        else {
            char key[32];
            snprintf(key, sizeof key, "root.%s", roles[i]);
            pthread_mutex_lock(&st->a->mu);
            paths[i] = st_setting_locked(st->a->db, key);
            pthread_mutex_unlock(&st->a->mu);
        }
        if (!paths[i] || !paths[i][0]) {
            char m[96];
            snprintf(m, sizeof m, "no %s root is configured: give its path", roles[i]);
            rc = st_bad(res, roles[i], m);
            goto out;
        }
    }
    for (int i = 0; i < 2; i++) {
        char why[32], m[200];
        if (st->go) {
            if (st_rbgo_path_ok(st, roles[i], paths[i], why, sizeof why, m, sizeof m)) continue;
            rc = root_err(res, 400, "root_invalid", m, roles[i], why);
            goto out;
        }
        if (!st_root_confined_rel(st, roles[i], paths[i], why, sizeof why)) {
            snprintf(m, sizeof m, "the %s path must be a clean absolute path below the root's originals folder", roles[i]);
            rc = root_err(res, 400, "root_invalid", m, roles[i], why);
            goto out;
        }
    }
    size_t l0 = strlen(paths[0]), l1 = strlen(paths[1]);
    if (!strcmp(paths[0], paths[1]) || (l0 < l1 && !strncmp(paths[0], paths[1], l0) && paths[1][l0] == '/') ||
        (l1 < l0 && !strncmp(paths[1], paths[0], l1) && paths[0][l1] == '/')) {
        rc = root_err(res, 400, "root_invalid", "the working and picked roots overlap", "picked", "overlap");
        goto out;
    }
    /* the library: the catalog's when there is one, else the one the roots' markers name */
    const char *have_lib = st->go && app_go_no_library() ? "" : st->a->library_id;
    long long busy = 0;
    if (!(tok = st_slot_take(st, 0, "catalog_rebuild", &busy))) { rc = busy_slot(st, res, busy, "a rebuild"); goto out; }
    if (other_job_running(st, res, "a rebuild")) goto out;
    for (int i = 0; i < 2; i++) {
        if (st->go) st_rbgo_open_root(st, roles[i], paths[i], "", &r[i]);
        else st_root_resolve(st, roles[i], paths[i], "", &r[i]);
        char m[160];
        if (r[i].state == ST_ONLINE) continue;
        if (r[i].state == ST_FOREIGN) {
            snprintf(m, sizeof m, "the %s path carries the marker of another role or library", roles[i]);
            rc = root_err(res, 409, "root_foreign", m, i ? "\"picked\"" : "\"working\"", NULL);
        } else if (!strcmp(r[i].error, "marker missing")) {
            snprintf(m, sizeof m, "the %s path has no OKPhotos marker: a rebuild reads a library's roots", roles[i]);
            rc = root_err(res, 409, "marker_missing", m, i ? "\"picked\"" : "\"working\"", NULL);
        } else {
            snprintf(m, sizeof m, "the %s root is not online", roles[i]);
            rc = root_err(res, 503, "root_offline", m, roles[i], NULL);
        }
        goto out;
    }
    if (strcmp(r[0].marker.library_id, r[1].marker.library_id)) {
        rc = root_err(res, 409, "root_foreign", "the working and picked roots belong to different libraries", "\"working\",\"picked\"", NULL);
        goto out;
    }
    if (have_lib[0] && strcmp(r[0].marker.library_id, have_lib)) {
        rc = root_err(res, 409, "root_foreign", "the roots carry the marker of another library", "\"working\",\"picked\"", NULL);
        goto out;
    }
    int rbfd = open_rbdir(st, 1);
    int is_staged = rbfd < 0 || staged(rbfd);
    if (rbfd >= 0) close(rbfd);
    if (is_staged) {
        rc = st_err(res, 409, "conflict", rbfd < 0 ? "state/catalog/rebuild cannot be opened"
                                                   : "a rebuilt catalog is staged for install; restart the daemon to install it", NULL);
        goto out;
    }
    rbarg *ra = calloc(1, sizeof *ra);
    long long id = 0;
    if (ra) {
        ra->st = st;
        ra->token = tok;
        snprintf(ra->working, sizeof ra->working, "%s", paths[0]);
        snprintf(ra->picked, sizeof ra->picked, "%s", paths[1]);
        snprintf(ra->library_id, sizeof ra->library_id, "%s", r[0].marker.library_id);
        id = app_jobs_submit(st->a->jobs, "catalog_rebuild", rebuild_fn, ra, rbarg_destroy);
    }
    if (id <= 0) {
        free(ra);
        rc = st_internal(res, "rebuild: the job could not be started");
        goto out;
    }
    tok = 0; /* the job's destroy releases the slot */
    char o[64], jid[32];
    st_job_id(id, jid);
    snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
    rc = app_json(res, 202, o) < 0 ? -1 : 0;
out:
    if (tok) st_slot_release(st, 0, tok);
    st_root_close(&r[0]);
    st_root_close(&r[1]);
    free(paths[0]);
    free(paths[1]);
    sj_free(b);
    return rc;
}

int st_h_rebuild_status(st_state *st, const ok_request *req, ok_response *res) { return st_rbgo_h_status(st, req, res); }

int st_h_rebuild_install(st_state *st, const ok_request *req, ok_response *res) {
    if (st->go) return st_rbgo_h_install(st, req, res); /* a Go library: st_rebuild_go.c */
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"rebuild_id", "replace", NULL};
    const char *bad = NULL;
    const sj *rid = sj_get(b, "rebuild_id"), *rep = sj_get(b, "replace");
    int rc = 0;
    unsigned tok = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    if (!rid || rid->t != SJ_STR || !rid->s[0] || strlen(rid->s) >= 64) { rc = st_bad(res, "rebuild_id", "rebuild_id is required"); goto out; }
    if (rep && rep->t != SJ_BOOL && rep->t != SJ_NULL) { rc = st_bad(res, "replace", "replace must be true or false"); goto out; }
    long long busy = 0;
    if (!(tok = st_slot_take(st, 0, "catalog_rebuild", &busy))) { rc = busy_slot(st, res, busy, "installing a rebuilt catalog"); goto out; }
    if (other_job_running(st, res, "installing a rebuilt catalog")) goto out;
    int rbfd = open_rbdir(st, 0);
    rbmeta m;
    int found = rbfd >= 0 && meta_read(rbfd, &m) == 0 && !strcmp(m.rebuild_id, rid->s);
    int is_staged = rbfd >= 0 && staged(rbfd);
    if (rbfd >= 0) close(rbfd);
    if (!found) {
        char msg[200];
        snprintf(msg, sizeof msg, "no complete rebuilt catalog %s (a newer rebuild replaced it, it was installed, or it did not finish)", rid->s);
        rc = st_err(res, 404, "rebuild_not_found", msg, NULL);
        goto out;
    }
    /* a native root always has a library: replacing its catalog must be asked for */
    if (!rep || rep->t != SJ_BOOL || !rep->b) {
        rc = st_err(res, 409, "library_exists", "a library exists; install with \"replace\": true to replace its catalog", NULL);
        goto out;
    }
    if (!st_rebuild_hook_ran()) {
        rc = st_err(res, 501, "not_implemented",
                     "installing a rebuilt catalog needs the start-up hook storage_rebuild_recover (native/st_rebuild.h), which "
                     "this build does not run; nothing was staged", "\"owner\":\"C4\"");
        goto out;
    }
    if (is_staged) { rc = st_err(res, 409, "conflict", "a rebuilt catalog is staged already; restart the daemon to install it", NULL); goto out; }
    if (backup_restore_pending(st->a)) { rc = st_err(res, 409, "restore_pending", "a restore is staged; restart the daemon first", NULL); goto out; }
    rbarg *ra = calloc(1, sizeof *ra);
    long long id = 0;
    if (ra) {
        ra->st = st;
        ra->token = tok;
        snprintf(ra->rebuild_id, sizeof ra->rebuild_id, "%s", rid->s);
        id = app_jobs_submit(st->a->jobs, "catalog_rebuild", install_fn, ra, rbarg_destroy);
    }
    if (id <= 0) {
        free(ra);
        rc = st_internal(res, "rebuild install: the job could not be started");
        goto out;
    }
    tok = 0;
    char o[64], jid[32];
    st_job_id(id, jid);
    snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
    rc = app_json(res, 202, o) < 0 ? -1 : 0;
out:
    if (tok) st_slot_release(st, 0, tok);
    sj_free(b);
    return rc;
}
