/* im_gorun.c - an import in a Go layout (native/EXISTING.md): okphotosd's import contract
 * (internal/ingest run.go, docs/STORAGE.md 4, 6, 8.1 and 13), so that okphotosd and this daemon
 * can each resume and finish the other's imports on the same library.
 *
 * Each planned file goes pending -> copied -> inserted -> stored (import_files.state), each step
 * recorded in the catalog transaction that records its result:
 *
 *   copy       STATE/inbox/<id>/tmp/<idx>.part while hashing (pausing at the inbox high-water
 *              mark of config.json, cache.inbox_min_free_bytes); fsync; a duplicate of the
 *              library or of an earlier file of the import is recorded and the copy dropped;
 *              else the row becomes "copied" with the hash BEFORE the rename to
 *              STATE/inbox/<id>/<sha>.<ext> and the directory fsync (no inbox file is ever
 *              unaccounted for);
 *   catalogue  first decode of the inbox file, thumbnail/preview (and the embedded JPEG) in
 *              CACHE, then one transaction inserts the asset (tier '', local_state 'inbox',
 *              want_tier 'working', want_path, source_path, import_id, meta_rev 0) and marks the
 *              row "inserted";
 *   hand-off   the store operation is queued (storage_queue_store_locked, as the Go Storer's
 *              StoreInbox), storage_kick, and the row becomes "stored".
 *
 * Every run first empties tmp/, turns a "copied" row whose inbox file is missing back into
 * pending, and removes inbox files no copied/inserted/stored row names; then the files already
 * in the inbox are finished and the pending ones copied in source order. RAW+JPEG pairs are
 * stacked and the import is marked done (or cancelled) once no file is left to copy, catalogue
 * or hand off. A user's cancel marks the pending files cancelled and still finishes the files
 * already in the inbox; a daemon stop leaves the import running for the next start (either
 * daemon's).
 */
#include "im.h"
#include "pv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- shared with add in place (im_go.c) ------------------------------------------------------------ */

const char *im_go_develop_reason(int fmt, int damaged, const im_meta *m) {
    if (fmt != IM_FMT_RAW) return im_format_develop_reason(fmt);
    if (damaged) return "damaged";
    if (!m->ok || (m->problem[0] && strcmp(m->problem, "no_preview") != 0)) return "unsupported_raw";
    if (!m->reason[0]) return NULL;
    if (strcmp(m->reason, "truncated") == 0) return "damaged";
    if (strcmp(m->reason, "not_raw") == 0) return "tiff";
    return "unsupported_raw";
}

int im_go_insert_asset(sqlite3 *db, const im_go_asset *n, int64_t *id) {
    im_meta *m = n->m;
    im_normalise(m->make);
    im_normalise(m->model);
    im_normalise(m->lens);
    char *fold = im_fold(n->name), *now = im_now_text();
    if (!fold || !now) { free(fold); free(now); return SQLITE_NOMEM; }
    double iso = round(m->iso > 1e9 ? 1e9 : (m->iso > 0 && !isnan(m->iso) ? m->iso : 0));
    int has_emb = n->has_embedded && m->emb_width > 0 && m->emb_height > 0;
    const char *captured = m->captured_at[0] ? m->captured_at : n->captured_at ? n->captured_at : "";
    const char *offset = m->captured_at[0] ? (m->offset[0] ? m->offset : NULL) : (n->captured_at ? n->captured_offset : NULL);
    const char *flag = n->flag ? n->flag : "none", *label = n->label ? n->label : "none";
    sqlite3_stmt *st = NULL;
    /* catalog Tx.InsertAsset, column for column. */
    int rc = sqlite3_prepare_v2(db,
        "INSERT INTO assets(sha256, file_sha256, size, kind, folder_id, name, name_fold, captured_at, captured_offset,"
        " imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation, embedded_width,"
        " embedded_height, develop_reason, rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json,"
        " edit_updated_at, meta_rev, tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state, want_tier,"
        " want_path) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,"
        " ?26,?27,?28,?29,?30,?31,?32,?33,?34,?35,?36,?37,?38,?39,?40)", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        double num[3] = {m->shutter, m->aperture, m->focal};
        for (int i = 0; i < 3; i++)
            if (!(num[i] >= 0) || isinf(num[i])) num[i] = 0;
        sqlite3_bind_blob(st, 1, n->rend, 32, SQLITE_TRANSIENT);
        if (memcmp(n->rend, n->sha, 32) != 0) sqlite3_bind_blob(st, 2, n->sha, 32, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, n->size);
        sqlite3_bind_text(st, 4, im_format_kind(n->fmt), -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, n->folder_id);
        sqlite3_bind_text(st, 6, n->name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, fold, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, captured, -1, SQLITE_TRANSIENT);
        if (offset && *offset) sqlite3_bind_text(st, 9, offset, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 10, n->imported_at && *n->imported_at ? n->imported_at : now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 11, m->make, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 12, m->model, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 13, m->lens, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 14, (int64_t)iso);
        sqlite3_bind_double(st, 15, num[0]);
        sqlite3_bind_double(st, 16, num[1]);
        sqlite3_bind_double(st, 17, num[2]);
        sqlite3_bind_int(st, 18, m->width > 0 && m->height > 0 ? m->width : 0);
        sqlite3_bind_int(st, 19, m->width > 0 && m->height > 0 ? m->height : 0);
        sqlite3_bind_int(st, 20, m->orientation >= 1 && m->orientation <= 8 ? m->orientation : 1);
        if (has_emb) {
            sqlite3_bind_int(st, 21, m->emb_width);
            sqlite3_bind_int(st, 22, m->emb_height);
        }
        const char *dr = im_go_develop_reason(n->fmt, n->damaged, m);
        if (dr) sqlite3_bind_text(st, 23, dr, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 24, n->rating);
        sqlite3_bind_text(st, 25, flag, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 26, label, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 27, n->damaged ? 1 : 0);
        sqlite3_bind_text(st, 28, n->source_path ? n->source_path : "", -1, SQLITE_TRANSIENT);
        if (n->import_id && *n->import_id) sqlite3_bind_text(st, 29, n->import_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 30, n->edit_json ? n->edit_rev : 0);
        if (n->edit_json) {
            sqlite3_bind_text(st, 31, n->edit_json, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 32, now, -1, SQLITE_TRANSIENT);
        }
        sqlite3_bind_int64(st, 33, n->meta_rev);
        sqlite3_bind_text(st, 34, n->tier ? n->tier : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 35, n->stored_path ? n->stored_path : "", -1, SQLITE_TRANSIENT);
        if (n->tier && *n->tier) sqlite3_bind_text(st, 36, now, -1, SQLITE_TRANSIENT); /* verified now */
        sqlite3_bind_int64(st, 37, n->sidecar_rev_stored);
        sqlite3_bind_text(st, 38, n->local_state ? n->local_state : n->tier && *n->tier ? "none" : "inbox", -1, SQLITE_STATIC);
        /* R4: picked exactly when the flag is pick and the file is not damaged. */
        sqlite3_bind_text(st, 39, strcmp(flag, "pick") == 0 && !n->damaged ? "picked" : "working", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 40, n->want_path, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(st);
        rc = rc == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_OK) *id = sqlite3_last_insert_rowid(db);
    free(fold);
    free(now);
    return rc;
}

/* runner.describe: the first decode of fd and its renditions at rev 0 in CACHE (keyed by the
 * content hash), the embedded JPEG unchanged when the embedded cache has a cap. */
void im_go_describe_caps(app *a, int fd, int fmt, const uint8_t sha[32], int64_t prev_cap, int64_t emb_cap,
                         im_meta *m, int *has_embedded) {
    char hex[65], name[80];
    im_hex(sha, 32, hex);
    snprintf(name, sizeof name, "%s-0.jpg", hex);
    int have = im_cache_has(a, "thumbs", name) && (prev_cap == 0 || im_cache_has(a, "previews", name));
    snprintf(name, sizeof name, "%s.jpg", hex);
    int container = fmt == IM_FMT_RAW || fmt == IM_FMT_TIFF;
    int want_emb = container && emb_cap != 0 && !im_cache_has(a, "embedded", name);
    uint8_t *pv = NULL, *th = NULL, *eb = NULL;
    size_t pn = 0, tn = 0, en = 0;
    memset(m, 0, sizeof *m);
    m->orientation = 1;
    im_describe_ex(fd, fmt, !have, m, &pv, &pn, &th, &tn, want_emb ? &eb : NULL, &en);
    /* The problem codes of runner.describe: a decode problem of the container (the file could
     * not be parsed), else no_preview only when renditions were made from a preview (the JPEG,
     * or an embedded JPEG) and failed. A RAW without an embedded preview has no problem, and a
     * JPEG's EXIF is read in process (no decode problem). */
    int src = fmt == IM_FMT_JPEG || (container && m->ok && m->has_preview);
    if (fmt == IM_FMT_JPEG || (m->ok && (!strcmp(m->problem, "no_preview") || !strcmp(m->problem, "decode_error")))) m->problem[0] = 0;
    if (!have) {
        snprintf(name, sizeof name, "%s-0.jpg", hex);
        if (th && pv) {
            if (im_put_cache(a, "thumbs", name, th, tn) != 0) im_log("%s: thumbnail not cached", hex);
            if (prev_cap != 0 && im_put_cache(a, "previews", name, pv, pn) != 0) im_log("%s: preview not cached", hex);
        } else if (src && !m->problem[0]) {
            snprintf(m->problem, sizeof m->problem, "no_preview");
        }
    }
    if (eb) {
        snprintf(name, sizeof name, "%s.jpg", hex);
        if (im_put_cache(a, "embedded", name, eb, en) != 0) im_log("%s: embedded JPEG not cached", hex);
    }
    *has_embedded = container && m->has_preview;
    free(pv);
    free(th);
    free(eb);
}

void im_go_describe(app *a, int fd, int fmt, const uint8_t sha[32], im_meta *m, int *has_embedded) {
    int64_t prev_cap = im_go_setting(a, "$.cache.previews_cap_bytes", 1);
    int64_t emb_cap = im_go_setting(a, "$.cache.embedded_cap_bytes", 1);
    im_go_describe_caps(a, fd, fmt, sha, prev_cap, emb_cap, m, has_embedded);
}

/* cache.SeedRenditions: a re-import of bytes only in Trash gets its own rev-0 thumbnail and
 * preview, copied from the ones of the content hash. */
void im_go_seed(app *a, const uint8_t file_sha[32], const uint8_t rend[32]) {
    static const char *const kinds[2] = {"thumbs", "previews"};
    char fh[65], rh[65];
    im_hex(file_sha, 32, fh);
    im_hex(rend, 32, rh);
    for (int i = 0; i < 2; i++) {
        char rel[PATH_MAX], name[80];
        snprintf(rel, sizeof rel, "%s/%.2s/%.2s/%s-0.jpg", kinds[i], fh, fh + 2, fh);
        int fd = app_open_in(a, APP_DIR_CACHE, rel, 'f');
        if (fd < 0) continue;
        struct stat st;
        uint8_t *buf = NULL;
        if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (64 << 20) && (buf = malloc((size_t)st.st_size)) &&
            pread(fd, buf, (size_t)st.st_size, 0) == st.st_size) {
            snprintf(name, sizeof name, "%s-0.jpg", rh);
            im_put_cache(a, kinds[i], name, buf, (size_t)st.st_size);
        }
        free(buf);
        close(fd);
    }
}

