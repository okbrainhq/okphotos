/* st_verify.c - POST /api/storage/verify (API.md 8.6, STORAGE.md 11) and the stored repair
 * plans it produces. Verify never changes anything on a root. A deep verify records its cursor
 * after every hashed asset, so a cancelled or interrupted one continues where it stopped. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- a set of walked files ----------------------------------------------------------------- */

typedef struct fent { char *rel; int64_t size; int used; } fent;
typedef struct fset { fent *t; size_t cap, n; } fset;

static uint64_t fnv(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}

static int fset_put(fset *f, const char *rel, int64_t size) {
    if ((f->n + 1) * 2 > f->cap) {
        size_t nc = f->cap ? f->cap * 2 : 1024;
        fent *nt = calloc(nc, sizeof *nt);
        if (!nt) return -1;
        for (size_t i = 0; i < f->cap; i++) {
            if (!f->t[i].rel) continue;
            size_t j = fnv(f->t[i].rel) & (nc - 1);
            while (nt[j].rel) j = (j + 1) & (nc - 1);
            nt[j] = f->t[i];
        }
        free(f->t);
        f->t = nt;
        f->cap = nc;
    }
    size_t j = fnv(rel) & (f->cap - 1);
    while (f->t[j].rel) {
        if (!strcmp(f->t[j].rel, rel)) return 0;
        j = (j + 1) & (f->cap - 1);
    }
    if (!(f->t[j].rel = strdup(rel))) return -1;
    f->t[j].size = size;
    f->n++;
    return 0;
}

static fent *fset_get(fset *f, const char *rel) {
    if (!f->cap) return NULL;
    size_t j = fnv(rel) & (f->cap - 1);
    while (f->t[j].rel) {
        if (!strcmp(f->t[j].rel, rel)) return &f->t[j];
        j = (j + 1) & (f->cap - 1);
    }
    return NULL;
}

static void fset_free(fset *f) {
    for (size_t i = 0; i < f->cap; i++) free(f->t[i].rel);
    free(f->t);
    memset(f, 0, sizeof *f);
}

typedef struct wctx { fset *set; ok_job *job; } wctx;

static int walk_add(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    wctx *w = user;
    if (w->job && ok_job_cancelled(w->job)) return ST_E_CANCEL;
    return fset_put(w->set, rel, size) ? -ENOMEM : 0;
}

/* ---- findings ------------------------------------------------------------------------------ */

typedef struct vrun {
    st_state *st;
    ok_job *job;
    long long id;
    long long seq;
    long long counts[8]; /* missing unknown size_mismatch hash_mismatch leftover_part both_tiers sidecar_stale misplaced */
    long long checked, bytes_hashed;
} vrun;

static const char *const finding_names[8] = {"missing", "unknown", "size_mismatch", "hash_mismatch",
                                             "leftover_part", "both_tiers", "sidecar_stale", "misplaced"};

static int finding_index(const char *f) {
    for (int i = 0; i < 8; i++)
        if (!strcmp(finding_names[i], f)) return i;
    return -1;
}

/* Records one finding (a->mu held). */
static int add_finding_locked(vrun *v, const char *phase, const char *finding, const char *repair, long long asset,
                              const char *name, const char *sroot, const char *src, const char *droot, const char *dst,
                              long long size, const char *detail) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(v->st->a->db, "INSERT INTO verify_findings (run_id, seq, phase, finding, repair, asset_id, name, "
                                         "src_root, src, dst_root, dst, size, detail) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
                           -1, &s, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int64(s, 1, v->id);
    sqlite3_bind_int64(s, 2, ++v->seq);
    sqlite3_bind_text(s, 3, phase, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 4, finding, -1, SQLITE_STATIC);
    if (repair) sqlite3_bind_text(s, 5, repair, -1, SQLITE_STATIC);
    if (asset) sqlite3_bind_int64(s, 6, asset);
    sqlite3_bind_text(s, 7, name ? name : "", -1, SQLITE_STATIC);
    if (src) { sqlite3_bind_text(s, 8, sroot, -1, SQLITE_STATIC); sqlite3_bind_text(s, 9, src, -1, SQLITE_STATIC); }
    if (dst) { sqlite3_bind_text(s, 10, droot, -1, SQLITE_STATIC); sqlite3_bind_text(s, 11, dst, -1, SQLITE_STATIC); }
    sqlite3_bind_int64(s, 12, size);
    if (detail) sqlite3_bind_text(s, 13, detail, -1, SQLITE_STATIC);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) return -1;
    int fi = finding_index(finding);
    if (fi >= 0) v->counts[fi]++;
    return 0;
}

