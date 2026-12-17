/* im_scan.c - the import scan (docs/API.md 7, internal/ingest/scan.go): a read-only walk of a
 * source directory below ROOT/inbox or ROOT/originals, hashing every file, a RAW/TIFF header
 * probe, and the status of every file in rel order (empty -> duplicate -> truncated ->
 * collision -> new). Names starting with '.' are ignored and counted; symlinks and special
 * files are skipped, never followed. */
#include "im.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

const char *im_status_name(int st) {
    switch (st) {
    case IM_ST_NEW: return "new";
    case IM_ST_DUPLICATE: return "duplicate";
    case IM_ST_COLLISION: return "collision";
    case IM_ST_DAMAGED: return "damaged";
    }
    return "";
}

const char *im_damaged_name(int d) {
    return d == IM_DMG_EMPTY ? "empty" : d == IM_DMG_TRUNCATED ? "truncated" : NULL;
}

void im_items_free(im_item *items, size_t n) {
    for (size_t i = 0; items && i < n; i++) {
        free(items[i].rel);
        free(items[i].name);
        free(items[i].dest_folder);
        free(items[i].dest_name);
    }
    free(items);
}

/* ---- small sets ------------------------------------------------------------------------------- */

typedef struct strset {
    char **k;
    size_t cap, n;
} strset;

static uint64_t fnv(const void *p, size_t n) {
    const unsigned char *b = p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static int set_has(const strset *s, const char *k) {
    if (!s->cap) return 0;
    for (size_t i = fnv(k, strlen(k)) & (s->cap - 1);; i = (i + 1) & (s->cap - 1)) {
        if (!s->k[i]) return 0;
        if (strcmp(s->k[i], k) == 0) return 1;
    }
}

static int set_add(strset *s, const char *k) {
    if (set_has(s, k)) return 0;
    if ((s->n + 1) * 2 > s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 64;
        char **nk = calloc(cap, sizeof *nk);
        if (!nk) return -1;
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->k[i]) continue;
            size_t j = fnv(s->k[i], strlen(s->k[i])) & (cap - 1);
            while (nk[j]) j = (j + 1) & (cap - 1);
            nk[j] = s->k[i];
        }
        free(s->k);
        s->k = nk;
        s->cap = cap;
    }
    char *d = im_strdup(k);
    if (!d) return -1;
    size_t i = fnv(k, strlen(k)) & (s->cap - 1);
    while (s->k[i]) i = (i + 1) & (s->cap - 1);
    s->k[i] = d;
    s->n++;
    return 0;
}

static void set_free(strset *s) {
    for (size_t i = 0; i < s->cap; i++) free(s->k[i]);
    free(s->k);
    memset(s, 0, sizeof *s);
}

/* ---- the decider (scan.go decider) ------------------------------------------------------------ */

typedef struct dfolder {
    char *folder; /* destination folder as planned */
    char *path;   /* the catalog folder's path when it exists (case may differ), else folder */
    strset lib;   /* folded names of assets there (trash included: names stay reserved) */
    strset taken; /* folded names given in this scan */
    int dfd;      /* ROOT/originals/<path>, -1 if absent */
} dfolder;

typedef struct decider {
    const char *dest;
    const char *tierdir; /* the working tier root ("originals/<sub>"), NULL or "" if none */
    dfolder *f;
    size_t nf, capf;
    /* sha -> index of the first file with those bytes (open addressing) */
    uint8_t (*sk)[32];
    int *sv;
    size_t scap, sn;
} decider;

static void decider_free(decider *d) {
    for (size_t i = 0; i < d->nf; i++) {
        free(d->f[i].folder);
        free(d->f[i].path);
        set_free(&d->f[i].lib);
        set_free(&d->f[i].taken);
        if (d->f[i].dfd >= 0) close(d->f[i].dfd);
    }
    free(d->f);
    free(d->sk);
    free(d->sv);
}

static int seen_get(const decider *d, const uint8_t sha[32]) {
    if (!d->scap) return -1;
    for (size_t i = fnv(sha, 8) & (d->scap - 1);; i = (i + 1) & (d->scap - 1)) {
        if (d->sv[i] < 0) return -1;
        if (memcmp(d->sk[i], sha, 32) == 0) return d->sv[i];
    }
}