/* ---- the run ----------------------------------------------------------------------------------- */

enum { GO_OK = 0, GO_SKIP = 1, GO_FATAL = -1, GO_CANCEL = 2 };

typedef struct gorun {
    im_run r;           /* r.tmp: STATE/inbox/<id>/tmp */
    int dir;            /* STATE/inbox/<id> */
    int honor_cancel;   /* 0 while a cancelled import finishes its inbox files */
    int handoff_failed;
    int paused;
    unsigned total;
    int64_t bytes_done, bytes_total;
    int64_t prev_cap, emb_cap;
    time_t event_at;
    pthread_mutex_t mu; /* leaf lock: guards done, bytes_done, paused, event_at, row asset_id hand-off */
    /* sha -> row index of the file of this import holding those bytes (run.go inflight) */
    uint8_t (*sk)[32];
    long *sv;
    size_t scap, sn;
} gorun;

static uint64_t sha_slot(const uint8_t *sha) {
    uint64_t h;
    memcpy(&h, sha, sizeof h);
    return h;
}

static long inflight_get(const gorun *g, const uint8_t sha[32]) {
    if (!g->scap) return -1;
    for (size_t i = sha_slot(sha) & (g->scap - 1);; i = (i + 1) & (g->scap - 1)) {
        if (g->sv[i] < 0) return -1;
        if (memcmp(g->sk[i], sha, 32) == 0) return g->sv[i];
    }
}

static int inflight_put(gorun *g, const uint8_t sha[32], long row) {
    if (g->scap) {
        for (size_t i = sha_slot(sha) & (g->scap - 1);; i = (i + 1) & (g->scap - 1)) {
            if (g->sv[i] < 0) break;
            if (memcmp(g->sk[i], sha, 32) == 0) { g->sv[i] = row; return 0; }
        }
    }
    if ((g->sn + 1) * 2 > g->scap) {
        size_t cap = g->scap ? g->scap * 2 : 256;
        uint8_t(*nk)[32] = malloc(cap * 32);
        long *nv = malloc(cap * sizeof *nv);
        if (!nk || !nv) { free(nk); free(nv); return -1; }
        for (size_t i = 0; i < cap; i++) nv[i] = -1;
        for (size_t i = 0; i < g->scap; i++) {
            if (g->sv[i] < 0) continue;
            size_t j = sha_slot(g->sk[i]) & (cap - 1);
            while (nv[j] >= 0) j = (j + 1) & (cap - 1);
            memcpy(nk[j], g->sk[i], 32);
            nv[j] = g->sv[i];
        }
        free(g->sk);
        free(g->sv);
        g->sk = nk;
        g->sv = nv;
        g->scap = cap;
    }
    size_t i = sha_slot(sha) & (g->scap - 1);
    while (g->sv[i] >= 0) i = (i + 1) & (g->scap - 1);
    memcpy(g->sk[i], sha, 32);
    g->sv[i] = row;
    g->sn++;
    return 0;
}

static int st_is(const im_row *f, const char *s) { return f->state && strcmp(f->state, s) == 0; }

/* kind.go inboxExt: the lower-cased extension of the source name, "bin" when it is empty,
 * longer than 16 or not [a-z0-9]. */
