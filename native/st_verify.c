/* st_verify.c - POST /api/storage/verify (API.md 8.6, STORAGE.md 11) and the stored repair
 * plans it produces. Verify never changes anything on a root. A deep verify records its cursor
 * after every hashed asset, so a cancelled or interrupted one continues where it stopped. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"
#include "st_sidecar.h"
#include "wire_jobs.h"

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

typedef struct wctx { fset *set; fset *unread; ok_job *job; } wctx;

static int walk_add(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    wctx *w = user;
    if (w->job && ok_job_cancelled(w->job)) return ST_E_CANCEL;
    return fset_put(w->set, rel, size) ? -ENOMEM : 0;
}

/* st_walk's bad: size -1 is a file or folder that could not be examined (kept, so nothing
 * below it is judged from the walk); symbolic links and special files are not originals. */
static int walk_bad(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    wctx *w = user;
    if (size >= 0) return 0;
    fprintf(stderr, "storage: verify: cannot read %s; nothing below it is reported missing\n", rel);
    return fset_put(w->unread, rel, -1) ? -ENOMEM : 0;
}

/* Is rel an unreadable entry or below one? */
static int under_unread(fset *u, const char *rel) {
    if (!u->n) return 0;
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", rel);
    for (;;) {
        if (fset_get(u, buf)) return 1;
        char *sl = strrchr(buf, '/');
        if (!sl) return 0;
        *sl = 0;
    }
}

/* ---- findings ------------------------------------------------------------------------------ */

typedef struct vrun {
    st_state *st;
    ok_job *job;
    long long id;
    long long seq;
    long long counts[8]; /* missing unknown size_mismatch hash_mismatch leftover_part both_tiers sidecar_stale misplaced */
    long long checked, bytes_hashed;
    long long unreadable; /* originals that could not be examined: no finding, no repair */
    long long sidecars_applied; /* sidecars newer than the catalog taken over (after a restore) */
    const char *io_role;        /* the root whose walk failed (the job's io_error), else NULL */
} vrun;

/* A catalog change the walk decided for an asset's sidecar state (reconcile sidecarFix): applied
 * at the end of the walk, in one transaction, only to a row still as the walk saw it. */
typedef struct sfix {
    long long id, meta_rev, side_rev, new_rev; /* new_rev -1: apply sc */
    st_sc sc;
    int apply;
} sfix;
typedef struct sfixes { sfix *v; size_t n, cap; } sfixes;

static void sfixes_free(sfixes *f) {
    for (size_t i = 0; i < f->n; i++)
        if (f->v[i].apply) st_sc_free(&f->v[i].sc);
    free(f->v);
    memset(f, 0, sizeof *f);
}

static sfix *sfixes_add(sfixes *f) {
    if (f->n == f->cap) {
        size_t nc = f->cap ? f->cap * 2 : 32;
        sfix *nv = realloc(f->v, nc * sizeof *nv);
        if (!nv) return NULL;
        f->v = nv;
        f->cap = nc;
    }
    sfix *x = &f->v[f->n++];
    memset(x, 0, sizeof *x);
    return x;
}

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

/* Is there an intact-looking SSD copy (cache original or inbox file of the right size)?
 * 1 yes, 0 definitely not, -1 cannot tell (then no repair is planned: restore and forget both
 * need a definite answer). */
static int local_copy(st_state *st, const st_asset *a) {
    char ext[17], rel[256];
    int64_t sz;
    st_ext_of(a->name, ext);
    int fd = st_dir_fd(st, ST_DIR_CACHE, 0);
    int ok = 0, unsure = 0;
    if (fd >= 0) {
        st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
        int r = st_stat(fd, rel, &sz, NULL);
        ok = r == 0 && sz == a->size;
        if (r && r != -ENOENT) unsure = 1;
        close(fd);
    } else if (fd != -ENOENT) {
        unsure = 1;
    }
    if (!ok && a->import_id && st_rel_ok(a->import_id, 0) && (fd = st_dir_fd(st, ST_DIR_INBOX, 0)) >= 0) {
        snprintf(rel, sizeof rel, "%s/%s.%s", a->import_id, a->shahex, ext);
        int r = st_stat(fd, rel, &sz, NULL);
        ok = r == 0 && sz == a->size;
        if (r && r != -ENOENT) unsure = 1;
        close(fd);
    }
    return ok ? 1 : unsure ? -1 : 0;
}