/* Is there an intact-looking SSD copy (cache original or inbox file of the right size)? */
static int local_copy(st_state *st, const st_asset *a) {
    char ext[16], rel[256];
    int64_t sz;
    st_ext_of(a->name, ext);
    int fd = st_sub_dir(st, "cache", 0);
    int ok = 0;
    if (fd >= 0) {
        st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
        ok = st_stat(fd, rel, &sz, NULL) == 0 && sz == a->size;
        close(fd);
    }
    if (!ok && a->import_id && st_rel_ok(a->import_id, 0) && (fd = st_sub_dir(st, "inbox", 0)) >= 0) {
        snprintf(rel, sizeof rel, "%s/%s.%s", a->import_id, a->shahex, ext);
        ok = st_stat(fd, rel, &sz, NULL) == 0 && sz == a->size;
        close(fd);
    }
    return ok;
}

static const char *base_of(const char *rel) {
    const char *s = strrchr(rel, '/');
    return s ? s + 1 : rel;
}

static int is_part(const char *rel) { return strstr(base_of(rel), ".part-") != NULL && base_of(rel)[0] == '.'; }
static int is_sidecar(const char *rel) {
    size_t n = strlen(rel);
    return n > 4 && !strcmp(rel + n - 4, ".okp");
}

/* The walk phase: compares the files on the roots with the catalog. */
static int walk_phase(vrun *v, st_root *roots, int nroots, int sel[2]) {
    st_state *st = v->st;
    sqlite3 *db = st->a->db;
    fset sets[2] = {{0}, {0}};
    int err = 0;
    for (int i = 0; i < 2 && !err; i++) {
        if (!sel[i]) continue;
        wctx w = {&sets[i], v->job};
        err = st_walk(roots[i].fd, "", 1, walk_add, NULL, &w);
        if (err == ST_E_CANCEL) break;
    }
    (void)nroots;
    if (err) { fset_free(&sets[0]); fset_free(&sets[1]); return err; }
    for (int i = 0; i < 2 && !err; i++) {
        if (!sel[i]) continue;
        const char *role = i ? "picked" : "working", *other = i ? "working" : "picked";
        long long ids[256];
        long long after = 0;
        for (;;) {
            int n = 0;
            pthread_mutex_lock(&st->a->mu);
            sqlite3_stmt *s = NULL;
            if (sqlite3_prepare_v2(db, "SELECT id FROM assets WHERE tier = ? AND copy_of IS NULL AND id > ? "
                                       "AND substr(stored_path, 1, 16) <> '.okphotos/trash/' ORDER BY id LIMIT 256", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_text(s, 1, role, -1, SQLITE_STATIC);
                sqlite3_bind_int64(s, 2, after);
                while (n < 256 && sqlite3_step(s) == SQLITE_ROW) ids[n++] = sqlite3_column_int64(s, 0);
            } else err = -EIO;
            sqlite3_finalize(s);
            pthread_mutex_unlock(&st->a->mu);
            if (err || !n) break;
            after = ids[n - 1];
            for (int k = 0; k < n && !err; k++) {
                if (v->job && ok_job_cancelled(v->job)) { err = ST_E_CANCEL; break; }
                st_asset a;
                pthread_mutex_lock(&st->a->mu);
                int r = st_asset_load_locked(db, ids[k], &a);
                pthread_mutex_unlock(&st->a->mu);
                if (r) continue;
                fent *e = fset_get(&sets[i], a.stored_path);
                if (e) e->used = 1;
                char *sc = NULL;
                if (asprintf(&sc, "%s.okp", a.stored_path) >= 0) {
                    fent *se = fset_get(&sets[i], sc);
                    if (se) se->used = 1;
                    free(sc);
                }
                v->checked++;
                if (a.live_ops > 0) { st_asset_free(&a); continue; } /* in flight: its operation owns it */
                const char *repl = local_copy(st, &a) ? "restore" : "forget";
                pthread_mutex_lock(&st->a->mu);
                if (!e) {
                    /* a file of the same name and size elsewhere on a tier root: misplaced */
                    const char *found = NULL, *froot = NULL;
                    for (int t = 0; t < 2 && !found; t++) {
                        if (!sel[t]) continue;
                        for (size_t q = 0; q < sets[t].cap; q++) {
                            fent *c = &sets[t].t[q];
                            if (c->rel && !c->used && c->size == a.size && !strcmp(base_of(c->rel), a.name)) {
                                found = c->rel;
                                froot = t ? "picked" : "working";
                                c->used = 1;
                                break;
                            }
                        }
                    }
                    if (found) err = add_finding_locked(v, "walk", "misplaced", "adopt", a.id, a.name, froot, found, role, a.stored_path, a.size, NULL);
                    else err = add_finding_locked(v, "walk", "missing", repl, a.id, a.name, role, repl[0] == 'f' ? a.stored_path : NULL,
                                                  role, repl[0] == 'r' ? a.stored_path : NULL, a.size, NULL);
                } else if (e->size != a.size) {
                    char d[80];
                    snprintf(d, sizeof d, "size %lld, recorded %lld", (long long)e->size, a.size);
                    err = add_finding_locked(v, "walk", "size_mismatch", repl, a.id, a.name, role, repl[0] == 'f' ? a.stored_path : NULL,
                                             role, repl[0] == 'r' ? a.stored_path : NULL, a.size, d);
                }
                int oi = !i;
                fent *dup = sel[oi] ? fset_get(&sets[oi], a.stored_path) : NULL;
                if (!err && dup && dup->size == a.size && !dup->used) {
                    dup->used = 1;
                    char *dsc = NULL;
                    if (asprintf(&dsc, "%s.okp", a.stored_path) >= 0) {
                        fent *dse = fset_get(&sets[oi], dsc);
                        if (dse) dse->used = 1;
                        free(dsc);
                    }
                    err = add_finding_locked(v, "walk", "both_tiers", "release_duplicate", a.id, a.name, other, a.stored_path, role,
                                             a.stored_path, a.size, NULL);
                }
                if (!err && a.meta_rev != a.sidecar_rev_stored)
                    err = add_finding_locked(v, "walk", "sidecar_stale", NULL, a.id, a.name, NULL, NULL, role, a.stored_path, 0, NULL);
                pthread_mutex_unlock(&st->a->mu);
                st_asset_free(&a);
            }
            if (v->job) ok_job_progress(v->job, (unsigned)v->checked, 0, "verifying");
        }
    }
    /* files nobody accounts for: leftover parts and unknown originals */
    for (int i = 0; i < 2 && !err; i++) {
        if (!sel[i]) continue;
        const char *role = i ? "picked" : "working";
        pthread_mutex_lock(&st->a->mu);
        for (size_t q = 0; q < sets[i].cap && !err; q++) {
            fent *c = &sets[i].t[q];
            if (!c->rel || c->used) continue;
            if (is_part(c->rel)) {
                const char *p = strstr(base_of(c->rel), ".part-") + 6;
                char *e;
                long long owner = strtoll(p, &e, 10);
                int ok = 0;
                if (!*e && owner > 0 && st_scalar_locked(db, "SELECT count(*) FROM ops WHERE id = ? AND state IN "
                                                             "('queued','running','retrying','blocked')", owner, &ok) > 0 && ok)
                    continue; /* a live operation owns it */
                err = add_finding_locked(v, "walk", "leftover_part", "remove_part", 0, base_of(c->rel), role, c->rel, NULL, NULL, c->size, NULL);
            } else if (is_sidecar(c->rel)) {
                continue; /* a sidecar travels with its original */
            } else {
                err = add_finding_locked(v, "walk", "unknown", "adopt", 0, base_of(c->rel), role, c->rel, NULL, NULL, c->size, NULL);
            }
        }
        pthread_mutex_unlock(&st->a->mu);
    }
    fset_free(&sets[0]);
    fset_free(&sets[1]);
    return err;
}

/* The hash phase of a deep verify: assets with id > cursor, cursor saved after each. */
static int hash_phase(vrun *v, st_root *roots, int sel[2], long long cursor) {
    st_state *st = v->st;
    sqlite3 *db = st->a->db;
    int err = 0;
    for (;;) {
        long long id = 0;
        pthread_mutex_lock(&st->a->mu);
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id FROM assets WHERE id > ? AND copy_of IS NULL AND tier IN (?, ?) AND live_ops = 0 "
                                   "AND substr(stored_path, 1, 16) <> '.okphotos/trash/' ORDER BY id LIMIT 1", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, cursor);
            sqlite3_bind_text(s, 2, sel[0] ? "working" : "-", -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 3, sel[1] ? "picked" : "-", -1, SQLITE_STATIC);
            if (sqlite3_step(s) == SQLITE_ROW) id = sqlite3_column_int64(s, 0);
        } else err = -EIO;
        sqlite3_finalize(s);
        st_asset a;
        int r = id ? st_asset_load_locked(db, id, &a) : 1;
        pthread_mutex_unlock(&st->a->mu);
        if (err || !id) break;
        if (r) { cursor = id; continue; }
        if (v->job && ok_job_cancelled(v->job)) { st_asset_free(&a); err = ST_E_CANCEL; break; }
        int fd = roots[!strcmp(a.tier, "picked")].fd;
        uint8_t sha[32];
        int64_t n = 0, sz;
        int fr = st_stat(fd, a.stored_path, &sz, NULL);
        if (fr == 0 && sz == a.size) fr = st_fetch(fd, a.stored_path, sha, &n, st_cancelled_cb, v->job);
        else fr = 1; /* missing or wrong size: the walk reported it */
        if (fr == ST_E_CANCEL) { st_asset_free(&a); err = fr; break; }
        pthread_mutex_lock(&st->a->mu);
        int e = st_begin_locked(db);
        if (fr == 0) {
            v->bytes_hashed += n;
            if (memcmp(sha, a.sha, 32)) {
                const char *repl = local_copy(st, &a) ? "restore" : "forget";
                e = e ? e : add_finding_locked(v, "hash", "hash_mismatch", repl, a.id, a.name, a.tier, repl[0] == 'f' ? a.stored_path : NULL,
                                               a.tier, repl[0] == 'r' ? a.stored_path : NULL, a.size, NULL);
            } else {
                sqlite3_stmt *u = NULL;
                if (!e && sqlite3_prepare_v2(db, "UPDATE assets SET stored_verified_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') WHERE id = ?",
                                             -1, &u, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(u, 1, a.id);
                    sqlite3_step(u);
                }
                sqlite3_finalize(u);
            }
        }
        sqlite3_stmt *u = NULL;
        if (!e && sqlite3_prepare_v2(db, "UPDATE verify_runs SET cursor = ?2, checked = checked + 1, bytes_hashed = ?3, "
                                         "updated_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') WHERE id = ?1", -1, &u, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(u, 1, v->id);
            sqlite3_bind_int64(u, 2, a.id);
            sqlite3_bind_int64(u, 3, v->bytes_hashed);
            if (sqlite3_step(u) != SQLITE_DONE) e = -1;
        }
        sqlite3_finalize(u);
        if (e) st_rollback_locked(db);
        else e = st_commit_locked(db);
        pthread_mutex_unlock(&st->a->mu);
        cursor = a.id;
        v->checked++;
        st_asset_free(&a);
        if (e) { err = -EIO; break; }
        if (v->job) ok_job_progress(v->job, (unsigned)(v->bytes_hashed >> 20), 0, "hashing (MiB)");
    }
    return err;
}

static int verify_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    st_state *st = ja->st;
    sqlite3 *db = st->a->db;
    vrun v;
    memset(&v, 0, sizeof v);
    v.st = st;
    v.job = job;
    v.id = ja->run_id;
    int sel[2] = {strstr(ja->roles, "working") != NULL, strstr(ja->roles, "picked") != NULL};
    int deep = !strcmp(ja->depth, "deep");
    pthread_mutex_lock(&st->exec); /* no operation moves files while the roots are compared */
    st_root roots[2];
    st_root_load(st, "working", &roots[0]);
    st_root_load(st, "picked", &roots[1]);
    int err = 0;
    for (int i = 0; i < 2; i++)
        if (sel[i] && roots[i].state != ST_ONLINE) err = ST_E_OFFLINE;
    char phase[8] = "walk";
    long long cursor = 0;
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT phase, cursor, checked, bytes_hashed, (SELECT ifnull(max(seq),0) FROM verify_findings "
                               "WHERE run_id = ?1) FROM verify_runs WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, v.id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            snprintf(phase, sizeof phase, "%s", sqlite3_column_text(s, 0));
            cursor = sqlite3_column_int64(s, 1);
            v.bytes_hashed = sqlite3_column_int64(s, 3);
            v.seq = sqlite3_column_int64(s, 4);
        }
    }
    sqlite3_finalize(s);
    /* counts of findings kept from an earlier slice */
    s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT finding, count(*) FROM verify_findings WHERE run_id = ? GROUP BY finding", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, v.id);
        while (sqlite3_step(s) == SQLITE_ROW) {
            int fi = finding_index((const char *)sqlite3_column_text(s, 0));
            if (fi >= 0) v.counts[fi] = sqlite3_column_int64(s, 1);
        }
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    if (!err && !strcmp(phase, "walk")) {
        pthread_mutex_lock(&st->a->mu);
        s = NULL; /* a walk restarts from scratch: its earlier findings go */
        if (sqlite3_prepare_v2(db, "DELETE FROM verify_findings WHERE run_id = ? AND phase = 'walk'", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, v.id);
            sqlite3_step(s);
        }
        sqlite3_finalize(s);
        for (int i = 0; i < 8; i++)
            if (i != 3) v.counts[i] = 0;
        pthread_mutex_unlock(&st->a->mu);
        err = walk_phase(&v, roots, 2, sel);
        if (!err) {
            pthread_mutex_lock(&st->a->mu);
            s = NULL;
            if (sqlite3_prepare_v2(db, "UPDATE verify_runs SET phase = ?2, checked = ?3, updated_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') "
                                       "WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(s, 1, v.id);
                sqlite3_bind_text(s, 2, deep ? "hash" : "done", -1, SQLITE_STATIC);
                sqlite3_bind_int64(s, 3, deep ? 0 : v.checked);
                sqlite3_step(s);
            }
            sqlite3_finalize(s);
            pthread_mutex_unlock(&st->a->mu);
            snprintf(phase, sizeof phase, "%s", deep ? "hash" : "done");
            if (deep) v.checked = 0;
        }
    }
    if (!err && deep && !strcmp(phase, "hash")) err = hash_phase(&v, roots, sel, cursor);
    st_root_close(&roots[0]);
    st_root_close(&roots[1]);
    pthread_mutex_unlock(&st->exec);

    /* the end: done (with a repair plan id when there is something to repair), paused or failed */
    char plan[64] = "", stamp[32];
    st_fmt_stamp(time(NULL), stamp);
    pthread_mutex_lock(&st->a->mu);
    int ok;
    long long repairs = st_scalar_locked(db, "SELECT count(*) FROM verify_findings WHERE run_id = ? AND repair IS NOT NULL", v.id, &ok);
    const char *state = err == 0 ? "done" : (deep && err == ST_E_CANCEL) ? "paused" : "failed";
    if (!err && ok && repairs > 0) snprintf(plan, sizeof plan, "r_%s_%lld", stamp, v.id);
    s = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE verify_runs SET state = ?2, plan_id = ?3, updated_at = strftime('%Y-%m-%dT%H:%M:%SZ','now'), "
                               "finished_at = CASE WHEN ?2 = 'paused' THEN NULL ELSE strftime('%Y-%m-%dT%H:%M:%SZ','now') END, "
                               "phase = CASE WHEN ?2 = 'done' THEN 'done' ELSE phase END WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, v.id);
        sqlite3_bind_text(s, 2, state, -1, SQLITE_STATIC);
        if (plan[0]) sqlite3_bind_text(s, 3, plan, -1, SQLITE_STATIC);
        sqlite3_step(s);
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    sb b;
    sb_init(&b);
    sb_printf(&b, "result {\"depth\":\"%s\",\"checked\":%lld,\"bytes_hashed\":%lld,\"findings\":{", ja->depth, v.checked, v.bytes_hashed);
    for (int i = 0; i < 8; i++) sb_printf(&b, "%s\"%s\":%lld", i ? "," : "", finding_names[i], v.counts[i]);
    sb_puts(&b, "},\"plan_id\":");
    sb_jstr(&b, plan[0] ? plan : NULL);
    sb_printf(&b, ",\"complete\":%s,\"sidecars_applied\":0", err ? "false" : "true");
    if (err == ST_E_OFFLINE) sb_puts(&b, ",\"error\":\"root_offline\"");
    sb_puts(&b, "}");
    char *msg = sb_take(&b);
    if (msg) {
        ok_job_progress(job, 1, 1, msg);
        fprintf(stderr, "storage: verify %lld: %s\n", v.id, msg);
    }
    free(msg);
    return err ? -1 : 0;
}