static int seen_put(decider *d, const uint8_t sha[32], int idx) {
    if ((d->sn + 1) * 2 > d->scap) {
        size_t cap = d->scap ? d->scap * 2 : 256;
        uint8_t(*nk)[32] = malloc(cap * 32);
        int *nv = malloc(cap * sizeof(int));
        if (!nk || !nv) { free(nk); free(nv); return -1; }
        for (size_t i = 0; i < cap; i++) nv[i] = -1;
        for (size_t i = 0; i < d->scap; i++) {
            if (d->sv[i] < 0) continue;
            size_t j = fnv(d->sk[i], 8) & (cap - 1);
            while (nv[j] >= 0) j = (j + 1) & (cap - 1);
            memcpy(nk[j], d->sk[i], 32);
            nv[j] = d->sv[i];
        }
        free(d->sk);
        free(d->sv);
        d->sk = nk;
        d->sv = nv;
        d->scap = cap;
    }
    size_t i = fnv(sha, 8) & (d->scap - 1);
    while (d->sv[i] >= 0) i = (i + 1) & (d->scap - 1);
    memcpy(d->sk[i], sha, 32);
    d->sv[i] = idx;
    d->sn++;
    return 0;
}

static dfolder *folder_of(decider *d, sqlite3 *db, const char *folder, int *rc) {
    for (size_t i = 0; i < d->nf; i++)
        if (strcmp(d->f[i].folder, folder) == 0) return &d->f[i];
    if (d->nf == d->capf) {
        size_t cap = d->capf ? d->capf * 2 : 8;
        dfolder *nf = realloc(d->f, cap * sizeof *nf);
        if (!nf) { *rc = SQLITE_NOMEM; return NULL; }
        d->f = nf;
        d->capf = cap;
    }
    dfolder *f = &d->f[d->nf];
    memset(f, 0, sizeof *f);
    f->dfd = -1;
    f->folder = im_strdup(folder);
    if (!f->folder) { *rc = SQLITE_NOMEM; return NULL; }
    d->nf++;
    if (!*folder) return f;
    char *fold = im_fold(folder);
    sqlite3_stmt *st = NULL;
    *rc = sqlite3_prepare_v2(db, "SELECT path FROM folders WHERE path_fold = ?1", -1, &st, NULL);
    if (*rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fold, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) f->path = im_strdup((const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        *rc = sqlite3_prepare_v2(db, "SELECT a.name_fold FROM assets a JOIN folders f ON f.id = a.folder_id"
                                     " WHERE f.path_fold = ?1", -1, &st, NULL);
    }
    if (*rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fold, -1, SQLITE_TRANSIENT);
        int s;
        while ((s = sqlite3_step(st)) == SQLITE_ROW) set_add(&f->lib, (const char *)sqlite3_column_text(st, 0));
        if (s != SQLITE_DONE) *rc = s;
        sqlite3_finalize(st);
    }
    free(fold);
    if (*rc != SQLITE_OK) return NULL;
    if (!f->path) f->path = im_strdup(folder);
    if (f->path && d->tierdir && *d->tierdir) {
        int fd = im_open_in(G.root, d->tierdir, f->path, 'd');
        f->dfd = fd >= 0 ? fd : -1;
    }
    return f;
}

/* A name is taken in the destination when the catalog has it (case-insensitively), this scan
 * gave it already, or a file of that name sits in <working tier root>/<folder> (any
 * case-sensitive entry, catalogued or not). */