/* The repair kind for a bad tier copy: restore, forget, or NULL when undecidable. */
static const char *repair_for(st_state *st, const st_asset *a) {
    int l = local_copy(st, a);
    return l > 0 ? "restore" : l == 0 ? "forget" : NULL;
}

/* 1 when an import still owns the asset (its row is inserted, its file not yet linked). */
static int importing_locked(sqlite3 *db, long long id) {
    int ok;
    long long n = st_scalar_locked(db, "SELECT count(*) FROM import_files WHERE asset_id = ? AND state = 'inserted'", id, &ok);
    return !ok || n > 0;
}

/* The re-check before a finding is recorded (a->tier_mu held, a->mu not): the row reloaded
 * must still be the same file at the same place, not imported right now and without a live
 * operation. 1 = still to be judged (*now filled; the caller frees it), 0 = skip. */
static int recheck_row(st_state *st, const st_asset *was, st_asset *now) {
    pthread_mutex_lock(&st->a->mu);
    int r = st_asset_load_locked(st->a->db, was->id, now);
    int busy = r == 0 && importing_locked(st->a->db, was->id);
    pthread_mutex_unlock(&st->a->mu);
    if (r) return 0;
    if (busy || now->live_ops > 0 || strcmp(now->tier, was->tier) || strcmp(now->stored_path, was->stored_path) ||
        memcmp(now->sha, was->sha, 32) || now->size != was->size || now->copy_of) {
        st_asset_free(now);
        return 0;
    }
    return 1;
}

static const char *base_of(const char *rel) {
    const char *s = strrchr(rel, '/');
    return s ? s + 1 : rel;
}

static int is_part(const char *rel) { return strstr(base_of(rel), ".part-") != NULL && base_of(rel)[0] == '.'; }

/* checkSidecar (internal/reconcile/verify.go): the sidecar beside an intact copy against what
 * the catalog records. When the root is said to reflect meta_rev, a sidecar of that revision is
 * there exactly when the metadata is not all default; else a sidecar_stale finding (*stale, why
 * in detail) and a fix that makes the plan rewrite it. After a restore, a sidecar newer than the
 * catalog is taken over instead (a fix with apply). Returns 0, or -1 when the sidecar could not
 * be read (the original then counts as unreadable: no finding, the verify is not complete). */