int st_h_verify(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"depth", "roles", NULL};
    const char *bad = NULL;
    const sj *depth = sj_get(b, "depth"), *roles = sj_get(b, "roles");
    int rc = 0;
    int sel[2] = {1, 1};
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    if (depth && (depth->t != SJ_STR || (strcmp(depth->s, "quick") && strcmp(depth->s, "deep")))) {
        rc = st_bad(res, "depth", "depth must be quick or deep");
        goto out;
    }
    if (roles && roles->t != SJ_NULL) {
        if (roles->t != SJ_ARR || !roles->n) { rc = st_bad(res, "roles", "roles must be a list of tier roles"); goto out; }
        sel[0] = sel[1] = 0;
        for (size_t i = 0; i < roles->n; i++) {
            const sj *r = &roles->v[i];
            if (r->t == SJ_STR && !strcmp(r->s, "working")) sel[0] = 1;
            else if (r->t == SJ_STR && !strcmp(r->s, "picked")) sel[1] = 1;
            else { rc = st_bad(res, "roles", "roles must be working and/or picked"); goto out; }
        }
    }
    for (int i = 0; i < 2; i++) {
        if (!sel[i]) continue;
        st_root r;
        st_root_load(st, i ? "picked" : "working", &r);
        int online = r.state == ST_ONLINE;
        st_root_close(&r);
        if (!online) {
            char extra[48];
            snprintf(extra, sizeof extra, "\"root\":\"%s\"", i ? "picked" : "working");
            rc = st_err(res, 503, "root_offline", "the root is not online", extra);
            goto out;
        }
    }
    const char *dp = depth ? depth->s : "quick";
    char rolestr[32];
    snprintf(rolestr, sizeof rolestr, "%s", sel[0] && sel[1] ? "picked,working" : sel[0] ? "working" : "picked");
    long long busy = 0;
    unsigned tok = st_slot_take(st, 0, "storage_verify", &busy);
    if (!tok) {
        char extra[64], jid[32];
        st_job_id(busy, jid);
        snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
        rc = st_err(res, 409, "job_running", "a storage job is already running", extra);
        goto out;
    }
    sqlite3 *db = st->a->db;
    long long run = 0;
    pthread_mutex_lock(&st->a->mu);
    int ok;
    if (!strcmp(dp, "deep")) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id FROM verify_runs WHERE depth = 'deep' AND roles = ? AND state = 'paused' "
                                   "ORDER BY id DESC LIMIT 1", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, rolestr, -1, SQLITE_STATIC);
            if (sqlite3_step(s) == SQLITE_ROW) run = sqlite3_column_int64(s, 0);
        }
        sqlite3_finalize(s);
    }
    sqlite3_stmt *s = NULL;
    const char *sql = run ? "UPDATE verify_runs SET state = 'running', updated_at = ?3 WHERE id = ?4"
                          : "INSERT INTO verify_runs (depth, roles, state, created_at, updated_at) VALUES (?1, ?2, 'running', ?3, ?3)";
    char now[32];
    st_fmt_time(time(NULL), now);
    ok = sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK;
    if (ok) {
        if (!run) {
            sqlite3_bind_text(s, 1, dp, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 2, rolestr, -1, SQLITE_STATIC);
        }
        sqlite3_bind_text(s, 3, now, -1, SQLITE_STATIC);
        if (run) sqlite3_bind_int64(s, 4, run);
        ok = sqlite3_step(s) == SQLITE_DONE;
        if (ok && !run) run = sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    if (!ok) { st_slot_release(st, 0, tok); rc = st_internal(res, "verify: recording the run"); goto out; }
    st_jobarg *ja = calloc(1, sizeof *ja);
    long long id = 0;
    if (ja) {
        ja->st = st;
        ja->token = tok;
        ja->slot = 0;
        ja->run_id = run;
        snprintf(ja->depth, sizeof ja->depth, "%s", dp);
        snprintf(ja->roles, sizeof ja->roles, "%s", rolestr);
        id = ok_jobs_submit(st->a->jobs, "storage_verify", verify_fn, ja, st_jobarg_destroy);
    }
    if (id <= 0) {
        free(ja);
        st_slot_release(st, 0, tok);
        pthread_mutex_lock(&st->a->mu);
        sqlite3_stmt *u = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE verify_runs SET state = CASE depth WHEN 'deep' THEN 'paused' ELSE 'failed' END WHERE id = ?",
                               -1, &u, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(u, 1, run);
            sqlite3_step(u);
        }
        sqlite3_finalize(u);
        pthread_mutex_unlock(&st->a->mu);
        rc = st_internal(res, "verify: the job could not be started");
        goto out;
    }
    st_slot_set_job(st, 0, tok, id);
    char o[64], jid[32];
    st_job_id(id, jid);
    snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
    rc = app_json(res, 202, o) < 0 ? -1 : 0;