static int name_taken(dfolder *f, const char *name, const char *fold) {
    if (set_has(&f->lib, fold) || set_has(&f->taken, fold)) return 1;
    if (f->dfd >= 0) {
        struct stat st;
        if (fstatat(f->dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) return 1;
    }
    return 0;
}

/* ingest.destOf: the library folder and cleaned name a source file lands at. */
static int dest_of(const char *dest, const char *rel, char **folder, char **name) {
    const char *slash = strrchr(rel, '/');
    *name = im_clean_name(slash ? slash + 1 : rel);
    im_jb b = {0};
    im_jb_raw(&b, "");
    if (*dest) im_jb_raw(&b, dest);
    if (slash) {
        char *dir = strndup(rel, (size_t)(slash - rel));
        for (char *seg = dir, *next; dir && seg; seg = next) {
            next = strchr(seg, '/');
            if (next) *next++ = 0;
            char *c = im_clean_name(seg);
            if (b.n) im_jb_raw(&b, "/");
            im_jb_raw(&b, c ? c : "_");
            free(c);
        }
        free(dir);
    }
    *folder = b.oom ? NULL : im_strdup(im_jb_cstr(&b));
    im_jb_free(&b);
    return (*folder && *name) ? 0 : -1;
}

/* catalog.ImportMatch: a non-trashed physical asset with these bytes. */
static int import_match(sqlite3 *db, const uint8_t sha[32], int64_t *id) {
    sqlite3_stmt *st = NULL;
    *id = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT id, trashed_at IS NOT NULL FROM assets WHERE copy_of IS NULL"
                                    " AND ((file_sha256 IS NULL AND sha256 = ?1) OR file_sha256 = ?1)"
                                    " ORDER BY trashed_at IS NOT NULL, id LIMIT 1", -1, &st, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_blob(st, 1, sha, 32, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        if (!sqlite3_column_int(st, 1)) *id = sqlite3_column_int64(st, 0);
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(st);
    return rc;
}

static int quick_duplicate(sqlite3 *db, const char *abs, int64_t size, int64_t mtime_ns, int64_t *id) {
    sqlite3_stmt *st = NULL;
    *id = 0;
    int rc = sqlite3_prepare_v2(db,
        "SELECT a.id FROM import_files f JOIN assets prev ON prev.id = coalesce(f.asset_id, f.dup_of)"
        " JOIN assets a ON a.copy_of IS NULL AND a.trashed_at IS NULL AND"
        " ((a.file_sha256 IS NULL AND a.sha256 = coalesce(prev.file_sha256, prev.sha256))"
        "  OR a.file_sha256 = coalesce(prev.file_sha256, prev.sha256))"
        " WHERE f.source_path = ?1 AND f.size = ?2 AND f.mtime_ns = ?3"
        " AND (f.asset_id IS NOT NULL OR f.dup_of IS NOT NULL) LIMIT 1", -1, &st, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_text(st, 1, abs, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, size);
    sqlite3_bind_int64(st, 3, mtime_ns);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) *id = sqlite3_column_int64(st, 0);
    rc = (rc == SQLITE_ROW || rc == SQLITE_DONE) ? SQLITE_OK : rc;
    sqlite3_finalize(st);
    return rc;
}

/* Decides items[i]; every earlier item has been decided. source: absolute source directory. */
static int decide(decider *d, sqlite3 *db, const char *source, im_item *items, size_t i, int excluded) {
    im_item *f = &items[i];
    free(f->dest_folder);
    free(f->dest_name);
    f->dest_folder = f->dest_name = NULL;
    if (dest_of(d->dest, f->rel, &f->dest_folder, &f->dest_name) != 0) return SQLITE_NOMEM;
    f->status = IM_ST_NONE;
    f->dup_of = 0;
    f->dup_index = -1;
    f->import = 0;
    int rc = SQLITE_OK;
    dfolder *lf = folder_of(d, db, f->dest_folder, &rc);
    if (!lf) return rc;
    if (f->damaged == IM_DMG_EMPTY) {
        f->status = IM_ST_DAMAGED;
        return SQLITE_OK;
    }
    int64_t id = 0;
    if (f->has_sha) {
        int j = seen_get(d, f->sha);
        if (j >= 0) {
            f->status = IM_ST_DUPLICATE;
            f->dup_index = j;
            return SQLITE_OK;
        }
        if ((rc = import_match(db, f->sha, &id)) != SQLITE_OK) return rc;
    } else {
        char *abs = strcmp(source, "/") == 0 ? im_printf("/%s", f->rel) : im_printf("%s/%s", source, f->rel);
        if (!abs) return SQLITE_NOMEM;
        rc = quick_duplicate(db, abs, f->size, f->mtime_ns, &id);
        free(abs);
        if (rc != SQLITE_OK) return rc;
    }
    if (id) {
        f->status = IM_ST_DUPLICATE;
        f->dup_of = id;
        return SQLITE_OK;
    }
    if (excluded) return SQLITE_OK;
    if (f->has_sha && seen_put(d, f->sha, (int)i) != 0) return SQLITE_NOMEM;
    f->import = 1;
    char *fold = im_fold(f->dest_name);
    if (!fold) return SQLITE_NOMEM;
    int clash = name_taken(lf, f->dest_name, fold);
    for (int n = 2; clash; n++) {
        char *cand = im_with_suffix(f->dest_name, n), *cf = cand ? im_fold(cand) : NULL;
        if (!cand || !cf) { free(cand); free(cf); free(fold); return SQLITE_NOMEM; }
        if (!name_taken(lf, cand, cf)) {
            free(f->dest_name);
            free(fold);
            f->dest_name = cand;
            fold = cf;
            break;
        }
        free(cand);
        free(cf);
    }
    set_add(&lf->taken, fold);
    free(fold);
    f->status = f->damaged == IM_DMG_TRUNCATED ? IM_ST_DAMAGED : clash ? IM_ST_COLLISION : IM_ST_NEW;
    return SQLITE_OK;
}

int im_decide_all(sqlite3 *db, const char *source, const char *dest, im_item *items, size_t n,
                 const char *excluded, const char *tierdir) {
    decider d = {.dest = dest, .tierdir = tierdir};
    int rc = SQLITE_OK;
    for (size_t i = 0; i < n && rc == SQLITE_OK; i++) rc = decide(&d, db, source, items, i, excluded && excluded[i]);
    decider_free(&d);
    return rc;
}

/* ---- the walk ----------------------------------------------------------------------------------- */

typedef struct walk {
    im_item *v;
    size_t n, cap;
    long ignored, skipped;
    ok_job *job;
    int err; /* errno of the source itself */
    const char *skip[2]; /* tier roots below the source, relative to it (docs/API.md 7) */
    im_devino skip_di[8]; /* Go layout: STATE, CACHE, temp and storage roots, by device and inode */
    int n_skip_di;
} walk;

static int is_skipped(const walk *w, const char *rel) {
    for (int i = 0; i < 2; i++)
        if (w->skip[i] && strcmp(w->skip[i], rel) == 0) return 1;
    return 0;
}

static int skipped_di(const walk *w, const struct stat *st) {
    for (int i = 0; i < w->n_skip_di; i++)
        if (w->skip_di[i].dev == st->st_dev && w->skip_di[i].ino == st->st_ino) return 1;
    return 0;
}

static int walk_dir(walk *w, int dfd, const char *rel) {
    DIR *dir = fdopendir(dfd);
    if (!dir) {
        close(dfd);
        return -1;
    }
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(dir))) {
        if (w->job && ok_job_cancelled(w->job)) { rc = -2; break; }
        const char *name = e->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (name[0] == '.') { w->ignored++; continue; }
        struct stat st;
        if (fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) != 0) { w->skipped++; continue; }
        char *r = *rel ? im_printf("%s/%s", rel, name) : im_strdup(name);
        if (!r) { rc = -1; break; }
        if (S_ISDIR(st.st_mode)) {
            if (is_skipped(w, r) || skipped_di(w, &st)) { /* a storage root below the source is never scanned */
                w->skipped++;
                free(r);
                continue;
            }
            int sub = openat(dirfd(dir), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0) w->skipped++;
            else rc = walk_dir(w, sub, r);
            free(r);
            continue;
        }
        if (!S_ISREG(st.st_mode)) { /* symlinks, devices, sockets */
            w->skipped++;
            free(r);
            continue;
        }
        if (w->n == w->cap) {
            size_t cap = w->cap ? w->cap * 2 : 64;
            im_item *nv = realloc(w->v, cap * sizeof *nv);
            if (!nv) { free(r); rc = -1; break; }
            w->v = nv;
            w->cap = cap;
        }
        im_item *it = &w->v[w->n];
        memset(it, 0, sizeof *it);
        it->rel = r;
        it->name = im_strdup(name);
        it->size = st.st_size;
        it->mtime_ns = im_mtime_ns(&st);
        it->fmt = im_format_of(name);
        it->dup_index = -1;
        if (!it->name) { free(r); rc = -1; break; }
        w->n++;
    }
    closedir(dir);
    return rc;
}