static int check_sidecar(const st_root *root, fset *set, const st_asset *a, int after_restore, int *stale, char *detail,
                         size_t cap, sfixes *fixes) {
    *stale = 0;
    char *rel = NULL;
    if (asprintf(&rel, "%s.okp", a->stored_path) < 0) return -ENOMEM;
    int has = fset_get(set, rel) != NULL;
    free(rel);
    int reflects = a->meta_rev == a->sidecar_rev_stored, deflt = st_asset_meta_default(a);
    if (!reflects && !(after_restore && has)) return 0; /* the plan has a sidecar_put for it already */
    const char *why = NULL;
    st_scread sr;
    memset(&sr, 0, sizeof sr);
    if (!has) {
        if (deflt) return 0;
        why = "no sidecar beside the original";
    } else {
        int r = st_sc_read_root(root, a->stored_path, a->sha, &sr);
        if (r) {
            fprintf(stderr, "storage: verify: the sidecar of %s/%s cannot be read (%s); not judged\n", a->tier, a->stored_path,
                    st_strerror(r));
            return r;
        }
        if (!sr.present) {
            if (deflt) return 0;
            why = "no sidecar beside the original";
        } else if (sr.problem && !strcmp(sr.problem, "newer_version")) {
            return 0; /* reported and skipped, never rewritten */
        } else if (!sr.usable) {
            snprintf(detail, cap, "the sidecar is %s", sr.problem ? sr.problem : "invalid");
            why = detail;
        } else if (after_restore && sr.sc.meta_rev > a->meta_rev) {
            sfix *x = sfixes_add(fixes);
            if (!x) { st_scread_free(&sr); return -ENOMEM; }
            x->id = a->id;
            x->meta_rev = a->meta_rev;
            x->side_rev = a->sidecar_rev_stored;
            x->new_rev = -1;
            x->apply = 1;
            x->sc = sr.sc; /* moved */
            memset(&sr, 0, sizeof sr);
            return 0;
        } else if (deflt) {
            why = "a sidecar beside an original whose metadata is all default";
        } else if (sr.sc.meta_rev != a->meta_rev) {
            snprintf(detail, cap, "the sidecar has revision %lld, the catalog %lld", sr.sc.meta_rev, a->meta_rev);
            why = detail;
        }
        st_scread_free(&sr);
    }
    if (!why || !reflects) return 0;
    if (why != detail) snprintf(detail, cap, "%s", why);
    sfix *x = sfixes_add(fixes);
    if (!x) return -ENOMEM;
    x->id = a->id;
    x->meta_rev = a->meta_rev;
    x->side_rev = a->sidecar_rev_stored;
    x->new_rev = st_stale_sidecar_rev(a->meta_rev, deflt);
    *stale = 1;
    return 0;
}

/* recordWalk's sidecar decisions: each applied only to a row still as the walk saw it. */
static int apply_fixes(vrun *v, sfixes *fx) {
    if (!fx->n) return 0;
    sqlite3 *db = v->st->a->db;
    char now[32];
    st_fmt_time(time(NULL), now);
    long long used = 0;
    pthread_mutex_lock(&v->st->a->mu);
    int err = st_begin_locked(db);
    for (size_t i = 0; i < fx->n && !err; i++) {
        sfix *x = &fx->v[i];
        sqlite3_stmt *s = NULL;
        int same = 0;
        if (sqlite3_prepare_v2(db, "SELECT meta_rev = ?2 AND sidecar_rev_stored = ?3 AND live_ops = 0 FROM assets WHERE id = ?1",
                               -1, &s, NULL) != SQLITE_OK) { err = -1; break; }
        sqlite3_bind_int64(s, 1, x->id);
        sqlite3_bind_int64(s, 2, x->meta_rev);
        sqlite3_bind_int64(s, 3, x->side_rev);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_ROW) same = sqlite3_column_int(s, 0);
        else if (rc != SQLITE_DONE) err = -1;
        sqlite3_finalize(s);
        if (err || !same) continue;
        if (x->apply) {
            if (st_apply_sidecar_locked(db, x->id, &x->sc, now) != SQLITE_OK) err = -1;
            else used++;
            continue;
        }
        if (sqlite3_prepare_v2(db, "UPDATE assets SET sidecar_rev_stored = ?2 WHERE id = ?1", -1, &s, NULL) != SQLITE_OK) { err = -1; break; }
        sqlite3_bind_int64(s, 1, x->id);
        sqlite3_bind_int64(s, 2, x->new_rev);
        if (sqlite3_step(s) != SQLITE_DONE) err = -1;
        sqlite3_finalize(s);
    }
    if (err) st_rollback_locked(db);
    else err = st_commit_locked(db);
    pthread_mutex_unlock(&v->st->a->mu);
    if (!err) {
        v->sidecars_applied += used;
        if (used) fprintf(stderr, "storage: verify %lld: took the newer metadata of %lld sidecars on the roots into the catalog\n", v->id, used);
        if (used && v->job) wire_job_log(v->job, "info", "took the newer metadata of %lld sidecars on the roots into the catalog", used);
    }
    return err ? -EIO : 0;
}