out:
    sj_free(b);
    return rc;
}

/* ---- stored repair plans ------------------------------------------------------------------- */

int st_repair_load_locked(sqlite3 *db, const char *plan_id, char applied[128], st_item **items, size_t *n,
                          char roles[32], char computed_at[32]) {
    *items = NULL;
    *n = 0;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, roles, applied_kinds, finished_at FROM verify_runs WHERE plan_id = ? AND state = 'done'",
                           -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(s, 1, plan_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) != SQLITE_ROW) { sqlite3_finalize(s); return 1; }
    long long run = sqlite3_column_int64(s, 0);
    snprintf(roles, 32, "%s", sqlite3_column_text(s, 1));
    snprintf(applied, 128, "%s", sqlite3_column_text(s, 2) ? (const char *)sqlite3_column_text(s, 2) : "[]");
    snprintf(computed_at, 32, "%s", sqlite3_column_text(s, 3) ? (const char *)sqlite3_column_text(s, 3) : "");
    sqlite3_finalize(s);
    /* stale once 24 hours passed or a newer verify of the same roots finished */
    time_t fin = st_parse_time(computed_at);
    if (fin < 0 || time(NULL) - fin > 24 * 3600) return 1;
    s = NULL;
    int newer = 1;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM verify_runs WHERE roles = ? AND id > ? AND state = 'done'", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, roles, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 2, run);
        if (sqlite3_step(s) == SQLITE_ROW) newer = sqlite3_column_int(s, 0) > 0;
    }
    sqlite3_finalize(s);
    if (newer) return 1;
    s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT f.seq, f.finding, f.repair, ifnull(f.asset_id,0), f.name, ifnull(f.src_root,''), f.src, "
                               "ifnull(f.dst_root,''), f.dst, f.size, f.detail, a.sha256 FROM verify_findings f "
                               "LEFT JOIN assets a ON a.id = f.asset_id WHERE f.run_id = ? AND f.repair IS NOT NULL ORDER BY f.seq",
                           -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(s, 1, run);
    size_t cap = 0;
    int err = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        const char *repair = (const char *)sqlite3_column_text(s, 2);
        char q[32];
        snprintf(q, sizeof q, "\"%s\"", repair);
        if (strstr(applied, q)) continue; /* a group is applied once */
        long long asset = sqlite3_column_int64(s, 3);
        if (asset == 0 && strcmp(repair, "remove_part") && strcmp(repair, "adopt")) continue; /* the asset went since */
        if (*n == cap) {
            cap = cap ? cap * 2 : 16;
            st_item *ni = realloc(*items, cap * sizeof *ni);
            if (!ni) { err = -1; break; }
            *items = ni;
        }
        st_item *it = &(*items)[(*n)++];
        memset(it, 0, sizeof *it);
        it->seq = sqlite3_column_int64(s, 0);
        snprintf(it->finding, sizeof it->finding, "%s", sqlite3_column_text(s, 1));
        snprintf(it->kind, sizeof it->kind, "%s", repair);
        it->asset_id = asset;
        it->name = st_col_dup(s, 4);
        snprintf(it->src_root, sizeof it->src_root, "%s", sqlite3_column_text(s, 5));
        it->src = st_col_dup(s, 6);
        snprintf(it->dst_root, sizeof it->dst_root, "%s", sqlite3_column_text(s, 7));
        it->dst = st_col_dup(s, 8);
        it->size = sqlite3_column_int64(s, 9);
        it->detail = st_col_dup(s, 10);
        if (sqlite3_column_bytes(s, 11) == 32) st_hex(sqlite3_column_blob(s, 11), 32, it->sha);
    }
    sqlite3_finalize(s);
    if (err) { st_items_free(*items, *n); *items = NULL; *n = 0; }
    return err;
}