static int by_rel(const void *a, const void *b) {
    return strcmp(((const im_item *)a)->rel, ((const im_item *)b)->rel);
}

/* Hashes and probes one file (scan.go probeFile). */
static void probe(im_scan *s, const char *areadir, const char *srcrel, im_item *f, ok_job *job, int hash) {
    if (f->size == 0) {
        f->damaged = IM_DMG_EMPTY;
        return;
    }
    f->preview = f->fmt == IM_FMT_JPEG;
    int fd;
    if (G.go) { /* any local directory: opened from "/", no symlink followed */
        char *abs = strcmp(s->source, "/") == 0 ? im_printf("/%s", f->rel) : im_printf("%s/%s", s->source, f->rel);
        fd = abs ? im_go_open(abs, 'f') : -IM_E_IO;
        free(abs);
    } else {
        char *rel = *srcrel ? im_printf("%s/%s", srcrel, f->rel) : im_strdup(f->rel);
        if (!rel) return;
        fd = im_open_in(G.root, areadir, rel, 'f');
        free(rel);
    }
    if (fd < 0) return;
    int64_t n = 0;
    if (hash && im_hash_fd(fd, f->sha, &n, job) == 0 && n == f->size) f->has_sha = 1;
    if ((f->fmt == IM_FMT_RAW || f->fmt == IM_FMT_TIFF) && !s->in_root && !ok_job_cancelled(job)) {
        im_meta m;
        uint8_t *pv, *th;
        size_t pn, tn;
        if (im_describe(fd, f->fmt, 0, &m, &pv, &pn, &th, &tn) == 0 && m.ok) {
            if (m.truncated) f->damaged = IM_DMG_TRUNCATED;
            f->preview = m.has_preview;
        }
    }
    close(fd);
}