/* The walk phase: compares the files on the roots with the catalog. Only a file that is
 * absent (ENOENT, checked again under a->tier_mu) is missing; a file or folder that cannot be
 * examined is counted as unreadable and gets no finding and no repair. */
static int walk_phase(vrun *v, st_root *roots, int nroots, int sel[2]) {
    st_state *st = v->st;
    sqlite3 *db = st->a->db;
    fset sets[2] = {{0}, {0}}, unread[2] = {{0}, {0}};
    int err = 0;
    sfixes fixes = {0};
    /* after a restore, a verify of both tier roots takes newer sidecars into the catalog */
    app_reconcile rr;
    pthread_mutex_lock(&st->a->mu);
    int after_restore = sel[0] && sel[1] && st_reconcile_locked(db, &rr) && rr.needed;
    pthread_mutex_unlock(&st->a->mu);
    for (int i = 0; i < 2 && !err; i++) {
        if (!sel[i]) continue;
        wctx w = {&sets[i], &unread[i], v->job};
        err = st_t_walk(&roots[i], "", 1, walk_add, walk_bad, &w);
        if (err == ST_E_CANCEL) break;
        if (err) v->io_role = i ? "picked" : "working";
    }
    (void)nroots;
    if (err) goto out;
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
                int importing = r == 0 && importing_locked(db, ids[k]);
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
                /* an import that has not finished owns its asset and file; an operation in
                 * flight owns its asset (STORAGE.md 7.3) */
                v->checked++;
                if (importing || a.live_ops > 0) { st_asset_free(&a); continue; }
                if (!e || e->size != a.size) {
                    /* bad by the walk: judged again under a->tier_mu (not across the network: no
                     * import writes to an okdisk root), on the row as it is now */
                    int tlock = !st_tier_remote(&roots[i]);
                    if (tlock) pthread_mutex_lock(&st->a->tier_mu);
                    st_asset cur;
                    if (recheck_row(st, &a, &cur)) {
                        int64_t sz = 0;
                        int sr = st_t_stat(&roots[i], cur.stored_path, &sz);
                        const char *repl = NULL;
                        if (sr == 0 && sz == cur.size) {
                            /* there now (linked after the walk): not a finding */
                        } else if ((sr && sr != -ENOENT) || under_unread(&unread[i], cur.stored_path)) {
                            v->unreadable++; /* cannot tell: never missing, never repaired */
                            fprintf(stderr, "storage: verify: %s/%s cannot be examined (%s); not reported missing\n", role,
                                    cur.stored_path, st_strerror(sr ? sr : -EACCES));
                        } else if (sr == 0) {
                            repl = repair_for(st, &cur);
                            char d[80];
                            snprintf(d, sizeof d, "size %lld, recorded %lld", (long long)sz, cur.size);
                            pthread_mutex_lock(&st->a->mu);
                            err = add_finding_locked(v, "walk", "size_mismatch", repl, cur.id, cur.name, role,
                                                     repl && repl[0] == 'f' ? cur.stored_path : NULL, role,
                                                     repl && repl[0] == 'r' ? cur.stored_path : NULL, cur.size, d);
                            pthread_mutex_unlock(&st->a->mu);
                        } else {
                            /* absent: a file of the same name and size elsewhere on a tier root is misplaced */
                            const char *found = NULL, *froot = NULL;
                            for (int t = 0; t < 2 && !found; t++) {
                                if (!sel[t]) continue;
                                for (size_t q = 0; q < sets[t].cap; q++) {
                                    fent *c = &sets[t].t[q];
                                    if (c->rel && !c->used && c->size == cur.size && !strcmp(base_of(c->rel), cur.name)) {
                                        found = c->rel;
                                        froot = t ? "picked" : "working";
                                        c->used = 1;
                                        break;
                                    }
                                }
                            }
                            if (!found) repl = repair_for(st, &cur);
                            pthread_mutex_lock(&st->a->mu);
                            if (found)
                                err = add_finding_locked(v, "walk", "misplaced", "adopt", cur.id, cur.name, froot, found, role,
                                                         cur.stored_path, cur.size, NULL);
                            else
                                err = add_finding_locked(v, "walk", "missing", repl, cur.id, cur.name, role,
                                                         repl && repl[0] == 'f' ? cur.stored_path : NULL, role,
                                                         repl && repl[0] == 'r' ? cur.stored_path : NULL, cur.size, NULL);
                            pthread_mutex_unlock(&st->a->mu);
                        }
                        st_asset_free(&cur);
                    }
                    if (tlock) pthread_mutex_unlock(&st->a->tier_mu);
                }
                int oi = !i;
                fent *dup = sel[oi] ? fset_get(&sets[oi], a.stored_path) : NULL;
                /* the sidecar of an intact copy (judged on the walk's sizes, as the copy itself) */
                int stale = 0;
                char sdetail[96] = "";
                if (!err && e && e->size == a.size) {
                    int scr = check_sidecar(&roots[i], &sets[i], &a, after_restore, &stale, sdetail, sizeof sdetail, &fixes);
                    if (scr == ST_E_CANCEL || scr == -ENOMEM) {
                        err = scr;
                    } else if (scr) {
                        v->unreadable++;
                        if (v->job) wire_job_log(v->job, "warn", "%s:%s.okp: %s (not judged)", role, a.stored_path, st_strerror(scr));
                    }
                }
                pthread_mutex_lock(&st->a->mu);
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
                if (!err && stale) {
                    char *srel = NULL;
                    if (asprintf(&srel, "%s.okp", a.stored_path) < 0) err = -ENOMEM;
                    else err = add_finding_locked(v, "walk", "sidecar_stale", NULL, a.id, a.name, NULL, NULL, role, srel, 0, sdetail);
                    free(srel);
                }
                pthread_mutex_unlock(&st->a->mu);
                st_asset_free(&a);
            }
            if (v->job) ok_job_progress(v->job, (unsigned)v->checked, 0, "verifying");
        }
    }
    /* files nobody accounts for: leftover parts and unknown originals (an unknown file is
     * checked again under a->tier_mu: an import may have recorded it since the walk) */
    for (int i = 0; i < 2 && !err; i++) {
        if (!sel[i]) continue;
        const char *role = i ? "picked" : "working";
        pthread_mutex_lock(&st->a->tier_mu);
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
            } else if (st_ignored_rel(c->rel)) {
                continue; /* reconcile.ignoredRel: names starting with '.' are not the library's */
            } else if (st_is_sidecar_rel(c->rel)) {
                /* a sidecar beside nothing the library has there: reported, left in place */
                size_t L = strlen(c->rel);
                char *orig = strndup(c->rel, L - 4);
                if (!orig) { err = -ENOMEM; break; }
                long long claimed = fset_get(&sets[i], orig) ? 1 : 0;
                if (!claimed) {
                    sqlite3_stmt *s = NULL;
                    claimed = 1;
                    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM assets WHERE tier = ?1 AND stored_path = ?2", -1, &s, NULL) == SQLITE_OK) {
                        sqlite3_bind_text(s, 1, role, -1, SQLITE_STATIC);
                        sqlite3_bind_text(s, 2, orig, -1, SQLITE_STATIC);
                        if (sqlite3_step(s) == SQLITE_ROW) claimed = sqlite3_column_int64(s, 0);
                    }
                    sqlite3_finalize(s);
                }
                free(orig);
                if (!claimed)
                    err = add_finding_locked(v, "walk", "unknown", NULL, 0, base_of(c->rel), role, c->rel, NULL, NULL, c->size,
                                             "a sidecar with no original beside it; left in place");
            } else {
                sqlite3_stmt *s = NULL;
                long long claimed = 1;
                if (sqlite3_prepare_v2(db, "SELECT count(*) FROM assets WHERE tier = ?1 AND stored_path = ?2", -1, &s, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(s, 1, role, -1, SQLITE_STATIC);
                    sqlite3_bind_text(s, 2, c->rel, -1, SQLITE_STATIC);
                    if (sqlite3_step(s) == SQLITE_ROW) claimed = sqlite3_column_int64(s, 0);
                }
                sqlite3_finalize(s);
                if (claimed) continue; /* recorded since the walk, or undecidable: not unknown */
                /* catalogued in place when the plan is applied; never a file at the top of the root
                 * or an empty one */
                const char *repair = "adopt", *detail = NULL;
                if (!strchr(c->rel, '/')) repair = NULL, detail = "a file at the top of the root; photos live in folders";
                else if (c->size == 0) repair = NULL, detail = "an empty file (damaged: empty) is never catalogued";
                err = add_finding_locked(v, "walk", "unknown", repair, 0, base_of(c->rel), role, c->rel, NULL, NULL, c->size, detail);
            }
        }
        pthread_mutex_unlock(&st->a->mu);
        pthread_mutex_unlock(&st->a->tier_mu);
    }
    if (!err) err = apply_fixes(v, &fixes);