static void inbox_ext(const char *rel, char out[20]) {
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    const char *dot = strrchr(base, '.');
    size_t n = dot ? strlen(dot + 1) : 0;
    if (!dot || n == 0 || n > 16) { strcpy(out, "bin"); return; }
    for (size_t i = 0; i < n; i++) {
        char c = dot[1 + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) { strcpy(out, "bin"); return; }
        out[i] = c;
    }
    out[n] = 0;
}

static void inbox_name(const im_row *f, char out[96]) {
    char hex[65], ext[20];
    im_hex(f->sha, 32, hex);
    inbox_ext(f->rel, ext);
    snprintf(out, 96, "%s.%s", hex, ext);
}

static int cancelled(gorun *g) {
    if (app_stopping()) return 1;
    return g->honor_cancel && ok_job_cancelled(g->r.job);
}

/* events.ImportData (the `import` event): phase copy at most twice a second, store and done always. */
static void publish(gorun *g, const char *phase, int force) {
    /* the job's wire id (j_N of STATE/jobs, as POST /api/import answered), not the runner's */
    long long seq = wire_job_seq(g->r.job);
    if (seq <= 0) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&g->mu);
    if (!force && ts.tv_sec == g->event_at) {
        pthread_mutex_unlock(&g->mu);
        return;
    }
    g->event_at = ts.tv_sec;
    unsigned done = g->r.done;
    int64_t bytes_done = g->bytes_done;
    int paused = g->paused;
    pthread_mutex_unlock(&g->mu);
    int64_t stored = 0;
    pthread_mutex_lock(&g->r.a->mu);
    im_q_int(g->r.a->db, &stored, NULL, "SELECT count(*) FROM assets WHERE import_id = ?1 AND tier <> ''", "t", g->r.id);
    pthread_mutex_unlock(&g->r.a->mu);
    char buf[400];
    snprintf(buf, sizeof buf,
             "{\"import_id\":\"%s\",\"job_id\":\"" IM_JOB_ID_FMT "\",\"phase\":\"%s\",\"files_done\":%u,\"files_total\":%u,"
             "\"bytes_done\":%lld,\"bytes_total\":%lld,\"stored\":%lld,\"inbox_paused\":%s}",
             g->r.id, seq, phase, done, g->total, (long long)bytes_done, (long long)g->bytes_total,
             (long long)stored, paused ? "true" : "false");
    app_jobs_publish(g->r.a->jobs, "import", buf);
}

static void file_done(gorun *g, const im_row *f) {
    pthread_mutex_lock(&g->mu);
    unsigned done = ++g->r.done;
    pthread_mutex_unlock(&g->mu);
    const char *base = strrchr(f->rel, '/');
    ok_job_progress(g->r.job, done, g->total, base ? base + 1 : f->rel);
    publish(g, "copy", 0);
}

static int set_row(gorun *g, im_row *f, const char *state, const char *sql_sets, const char *fmt, ...) {
    /* UPDATE import_files SET state = ?, <sets> WHERE import_id = ? AND idx = ? (one transaction). */
    char sql[512];
    snprintf(sql, sizeof sql, "UPDATE import_files SET state = '%s'%s%s WHERE import_id = ?%d AND idx = ?%d", state,
             sql_sets ? ", " : "", sql_sets ? sql_sets : "", (int)strlen(fmt) + 1, (int)strlen(fmt) + 2);
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g->r.a->mu);
    int rc = sqlite3_prepare_v2(g->r.a->db, sql, -1, &st, NULL);
    va_list ap;
    va_start(ap, fmt);
    for (int i = 1; rc == SQLITE_OK && fmt[i - 1]; i++) {
        switch (fmt[i - 1]) {
        case 'i': rc = sqlite3_bind_int64(st, i, va_arg(ap, int64_t)); break;
        case 'I': { int64_t v = va_arg(ap, int64_t); rc = v ? sqlite3_bind_int64(st, i, v) : sqlite3_bind_null(st, i); break; }
        case 't': { const char *s = va_arg(ap, const char *); rc = s ? sqlite3_bind_text(st, i, s, -1, SQLITE_TRANSIENT) : sqlite3_bind_null(st, i); break; }
        case 'b': rc = sqlite3_bind_blob(st, i, va_arg(ap, const uint8_t *), 32, SQLITE_TRANSIENT); break;
        }
    }
    va_end(ap);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, (int)strlen(fmt) + 1, g->r.id, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, (int)strlen(fmt) + 2, f->idx);
    if (rc == SQLITE_OK) rc = sqlite3_step(st) == SQLITE_DONE ? SQLITE_OK : sqlite3_errcode(g->r.a->db);
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g->r.a->mu);
    if (rc == SQLITE_OK) im_set_state(f, state);
    return rc;
}

static int fail_row(gorun *g, im_row *f, const char *code, const char *msg) {
    if (im_fail_file(&g->r, f, code, msg) != SQLITE_OK) return GO_FATAL;
    file_done(g, f);
    return GO_SKIP;
}

/* os.RemoveAll of an entry of dfd (no symlink followed). */
static void remove_all(int dfd, const char *name) {
    if (unlinkat(dfd, name, 0) == 0 || errno == ENOENT) return;
    int sub = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sub >= 0) {
        DIR *d = fdopendir(sub);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)))
                if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) remove_all(dirfd(d), e->d_name);
            closedir(d);
        } else {
            close(sub);
        }
    }
    unlinkat(dfd, name, AT_REMOVEDIR);
}

/* dirBytes: the sizes of the regular files below dfd. */
static int64_t dir_bytes(int dfd) {
    int d = dup(dfd);
    DIR *dir = d >= 0 ? fdopendir(d) : NULL;
    if (!dir) { if (d >= 0) close(d); return -1; }
    int64_t n = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISREG(st.st_mode)) n += st.st_size;
        else if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd(dir), e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) {
                int64_t k = dir_bytes(sub);
                close(sub);
                if (k > 0) n += k;
            }
        }
    }
    closedir(dir);
    return n;
}

/* prepareInbox: inbox/<id>/tmp emptied, copied rows without their inbox file pending again,
 * inbox files no row accounts for removed. */