void im_scan_unref(void *arg) {
    im_scan *s = arg;
    pthread_mutex_lock(&G.mu);
    int last = --s->refs == 0;
    pthread_mutex_unlock(&G.mu);
    if (!last) return;
    im_items_free(s->items, s->n_total);
    free(s->source);
    free(s->dest);
    free(s->in_root_folder);
    free(s);
}

static void scan_end(im_scan *s, int state) {
    pthread_mutex_lock(&G.mu);
    s->state = state;
    s->ended = (int64_t)time(NULL);
    pthread_mutex_unlock(&G.mu);
}

/* The scan object as the job's result, also when it failed or was cancelled (Go's importapi
 * returns it with the error). */
static void scan_result(ok_job *job, im_scan *s) {
    char *obj = im_scan_result(s);
    if (!obj || wire_job_result(job, obj) != 0) im_log("scan %s: the job result could not be recorded", s->id);
    free(obj);
}

typedef struct scan_pool {
    im_scan *s;
    const char *areadir;
    const char *srcrel;
    im_item *items;
    size_t n;
    ok_job *job;
    int hash;
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_done;
    size_t next_probe;
    size_t next_decide;
    size_t window;
    uint8_t *done;
    int stop;
    int active;
    int peak;
} scan_pool;

static void *scan_worker(void *arg) {
    scan_pool *p = arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (!p->stop && !ok_job_cancelled(p->job) &&
               (p->next_probe >= p->n || p->next_probe >= p->next_decide + p->window)) {
            if (p->next_probe >= p->n) break;
            pthread_cond_wait(&p->cv_work, &p->mu);
        }
        if (p->stop || ok_job_cancelled(p->job) || p->next_probe >= p->n) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        size_t idx = p->next_probe++;
        p->active++;
        if (p->active > p->peak) p->peak = p->active;
        pthread_mutex_unlock(&p->mu);

        probe(p->s, p->areadir, p->srcrel, &p->items[idx], p->job, p->hash);

        pthread_mutex_lock(&p->mu);
        p->active--;
        p->done[idx] = 1;
        pthread_cond_signal(&p->cv_done);
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

int im_scan_job(ok_job *job, void *arg) {
    im_scan *s = arg;
    app *a = G.a;
    const char *srcrel = "";
    int area = G.go ? IM_AREA_OUTSIDE : im_area(G.root, s->source, &srcrel);
    const char *areadir = area == IM_AREA_ORIGINALS ? "originals" : "inbox";
    wire_job_unit(job, "files"); /* ingest RunScan: p.SetUnit("files") */
    ok_job_progress(job, 0, 0, "walking the source");
    int dfd = G.go ? im_go_open(s->source, 'd') : im_open_in(G.root, areadir, srcrel, 'd');
    if (dfd < 0) {
        im_log("scan %s: cannot open %s", s->id, s->source);
        scan_end(s, IM_SCAN_FAILED);
        scan_result(job, s);
        /* Go: a *SourceError (no code) is internal_error with its text */
        wire_job_fail(job, "internal_error", "ingest: source: %s cannot be read", s->source);
        ok_job_progress(job, 0, 0, "the source cannot be read");
        return -1;
    }
    walk w = {.job = job};
    /* Go layout (scan.go walk): STATE, CACHE (and temp) are never entered, nor, unless the
     * source is inside a root, any storage root below it. */
    if (G.go) w.n_skip_di = im_go_skip_set(a, s->in_root, w.skip_di, 8);
    /* Tier roots strictly below a source in originals are skipped; the working root's folders
     * hold the names a destination already has. */
    im_tiers tiers;
    if (G.go) memset(&tiers, 0, sizeof tiers);
    else im_tiers_load(a, &tiers);
    for (int i = 0; i < 2 && area == IM_AREA_ORIGINALS; i++) {
        if (!tiers.set[i]) continue;
        const char *sub = tiers.rel[i] + 10; /* after "originals/" */
        size_t sl = strlen(srcrel);
        if (!*srcrel) w.skip[i] = sub;
        else if (strncmp(sub, srcrel, sl) == 0 && sub[sl] == '/') w.skip[i] = sub + sl + 1;
    }
    int rc = walk_dir(&w, dfd, "");
    if (rc != 0) {
        im_items_free(w.v, w.n);
        scan_end(s, rc == -2 ? IM_SCAN_CANCELLED : IM_SCAN_FAILED);
        scan_result(job, s);
        if (rc != -2) wire_job_fail(job, "internal_error", "ingest: source: %s cannot be read", s->source);
        ok_job_progress(job, 0, 0, rc == -2 ? "cancelled" : "the source cannot be read");
        return rc == -2 ? 1 : -1;
    }
    if (w.n) qsort(w.v, w.n, sizeof *w.v, by_rel);
    pthread_mutex_lock(&G.mu);
    s->items = w.v;
    s->n_total = w.n;
    s->ignored = w.ignored;
    s->skipped = w.skipped;
    pthread_mutex_unlock(&G.mu);

    decider d = {.dest = s->dest, .tierdir = tiers.set[0] ? tiers.rel[0] : NULL};
    /* Go layout: HashAuto, files are hashed when they total at most 4 GiB (AutoHashLimit);
     * a larger source relies on the quick check and on the hash taken while copying. */
    int hash = 1;
    if (G.go) {
        int64_t total = 0;
        for (size_t i = 0; i < w.n; i++) total += w.v[i].size;
        hash = total <= (4LL << 30);
    }
    int state = IM_SCAN_DONE;
    int workers = im_worker_count(w.n, 4, 1);
    uint8_t *done = workers > 1 ? calloc(w.n, 1) : NULL;
    if (workers > 1 && done) {
        scan_pool sp;
        memset(&sp, 0, sizeof sp);
        sp.s = s;
        sp.areadir = areadir;
        sp.srcrel = srcrel;
        sp.items = w.v;
        sp.n = w.n;
        sp.job = job;
        sp.hash = hash;
        sp.window = (size_t)workers * 4 + 8;
        sp.done = done;
        pthread_mutex_init(&sp.mu, NULL);
        pthread_cond_init(&sp.cv_work, NULL);
        pthread_cond_init(&sp.cv_done, NULL);
        pthread_t th[4];
        int spawned = 0;
        for (int t = 0; t < workers && t < 4; t++) {
            if (pthread_create(&th[spawned], NULL, scan_worker, &sp) == 0) spawned++;
        }
        if (spawned == 0) {
            pthread_cond_destroy(&sp.cv_done);
            pthread_cond_destroy(&sp.cv_work);
            pthread_mutex_destroy(&sp.mu);
            free(done);
            done = NULL;
            workers = 1;
        } else {
            size_t next = 0;
            while (next < w.n) {
                pthread_mutex_lock(&sp.mu);
                while (!sp.done[next] && !ok_job_cancelled(job)) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 25 * 1000 * 1000;
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec++;
                        ts.tv_nsec -= 1000000000L;
                    }
                    pthread_cond_timedwait(&sp.cv_done, &sp.mu, &ts);
                }
                if (ok_job_cancelled(job)) {
                    sp.stop = 1;
                    pthread_cond_broadcast(&sp.cv_work);
                    pthread_mutex_unlock(&sp.mu);
                    state = IM_SCAN_CANCELLED;
                    break;
                }
                size_t end = next;
                while (end < w.n && end - next < 16 && sp.done[end]) end++;
                pthread_mutex_unlock(&sp.mu);

                int drc = SQLITE_OK;
                size_t decided = next;
                pthread_mutex_lock(&a->mu);
                for (size_t i = next; i < end; i++) {
                    if (ok_job_cancelled(job)) {
                        state = IM_SCAN_CANCELLED;
                        break;
                    }
                    drc = decide(&d, a->db, s->source, w.v, i, 0);
                    if (drc != SQLITE_OK) break;
                    decided = i + 1;
                }
                pthread_mutex_unlock(&a->mu);
                if (drc != SQLITE_OK) {
                    im_log("scan %s: catalog error %d", s->id, drc);
                    wire_job_fail(job, "internal_error", "scan %s: catalog error %d (%s)", s->id, drc, sqlite3_errstr(drc));
                    state = IM_SCAN_FAILED;
                    break;
                }
                if (decided > next) {
                    pthread_mutex_lock(&G.mu);
                    s->n_pub = decided;
                    pthread_mutex_unlock(&G.mu);
                    ok_job_progress(job, (unsigned)decided, (unsigned)w.n, w.v[decided - 1].name);
                    next = decided;
                    pthread_mutex_lock(&sp.mu);
                    sp.next_decide = next;
                    pthread_cond_broadcast(&sp.cv_work);
                    pthread_mutex_unlock(&sp.mu);
                }
                if (state != IM_SCAN_DONE) break;
            }
            pthread_mutex_lock(&sp.mu);
            sp.stop = 1;
            pthread_cond_broadcast(&sp.cv_work);
            pthread_mutex_unlock(&sp.mu);
            for (int t = 0; t < spawned; t++) pthread_join(th[t], NULL);
            im_test_stat_peak("scan", sp.peak, spawned);
            pthread_cond_destroy(&sp.cv_done);
            pthread_cond_destroy(&sp.cv_work);
            pthread_mutex_destroy(&sp.mu);
            free(done);
        }
    }
    if (workers <= 1) {
        free(done);
        for (size_t i = 0; i < w.n; i++) {
            if (ok_job_cancelled(job)) { state = IM_SCAN_CANCELLED; break; }
            probe(s, areadir, srcrel, &w.v[i], job, hash);
            if (ok_job_cancelled(job)) { state = IM_SCAN_CANCELLED; break; }
            pthread_mutex_lock(&a->mu);
            int drc = decide(&d, a->db, s->source, w.v, i, 0);
            pthread_mutex_unlock(&a->mu);
            if (drc != SQLITE_OK) {
                im_log("scan %s: catalog error %d", s->id, drc);
                wire_job_fail(job, "internal_error", "scan %s: catalog error %d (%s)", s->id, drc, sqlite3_errstr(drc));
                state = IM_SCAN_FAILED;
                break;
            }
            pthread_mutex_lock(&G.mu);
            s->n_pub = i + 1;
            pthread_mutex_unlock(&G.mu);
            ok_job_progress(job, (unsigned)(i + 1), (unsigned)w.n, w.v[i].name);
        }
    }
    decider_free(&d);
    scan_end(s, state);
    scan_result(job, s);
    if (state == IM_SCAN_DONE) {
        /* importapi: t.Infof after a scan that ended well */
        long c[5] = {0};
        pthread_mutex_lock(&G.mu);
        for (size_t i = 0; i < s->n_pub; i++) c[s->items[i].status]++;
        pthread_mutex_unlock(&G.mu);
        wire_job_log(job, "info", "scan of %s: %ld files, %ld new, %ld duplicates, %ld damaged, %ld collisions, %ld ignored",
                     s->source, c[1] + c[2] + c[3] + c[4], c[IM_ST_NEW], c[IM_ST_DUPLICATE], c[IM_ST_DAMAGED],
                     c[IM_ST_COLLISION], w.ignored);
    }
    char msg[160];
    snprintf(msg, sizeof msg, "{\"scan_id\":\"%s\",\"state\":\"%s\",\"total\":%zu,\"ignored\":%ld}", s->id,
             state == IM_SCAN_DONE ? "done" : state == IM_SCAN_CANCELLED ? "cancelled" : "failed",
             s->n_pub, w.ignored);
    ok_job_progress(job, (unsigned)s->n_pub, (unsigned)w.n, msg);
    return state == IM_SCAN_FAILED ? -1 : state == IM_SCAN_CANCELLED ? 1 : 0;
}

void im_scan_job_destroy(void *arg) {
    im_scan *s = arg;
    pthread_mutex_lock(&G.mu);
    if (s->state == IM_SCAN_RUNNING) { /* cancelled while queued: the job never ran */
        s->state = IM_SCAN_CANCELLED;
        s->ended = (int64_t)time(NULL);
    }
    pthread_mutex_unlock(&G.mu);
    im_scan_unref(s);
}