int st_repair_mark_applied_locked(sqlite3 *db, const char *plan_id, const char *kinds_json) {
    char *cur = NULL;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT applied_kinds FROM verify_runs WHERE plan_id = ?", -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(s, 1, plan_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) == SQLITE_ROW) cur = st_col_dup(s, 0);
    sqlite3_finalize(s);
    sj *a = cur ? sj_parse(cur, strlen(cur)) : NULL, *b = sj_parse(kinds_json, strlen(kinds_json));
    free(cur);
    sb o;
    sb_init(&o);
    sb_puts(&o, "[");
    int n = 0;
    static const char *const all[5] = {"restore", "adopt", "forget", "remove_part", "release_duplicate"};
    for (int i = 0; i < 5; i++) {
        int in = 0;
        for (int k = 0; k < 2; k++) {
            sj *l = k ? b : a;
            for (size_t j = 0; l && l->t == SJ_ARR && j < l->n; j++)
                if (l->v[j].t == SJ_STR && !strcmp(l->v[j].s, all[i])) in = 1;
        }
        if (in) sb_printf(&o, "%s\"%s\"", n++ ? "," : "", all[i]);
    }
    sb_puts(&o, "]");
    sj_free(a);
    sj_free(b);
    char *js = sb_take(&o);
    if (!js) return -1;
    s = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "UPDATE verify_runs SET applied_kinds = ? WHERE plan_id = ?", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, js, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, plan_id, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(s) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(s);
    free(js);
    return rc;
}