out:
    sfixes_free(&fixes);
    fset_free(&sets[0]);
    fset_free(&sets[1]);
    fset_free(&unread[0]);
    fset_free(&unread[1]);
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
                                   "AND substr(stored_path, 1, 16) <> '.okphotos/trash/' AND NOT EXISTS (SELECT 1 FROM import_files f "
                                   "WHERE f.asset_id = assets.id AND f.state = 'inserted') ORDER BY id LIMIT 1", -1, &s, NULL) == SQLITE_OK) {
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
        const st_root *tr = &roots[!strcmp(a.tier, "picked")];
        uint8_t sha[32];
        int64_t n = 0, sz;
        int fr = st_t_stat(tr, a.stored_path, &sz);
        if (fr == 0 && sz == a.size) fr = st_t_hash(tr, a.stored_path, sha, &n, st_cancelled_cb, v->job); /* okdisk: the server's hash */
        else if (fr == 0 || fr == -ENOENT) fr = 1; /* missing or wrong size: the walk reported it */
        if (fr == ST_E_CANCEL) { st_asset_free(&a); err = fr; break; }
        if (fr < 0 && fr != -ENOENT) {
            v->unreadable++; /* cannot tell: no finding */
            fprintf(stderr, "storage: verify: %s/%s cannot be read (%s); not judged\n", a.tier, a.stored_path, st_strerror(fr));
            if (v->job) wire_job_log(v->job, "warn", "%s:%s: %s (not judged)", a.tier, a.stored_path, st_strerror(fr));
        }
        /* a mismatch is judged again under a->tier_mu on the row as it is now (same file, same
         * place, still there with its size) before it is recorded */
        int mismatch = fr == 0 && memcmp(sha, a.sha, 32) != 0, tier_held = mismatch && !st_tier_remote(tr);
        const char *repl = NULL;
        if (mismatch) {
            if (tier_held) pthread_mutex_lock(&st->a->tier_mu);
            st_asset cur;
            mismatch = recheck_row(st, &a, &cur);
            if (mismatch) {
                int64_t sz2;
                mismatch = st_t_stat(tr, cur.stored_path, &sz2) == 0 && sz2 == cur.size;
                st_asset_free(&cur);
            }
            if (mismatch) repl = repair_for(st, &a);
        }
        pthread_mutex_lock(&st->a->mu);
        int e = st_begin_locked(db);
        if (fr == 0) {
            v->bytes_hashed += n;
            if (mismatch) {
                e = e ? e : add_finding_locked(v, "hash", "hash_mismatch", repl, a.id, a.name, a.tier,
                                               repl && repl[0] == 'f' ? a.stored_path : NULL, a.tier,
                                               repl && repl[0] == 'r' ? a.stored_path : NULL, a.size, NULL);
            } else if (memcmp(sha, a.sha, 32)) {
                /* changed since it was read: judged by the next verify */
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
        if (tier_held) pthread_mutex_unlock(&st->a->tier_mu);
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
    wire_job_unit(job, deep ? "bytes" : "assets"); /* reconcile verifier.execute */
    pthread_mutex_lock(&st->exec); /* no operation moves files while the roots are compared */
    st_root roots[2];
    st_root_load(st, "working", &roots[0]);
    st_root_load(st, "picked", &roots[1]);
    int err = 0;
    const char *off_role = NULL, *off_state = NULL;
    for (int i = 0; i < 2; i++)
        if (sel[i] && roots[i].state != ST_ONLINE && !err) {
            err = ST_E_OFFLINE;
            off_role = i ? "picked" : "working";
            off_state = st_root_state_name(roots[i].state);
        }
    char phase[8] = "walk";
    long long cursor = 0, was_checked = 0;
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT phase, cursor, checked, bytes_hashed, (SELECT ifnull(max(seq),0) FROM verify_findings "
                               "WHERE run_id = ?1) FROM verify_runs WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, v.id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            snprintf(phase, sizeof phase, "%s", sqlite3_column_text(s, 0));
            cursor = sqlite3_column_int64(s, 1);
            was_checked = sqlite3_column_int64(s, 2);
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
    if (!err && deep && (strcmp(phase, "walk") || cursor > 0))
        wire_job_log(job, "info", "continuing deep verify %lld after asset %lld (%lld assets, %lld bytes already hashed)", v.id,
                     cursor, was_checked, v.bytes_hashed);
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
    /* A restore's reconcile (app.h) ends with this run, in the same transaction, only when it is
     * a complete verify of both tier roots, started after the restore, with no finding at all
     * (and every original examined). Anything else leaves storage actions held. */
    app_reconcile rr;
    int hold = st_reconcile_locked(db, &rr), cleared = 0, began = st_begin_locked(db) == 0;
    long long nfind = st_scalar_locked(db, "SELECT count(*) FROM verify_findings WHERE run_id = ?", v.id, &ok);
    if (!ok) nfind = -1;
    s = NULL;
    int upd = 0;
    if (sqlite3_prepare_v2(db, "UPDATE verify_runs SET state = ?2, plan_id = ?3, updated_at = strftime('%Y-%m-%dT%H:%M:%SZ','now'), "
                               "finished_at = CASE WHEN ?2 = 'paused' THEN NULL ELSE strftime('%Y-%m-%dT%H:%M:%SZ','now') END, "
                               "phase = CASE WHEN ?2 = 'done' THEN 'done' ELSE phase END WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, v.id);
        sqlite3_bind_text(s, 2, state, -1, SQLITE_STATIC);
        if (plan[0]) sqlite3_bind_text(s, 3, plan, -1, SQLITE_STATIC);
        upd = sqlite3_step(s) == SQLITE_DONE;
    }
    sqlite3_finalize(s);
    int complete = !err && !v.unreadable && sel[0] && sel[1];
    if (began && upd && hold && rr.baseline && v.id > rr.verify_runs && complete && nfind == 0)
        cleared = st_setting_put_locked(db, APP_RECONCILE_KEY, NULL) == 0;
    if (began && (st_commit_locked(db) != 0)) {
        st_rollback_locked(db);
        cleared = 0;
    }
    pthread_mutex_unlock(&st->a->mu);
    if (cleared) {
        fprintf(stderr, "storage: verify %lld: the restore is reconciled (both tier roots verified, nothing found); "
                        "storage actions resume\n", v.id);
        wire_job_log(job, "info", "the catalog restored from backup is reconciled with the roots");
        storage_kick(st->a);
    } else if (hold && !err) {
        fprintf(stderr, "storage: verify %lld: the restore is NOT reconciled (%s); storage actions stay held\n", v.id,
                !rr.baseline ? "no baseline recorded" : v.id <= rr.verify_runs ? "a run from before the restore"
                : !(sel[0] && sel[1]) ? "both tier roots must be verified" : v.unreadable ? "unreadable originals"
                : nfind != 0 ? "findings remain: apply the repair plan, then verify again" : "not recorded");
    }
    /* The job's result: reconcile VerifyResult (same members, same order), also as the partial
     * result of a cancelled or failed run (complete false). "unreadable" (originals that could
     * not be examined, so the verify is not complete) is the native daemon's own, last. */
    sb b;
    sb_init(&b);
    sb_printf(&b, "{\"depth\":\"%s\",\"checked\":%lld,\"bytes_hashed\":%lld,\"findings\":{", ja->depth, v.checked,
              v.bytes_hashed);
    for (int i = 0; i < 8; i++) sb_printf(&b, "%s\"%s\":%lld", i ? "," : "", finding_names[i], v.counts[i]);
    sb_puts(&b, "},\"plan_id\":");
    sb_jstr(&b, plan[0] ? plan : NULL);
    sb_printf(&b, ",\"complete\":%s,\"sidecars_applied\":%lld,\"unreadable\":%lld}", err || v.unreadable ? "false" : "true",
              v.sidecars_applied, v.unreadable);
    char *msg = sb_take(&b);
    if (msg) {
        wire_job_result(job, msg);
        fprintf(stderr, "storage: verify %lld: %s\n", v.id, msg);
    }
    free(msg);
    if (err == ST_E_OFFLINE)
        wire_job_fail(job, "root_offline", "the %s root is %s", off_role ? off_role : "working", off_state ? off_state : "offline");
    else if (err && err != ST_E_CANCEL && v.io_role)
        wire_job_fail(job, "io_error", "the %s root: %s", v.io_role, st_strerror(err));
    else if (err && err != ST_E_CANCEL)
        wire_job_fail(job, "internal_error", "verify %lld: %s", v.id, st_strerror(err));
    /* No closing progress: Go leaves the last one (the result says the rest). */
    return err ? -1 : 0;
}

long long st_verify_start(st_state *st, const char *dp, const int sel[2], long long *busy) {
    char rolestr[32];
    snprintf(rolestr, sizeof rolestr, "%s", sel[0] && sel[1] ? "picked,working" : sel[0] ? "working" : "picked");
    *busy = 0;
    unsigned tok = st_slot_take(st, 0, "storage_verify", busy);
    if (!tok) return 0;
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
    if (!ok) {
        st_slot_release(st, 0, tok);
        return -1;
    }
    st_jobarg *ja = calloc(1, sizeof *ja);
    long long id = 0;
    if (ja) {
        ja->st = st;
        ja->token = tok;
        ja->slot = 0;
        ja->run_id = run;
        snprintf(ja->depth, sizeof ja->depth, "%s", dp);
        snprintf(ja->roles, sizeof ja->roles, "%s", rolestr);
        id = app_jobs_submit(st->a->jobs, "storage_verify", verify_fn, ja, st_jobarg_destroy);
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
        return -1;
    }
    st_slot_set_job(st, 0, tok, id);
    return id;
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
    long long busy = 0, id = st_verify_start(st, dp, sel, &busy);
    if (id == 0) {
        char extra[64], jid[32];
        st_job_id(busy, jid);
        snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
        rc = st_err(res, 409, "job_running", "a storage job is already running", extra);
        goto out;
    }
    if (id < 0) { rc = st_internal(res, "verify: the run could not be recorded or started"); goto out; }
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