static int prepare_inbox(gorun *g) {
    im_run *r = &g->r;
    int inbox = app_open_in(r->a, APP_DIR_INBOX, "", 'd');
    if (inbox < 0) { im_log("import %s: STATE/inbox cannot be opened", r->id); return -1; }
    if (mkdirat(inbox, r->id, 0700) != 0 && errno != EEXIST) { close(inbox); return -1; }
    g->dir = openat(inbox, r->id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(inbox);
    if (g->dir < 0) return -1;
    if (mkdirat(g->dir, "tmp", 0700) != 0 && errno != EEXIST) return -1;
    r->tmp = openat(g->dir, "tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (r->tmp < 0) return -1;
    int d = dup(r->tmp);
    DIR *dir = d >= 0 ? fdopendir(d) : NULL;
    if (!dir) { if (d >= 0) close(d); return -1; }
    struct dirent *e;
    while ((e = readdir(dir)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) remove_all(r->tmp, e->d_name);
    closedir(dir);
    /* keep: names of copied (with their file), inserted and stored rows */
    char (*keep)[96] = calloc(r->n ? r->n : 1, sizeof *keep);
    if (!keep) return -1;
    size_t nk = 0;
    int rc = 0;
    for (size_t i = 0; i < r->n && rc == 0; i++) {
        im_row *f = &r->rows[i];
        if (!f->has_sha) continue;
        char name[96];
        inbox_name(f, name);
        if (st_is(f, "copied")) {
            struct stat st;
            if (fstatat(g->dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) || st.st_size != f->size) {
                /* the crash came between recording the copy and the rename */
                if (set_row(g, f, "pending", "sha = NULL", "") != SQLITE_OK) rc = -1;
                f->has_sha = 0;
                continue;
            }
            memcpy(keep[nk++], name, sizeof name);
        } else if (st_is(f, "inserted") || st_is(f, "stored")) {
            memcpy(keep[nk++], name, sizeof name);
        }
    }
    int removed = 0;
    d = rc == 0 ? dup(g->dir) : -1;
    dir = d >= 0 ? fdopendir(d) : NULL;
    if (rc == 0 && !dir) rc = -1;
    while (dir && (e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, "tmp")) continue;
        int k = 0;
        for (size_t i = 0; i < nk && !k; i++) k = strcmp(keep[i], e->d_name) == 0;
        if (k) continue;
        remove_all(g->dir, e->d_name);
        removed++;
    }
    if (dir) closedir(dir);
    else if (d >= 0) close(d);
    free(keep);
    if (removed) {
        im_fsync_dir(g->dir);
        im_log("import %s: removed %d inbox file(s) that no imported file accounts for", r->id, removed);
    }
    for (size_t i = 0; i < r->n && rc == 0; i++) {
        im_row *f = &r->rows[i];
        if (f->has_sha && (st_is(f, "copied") || st_is(f, "inserted") || st_is(f, "stored")) && inflight_put(g, f->sha, (long)i) != 0)
            rc = -1;
    }
    return rc;
}

/* waitRoom: free STATE space minus size must stay above the inbox high-water mark; wait for the
 * store operations to drain the inbox, or GO_SKIP (no_space) when an empty inbox cannot fit it. */
static int wait_room(gorun *g, im_row *f) {
    im_run *r = &g->r;
    for (;;) {
        int64_t min = im_go_inbox_min_free(r->a);
        int64_t freeb = im_free_bytes(r->a->state_dir);
        if (freeb < 0) return GO_FATAL;
        if (freeb - f->size >= min) {
            int was = 0;
            pthread_mutex_lock(&g->mu);
            was = g->paused;
            g->paused = 0;
            pthread_mutex_unlock(&g->mu);
            if (was) publish(g, "copy", 1);
            return GO_OK;
        }
        int inbox = app_open_in(r->a, APP_DIR_INBOX, "", 'd');
        int64_t used = inbox >= 0 ? dir_bytes(inbox) : -1;
        if (inbox >= 0) close(inbox);
        if (used < 0) return GO_FATAL;
        if (used == 0) {
            int was = 0;
            pthread_mutex_lock(&g->mu);
            was = g->paused;
            g->paused = 0;
            pthread_mutex_unlock(&g->mu);
            if (was) publish(g, "copy", 1);
            char msg[96];
            snprintf(msg, sizeof msg, "%lld bytes do not fit under the inbox high-water mark", (long long)f->size);
            return fail_row(g, f, "no_space", msg);
        }
        int now_paused = 0;
        unsigned done = 0;
        pthread_mutex_lock(&g->mu);
        if (!g->paused) {
            g->paused = 1;
            now_paused = 1;
            done = g->r.done;
        }
        pthread_mutex_unlock(&g->mu);
        if (now_paused) {
            im_log("import %s: inbox at its high-water mark: copying paused until stored files leave it", r->id);
            ok_job_progress(r->job, done, g->total, "inbox_paused: waiting for stored files to leave the inbox");
            publish(g, "copy", 1);
        }
        for (int i = 0; i < 3; i++) { /* PollInterval 150 ms */
            if (cancelled(g)) return GO_CANCEL;
            struct timespec ts = {0, 50 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static void lower_err(const char *what, const char *path, int e, char *out, size_t cap) {
    snprintf(out, cap, "%s %s: %s", what, path, strerror(e));
    char *c = strstr(out, ": ");
    if (c && c[2] >= 'A' && c[2] <= 'Z') c[2] = (char)(c[2] - 'A' + 'a'); /* Go's syscall wording */
}

/* copyOne + finishOne for one pending file. GO_OK: the file is in the inbox, row copied. */
static int copy_file(gorun *g, im_row *f) {
    im_run *r = &g->r;
    int w = wait_room(g, f);
    if (w != GO_OK) return w;
    char msg[PATH_MAX + 128];
    int src = im_go_open(f->source_path, 'f');
    if (src < 0) {
        int e = src == -IM_E_NOTFOUND ? ENOENT : src == -IM_E_DENIED ? EACCES : src == -IM_E_NOTDIR ? EISDIR : EIO;
        lower_err("open", f->source_path, e, msg, sizeof msg);
        return fail_row(g, f, "read_error", msg);
    }
    struct stat st;
    if (fstat(src, &st) != 0) {
        lower_err("stat", f->source_path, errno, msg, sizeof msg);
        close(src);
        return fail_row(g, f, "read_error", msg);
    }
    if (!S_ISREG(st.st_mode) || st.st_size != f->size || im_mtime_ns(&st) != f->mtime_ns) {
        close(src);
        return fail_row(g, f, "source_changed", "size or modification time differ from the scan");
    }
    char part[32];
    snprintf(part, sizeof part, "%lld.part", (long long)f->idx);
    int out = openat(r->tmp, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) {
        im_log("import %s: cannot create tmp/%s: %s", r->id, part, strerror(errno));
        close(src);
        return GO_FATAL;
    }
    enum { BUF = 1 << 20 };
    uint8_t *buf = malloc(BUF);
    im_sha256 h;
    im_sha256_init(&h);
    int64_t n = 0;
    int rerr = 0, werr = buf ? 0 : ENOMEM, cancel = 0, half = f->size == 0;
    while (!werr && !rerr) {
        if (cancelled(g)) { cancel = 1; break; }
        /* never read more than the one byte past the size that tells a file grew */
        size_t want = BUF;
        if (f->size + 1 - n < (int64_t)want) want = (size_t)(f->size + 1 - n);
        ssize_t k = pread(src, buf, want, n);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) { rerr = errno; break; }
        if (k == 0) break;
        if (n + k > f->size) { n += k; break; } /* grew: not written */
        size_t off = 0;
        if (!half && n + k > f->size / 2) { /* write up to the half, then the kill point copy_mid */
            size_t kk = (size_t)(f->size / 2 - n);
            im_sha256_update(&h, buf, kk);
            if (write_all(out, buf, kk) != 0) { werr = errno ? errno : EIO; break; }
            off = kk;
            half = 1;
            im_kill_point("copy_mid", f->idx);
        }
        im_sha256_update(&h, buf + off, (size_t)k - off);
        if (write_all(out, buf + off, (size_t)k - off) != 0) { werr = errno ? errno : EIO; break; }
        n += k;
        pthread_mutex_lock(&g->mu);
        g->bytes_done += k;
        pthread_mutex_unlock(&g->mu);
    }
    free(buf);
    close(src);
    if (cancel || werr || rerr || n != f->size) {
        close(out);
        unlinkat(r->tmp, part, 0);
        if (cancel) return GO_CANCEL;
        if (werr) { im_log("import %s: writing tmp/%s: %s", r->id, part, strerror(werr)); return GO_FATAL; }
        if (rerr) { lower_err("read", f->source_path, rerr, msg, sizeof msg); return fail_row(g, f, "read_error", msg); }
        return fail_row(g, f, "source_changed", n < f->size ? "the file became shorter" : "the file grew");
    }
    uint8_t sha[32];
    im_sha256_final(&h, sha);
    /* finishOne */
    if (fsync(out) != 0) { close(out); unlinkat(r->tmp, part, 0); return GO_FATAL; }
    if (close(out) != 0) { unlinkat(r->tmp, part, 0); return GO_FATAL; }
    if (f->has_scan_sha && memcmp(sha, f->scan_sha, 32) != 0) {
        unlinkat(r->tmp, part, 0);
        return fail_row(g, f, "source_changed", "content differs from the scan");
    }
    int64_t dup_of = 0;
    int is_dup = 0;
    long j = inflight_get(g, sha);
    if (j >= 0 && r->rows[j].idx != f->idx) {
        is_dup = 1;
        pthread_mutex_lock(&g->mu);
        dup_of = r->rows[j].asset_id;
        pthread_mutex_unlock(&g->mu);
    } else {
        int trash_only = 0;
        pthread_mutex_lock(&r->a->mu);
        int rc = im_match_sha(r->a->db, sha, &dup_of, &trash_only); /* AssetByFileSHA: not trashed */
        pthread_mutex_unlock(&r->a->mu);
        if (rc != SQLITE_OK) { unlinkat(r->tmp, part, 0); return GO_FATAL; }
        is_dup = dup_of != 0;
    }
    if (is_dup) {
        unlinkat(r->tmp, part, 0);
        if (set_row(g, f, "duplicate", "sha = ?1, dup_of = ?2", "bI", sha, dup_of) != SQLITE_OK) return GO_FATAL;
        memcpy(f->sha, sha, 32);
        f->has_sha = 1;
        f->dup_of = dup_of;
        file_done(g, f);
        return GO_SKIP;
    }
    /* The hash is recorded before the inbox file gets its name. */
    if (set_row(g, f, "copied", "sha = ?1", "b", sha) != SQLITE_OK) { unlinkat(r->tmp, part, 0); return GO_FATAL; }
    memcpy(f->sha, sha, 32);
    f->has_sha = 1;
    im_kill_point("copied", f->idx);
    char name[96];
    inbox_name(f, name);
    if (renameat(r->tmp, part, g->dir, name) != 0) { im_log("import %s: rename to the inbox: %s", r->id, strerror(errno)); return GO_FATAL; }
    if (fsync(g->dir) != 0) return GO_FATAL;
    if (inflight_put(g, sha, (long)(f - r->rows)) != 0) return GO_FATAL;
    im_kill_point("renamed", f->idx);
    return GO_OK;
}

/* Parallel stage: first decode + rev-0 renditions into CACHE (no DB lock, no shared state). */
static int describe_row(gorun *g, const im_row *f, im_meta *m, int *has_emb) {
    im_run *r = &g->r;
    char name[96];
    inbox_name(f, name);
    int fd = openat(g->dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { im_log("import %s: %s: the inbox file %s is missing", r->id, f->rel, name); return GO_FATAL; }
    im_go_describe_caps(r->a, fd, f->fmt, f->sha, g->prev_cap, g->emb_cap, m, has_emb);
    close(fd);
    return GO_OK;
}

/* Ordered commit stage: inserts the asset and updates import_files in one transaction. GO_OK
 * when inserted, GO_SKIP when it turned out a duplicate. */
static int catalogue_commit(gorun *g, im_row *f, im_meta *m, int has_emb) {
    im_run *r = &g->r;
    char name[96];
    inbox_name(f, name);
    int truncated = (f->damaged && strcmp(f->damaged, "truncated") == 0) || (m->ok && m->truncated);
    im_go_asset n = {.sha = f->sha, .size = f->size, .fmt = f->fmt, .damaged = truncated, .m = m,
                     .has_embedded = has_emb, .source_path = f->source_path, .import_id = r->id};
    memcpy(n.rend, f->sha, 32);
    const char *problem = m->problem[0] ? m->problem : NULL;
    app *a = r->a;
    pthread_mutex_lock(&a->mu);
    sqlite3 *db = a->db;
    int64_t dup = 0, folder_id = 0, asset_id = 0, before = 0, after = 0;
    int trash_only = 0;
    char *fpath = NULL, *dest = NULL, *orig = NULL, *wp = NULL;
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    /* tx.CheckImport: a restore or another import can race the copy */
    if (rc == SQLITE_OK) rc = im_match_sha(db, f->sha, &dup, &trash_only);
    if (rc == SQLITE_OK && dup) {
        rc = im_q_run(db, "UPDATE import_files SET state = 'duplicate', dup_of = ?1 WHERE import_id = ?2 AND idx = ?3", "iti",
                      dup, r->id, f->idx);
    } else if (rc == SQLITE_OK) {
        if (trash_only && im_derived_sha(f->sha, n.rend) != 0) rc = SQLITE_ERROR;
        if (rc == SQLITE_OK) rc = im_q_int(db, &before, NULL, "SELECT count(*) FROM folders", "");
        if (rc == SQLITE_OK) rc = im_ensure_folder(db, f->folder, &folder_id, &fpath);
        if (rc == SQLITE_OK) rc = im_q_int(db, &after, NULL, "SELECT count(*) FROM folders", "");
        if (rc == SQLITE_OK) {
            const char *slash = strrchr(f->rel, '/');
            orig = im_clean_name(slash ? slash + 1 : f->rel);
            rc = orig ? im_free_name(db, folder_id, -1, f->dest_name, orig, &dest) : SQLITE_NOMEM;
        }
        if (rc == SQLITE_OK) rc = (wp = im_printf("%s/%s", fpath, dest)) ? SQLITE_OK : SQLITE_NOMEM;
        if (rc == SQLITE_OK) {
            n.folder_id = folder_id;
            n.name = dest;
            n.want_path = wp;
            rc = im_go_insert_asset(db, &n, &asset_id);
        }
        if (rc == SQLITE_OK)
            rc = im_q_run(db, "UPDATE import_files SET state = 'inserted', asset_id = ?1, dest_name = ?2, damaged = ?3, error = ?4,"
                              " message = ?5 WHERE import_id = ?6 AND idx = ?7", "itttt" "ti",
                          asset_id, dest, truncated ? "truncated" : (f->damaged && *f->damaged ? f->damaged : NULL), problem,
                          problem ? "the first decode reported a problem" : NULL, r->id, f->idx);
    }
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    if (rc != SQLITE_OK) im_log("import %s: %s: catalog error %d (%s)", r->id, f->rel, rc, sqlite3_errmsg(db));
    pthread_mutex_unlock(&a->mu);
    free(fpath);
    free(orig);
    free(wp);
    if (rc != SQLITE_OK) { free(dest); return GO_FATAL; }
    if (dup) {
        free(dest);
        im_set_state(f, "duplicate");
        f->dup_of = dup;
        unlinkat(g->dir, name, 0);
        file_done(g, f);
        return GO_SKIP;
    }
    im_set_state(f, "inserted");
    pthread_mutex_lock(&g->mu);
    f->asset_id = asset_id;
    pthread_mutex_unlock(&g->mu);
    free(f->dest_name);
    f->dest_name = dest;
    if (truncated) { free(f->damaged); f->damaged = im_strdup("truncated"); }
    if (memcmp(n.rend, f->sha, 32) != 0) im_go_seed(a, f->sha, n.rend);
    char ev[128];
    snprintf(ev, sizeof ev, "{\"reason\":\"import\",\"ids\":[%lld],\"folder_ids\":[%lld]}", (long long)asset_id, (long long)folder_id);
    app_jobs_publish(a->jobs, "assets", ev);
    if (after != before) app_jobs_publish(a->jobs, "folders", "{\"reason\":\"import\"}");
    pv_schedule(a, asset_id); /* ingest Config.OnCommitted: the shared previews follow */
    return GO_OK;
}

/* Serial helper used when nw <= 1 or worker pool unavailable. */
static int catalogue(gorun *g, im_row *f) {
    im_meta m;
    int has_emb = 0;
    int rc = describe_row(g, f, &m, &has_emb);
    if (rc != GO_OK) return rc;
    return catalogue_commit(g, f, &m, has_emb);
}

/* The hand-off (ingest.Storer -> storage StoreInbox): idempotent per asset. 0, or -1 when the
 * store operation could not be queued (the row stays inserted). */
static int handoff(gorun *g, im_row *f) {
    im_run *r = &g->r;
    app *a = r->a;
    char name[96], src[128];
    inbox_name(f, name);
    snprintf(src, sizeof src, "%s/%s", r->id, name);
    pthread_mutex_lock(&a->mu);
    sqlite3 *db = a->db;
    sqlite3_stmt *st = NULL;
    char tier[16] = "";
    int found = 0, created = 0;
    int64_t live = 0;
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK) rc = sqlite3_prepare_v2(db, "SELECT tier FROM assets WHERE id = ?1", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, f->asset_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            snprintf(tier, sizeof tier, "%s", sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0) : "");
        }
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_OK && !found) { im_log("import %s: %s: asset %lld is gone", r->id, f->rel, (long long)f->asset_id); rc = SQLITE_NOTFOUND; }
    if (rc == SQLITE_OK && !tier[0]) /* stored already: the hand-off happened */
        rc = im_q_int(db, &live, NULL, "SELECT count(*) FROM ops WHERE asset_id = ?1 AND kind = 'store' AND state IN"
                                       " ('queued','running','retrying','blocked')", "i", f->asset_id);
    if (rc == SQLITE_OK && !tier[0] && !live) {
        struct stat sb;
        if (fstatat(g->dir, name, &sb, AT_SYMLINK_NOFOLLOW) != 0) {
            im_log("import %s: %s: the inbox copy %s is not there", r->id, f->rel, src);
            rc = SQLITE_NOTFOUND;
        }
        if (rc == SQLITE_OK && storage_queue_store_locked(a, f->asset_id) != 0) rc = SQLITE_ERROR;
        /* StoreInbox takes the inbox name from the import (ingest inboxExt of the source name),
         * which may differ from the one storage derives from the asset name: keep the import's. */
        if (rc == SQLITE_OK)
            rc = im_q_run(db, "UPDATE ops SET src = ?1 WHERE asset_id = ?2 AND kind = 'store' AND state = 'queued' AND src_root = 'inbox'"
                              " AND src <> ?1", "ti", src, f->asset_id);
        if (rc == SQLITE_OK)
            rc = im_q_int(db, &live, NULL, "SELECT count(*) FROM ops WHERE asset_id = ?1 AND kind = 'store' AND state IN"
                                           " ('queued','running','retrying','blocked')", "i", f->asset_id);
        if (rc == SQLITE_OK && !live) {
            /* an earlier store operation of the asset ended (failed): storage.insertStore makes a new one */
            char *now = im_now_text();
            int64_t want = 0;
            rc = now ? SQLITE_OK : SQLITE_NOMEM;
            if (rc == SQLITE_OK)
                rc = im_q_run(db, "INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, bytes, created_at,"
                                  " updated_at) SELECT NULL, 'store', id, 'inbox', ?1, 'working', want_path, 'mkdir', 'queued', size, ?2, ?2"
                                  " FROM assets WHERE id = ?3", "tti", src, now, f->asset_id);
            (void)want;
            free(now);
        }
        created = rc == SQLITE_OK;
    }
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&a->mu);
    if (rc != SQLITE_OK) return -1;
    if (created) storage_kick(a);
    return 0;
}

static int finish_handoff(gorun *g, im_row *f) {
    if (handoff(g, f) != 0) {
        g->handoff_failed++;
        im_log("import %s: %s: hand-off to the store operation failed", g->r.id, f->rel);
        file_done(g, f);
        return GO_OK;
    }
    im_kill_point("handed", f->idx);
    if (set_row(g, f, "stored", NULL, "") != SQLITE_OK) return GO_FATAL;
    im_kill_point("stored", f->idx);
    file_done(g, f);
    return GO_OK;
}

/* process: catalogue a copied file and hand it off (or only hand off an inserted one). */
static int process(gorun *g, im_row *f) {
    if (st_is(f, "copied")) {
        int c = catalogue(g, f);
        if (c != GO_OK) return c == GO_SKIP ? GO_OK : c;
        im_kill_point("inserted", f->idx);
    }
    if (!st_is(f, "inserted")) return GO_OK;
    return finish_handoff(g, f);
}

/* Bounded 3-stage pipeline: sequential Copier (in idx order) -> parallel Decode/Render/Cache
 * workers -> strictly idx-ordered Committer & Handoff. Preserves deterministic dedup/collision
 * naming, inbox high-water mark draining, immediate storage handoff, and every crash point. */
enum { GS_PENDING = 0, GS_COPIED, GS_DECODING, GS_DECODED, GS_HANDOFF, GS_SKIPPED, GS_FATAL };

typedef struct go_slot {
    size_t row;
    int state;
    im_meta m;
    int has_emb;
} go_slot;

typedef struct go_pipe {
    gorun *g;
    go_slot *slots;
    size_t nw;
    size_t window;
    pthread_mutex_t mu;
    pthread_cond_t cv_copy;
    pthread_cond_t cv_decode;
    pthread_cond_t cv_commit;
    size_t next_commit;
    size_t decode_scan;
    int copier_done;
    int copy_cancelled;
    int fatal;
    int stop;
    int active;
    int peak;
} go_pipe;

static void pipe_timedwait(pthread_cond_t *cv, pthread_mutex_t *mu, long ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ms * 1000000L;
    while (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(cv, mu, &ts);
}

static void *go_copier_worker(void *arg) {
    go_pipe *p = arg;
    gorun *g = p->g;
    for (size_t k = 0; k < p->nw; k++) {
        pthread_mutex_lock(&p->mu);
        if (p->slots[k].state != GS_PENDING) {
            pthread_mutex_unlock(&p->mu);
            continue;
        }
        while (!p->stop && !cancelled(g) && k >= p->next_commit + p->window)
            pipe_timedwait(&p->cv_copy, &p->mu, 25);
        if (p->stop || cancelled(g)) {
            if (!p->stop) p->copy_cancelled = 1;
            p->copier_done = 1;
            pthread_cond_broadcast(&p->cv_decode);
            pthread_cond_broadcast(&p->cv_commit);
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        size_t row = p->slots[k].row;
        pthread_mutex_unlock(&p->mu);

        int c = copy_file(g, &g->r.rows[row]);

        pthread_mutex_lock(&p->mu);
        if (c == GO_OK) {
            p->slots[k].state = GS_COPIED;
            pthread_cond_signal(&p->cv_decode);
        } else if (c == GO_SKIP) {
            p->slots[k].state = GS_SKIPPED;
            pthread_cond_signal(&p->cv_commit);
        } else if (c == GO_CANCEL) {
            p->copy_cancelled = 1;
            p->copier_done = 1;
            pthread_cond_broadcast(&p->cv_decode);
            pthread_cond_broadcast(&p->cv_commit);
            pthread_mutex_unlock(&p->mu);
            return NULL;
        } else {
            p->fatal = 1;
            p->stop = 1;
            p->copier_done = 1;
            pthread_cond_broadcast(&p->cv_decode);
            pthread_cond_broadcast(&p->cv_commit);
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        pthread_mutex_unlock(&p->mu);
    }
    pthread_mutex_lock(&p->mu);
    p->copier_done = 1;
    pthread_cond_broadcast(&p->cv_decode);
    pthread_cond_broadcast(&p->cv_commit);
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

static void *go_decode_worker(void *arg) {
    go_pipe *p = arg;
    gorun *g = p->g;
    for (;;) {
        size_t pick = p->nw;
        pthread_mutex_lock(&p->mu);
        for (;;) {
            if (p->stop || p->copy_cancelled || app_stopping()) break;
            while (p->decode_scan < p->nw &&
                   (p->slots[p->decode_scan].state == GS_HANDOFF ||
                    p->slots[p->decode_scan].state == GS_SKIPPED ||
                    p->slots[p->decode_scan].state == GS_DECODING ||
                    p->slots[p->decode_scan].state == GS_DECODED))
                p->decode_scan++;
            if (p->decode_scan < p->nw && p->slots[p->decode_scan].state == GS_COPIED) {
                pick = p->decode_scan++;
                break;
            }
            if (p->copier_done) break;
            pthread_cond_wait(&p->cv_decode, &p->mu);
        }
        if (pick >= p->nw) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        p->slots[pick].state = GS_DECODING;
        size_t row = p->slots[pick].row;
        p->active++;
        if (p->active > p->peak) p->peak = p->active;
        pthread_mutex_unlock(&p->mu);

        im_meta m;
        int has_emb = 0;
        int rc = describe_row(g, &g->r.rows[row], &m, &has_emb);

        pthread_mutex_lock(&p->mu);
        p->active--;
        if (rc == GO_OK) {
            p->slots[pick].m = m;
            p->slots[pick].has_emb = has_emb;
            p->slots[pick].state = GS_DECODED;
        } else {
            p->slots[pick].state = GS_FATAL;
            p->fatal = 1;
            p->stop = 1;
            pthread_cond_broadcast(&p->cv_copy);
            pthread_cond_broadcast(&p->cv_decode);
        }
        pthread_cond_signal(&p->cv_commit);
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

/* run: the queued files (copied, inserted) first, then the pending ones in source order. */
static int go_run(gorun *g) {
    im_run *r = &g->r;
    g->total = 0;
    r->done = 0;
    g->bytes_total = g->bytes_done = 0;
    g->prev_cap = im_go_setting(r->a, "$.cache.previews_cap_bytes", 1);
    g->emb_cap = im_go_setting(r->a, "$.cache.embedded_cap_bytes", 1);
    size_t nw = 0;
    int has_pending = 0;
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        if (st_is(f, "pending")) { g->total++; g->bytes_total += f->size; nw++; has_pending = 1; }
        else if (st_is(f, "copied") || st_is(f, "inserted")) { g->total++; nw++; }
        else if (st_is(f, "stored") || st_is(f, "failed")) { g->total++; r->done++; }
        /* as ingest's load: OnCommitted again for the rows already catalogued */
        if ((st_is(f, "inserted") || st_is(f, "stored")) && f->asset_id > 0) pv_schedule(r->a, f->asset_id);
    }
    ok_job_progress(r->job, r->done, g->total, "importing");
    publish(g, "copy", 1);
    if (nw == 0) return GO_OK;

    int workers = im_worker_count(nw, 8, 0);
    go_slot *slots = (nw > 1 && workers > 1) ? calloc(nw, sizeof *slots) : NULL;
    if (slots) {
        size_t pos = 0;
        for (size_t i = 0; i < r->n; i++) {
            im_row *f = &r->rows[i];
            if (st_is(f, "copied")) { slots[pos].row = i; slots[pos++].state = GS_COPIED; }
            else if (st_is(f, "inserted")) { slots[pos].row = i; slots[pos++].state = GS_HANDOFF; }
        }
        for (size_t i = 0; i < r->n; i++) {
            im_row *f = &r->rows[i];
            if (st_is(f, "pending")) { slots[pos].row = i; slots[pos++].state = GS_PENDING; }
        }
        go_pipe p;
        memset(&p, 0, sizeof p);
        p.g = g;
        p.slots = slots;
        p.nw = nw;
        p.window = (size_t)workers * 2 + 2;
        p.copier_done = !has_pending;
        pthread_mutex_init(&p.mu, NULL);
        pthread_cond_init(&p.cv_copy, NULL);
        pthread_cond_init(&p.cv_decode, NULL);
        pthread_cond_init(&p.cv_commit, NULL);

        pthread_t th[8], copier;
        int spawned = 0, copier_started = 0;
        for (int t = 0; t < workers && t < 8; t++) {
            if (pthread_create(&th[spawned], NULL, go_decode_worker, &p) == 0) spawned++;
        }
        if (spawned > 0 && has_pending) {
            if (pthread_create(&copier, NULL, go_copier_worker, &p) == 0) copier_started = 1;
        }
        if (spawned == 0 || (has_pending && !copier_started)) {
            pthread_mutex_lock(&p.mu);
            p.stop = 1;
            p.copier_done = 1;
            pthread_cond_broadcast(&p.cv_copy);
            pthread_cond_broadcast(&p.cv_decode);
            pthread_mutex_unlock(&p.mu);
            for (int t = 0; t < spawned; t++) pthread_join(th[t], NULL);
            pthread_cond_destroy(&p.cv_commit);
            pthread_cond_destroy(&p.cv_decode);
            pthread_cond_destroy(&p.cv_copy);
            pthread_mutex_destroy(&p.mu);
            free(slots);
            slots = NULL;
        } else {
            int rc = GO_OK;
            for (size_t k = 0; k < nw; k++) {
                int st;
                size_t row;
                im_meta m;
                int has_emb = 0;
                pthread_mutex_lock(&p.mu);
                for (;;) {
                    st = p.slots[k].state;
                    if (p.fatal || st == GS_FATAL) { rc = GO_FATAL; break; }
                    if (cancelled(g)) { rc = GO_CANCEL; break; }
                    if (st == GS_DECODED || st == GS_HANDOFF || st == GS_SKIPPED) break;
                    if (p.copy_cancelled) { rc = GO_CANCEL; break; }
                    pipe_timedwait(&p.cv_commit, &p.mu, 25);
                }
                if (rc != GO_OK) {
                    p.stop = 1;
                    pthread_cond_broadcast(&p.cv_copy);
                    pthread_cond_broadcast(&p.cv_decode);
                    pthread_mutex_unlock(&p.mu);
                    break;
                }
                row = p.slots[k].row;
                if (st == GS_DECODED) {
                    m = p.slots[k].m;
                    has_emb = p.slots[k].has_emb;
                }
                pthread_mutex_unlock(&p.mu);

                im_row *f = &r->rows[row];
                if (st == GS_DECODED) {
                    int c = catalogue_commit(g, f, &m, has_emb);
                    if (c == GO_FATAL) { rc = GO_FATAL; break; }
                    if (c == GO_OK) {
                        im_kill_point("inserted", f->idx);
                        st = GS_HANDOFF;
                    }
                }
                if (st == GS_HANDOFF) {
                    int h = finish_handoff(g, f);
                    if (h != GO_OK) { rc = h; break; }
                }
                pthread_mutex_lock(&p.mu);
                p.next_commit = k + 1;
                pthread_cond_signal(&p.cv_copy);
                pthread_mutex_unlock(&p.mu);
            }
            pthread_mutex_lock(&p.mu);
            p.stop = 1;
            pthread_cond_broadcast(&p.cv_copy);
            pthread_cond_broadcast(&p.cv_decode);
            pthread_mutex_unlock(&p.mu);
            if (copier_started) pthread_join(copier, NULL);
            for (int t = 0; t < spawned; t++) pthread_join(th[t], NULL);
            im_test_stat_peak("go_import", p.peak, spawned);
            pthread_cond_destroy(&p.cv_commit);
            pthread_cond_destroy(&p.cv_decode);
            pthread_cond_destroy(&p.cv_copy);
            pthread_mutex_destroy(&p.mu);
            free(slots);
            return rc;
        }
    }
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        if (!st_is(f, "copied") && !st_is(f, "inserted")) continue;
        if (cancelled(g)) return GO_CANCEL;
        int p = process(g, f);
        if (p != GO_OK) return p;
    }
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        if (!st_is(f, "pending")) continue;
        if (cancelled(g)) return GO_CANCEL;
        int c = copy_file(g, f);
        if (c == GO_SKIP) continue;
        if (c != GO_OK) return c;
        int p = process(g, f);
        if (p != GO_OK) return p;
    }
    return GO_OK;
}

/* finish: done (or cancelled) when no file is left to copy, catalogue or hand off. 1 finished,
 * 0 not (a hand-off failed), -1 catalog error. */
static int go_finish(gorun *g, int *was_cancelled) {
    im_run *r = &g->r;
    *was_cancelled = 0;
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        if (st_is(f, "pending") || st_is(f, "copied") || st_is(f, "inserted")) return 0;
        if (st_is(f, "cancelled")) *was_cancelled = 1;
    }
    app *a = r->a;
    pthread_mutex_lock(&a->mu);
    sqlite3 *db = a->db;
    char *now = im_now_text();
    int rc = now ? im_q_exec(db, "BEGIN IMMEDIATE") : SQLITE_NOMEM;
    if (rc == SQLITE_OK)
        rc = im_q_run(db, "UPDATE import_files SET dup_of = (SELECT id FROM assets WHERE copy_of IS NULL AND trashed_at IS NULL"
                          " AND ((file_sha256 IS NULL AND sha256 = import_files.sha) OR file_sha256 = import_files.sha) ORDER BY id LIMIT 1)"
                          " WHERE import_id = ?1 AND state = 'duplicate' AND dup_of IS NULL AND sha IS NOT NULL", "t", r->id);
    if (rc == SQLITE_OK)
        rc = im_q_run(db, "UPDATE imports SET state = ?1, finished_at = ?2 WHERE import_id = ?3", "ttt",
                      *was_cancelled ? "cancelled" : "done", now, r->id);
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&a->mu);
    free(now);
    if (rc != SQLITE_OK) return -1;
    unlinkat(g->dir, "tmp", AT_REMOVEDIR);
    int inbox = app_open_in(a, APP_DIR_INBOX, "", 'd');
    if (inbox >= 0) {
        unlinkat(inbox, r->id, AT_REMOVEDIR); /* only when empty: handed-off files stay until adopted */
        close(inbox);
    }
    return 1;
}

static void gorun_close(gorun *g) {
    if (g->r.tmp >= 0) close(g->r.tmp);
    if (g->dir >= 0) close(g->dir);
    g->r.tmp = g->dir = -1;
    free(g->sk);
    free(g->sv);
    g->sk = NULL;
    g->sv = NULL;
    g->scap = g->sn = 0;
}

/* One Run of the import (load, prepare the inbox, copy and finish). */
static int go_pass(gorun *g) {
    if (im_load(&g->r) != SQLITE_OK) { im_log("import %s: cannot load the plan", g->r.id); return GO_FATAL; }
    if (strcmp(g->r.state, "running") != 0) return GO_OK;
    gorun_close(g);
    if (prepare_inbox(g) != 0) { im_log("import %s: cannot prepare its inbox directory", g->r.id); return GO_FATAL; }
    return go_run(g);
}

int im_go_import_job(ok_job *job, void *arg) {
    const im_jobarg *ja = arg;
    gorun g = {.r = {.a = G.a, .job = job, .id = ja->text, .tmp = -1}, .dir = -1, .honor_cancel = 1};
    pthread_mutex_init(&g.mu, NULL);
    int ret = 0, resume_next = 1;
    int rc = go_pass(&g);
    if (rc == GO_OK && g.r.state && strcmp(g.r.state, "running") != 0) { /* finished already: its result */
        g.r.done = g.r.total = (unsigned)g.r.n;
        im_report(&g.r, 0, 0);
        goto out;
    }
    if (rc == GO_CANCEL) {
        if (app_stopping()) {
            /* A daemon stop is not a cancel: the import stays running and resumes at the next
             * start (of either daemon). */
            ok_job_progress(job, g.r.done, g.total, "the daemon stopped; the import resumes with the next start");
            im_log("import %s: interrupted by the stop; it resumes with the next start", g.r.id);
            resume_next = 0;
            ret = 1;
            goto out;
        }
        /* The user's cancel ends the import for good: files not copied yet are left out, the
         * files already in the inbox are catalogued and handed off (importapi importJob, Cancel). */
        im_log("import %s cancelled: files not copied yet are left out; files already in the inbox are finished", g.r.id);
        pthread_mutex_lock(&g.r.a->mu);
        int c = im_q_run(g.r.a->db, "UPDATE import_files SET state = 'cancelled' WHERE import_id = ?1 AND state = 'pending'", "t", g.r.id);
        pthread_mutex_unlock(&g.r.a->mu);
        if (c != SQLITE_OK) { rc = GO_FATAL; goto failed; }
        g.honor_cancel = 0;
        g.paused = 0;
        rc = go_pass(&g);
        ret = 1;
        if (rc == GO_CANCEL) { /* the daemon stopped meanwhile */
            resume_next = 0;
            goto out;
        }
    }
    if (rc == GO_FATAL) goto failed;
    publish(&g, "store", 1);
    if (im_stack(&g.r) != SQLITE_OK) { im_log("import %s: stacking failed", g.r.id); goto failed; }
    int was_cancelled = 0;
    int fin = go_finish(&g, &was_cancelled);
    if (fin < 0) goto failed;
    if (im_load(&g.r) == SQLITE_OK) {
        g.r.total = (unsigned)g.r.n;
        im_report(&g.r, 0, 0);
    }
    publish(&g, "done", 1);
    app_jobs_publish(g.r.a->jobs, "folders", "{\"reason\":\"counts\"}");
    if (fin == 0) {
        im_log("import %s: %d hand-off(s) to the store operation failed; it resumes with the next start", g.r.id, g.handoff_failed);
        ret = -1;
        goto out;
    }
    im_log("import %s %s", g.r.id, was_cancelled ? "cancelled" : "done");
    goto out;
failed:
    ok_job_progress(job, g.r.done, g.total, "the import stopped on an error; it resumes with the next start");
    ret = -1;
out:
    gorun_close(&g);
    pthread_mutex_destroy(&g.mu);
    im_rows_free(&g.r);
    free(g.r.source);
    free(g.r.dest);
    free(g.r.state);
    im_job_done_import(ja->gen, resume_next);
    return ret;
}
