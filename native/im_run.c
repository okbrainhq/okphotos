/* im_run.c - POST /api/import (plan + job) and POST /api/import/in-place (job).
 *
 * An import (internal/ingest plan.go, run.go, adapted to one local root) copies each planned
 * file from ROOT/inbox (or ROOT/originals) to ROOT/originals/<folder>/<name>:
 *
 *   pending   the plan row (import_files) written by im_prepare in one transaction
 *   inserted  the source was copied to ROOT/temp/import-<id>/<idx>.part while hashing, the part
 *             fsynced, and ONE transaction inserted the asset (tier working, stored_path =
 *             want_path) and marked the row inserted with its asset id and hash
 *   stored    the part was hard-linked to its final name (never replacing a file), the folder
 *             fsynced, the part removed, the renditions written, and the row marked stored
 *
 * Recovery (each run of a running import, also after a daemon restart): parts of rows that are
 * not inserted are removed; an inserted row whose final file is missing is linked from its
 * part, or, without a part, rolled back (asset deleted, row pending again) and copied anew. A
 * kill therefore costs at most the copy in flight, never leaves an orphan in originals and
 * never makes a second asset (the hash is unique in assets). Cancelling ends the import for
 * good: pending rows become cancelled, inserted ones are finished, the import is cancelled.
 */
#include "im.h"
#include "plat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#ifdef APP_TEST_HOOKS
/* Crash tests only (the hooks build of native-check, never build/okphotos-native):
 * OKPHOTOS_IMPORT_KILL_AT=POINT:IDX kills the process with SIGKILL when the import reaches POINT
 * (copied, inserted, linked) for the file IDX. */
void im_kill_point(const char *point, int64_t idx) {
    const char *spec = getenv("OKPHOTOS_IMPORT_KILL_AT");
    if (!spec || !*spec) return;
    size_t n = strlen(point);
    if (strncmp(spec, point, n) == 0 && spec[n] == ':' && strtoll(spec + n + 1, NULL, 10) == idx) {
        im_log("test kill point %s:%lld", point, (long long)idx);
        raise(SIGKILL);
    }
}

void im_test_stat_peak(const char *kind, int peak, int workers) {
    const char *path = getenv("OKPHOTOS_TEST_IMPORT_STATS");
    if (!path || !*path) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    char line[128];
    int n = snprintf(line, sizeof line, "%s peak=%d workers=%d\n", kind, peak, workers);
    if (n > 0) {
        ssize_t w = write(fd, line, (size_t)n);
        (void)w;
    }
    close(fd);
}
#endif

int im_worker_count(size_t items, int max_cap, int io_bound) {
    if (items <= 1 || max_cap <= 1) return 1;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 2;
    int w;
    if (io_bound) {
        w = (int)(ncpu / 2);
        if (w < 2 && ncpu >= 2) w = 2;
    } else {
        if (ncpu <= 2) w = (int)ncpu;
        else if (ncpu <= 4) w = (int)ncpu - 1;
        else w = (int)ncpu - 2;
    }
    if (w < 1) w = 1;
    if (w > max_cap) w = max_cap;
    if ((size_t)w > items) w = (int)items;
    return w;
}

/* ---- catalog helpers (caller holds a->mu) ------------------------------------------------------ */

int im_q_exec(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL); }

void im_rollback(sqlite3 *db) {
    if (!sqlite3_get_autocommit(db)) im_q_exec(db, "ROLLBACK");
}

/* Binds a list of values described by fmt: i (int64), t (text, NULL -> null), b (32-byte blob,
 * NULL -> null), d (double), n (null). */
static int bindv(sqlite3_stmt *st, const char *fmt, va_list ap) {
    for (int i = 1; *fmt; fmt++, i++) {
        int rc = SQLITE_OK;
        switch (*fmt) {
        case 'i': rc = sqlite3_bind_int64(st, i, va_arg(ap, int64_t)); break;
        case 't': {
            const char *s = va_arg(ap, const char *);
            rc = s ? sqlite3_bind_text(st, i, s, -1, SQLITE_TRANSIENT) : sqlite3_bind_null(st, i);
            break;
        }
        case 'b': {
            const uint8_t *b = va_arg(ap, const uint8_t *);
            rc = b ? sqlite3_bind_blob(st, i, b, 32, SQLITE_TRANSIENT) : sqlite3_bind_null(st, i);
            break;
        }
        case 'd': rc = sqlite3_bind_double(st, i, va_arg(ap, double)); break;
        case 'n': rc = sqlite3_bind_null(st, i); break;
        }
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

/* Runs a statement that returns no rows. */
int im_q_run(sqlite3 *db, const char *sql, const char *fmt, ...) {
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) {
        va_list ap;
        va_start(ap, fmt);
        rc = bindv(st, fmt, ap);
        va_end(ap);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(st);
        rc = (rc == SQLITE_DONE || rc == SQLITE_ROW) ? SQLITE_OK : rc;
    }
    sqlite3_finalize(st);
    return rc;
}

/* Runs a query whose first column of the first row is an integer; *found = 0 without rows. */
int im_q_int(sqlite3 *db, int64_t *out, int *found, const char *sql, const char *fmt, ...) {
    sqlite3_stmt *st = NULL;
    *out = 0;
    if (found) *found = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) {
        va_list ap;
        va_start(ap, fmt);
        rc = bindv(st, fmt, ap);
        va_end(ap);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            *out = sqlite3_column_int64(st, 0);
            if (found) *found = 1;
            rc = SQLITE_OK;
        } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    }
    sqlite3_finalize(st);
    return rc;
}

/* catalog.ImportMatch; *trash_only when only a trashed asset has the bytes. */
int im_match_sha(sqlite3 *db, const uint8_t sha[32], int64_t *id, int *trash_only) {
    sqlite3_stmt *st = NULL;
    *id = 0;
    *trash_only = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT id, trashed_at IS NOT NULL FROM assets WHERE copy_of IS NULL"
                                    " AND ((file_sha256 IS NULL AND sha256 = ?1) OR file_sha256 = ?1)"
                                    " ORDER BY trashed_at IS NOT NULL, id LIMIT 1", -1, &st, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_blob(st, 1, sha, 32, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_int(st, 1)) *trash_only = 1;
        else *id = sqlite3_column_int64(st, 0);
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(st);
    return rc;
}

/* copies.go newDerivedSHA: the rendition key of a re-import of bytes that are only in Trash. */
int im_derived_sha(const uint8_t sha[32], uint8_t out[32]) {
    uint8_t nonce[16];
    if (app_random_bytes(nonce, sizeof nonce) != 0) return -1;
    im_sha256 h;
    im_sha256_init(&h);
    im_sha256_update(&h, "okphotos:reimport", 17);
    im_sha256_update(&h, "", 1);
    im_sha256_update(&h, sha, 32);
    im_sha256_update(&h, "", 1);
    im_sha256_update(&h, nonce, sizeof nonce);
    im_sha256_final(&h, out);
    return 0;
}

/* catalog EnsureFolderPath: the folder at path (segments matched case-insensitively), created
 * with its missing parents. *real receives the catalog path (malloc'd). */
int im_ensure_folder(sqlite3 *db, const char *path, int64_t *id, char **real) {
    char *dup = im_strdup(path), *now = im_now_text();
    int64_t cur = 0;
    int rc = (dup && now) ? SQLITE_OK : SQLITE_NOMEM;
    for (char *seg = dup, *next; rc == SQLITE_OK && seg; seg = next) {
        next = strchr(seg, '/');
        if (next) *next++ = 0;
        if (!im_valid_name(seg)) { rc = SQLITE_CONSTRAINT; break; }
        char *fold = im_fold(seg);
        int found = 0;
        int64_t fid = 0;
        if (!fold) { rc = SQLITE_NOMEM; break; }
        if (cur == 0)
            rc = im_q_int(db, &fid, &found, "SELECT id FROM folders WHERE parent_id IS NULL AND name_fold = ?1", "t", fold);
        else
            rc = im_q_int(db, &fid, &found, "SELECT id FROM folders WHERE parent_id = ?1 AND name_fold = ?2", "it", cur, fold);
        if (rc == SQLITE_OK && !found) {
            char *ppath = NULL;
            if (cur) {
                sqlite3_stmt *st = NULL;
                rc = sqlite3_prepare_v2(db, "SELECT path FROM folders WHERE id = ?1", -1, &st, NULL);
                if (rc == SQLITE_OK) {
                    sqlite3_bind_int64(st, 1, cur);
                    if (sqlite3_step(st) == SQLITE_ROW) ppath = im_strdup((const char *)sqlite3_column_text(st, 0));
                    else rc = SQLITE_ERROR;
                }
                sqlite3_finalize(st);
            }
            char *fpath = ppath ? im_printf("%s/%s", ppath, seg) : im_strdup(seg);
            char *pfold = fpath ? im_fold(fpath) : NULL;
            if (rc == SQLITE_OK && (!fpath || !pfold)) rc = SQLITE_NOMEM;
            if (rc == SQLITE_OK) {
                if (cur)
                    rc = im_q_run(db, "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at)"
                                   " VALUES(?1,?2,?3,?4,?5,?6)", "itttt" "t", cur, seg, fold, fpath, pfold, now);
                else
                    rc = im_q_run(db, "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at)"
                                   " VALUES(NULL,?1,?2,?3,?4,?5)", "ttttt", seg, fold, fpath, pfold, now);
                fid = sqlite3_last_insert_rowid(db);
            }
            free(ppath);
            free(fpath);
            free(pfold);
        }
        free(fold);
        cur = fid;
    }
    if (rc == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        rc = sqlite3_prepare_v2(db, "SELECT path FROM folders WHERE id = ?1", -1, &st, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, cur);
            if (sqlite3_step(st) == SQLITE_ROW) *real = im_strdup((const char *)sqlite3_column_text(st, 0));
            else rc = SQLITE_ERROR;
        }
        sqlite3_finalize(st);
        *id = cur;
        if (rc == SQLITE_OK && !*real) rc = SQLITE_NOMEM;
    }
    free(dup);
    free(now);
    return rc;
}

void im_normalise(char *s) {
    size_t n = strlen(s), a = 0;
    while (a < n && (s[a] == ' ' || s[a] == '\t')) a++;
    while (n > a && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    memmove(s, s + a, n - a);
    s[n - a] = 0;
    if (strspn(s, "-") == strlen(s)) s[0] = 0; /* Sony writes "----" for no lens */
    if (!im_valid_utf8(s, strlen(s))) s[0] = 0;
}

typedef struct newasset {
    const uint8_t *sha;      /* file bytes */
    uint8_t rend[32];        /* sha256 column (rendition key) */
    int derived;
    int64_t size;
    int fmt;
    int damaged;             /* truncated */
    const char *source_path; /* "" for in place */
    const char *import_id;   /* NULL for in place */
    const char *tier;        /* "working" (imports) or "picked" (in place on the picked root) */
    im_meta *m;
} newasset;

static const char *develop_reason(const newasset *n) {
    if (n->fmt != IM_FMT_RAW) return im_format_develop_reason(n->fmt);
    const im_meta *m = n->m;
    if (n->damaged) return "damaged";
    if (!m->ok || (m->problem[0] && strcmp(m->problem, "no_preview") != 0)) return "unsupported_raw";
    if (!m->reason[0]) return NULL;
    if (strcmp(m->reason, "truncated") == 0) return "damaged";
    if (strcmp(m->reason, "not_raw") == 0) return "tiff";
    return "unsupported_raw";
}

/* catalog Tx.InsertAsset for an asset stored at its place (stored_path, relative to the root of
 * tier n->tier). */
static int insert_asset(sqlite3 *db, const newasset *n, int64_t folder_id, const char *name,
                        const char *want_path, const char *stored_path, int64_t *id) {
    im_meta *m = n->m;
    im_normalise(m->make);
    im_normalise(m->model);
    im_normalise(m->lens);
    char *fold = im_fold(name), *now = im_now_text();
    if (!fold || !now) { free(fold); free(now); return SQLITE_NOMEM; }
    double iso = round(m->iso > 1e9 ? 1e9 : m->iso);
    int has_emb = (n->fmt == IM_FMT_RAW || n->fmt == IM_FMT_TIFF) && m->has_preview && m->emb_width > 0 && m->emb_height > 0;
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "INSERT INTO assets(sha256, file_sha256, size, kind, folder_id, name, name_fold, captured_at, captured_offset,"
        " imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation, embedded_width,"
        " embedded_height, develop_reason, rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json,"
        " edit_updated_at, meta_rev, tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state, want_tier,"
        " want_path) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,"
        " 0,?31,'none',?24,?25,?26,0,NULL,NULL,0,?30,?27,?28,0,'none',?32,?29)", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, n->rend, 32, SQLITE_TRANSIENT);
        if (n->derived) sqlite3_bind_blob(st, 2, n->sha, 32, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, n->size);
        sqlite3_bind_text(st, 4, im_format_kind(n->fmt), -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, folder_id);
        sqlite3_bind_text(st, 6, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, fold, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, m->captured_at, -1, SQLITE_TRANSIENT);
        if (m->captured_at[0] && m->offset[0]) sqlite3_bind_text(st, 9, m->offset, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 10, now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 11, m->make, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 12, m->model, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 13, m->lens, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 14, (int64_t)iso);
        sqlite3_bind_double(st, 15, m->shutter);
        sqlite3_bind_double(st, 16, m->aperture);
        sqlite3_bind_double(st, 17, m->focal);
        sqlite3_bind_int(st, 18, m->width > 0 && m->height > 0 ? m->width : 0);
        sqlite3_bind_int(st, 19, m->width > 0 && m->height > 0 ? m->height : 0);
        sqlite3_bind_int(st, 20, m->orientation >= 1 && m->orientation <= 8 ? m->orientation : 1);
        if (has_emb) {
            sqlite3_bind_int(st, 21, m->emb_width);
            sqlite3_bind_int(st, 22, m->emb_height);
        }
        const char *dr = develop_reason(n);
        if (dr) sqlite3_bind_text(st, 23, dr, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 24, n->damaged ? 1 : 0);
        sqlite3_bind_text(st, 25, n->source_path, -1, SQLITE_TRANSIENT);
        if (n->import_id) sqlite3_bind_text(st, 26, n->import_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 27, stored_path, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 28, now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 29, want_path, -1, SQLITE_TRANSIENT);
        /* STORAGE.md 11: a file added in place on the picked root gets the flag pick (R4), so it
         * wants that tier (schema: want_tier is picked only for an undamaged pick). */
        int picked = n->tier && strcmp(n->tier, "picked") == 0;
        sqlite3_bind_text(st, 30, picked ? "picked" : "working", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 31, picked ? "pick" : "none", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 32, picked && !n->damaged ? "picked" : "working", -1, SQLITE_STATIC);
        rc = sqlite3_step(st);
        rc = rc == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_OK) *id = sqlite3_last_insert_rowid(db);
    free(fold);
    free(now);
    return rc;
}

/* Is name taken in the folder: by an asset (case-insensitively, trash included) or by any
 * entry of <working tier root>/<path> (dfd)? */
static int taken_at(sqlite3 *db, int64_t folder_id, int dfd, const char *name, int *taken) {
    char *fold = im_fold(name);
    if (!fold) return SQLITE_NOMEM;
    int64_t v;
    int found = 0;
    int rc = im_q_int(db, &v, &found, "SELECT 1 FROM assets WHERE folder_id = ?1 AND name_fold = ?2", "it", folder_id, fold);
    free(fold);
    struct stat st;
    *taken = found || (dfd >= 0 && fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
    return rc;
}

/* run.go insert: the next free name from want (then orig-2, orig-3, ...). */
int im_free_name(sqlite3 *db, int64_t folder_id, int dfd, const char *want, const char *orig, char **out) {
    char *cand = im_strdup(want);
    char *want_fold = im_fold(want);
    int rc = (cand && want_fold) ? SQLITE_OK : SQLITE_NOMEM;
    for (int k = 2; rc == SQLITE_OK; k++) {
        int taken;
        if ((rc = taken_at(db, folder_id, dfd, cand, &taken)) != SQLITE_OK || !taken) break;
        free(cand);
        cand = im_with_suffix(orig, k);
        char *cf = cand ? im_fold(cand) : NULL;
        if (cf && strcmp(cf, want_fold) == 0) {
            free(cand);
            cand = im_with_suffix(orig, ++k);
        }
        free(cf);
        if (!cand) rc = SQLITE_NOMEM;
    }
    free(want_fold);
    if (rc != SQLITE_OK) { free(cand); return rc; }
    *out = cand;
    return SQLITE_OK;
}

/* ---- the plan --------------------------------------------------------------------------------- */

int im_prepare(app *a, im_scan *s, char **exclude, size_t n_exclude, char *import_id,
               const char **param, char **msg) {
    *param = NULL;
    *msg = NULL;
    /* A private copy of the finished scan's files. */
    pthread_mutex_lock(&G.mu);
    size_t n = s->n_pub;
    im_item *items = calloc(n ? n : 1, sizeof *items);
    int oom = !items;
    for (size_t i = 0; !oom && i < n; i++) {
        items[i] = s->items[i];
        items[i].rel = im_strdup(s->items[i].rel);
        items[i].name = im_strdup(s->items[i].name);
        items[i].dest_folder = items[i].dest_name = NULL;
        if (!items[i].rel || !items[i].name) oom = 1;
    }
    char *source = im_strdup(s->source), *dest = im_strdup(s->dest);
    pthread_mutex_unlock(&G.mu);
    char *excluded = calloc(n ? n : 1, 1);
    if (oom || !excluded || !source || !dest) {
        im_items_free(items, n);
        free(excluded); free(source); free(dest);
        return 500;
    }
    int status = 0;
    for (size_t e = 0; e < n_exclude && !status; e++) {
        const char *x = exclude[e];
        size_t xl = strlen(x);
        int hit = 0;
        for (size_t i = 0; i < n; i++) {
            if (xl && x[xl - 1] == '/' ? strncmp(items[i].rel, x, xl) == 0 : strcmp(items[i].rel, x) == 0)
                excluded[i] = 1, hit = 1;
        }
        if (!hit) {
            status = 400;
            *param = "exclude";
            *msg = im_printf("%s is not a file or directory of the scan", x);
        }
    }
    if (!status) {
        pthread_mutex_lock(&a->mu);
        sqlite3 *db = a->db;
        char tierdir[PATH_MAX];
        if (app_tier_rel_locked(a, "working", tierdir, sizeof tierdir) != 0) tierdir[0] = 0;
        int rc = im_q_exec(db, "BEGIN IMMEDIATE");
        if (rc == SQLITE_OK) rc = im_decide_all(db, source, dest, items, n, excluded, tierdir);
        for (size_t i = 0; rc == SQLITE_OK && !status && i < n; i++) {
            if (items[i].import && !items[i].dest_folder[0]) {
                status = 400;
                *param = "dest_folder";
                *msg = im_strdup("the source has files at its top level; choose a destination folder");
            }
        }
        int64_t seq = 0;
        char *now = im_now_text();
        if (rc == SQLITE_OK && !status) rc = im_q_int(db, &seq, NULL, "SELECT ifnull(max(seq), 0) + 1 FROM imports", "");
        if (rc == SQLITE_OK && !status) {
            snprintf(import_id, 24, "i_%05lld", (long long)seq);
            rc = im_q_run(db, "INSERT INTO imports(seq, import_id, source, dest_folder, created_at) VALUES(?1,?2,?3,?4,?5)",
                       "itttt", seq, import_id, source, dest, now);
        }
        for (size_t i = 0; rc == SQLITE_OK && !status && i < n; i++) {
            im_item *it = &items[i];
            const char *state = "pending", *st = im_status_name(it->status);
            if (it->damaged == IM_DMG_EMPTY) state = "empty";
            else if (it->status == IM_ST_DUPLICATE) state = "duplicate";
            else if (excluded[i]) state = "excluded", st = "excluded";
            /* filepath.Join(source, rel): a source of "/" has no double slash */
            char *sp = strcmp(source, "/") == 0 ? im_printf("/%s", it->rel) : im_printf("%s/%s", source, it->rel);
            if (!sp) { rc = SQLITE_NOMEM; break; }
            sqlite3_stmt *q = NULL;
            rc = sqlite3_prepare_v2(db, "INSERT INTO import_files(import_id, idx, rel, source_path, size, mtime_ns,"
                                        " format, folder, dest_name, status, damaged, scan_sha, state, dup_of)"
                                        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14)", -1, &q, NULL);
            if (rc == SQLITE_OK) {
                sqlite3_bind_text(q, 1, import_id, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(q, 2, (int64_t)i);
                sqlite3_bind_text(q, 3, it->rel, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(q, 4, sp, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(q, 5, it->size);
                sqlite3_bind_int64(q, 6, it->mtime_ns);
                sqlite3_bind_text(q, 7, im_format_name(it->fmt), -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 8, it->dest_folder, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(q, 9, it->dest_name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(q, 10, st, -1, SQLITE_STATIC);
                if (im_damaged_name(it->damaged)) sqlite3_bind_text(q, 11, im_damaged_name(it->damaged), -1, SQLITE_STATIC);
                if (it->has_sha) sqlite3_bind_blob(q, 12, it->sha, 32, SQLITE_TRANSIENT);
                sqlite3_bind_text(q, 13, state, -1, SQLITE_STATIC);
                if (it->dup_of) sqlite3_bind_int64(q, 14, it->dup_of);
                rc = sqlite3_step(q);
                rc = rc == SQLITE_DONE ? SQLITE_OK : rc;
            }
            sqlite3_finalize(q);
            free(sp);
        }
        if (rc == SQLITE_OK && !status) rc = im_q_exec(db, "COMMIT");
        if (rc != SQLITE_OK || status) im_rollback(db);
        pthread_mutex_unlock(&a->mu);
        free(now);
        if (rc != SQLITE_OK && !status) {
            im_log("import plan: catalog error %d (%s)", rc, sqlite3_errmsg(db));
            status = 500;
        }
    }
    im_items_free(items, n);
    free(excluded);
    free(source);
    free(dest);
    return status;
}

/* ---- the import job ---------------------------------------------------------------------------- */

/* im_row and im_run: im.h */

void im_rows_free(im_run *r) {
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        free(f->rel); free(f->source_path); free(f->folder); free(f->dest_name);
        free(f->state); free(f->damaged); free(f->error); free(f->message);
    }
    free(r->rows);
    r->rows = NULL;
    r->n = 0;
}

char *im_col_dup(sqlite3_stmt *st, int i) {
    const unsigned char *t = sqlite3_column_text(st, i);
    return t ? im_strdup((const char *)t) : NULL;
}

int im_fmt_by_name(const char *s) {
    for (int f = IM_FMT_RAW; f <= IM_FMT_OTHER; f++)
        if (s && strcmp(s, im_format_name(f)) == 0) return f;
    return IM_FMT_OTHER;
}

int im_load(im_run *r) {
    im_rows_free(r);
    free(r->source); free(r->dest); free(r->state);
    r->source = r->dest = r->state = NULL;
    sqlite3 *db = r->a->db;
    pthread_mutex_lock(&r->a->mu);
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT source, dest_folder, state FROM imports WHERE import_id = ?1", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, r->id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->source = im_col_dup(st, 0);
            r->dest = im_col_dup(st, 1);
            r->state = im_col_dup(st, 2);
        } else rc = SQLITE_NOTFOUND;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(db, "SELECT idx, rel, source_path, size, mtime_ns, format, folder, dest_name, damaged,"
                                    " scan_sha, sha, state, ifnull(asset_id, 0), ifnull(dup_of, 0), error, message,"
                                    " ifnull(status, '') = 'duplicate' FROM import_files WHERE import_id = ?1 ORDER BY idx",
                                -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, r->id, -1, SQLITE_STATIC);
        size_t cap = 0;
        int s;
        while ((s = sqlite3_step(st)) == SQLITE_ROW) {
            if (r->n == cap) {
                cap = cap ? cap * 2 : 64;
                im_row *nr = realloc(r->rows, cap * sizeof *nr);
                if (!nr) { rc = SQLITE_NOMEM; break; }
                r->rows = nr;
            }
            im_row *f = &r->rows[r->n++];
            memset(f, 0, sizeof *f);
            f->idx = sqlite3_column_int64(st, 0);
            f->rel = im_col_dup(st, 1);
            f->source_path = im_col_dup(st, 2);
            f->size = sqlite3_column_int64(st, 3);
            f->mtime_ns = sqlite3_column_int64(st, 4);
            f->fmt = im_fmt_by_name((const char *)sqlite3_column_text(st, 5));
            f->folder = im_col_dup(st, 6);
            f->dest_name = im_col_dup(st, 7);
            f->damaged = im_col_dup(st, 8);
            if (sqlite3_column_bytes(st, 9) == 32) { memcpy(f->scan_sha, sqlite3_column_blob(st, 9), 32); f->has_scan_sha = 1; }
            if (sqlite3_column_bytes(st, 10) == 32) { memcpy(f->sha, sqlite3_column_blob(st, 10), 32); f->has_sha = 1; }
            f->state = im_col_dup(st, 11);
            f->asset_id = sqlite3_column_int64(st, 12);
            f->dup_of = sqlite3_column_int64(st, 13);
            f->error = im_col_dup(st, 14);
            f->message = im_col_dup(st, 15);
            f->scan_dup = sqlite3_column_int(st, 16);
            if (!f->rel || !f->source_path || !f->folder || !f->dest_name || !f->state) { rc = SQLITE_NOMEM; break; }
        }
        if (rc == SQLITE_OK && s != SQLITE_DONE) rc = s;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&r->a->mu);
    return rc;
}

void im_set_state(im_row *f, const char *state) {
    char *s = im_strdup(state);
    if (s) { free(f->state); f->state = s; }
}

int im_fail_file(im_run *r, im_row *f, const char *code, const char *msg) {
    pthread_mutex_lock(&r->a->mu);
    int rc = im_q_run(r->a->db, "UPDATE import_files SET state = 'failed', error = ?1, message = ?2 WHERE import_id = ?3 AND idx = ?4",
                   "ttti", code, msg, r->id, f->idx);
    pthread_mutex_unlock(&r->a->mu);
    im_set_state(f, "failed");
    free(f->error); free(f->message);
    f->error = im_strdup(code);
    f->message = im_strdup(msg);
    im_log("import %s: %s: %s", r->id, f->rel, msg);
    wire_job_log(r->job, "warn", "%s: %s: %s", f->rel, code, msg); /* run.go failFile */
    return rc;
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* run.go publishImport: the `import` event of this run (phase copy, store or done; the hub
 * throttles it to 2/s per import and always sends store and done). `stored` is re-read for a
 * final phase or after a second. Nothing is sent outside a registered job (no job id). */
static void publish(im_run *r, const char *phase, int final) {
    long long seq = wire_job_seq(r->job);
    if (seq <= 0) return;
    int64_t now = mono_ms();
    if (final || r->stored_at == 0 || now - r->stored_at >= 1000) {
        int64_t n = 0;
        pthread_mutex_lock(&r->a->mu);
        int rc = im_q_int(r->a->db, &n, NULL, "SELECT count(*) FROM assets WHERE import_id = ?1 AND tier <> ''", "t", r->id);
        pthread_mutex_unlock(&r->a->mu);
        if (rc == SQLITE_OK) r->stored = n;
        r->stored_at = now;
    }
    char jid[32];
    snprintf(jid, sizeof jid, IM_JOB_ID_FMT, seq);
    wire_import d = {.import_id = r->id, .job_id = jid, .phase = phase, .files_done = r->done, .files_total = r->total,
                     .bytes_done = r->bytes_done, .bytes_total = r->bytes_total, .stored = r->stored,
                     .inbox_paused = 0 /* no inbox staging: copying never pauses */};
    if (wire_ev_import(&d) != 0 && errno != ECANCELED) im_log("import %s: the import event was not sent (%s)", r->id, strerror(errno));
}

static void part_name(const im_row *f, char *out, size_t cap) { snprintf(out, cap, "%lld.part", (long long)f->idx); }

/* Opens the planned source file: it must still be inside ROOT/inbox or ROOT/originals. */
static int open_source(const im_row *f) {
    const char *rel;
    int area = im_area(G.root, f->source_path, &rel);
    if (!im_clean_abs(f->source_path) || (area != IM_AREA_INBOX && area != IM_AREA_ORIGINALS) || !*rel)
        return -IM_E_DENIED;
    return im_open_in(G.root, area == IM_AREA_INBOX ? "inbox" : "originals", rel, 'f');
}

/* Writes already-rendered buffers to CACHE/previews and CACHE/thumbs (best effort). */
static void put_rendition_bufs(ok_job *job, const char *rel, const uint8_t rend[32],
                               const uint8_t *pv, size_t pn, const uint8_t *th, size_t tn) {
    if (!th || !pv) return;
    char hex[65];
    im_hex(rend, 32, hex);
    if (im_put_rendition(G.root, "previews", hex, pv, pn) != 0 || im_put_rendition(G.root, "thumbs", hex, th, tn) != 0) {
        im_log("renditions of %s could not be written", hex);
        wire_job_log(job, "warn", "%s: thumbnail not cached: the cache could not be written", rel); /* run.go describe */
    }
}

/* Writes the renditions of a stored file (best effort: a file without them is still imported). */
static void renditions(ok_job *job, const char *rel, int fd, int fmt, im_meta *m, const uint8_t rend[32], int render) {
    uint8_t *pv = NULL, *th = NULL;
    size_t pn = 0, tn = 0;
    im_describe(fd, fmt, render, m, &pv, &pn, &th, &tn);
    put_rendition_bufs(job, rel, rend, pv, pn, th, tn);
    free(pv);
    free(th);
}

/* Links the part of an inserted row to its final name in the working tier root, renaming the
 * asset when a file of that name appeared meanwhile. Returns 0, 1 (no part), or -1. The caller
 * holds a->tier_mu (not a->mu). */
static int link_part(im_run *r, im_row *f, const char *folder_path) {
    char part[32];
    part_name(f, part, sizeof part);
    int dfd = im_mkdirs_in(G.root, r->tier, folder_path);
    if (dfd < 0) return -1;
    int rc = -1;
    for (int attempt = 0; attempt < 100; attempt++) {
        if (linkat(r->tmp, part, dfd, f->dest_name, 0) == 0) { rc = 0; break; }
        if (errno == ENOENT) { rc = 1; break; }
        if (errno != EEXIST) break;
        /* Someone put a file there since the name was chosen: take the next free name. */
        pthread_mutex_lock(&r->a->mu);
        sqlite3 *db = r->a->db;
        char *orig = im_clean_name(strrchr(f->rel, '/') ? strrchr(f->rel, '/') + 1 : f->rel), *name = NULL;
        int64_t folder_id = 0;
        int s = im_q_int(db, &folder_id, NULL, "SELECT folder_id FROM assets WHERE id = ?1", "i", f->asset_id);
        if (s == SQLITE_OK && orig) s = im_q_exec(db, "BEGIN IMMEDIATE");
        if (s == SQLITE_OK) s = im_free_name(db, folder_id, dfd, f->dest_name, orig, &name);
        char *fold = name ? im_fold(name) : NULL, *wp = name ? im_printf("%s/%s", folder_path, name) : NULL;
        if (s == SQLITE_OK && (!fold || !wp)) s = SQLITE_NOMEM;
        if (s == SQLITE_OK)
            s = im_q_run(db, "UPDATE assets SET name = ?1, name_fold = ?2, want_path = ?3, stored_path = ?3 WHERE id = ?4",
                      "ttti", name, fold, wp, f->asset_id);
        if (s == SQLITE_OK)
            s = im_q_run(db, "UPDATE import_files SET dest_name = ?1 WHERE import_id = ?2 AND idx = ?3", "tti", name, r->id, f->idx);
        if (s == SQLITE_OK) s = im_q_exec(db, "COMMIT");
        if (s != SQLITE_OK) im_rollback(db);
        pthread_mutex_unlock(&r->a->mu);
        free(orig); free(fold); free(wp);
        if (s != SQLITE_OK) { free(name); break; }
        free(f->dest_name);
        f->dest_name = name;
    }
    if (rc == 0) {
        im_fsync_dir(dfd);
        unlinkat(r->tmp, part, 0);
        im_fsync_dir(r->tmp);
    }
    close(dfd);
    return rc;
}

static int mark_stored(im_run *r, im_row *f) {
    pthread_mutex_lock(&r->a->mu);
    int rc = im_q_run(r->a->db, "UPDATE import_files SET state = 'stored' WHERE import_id = ?1 AND idx = ?2", "ti", r->id, f->idx);
    pthread_mutex_unlock(&r->a->mu);
    if (rc == SQLITE_OK) im_set_state(f, "stored");
    return rc;
}

/* The asset's folder path, name and rendition key. */
static int asset_place(im_run *r, int64_t id, char **path, char **name, uint8_t rend[32]) {
    pthread_mutex_lock(&r->a->mu);
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(r->a->db, "SELECT f.path, a.name, a.sha256 FROM assets a JOIN folders f ON f.id = a.folder_id"
                                          " WHERE a.id = ?1", -1, &st, NULL);
    *path = *name = NULL;
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 2) == 32) {
            *path = im_col_dup(st, 0);
            *name = im_col_dup(st, 1);
            memcpy(rend, sqlite3_column_blob(st, 2), 32);
        } else rc = SQLITE_NOTFOUND;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&r->a->mu);
    if (rc == SQLITE_OK && (!*path || !*name)) rc = SQLITE_NOMEM;
    return rc;
}

/* Finishes an inserted row after a restart (see the top of the file). The final file is hashed
 * without a->tier_mu; the link of the part and the roll back of the row are made under it. */
static int recover_row(im_run *r, im_row *f) {
    char *path = NULL, *name = NULL;
    uint8_t rend[32];
    int rc = asset_place(r, f->asset_id, &path, &name, rend);
    int ok = 0;
    if (rc == SQLITE_OK) {
        free(f->dest_name);
        f->dest_name = im_strdup(name);
        char *rel = im_printf("%s/%s", path, name);
        int fd = rel ? im_open_in(G.root, r->tier, rel, 'f') : -1;
        free(rel);
        uint8_t sha[32];
        int64_t n;
        if (fd >= 0 && im_hash_fd(fd, sha, &n, NULL) == 0 && f->has_sha && memcmp(sha, f->sha, 32) == 0) ok = 1;
        if (!ok) {
            pthread_mutex_lock(&r->a->tier_mu);
            int l = f->dest_name ? link_part(r, f, path) : -1;
            pthread_mutex_unlock(&r->a->tier_mu);
            if (l == 0) {
                if (fd >= 0) close(fd);
                char *rel2 = im_printf("%s/%s", path, f->dest_name);
                fd = rel2 ? im_open_in(G.root, r->tier, rel2, 'f') : -1;
                free(rel2);
                ok = fd >= 0;
            }
        }
        if (ok) {
            im_meta m;
            renditions(r->job, f->rel, fd, f->fmt, &m, rend, 1);
        }
        if (fd >= 0) close(fd);
    }
    free(path);
    free(name);
    if (ok) {
        char part[32];
        part_name(f, part, sizeof part);
        unlinkat(r->tmp, part, 0);
        return mark_stored(r, f);
    }
    /* Neither the file nor its part: roll the row back and copy it again. */
    pthread_mutex_lock(&r->a->tier_mu);
    pthread_mutex_lock(&r->a->mu);
    sqlite3 *db = r->a->db;
    int s = im_q_exec(db, "BEGIN IMMEDIATE");
    if (s == SQLITE_OK) s = im_q_run(db, "DELETE FROM assets WHERE id = ?1 AND import_id = ?2", "it", f->asset_id, r->id);
    if (s == SQLITE_OK)
        s = im_q_run(db, "UPDATE import_files SET state = 'pending', asset_id = NULL, sha = NULL WHERE import_id = ?1 AND idx = ?2",
                  "ti", r->id, f->idx);
    if (s == SQLITE_OK) s = im_q_exec(db, "COMMIT");
    if (s != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&r->a->mu);
    pthread_mutex_unlock(&r->a->tier_mu);
    if (s == SQLITE_OK) {
        im_log("import %s: %s: rolled back after an interruption; copying it again", r->id, f->rel);
        im_set_state(f, "pending");
        f->asset_id = 0;
        f->has_sha = 0;
    }
    return s;
}

/* Prepared state of one pending row (Phase A: copy, hash, single decode+render). */
enum { RS_PENDING = 0, RS_PREPPING, RS_PREPPED, RS_PREP_ERR, RS_PREP_CANCEL, RS_LINKED, RS_STORING, RS_DONE };

typedef struct run_slot {
    size_t row;
    int state;
    uint8_t sha[32];
    uint8_t rend[32];
    im_meta m;
    uint8_t *pv, *th;
    size_t pn, tn;
    const char *err_code;
    const char *err_msg;
    int64_t bytes;
} run_slot;

static void slot_free_bufs(run_slot *s) {
    free(s->pv);
    free(s->th);
    s->pv = s->th = NULL;
    s->pn = s->tn = 0;
}

/* Phase A: copy source to tmp/<idx>.part while hashing, then single decode+render.
 * Returns RS_PREPPED, RS_PREP_ERR (err_code/err_msg set), or RS_PREP_CANCEL. */
static int prep_row(im_run *r, const im_row *f, run_slot *s) {
    s->err_code = s->err_msg = NULL;
    s->bytes = 0;
    int src = open_source(f);
    if (src < 0) {
        s->err_code = src == -IM_E_NOTFOUND ? "source_missing" : "read_error";
        s->err_msg = src == -IM_E_NOTFOUND ? "the source file is gone" : "the source file cannot be read";
        return RS_PREP_ERR;
    }
    struct stat st;
    if (fstat(src, &st) != 0 || st.st_size != f->size || im_mtime_ns(&st) != f->mtime_ns) {
        close(src);
        s->err_code = "source_changed";
        s->err_msg = "the file changed since the scan";
        return RS_PREP_ERR;
    }
    int64_t free_b = im_free_bytes(G.root);
    if (free_b >= 0 && free_b - f->size < IM_MIN_FREE) {
        close(src);
        s->err_code = "no_space";
        s->err_msg = "not enough free space for this file";
        return RS_PREP_ERR;
    }
    char part[32];
    part_name(f, part, sizeof part);
    unlinkat(r->tmp, part, 0);
    int64_t copied = 0;
    int c = im_copy_hash(src, r->tmp, part, f->size, s->sha, &copied, r->job);
    close(src);
    s->bytes = copied < f->size ? copied : f->size;
    if (c != 0) {
        if (ok_job_cancelled(r->job)) return RS_PREP_CANCEL;
        s->err_code = c == -IM_E_SPACE ? "no_space" : "read_error";
        s->err_msg = "the file could not be copied";
        return RS_PREP_ERR;
    }
    if (copied != f->size || (f->has_scan_sha && memcmp(s->sha, f->scan_sha, 32) != 0)) {
        unlinkat(r->tmp, part, 0);
        s->err_code = "source_changed";
        s->err_msg = "the file changed since the scan";
        return RS_PREP_ERR;
    }
    im_fsync_dir(r->tmp);
    im_kill_point("copied", f->idx);
    int pfd = openat(r->tmp, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    memset(&s->m, 0, sizeof s->m);
    s->m.orientation = 1;
    if (pfd >= 0) {
        im_describe(pfd, f->fmt, 1, &s->m, &s->pv, &s->pn, &s->th, &s->tn);
        close(pfd);
    }
    return RS_PREPPED;
}

/* Ordered commit + hard-link of a prepped row. Returns SQLITE_OK (with *linked = 1 when Phase B
 * should write renditions & mark_stored, or *linked = 0 when dup/failed), or an SQLite error. */
static int commit_and_link(im_run *r, im_row *f, run_slot *s, int *linked) {
    *linked = 0;
    char part[32];
    part_name(f, part, sizeof part);
    int truncated = (f->damaged && strcmp(f->damaged, "truncated") == 0) || s->m.truncated;
    newasset na = {.sha = s->sha, .size = f->size, .fmt = f->fmt, .damaged = truncated, .source_path = f->source_path,
                   .import_id = r->id, .tier = "working", .m = &s->m};
    memcpy(na.rend, s->sha, 32);

    /* a->tier_mu from the transaction that inserts the asset to the link of its file: nobody
     * judges (verify) or moves (storage) the pair in between. */
    pthread_mutex_lock(&r->a->tier_mu);
    pthread_mutex_lock(&r->a->mu);
    sqlite3 *db = r->a->db;
    int64_t dup = 0, folder_id = 0, asset_id = 0;
    int trash_only = 0, dfd = -1;
    char *fpath = NULL, *name = NULL, *orig = NULL, *wp = NULL;
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK) rc = im_match_sha(db, s->sha, &dup, &trash_only);
    if (rc == SQLITE_OK && dup) {
        rc = im_q_run(db, "UPDATE import_files SET state = 'duplicate', dup_of = ?1, sha = ?2 WHERE import_id = ?3 AND idx = ?4",
                   "ibti", dup, s->sha, r->id, f->idx);
    } else if (rc == SQLITE_OK) {
        if (trash_only) {
            if (im_derived_sha(s->sha, na.rend) == 0) na.derived = 1;
            else rc = SQLITE_ERROR;
        }
        if (rc == SQLITE_OK) rc = im_ensure_folder(db, f->folder, &folder_id, &fpath);
        if (rc == SQLITE_OK) {
            int d = im_open_in(G.root, r->tier, fpath, 'd');
            dfd = d >= 0 ? d : -1;
            const char *slash = strrchr(f->rel, '/');
            orig = im_clean_name(slash ? slash + 1 : f->rel);
            rc = orig ? im_free_name(db, folder_id, dfd, f->dest_name, orig, &name) : SQLITE_NOMEM;
        }
        if (rc == SQLITE_OK) rc = (wp = im_printf("%s/%s", fpath, name)) ? SQLITE_OK : SQLITE_NOMEM;
        if (rc == SQLITE_OK) rc = insert_asset(db, &na, folder_id, name, wp, wp, &asset_id);
        if (rc == SQLITE_OK) {
            const char *code = s->m.problem[0] ? s->m.problem : NULL;
            rc = im_q_run(db, "UPDATE import_files SET state = 'inserted', asset_id = ?1, dest_name = ?2, sha = ?3, damaged = ?4,"
                           " error = ?5, message = ?6 WHERE import_id = ?7 AND idx = ?8", "itbttt" "ti",
                       asset_id, name, s->sha, truncated ? "truncated" : (f->damaged ? f->damaged : NULL), code,
                       code ? "the first decode reported a problem" : NULL, r->id, f->idx);
        }
    }
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&r->a->mu);
    if (dfd >= 0) close(dfd);
    free(orig);
    free(wp);
    if (rc != SQLITE_OK || dup) pthread_mutex_unlock(&r->a->tier_mu);
    if (rc != SQLITE_OK) {
        unlinkat(r->tmp, part, 0);
        slot_free_bufs(s);
        free(fpath);
        free(name);
        im_log("import %s: %s: catalog error %d", r->id, f->rel, rc);
        return im_fail_file(r, f, "internal_error", "the catalog refused the file");
    }
    if (dup) {
        unlinkat(r->tmp, part, 0);
        slot_free_bufs(s);
        im_set_state(f, "duplicate");
        f->dup_of = dup;
        memcpy(f->sha, s->sha, 32);
        f->has_sha = 1;
        return SQLITE_OK;
    }
    if (s->m.problem[0] && strcmp(s->m.problem, "no_preview") != 0) /* run.go describe */
        wire_job_log(r->job, "warn", "%s: imported without metadata or preview: the first decode reported %s", f->rel, s->m.problem);
    im_set_state(f, "inserted");
    f->asset_id = asset_id;
    memcpy(f->sha, s->sha, 32);
    f->has_sha = 1;
    free(f->dest_name);
    f->dest_name = name;
    if (truncated) { free(f->damaged); f->damaged = im_strdup("truncated"); }
    im_kill_point("inserted", f->idx);
    int lrc = link_part(r, f, fpath);
    pthread_mutex_unlock(&r->a->tier_mu);
    free(fpath);
    if (lrc != 0) {
        slot_free_bufs(s);
        return recover_row(r, f) == SQLITE_OK && strcmp(f->state, "pending") == 0
                   ? im_fail_file(r, f, "write_error", "the file could not be stored")
                   : SQLITE_OK;
    }
    im_kill_point("linked", f->idx);
    memcpy(s->rend, na.rend, 32);
    *linked = 1;
    return SQLITE_OK;
}

/* Copies, catalogues and stores one pending row (serial path). */
static int process(im_run *r, im_row *f) {
    run_slot s;
    memset(&s, 0, sizeof s);
    int st = prep_row(r, f, &s);
    r->bytes_done += s.bytes;
    if (st == RS_PREP_CANCEL) return SQLITE_OK;
    if (st == RS_PREP_ERR) return im_fail_file(r, f, s.err_code, s.err_msg);
    int linked = 0;
    int rc = commit_and_link(r, f, &s, &linked);
    if (rc != SQLITE_OK || !linked) return rc;
    put_rendition_bufs(r->job, f->rel, s.rend, s.pv, s.pn, s.th, s.tn);
    slot_free_bufs(&s);
    return mark_stored(r, f);
}

typedef struct run_pipe {
    im_run *r;
    run_slot *slots;
    size_t nw;
    size_t window;
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_main;
    size_t next_prep;
    size_t next_commit;
    size_t store_scan;
    int pending_store;
    int stop_prep;
    int all_committed;
    int fatal;
    int active;
    int peak;
} run_pipe;

static void *native_import_worker(void *arg) {
    run_pipe *p = arg;
    im_run *r = p->r;
    for (;;) {
        int mode = 0; /* 1 = Phase A (prep), 2 = Phase B (store renditions + mark_stored) */
        size_t pick = p->nw;
        pthread_mutex_lock(&p->mu);
        for (;;) {
            /* Priority: Phase B drains linked rows, frees memory, and always finishes on cancel. */
            while (p->store_scan < p->nw && p->slots[p->store_scan].state == RS_DONE)
                p->store_scan++;
            for (size_t i = p->store_scan; i < p->nw && i < p->next_commit; i++) {
                if (p->slots[i].state == RS_LINKED) {
                    pick = i;
                    mode = 2;
                    break;
                }
            }
            if (mode) break;
            if (!p->stop_prep && !p->fatal && !ok_job_cancelled(r->job) &&
                p->next_prep < p->nw && p->next_prep < p->next_commit + p->window) {
                pick = p->next_prep++;
                mode = 1;
                break;
            }
            if (p->all_committed && p->pending_store == 0) break;
            pthread_cond_wait(&p->cv_work, &p->mu);
        }
        if (!mode) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        p->slots[pick].state = mode == 1 ? RS_PREPPING : RS_STORING;
        size_t row = p->slots[pick].row;
        p->active++;
        if (p->active > p->peak) p->peak = p->active;
        pthread_mutex_unlock(&p->mu);

        if (mode == 1) {
            int st = prep_row(r, &r->rows[row], &p->slots[pick]);
            pthread_mutex_lock(&p->mu);
            p->active--;
            p->slots[pick].state = st;
            pthread_cond_signal(&p->cv_main);
            pthread_mutex_unlock(&p->mu);
        } else {
            run_slot *s = &p->slots[pick];
            im_row *f = &r->rows[row];
            put_rendition_bufs(r->job, f->rel, s->rend, s->pv, s->pn, s->th, s->tn);
            slot_free_bufs(s);
            int rc = mark_stored(r, f);
            pthread_mutex_lock(&p->mu);
            p->active--;
            s->state = RS_DONE;
            p->pending_store--;
            if (rc != SQLITE_OK) {
                p->fatal = 1;
                p->stop_prep = 1;
            }
            pthread_cond_signal(&p->cv_main);
            if (p->all_committed && p->pending_store == 0) pthread_cond_broadcast(&p->cv_work);
            pthread_mutex_unlock(&p->mu);
        }
    }
    return NULL;
}

/* run.go stack: RAW+JPEG pairs of this import (same folder, same final base name) become one
 * stack, RAW on top, unless one of them is stacked already. */
int im_stack(im_run *r) {
    pthread_mutex_lock(&r->a->mu);
    sqlite3 *db = r->a->db;
    sqlite3_stmt *st = NULL;
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(db, "SELECT id, folder_id, name, kind, stack_id IS NOT NULL, ifnull(import_id, '') = ?1 FROM assets"
                                    " WHERE trashed_at IS NULL AND copy_of IS NULL AND kind IN ('raw', 'jpeg') AND folder_id IN"
                                    " (SELECT DISTINCT folder_id FROM assets WHERE import_id = ?1) ORDER BY folder_id, name", -1, &st, NULL);
    typedef struct mem { int64_t id, folder; char *key; int raw, stacked, mine; } mem;
    mem *v = NULL;
    size_t n = 0, cap = 0;
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, r->id, -1, SQLITE_STATIC);
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                mem *nv = realloc(v, cap * sizeof *nv);
                if (!nv) { rc = SQLITE_NOMEM; break; }
                v = nv;
            }
            const char *name = (const char *)sqlite3_column_text(st, 2);
            size_t e = im_ext_pos(name);
            if (e == 0) e = strlen(name);
            char *base = strndup(name, e);
            v[n].key = base ? im_fold(base) : NULL;
            free(base);
            v[n].id = sqlite3_column_int64(st, 0);
            v[n].folder = sqlite3_column_int64(st, 1);
            v[n].raw = strcmp((const char *)sqlite3_column_text(st, 3), "raw") == 0;
            v[n].stacked = sqlite3_column_int(st, 4);
            v[n].mine = sqlite3_column_int(st, 5);
            if (!v[n].key) { rc = SQLITE_NOMEM; break; }
            n++;
        }
    }
    sqlite3_finalize(st);
    /* Groups in order of first appearance. */
    for (size_t i = 0; rc == SQLITE_OK && i < n; i++) {
        int first = 1;
        for (size_t j = 0; j < i; j++)
            if (v[j].folder == v[i].folder && strcmp(v[j].key, v[i].key) == 0) { first = 0; break; }
        if (!first) continue;
        mem *raw = NULL, *jpg = NULL;
        for (size_t j = i; j < n; j++) {
            if (v[j].folder != v[i].folder || strcmp(v[j].key, v[i].key) != 0 || v[j].stacked) continue;
            if (v[j].raw && !raw) raw = &v[j];
            if (!v[j].raw && !jpg) jpg = &v[j];
        }
        if (raw && jpg && (raw->mine || jpg->mine))
            rc = im_q_run(db, "UPDATE assets SET stack_id = ?1, stack_top = (id = ?1) WHERE id IN (?1, ?2)", "ii", raw->id, jpg->id);
    }
    for (size_t i = 0; i < n; i++) free(v[i].key);
    free(v);
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&r->a->mu);
    return rc;
}

static int finish(im_run *r, int cancelled) {
    pthread_mutex_lock(&r->a->mu);
    sqlite3 *db = r->a->db;
    char *now = im_now_text();
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK && cancelled)
        rc = im_q_run(db, "UPDATE import_files SET state = 'cancelled' WHERE import_id = ?1 AND state IN ('pending', 'copied')", "t", r->id);
    if (rc == SQLITE_OK)
        rc = im_q_run(db, "UPDATE import_files SET dup_of = (SELECT id FROM assets WHERE copy_of IS NULL AND trashed_at IS NULL"
                       " AND ((file_sha256 IS NULL AND sha256 = import_files.sha) OR file_sha256 = import_files.sha) ORDER BY id LIMIT 1)"
                       " WHERE import_id = ?1 AND state = 'duplicate' AND dup_of IS NULL AND sha IS NOT NULL", "t", r->id);
    if (rc == SQLITE_OK)
        rc = im_q_run(db, "UPDATE imports SET state = ?1, finished_at = ?2 WHERE import_id = ?3", "ttt",
                   cancelled ? "cancelled" : "done", now, r->id);
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&r->a->mu);
    free(now);
    return rc;
}

/* plan.go Result, as JSON. */
char *im_result_json(im_run *r) {
    int64_t folder_id = 0;
    int found = 0;
    if (r->dest && *r->dest) {
        char *fold = im_fold(r->dest);
        pthread_mutex_lock(&r->a->mu);
        if (fold) im_q_int(r->a->db, &folder_id, &found, "SELECT id FROM folders WHERE path_fold = ?1", "t", fold);
        pthread_mutex_unlock(&r->a->mu);
        free(fold);
    }
    long imported = 0, dups = 0, excl = 0;
    im_jb dmg = {0}, col = {0}, fl = {0};
    for (size_t i = 0; i < r->n; i++) {
        im_row *f = &r->rows[i];
        int imp = strcmp(f->state, "inserted") == 0 || strcmp(f->state, "stored") == 0;
        if (imp) imported++;
        else if (strcmp(f->state, "duplicate") == 0) dups++;
        else if (strcmp(f->state, "excluded") == 0 || strcmp(f->state, "cancelled") == 0) excl++;
        else if (strcmp(f->state, "failed") == 0) {
            im_jb_raw(&fl, fl.n ? ",{\"rel\":" : "{\"rel\":");
            im_jb_str(&fl, f->rel);
            im_jb_raw(&fl, ",\"error\":");
            im_jb_str(&fl, f->error ? f->error : "");
            im_jb_raw(&fl, ",\"message\":");
            im_jb_str(&fl, f->message ? f->message : "");
            im_jb_raw(&fl, "}");
        }
        int empty = f->damaged && strcmp(f->damaged, "empty") == 0;
        int trunc = f->damaged && strcmp(f->damaged, "truncated") == 0;
        if (empty || (trunc && imp)) {
            im_jb_raw(&dmg, dmg.n ? ",{\"rel\":" : "{\"rel\":");
            im_jb_str(&dmg, f->rel);
            im_jb_fmt(&dmg, ",\"damaged\":\"%s\",\"asset_id\":", f->damaged);
            if (imp) im_jb_fmt(&dmg, "%lld}", (long long)f->asset_id);
            else im_jb_raw(&dmg, "null}");
        }
        if (imp) {
            const char *slash = strrchr(f->rel, '/');
            char *orig = im_clean_name(slash ? slash + 1 : f->rel);
            char *a = orig ? im_fold(orig) : NULL, *b = im_fold(f->dest_name);
            if (a && b && strcmp(a, b) != 0) {
                im_jb_raw(&col, col.n ? ",{\"rel\":" : "{\"rel\":");
                im_jb_str(&col, f->rel);
                im_jb_raw(&col, ",\"dest_name\":");
                im_jb_str(&col, f->dest_name);
                im_jb_fmt(&col, ",\"asset_id\":%lld}", (long long)f->asset_id);
            }
            free(orig); free(a); free(b);
        }
    }
    im_jb b = {0};
    im_jb_raw(&b, "{\"import_id\":");
    im_jb_str(&b, r->id);
    if (found) im_jb_fmt(&b, ",\"dest_folder_id\":%lld", (long long)folder_id);
    else im_jb_raw(&b, ",\"dest_folder_id\":null");
    im_jb_fmt(&b, ",\"imported\":%ld,\"duplicates\":%ld,\"excluded\":%ld,\"damaged\":[", imported, dups, excl);
    if (dmg.n) im_jb_rawn(&b, dmg.p, dmg.n);
    im_jb_raw(&b, "],\"collisions\":[");
    if (col.n) im_jb_rawn(&b, col.p, col.n);
    im_jb_raw(&b, "],\"failed\":[");
    if (fl.n) im_jb_rawn(&b, fl.p, fl.n);
    im_jb_raw(&b, "]}");
    im_jb_free(&dmg);
    im_jb_free(&col);
    im_jb_free(&fl);
    const char *s = im_jb_cstr(&b);
    char *out = s ? im_strdup(s) : NULL;
    im_jb_free(&b);
    return out;
}

/* Removes the parts no inserted row needs. */
static void clean_parts(im_run *r) {
    int d = dup(r->tmp);
    DIR *dir = d >= 0 ? fdopendir(d) : NULL;
    if (!dir) { if (d >= 0) close(d); return; }
    struct dirent *e;
    while ((e = readdir(dir))) {
        char *end;
        long long idx = strtoll(e->d_name, &end, 10);
        if (e->d_name[0] == '.') continue;
        int keep = 0;
        if (end != e->d_name && strcmp(end, ".part") == 0)
            for (size_t i = 0; i < r->n; i++)
                if (r->rows[i].idx == idx && strcmp(r->rows[i].state, "inserted") == 0) keep = 1;
        if (!keep) unlinkat(r->tmp, e->d_name, 0);
    }
    closedir(dir);
}

/* The job's result (plan.go Result). With logged (the end of run.go Run) also Go's log line:
 * "cancelled" for an import the user cancelled, else "done". Progress is r->done of r->total. */
void im_report(im_run *r, int logged, int cancelled) {
    char *res = im_result_json(r);
    long imported = 0, dups = 0, excl = 0, failed = 0, damaged = 0;
    for (size_t i = 0; i < r->n; i++) {
        const im_row *f = &r->rows[i];
        const char *st = f->state;
        int imp = !strcmp(st, "inserted") || !strcmp(st, "stored");
        if (imp) imported++;
        else if (!strcmp(st, "duplicate")) dups++;
        else if (!strcmp(st, "excluded") || !strcmp(st, "cancelled")) excl++;
        else if (!strcmp(st, "failed")) failed++;
        if (f->damaged && (!strcmp(f->damaged, "empty") || (imp && !strcmp(f->damaged, "truncated")))) damaged++;
    }
    if (logged && cancelled) wire_job_log(r->job, "info", "import %s cancelled: %ld imported", r->id, imported);
    else if (logged)
        wire_job_log(r->job, "info", "import %s done: %ld imported, %ld duplicates, %ld damaged, %ld failed", r->id, imported,
                     dups, damaged, failed);
    char counts[200];
    snprintf(counts, sizeof counts, "{\"import_id\":\"%s\",\"imported\":%ld,\"duplicates\":%ld,\"excluded\":%ld,"
             "\"failed_count\":%ld,\"truncated\":true}", r->id, imported, dups, excl, failed);
    im_job_result(r->job, r->done, r->total, res, counts);
    free(res);
}

/* run.go run: what this run has to do (after recovery: rows rolled back are pending again). */
static void count_work(im_run *r) {
    r->done = r->total = 0;
    r->bytes_done = r->bytes_total = 0;
    for (size_t i = 0; i < r->n; i++) {
        const im_row *f = &r->rows[i];
        if (!strcmp(f->state, "pending")) {
            r->total++;
            r->bytes_total += f->size;
        } else if (!strcmp(f->state, "inserted")) {
            r->total++;
        } else if (!strcmp(f->state, "stored") || !strcmp(f->state, "failed") ||
                   (!strcmp(f->state, "duplicate") && !f->scan_dup)) {
            r->total++;
            r->done++;
        }
    }
}

/* The base name of a rel path (path.Base). */
static const char *base_name(const char *rel) {
    const char *slash = strrchr(rel, '/');
    return slash ? slash + 1 : rel;
}

void im_import_arg_free(void *arg) {
    im_jobarg *ja = arg;
    im_job_done_import(ja->gen, 0);
    free(ja);
}

void im_inplace_arg_free(void *arg) {
    im_jobarg *ja = arg;
    im_job_done_inplace(ja->gen);
    free(ja);
}

int im_import_job(ok_job *job, void *arg) {
    const im_jobarg *ja = arg;
    const char *id = ja->text;
    im_run r = {.a = G.a, .job = job, .id = id, .tmp = -1};
    if (ja->resumed) wire_job_log(job, "info", "import %s: resuming after a restart", id); /* importapi importJob */
    int rc = im_load(&r), cancelled = 0, failed = 0, resume_next = 1;
    if (rc != SQLITE_OK) {
        im_log("import %s: cannot load the plan (%d)", id, rc);
        wire_job_fail(job, "internal_error", "import %s: cannot load the plan (%s)", id, sqlite3_errstr(rc));
        failed = 1;
        goto out;
    }
    if (strcmp(r.state, "running") != 0) { /* finished already: report it (Go: Result, no progress) */
        im_report(&r, 0, 0);
        goto out;
    }
    /* The files land in the working tier root; without it nothing is copied and the import stays
     * running, so the next start (or a later resume) continues it. */
    int tr = im_tier_dir(r.a, "working", r.tier, sizeof r.tier);
    if (tr != IM_TIER_ONLINE) {
        const char *why = tr == IM_TIER_UNSET ? "not set" : tr == IM_TIER_INVALID ? "not below ROOT/originals" : "offline";
        im_log("import %s: the working root is %s; the import resumes with the next start", id, why);
        wire_job_fail(job, "root_offline", "the working root is %s; the import resumes with the next start", why);
        ok_job_progress(job, 0, (unsigned)r.n, "the working root is offline; the import resumes with the next start");
        failed = 1;
        goto out;
    }
    snprintf(r.tmpname, sizeof r.tmpname, "import-%s", id);
    r.tmp = im_mkdirs_in(G.root, "temp", r.tmpname);
    if (r.tmp < 0) {
        im_log("import %s: cannot create its temp directory", id);
        wire_job_fail(job, "internal_error", "import %s: cannot create its temp directory", id);
        failed = 1;
        goto out;
    }
    wire_job_unit(job, "files"); /* run.go Run: p.SetUnit("files") once the inbox is prepared */
    clean_parts(&r);
    for (size_t i = 0; i < r.n; i++) {
        im_row *f = &r.rows[i];
        if (strcmp(f->state, "copied") == 0) im_set_state(f, "pending");
        if (strcmp(f->state, "inserted") == 0 && recover_row(&r, f) != SQLITE_OK) failed = 1;
    }
    count_work(&r);
    ok_job_progress(job, r.done, r.total, "");
    publish(&r, "copy", 0);
    size_t nw = 0;
    for (size_t i = 0; i < r.n && !failed; i++)
        if (strcmp(r.rows[i].state, "pending") == 0) nw++;
    int workers = im_worker_count(nw, 8, 0);
#ifdef APP_TEST_HOOKS
    /* Preserve strict sequential copied:IDX crash-hook order in native-layout crash tests. */
    const char *kh = getenv("OKPHOTOS_IMPORT_KILL_AT");
    if (kh && *kh) workers = 1;
#endif
    run_slot *slots = (!failed && nw > 1 && workers > 1) ? calloc(nw, sizeof *slots) : NULL;
    if (!slots) workers = 1;
    if (slots) {
        size_t pos = 0;
        for (size_t i = 0; i < r.n; i++)
            if (strcmp(r.rows[i].state, "pending") == 0) { slots[pos].row = i; slots[pos++].state = RS_PENDING; }
        run_pipe p;
        memset(&p, 0, sizeof p);
        p.r = &r;
        p.slots = slots;
        p.nw = nw;
        p.window = (size_t)workers * 2 + 2;
        pthread_mutex_init(&p.mu, NULL);
        pthread_cond_init(&p.cv_work, NULL);
        pthread_cond_init(&p.cv_main, NULL);
        pthread_t th[8];
        int spawned = 0;
        for (int t = 0; t < workers && t < 8; t++) {
            if (pthread_create(&th[spawned], NULL, native_import_worker, &p) == 0) spawned++;
        }
        if (spawned == 0) {
            pthread_cond_destroy(&p.cv_main);
            pthread_cond_destroy(&p.cv_work);
            pthread_mutex_destroy(&p.mu);
            free(slots);
            slots = NULL;
            workers = 1;
        } else {
            for (size_t k = 0; k < nw && !failed; k++) {
                int st = RS_PENDING;
                pthread_mutex_lock(&p.mu);
                for (;;) {
                    st = p.slots[k].state;
                    if (p.fatal) { failed = 1; break; }
                    if (ok_job_cancelled(job)) { cancelled = 1; p.stop_prep = 1; break; }
                    if (st == RS_PREPPED || st == RS_PREP_ERR || st == RS_PREP_CANCEL) break;
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 25 * 1000000L;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                    pthread_cond_timedwait(&p.cv_main, &p.mu, &ts);
                }
                pthread_mutex_unlock(&p.mu);
                if (failed || cancelled) break;
                im_row *f = &r.rows[p.slots[k].row];
                r.bytes_done += p.slots[k].bytes;
                if (st == RS_PREP_CANCEL) {
                    if (ok_job_cancelled(job)) { cancelled = 1; break; }
                    continue;
                }
                if (st == RS_PREP_ERR) {
                    if (im_fail_file(&r, f, p.slots[k].err_code, p.slots[k].err_msg) != SQLITE_OK) { failed = 1; break; }
                    pthread_mutex_lock(&p.mu);
                    p.slots[k].state = RS_DONE;
                    p.next_commit = k + 1;
                    pthread_cond_broadcast(&p.cv_work);
                    pthread_mutex_unlock(&p.mu);
                    r.done++;
                    ok_job_progress(job, r.done, r.total, base_name(f->rel));
                    publish(&r, "copy", 0);
                    continue;
                }
                int linked = 0;
                if (commit_and_link(&r, f, &p.slots[k], &linked) != SQLITE_OK) { failed = 1; break; }
                pthread_mutex_lock(&p.mu);
                if (linked) {
                    p.slots[k].state = RS_LINKED;
                    p.pending_store++;
                } else {
                    p.slots[k].state = RS_DONE;
                }
                p.next_commit = k + 1;
                pthread_cond_broadcast(&p.cv_work);
                pthread_mutex_unlock(&p.mu);
                r.done++;
                ok_job_progress(job, r.done, r.total, base_name(f->rel));
                publish(&r, "copy", 0);
            }
            pthread_mutex_lock(&p.mu);
            p.stop_prep = 1;
            p.all_committed = 1;
            pthread_cond_broadcast(&p.cv_work);
            pthread_mutex_unlock(&p.mu);
            for (int t = 0; t < spawned; t++) pthread_join(th[t], NULL);
            if (p.fatal) failed = 1;
            /* Clean up any lookahead parts that were prepped after cancel/failure. */
            for (size_t k = 0; k < nw; k++) {
                if (p.slots[k].state == RS_PREPPED) {
                    char part[32];
                    part_name(&r.rows[p.slots[k].row], part, sizeof part);
                    unlinkat(r.tmp, part, 0);
                }
                slot_free_bufs(&p.slots[k]);
            }
            im_test_stat_peak("native_import", p.peak, spawned);
            pthread_cond_destroy(&p.cv_main);
            pthread_cond_destroy(&p.cv_work);
            pthread_mutex_destroy(&p.mu);
            free(slots);
        }
    }
    if (workers <= 1) {
        for (size_t i = 0; i < r.n && !failed; i++) {
            im_row *f = &r.rows[i];
            if (strcmp(f->state, "pending") != 0) continue;
            if (ok_job_cancelled(job)) { cancelled = 1; break; }
            if (process(&r, f) != SQLITE_OK) failed = 1;
            if (strcmp(f->state, "pending") == 0) {
                if (ok_job_cancelled(job)) { cancelled = 1; break; }
                continue;
            }
            r.done++;
            ok_job_progress(job, r.done, r.total, base_name(f->rel));
            publish(&r, "copy", 0);
        }
    }
    if (ok_job_cancelled(job)) cancelled = 1;
    if (cancelled && !failed && app_stopping()) {
        /* The daemon stops (it cancels every job): not the user's cancel. The import stays
         * running with its pending rows and resumes with the next start, as after a crash. */
        publish(&r, "copy", 1);
        ok_job_progress(job, r.done, r.total, "the daemon stopped; the import resumes with the next start");
        im_log("import %s: interrupted by the stop; it resumes with the next start", id);
        resume_next = 0;
        goto out;
    }
    if (cancelled && !failed)
        wire_job_log(job, "info", "import %s cancelled: files not copied yet are left out; files already in the inbox are finished",
                     id);
    if (!failed) {
        publish(&r, "store", 1);
        if (im_stack(&r) != SQLITE_OK) {
            im_log("import %s: stacking failed", id);
            wire_job_log(job, "warn", "import %s: RAW+JPEG pairs could not be stacked", id);
        }
        if (finish(&r, cancelled) != SQLITE_OK) failed = 1;
    }
    if (!failed) {
        rc = im_load(&r); /* the rows as finished (the counts stay) */
        if (rc == SQLITE_OK) {
            publish(&r, "done", 1);
            im_report(&r, 1, cancelled);
        } else {
            im_log("import %s: cannot read its result (%d)", id, rc);
        }
        int t = im_open_in(G.root, "temp", "", 'd');
        if (t >= 0) {
            unlinkat(t, r.tmpname, AT_REMOVEDIR); /* only when empty */
            close(t);
        }
    } else {
        publish(&r, "copy", 1);
        wire_job_fail(job, "internal_error", "import %s stopped on a catalog error; it resumes with the next start", id);
        ok_job_progress(job, r.done, r.total, "the import stopped on a catalog error; it resumes with the next start");
    }
out:
    if (r.tmp >= 0) close(r.tmp);
    im_rows_free(&r);
    free(r.source); free(r.dest); free(r.state);
    im_job_done_import(ja->gen, resume_next);
    return failed ? -1 : cancelled ? 1 : 0;
}

/* ---- add in place ---------------------------------------------------------------------------------- */

typedef struct ipfile { char *rel; } ipfile;

typedef struct ipwalk {
    ipfile *v;
    size_t n, cap;
    ok_job *job;
} ipwalk;

static int is_sidecar(const char *name) {
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".okp") == 0;
}

static int ip_walk(ipwalk *w, int dfd, const char *rel) {
    DIR *dir = fdopendir(dfd);
    if (!dir) { close(dfd); return -1; }
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(dir))) {
        if (ok_job_cancelled(w->job)) { rc = -2; break; }
        const char *name = e->d_name;
        if (name[0] == '.') continue; /* also . and .. */
        struct stat st;
        if (fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        char *r = *rel ? im_printf("%s/%s", rel, name) : im_strdup(name);
        if (!r) { rc = -1; break; }
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd(dir), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) rc = ip_walk(w, sub, r);
            free(r);
            continue;
        }
        if (!S_ISREG(st.st_mode) || is_sidecar(name)) { free(r); continue; }
        if (w->n == w->cap) {
            size_t cap = w->cap ? w->cap * 2 : 64;
            ipfile *nv = realloc(w->v, cap * sizeof *nv);
            if (!nv) { free(r); rc = -1; break; }
            w->v = nv;
            w->cap = cap;
        }
        w->v[w->n++].rel = r;
    }
    closedir(dir);
    return rc;
}

static int by_iprel(const void *a, const void *b) { return strcmp(((const ipfile *)a)->rel, ((const ipfile *)b)->rel); }

/* A file of the failed list; logged as Go's AddInPlace does (not a name conflict). */
static void ip_fail(ok_job *job, im_jb *fl, const char *rel, const char *tier, const char *code, const char *msg) {
    if (strcmp(code, "dest_exists") != 0) wire_job_log(job, "warn", "%s:%s: %s", tier, rel, msg);
    im_jb_raw(fl, fl->n ? ",{\"rel\":" : "{\"rel\":");
    im_jb_str(fl, rel);
    im_jb_raw(fl, ",\"root\":");
    im_jb_str(fl, tier);
    im_jb_raw(fl, ",\"error\":");
    im_jb_str(fl, code);
    im_jb_raw(fl, ",\"message\":");
    im_jb_str(fl, msg);
    im_jb_raw(fl, "}");
}

static int same_file(const struct stat *x, const struct stat *y) {
    return x->st_dev == y->st_dev && x->st_ino == y->st_ino && x->st_size == y->st_size &&
           im_mtime_ns(x) == im_mtime_ns(y);
}

/* One file of add in place: rel is below the root of tier (tierdir relative to ROOT).
 * 0 added, 1 known, 2 empty, or a failure written to fl. The file is hashed and decoded without
 * a->tier_mu; under it the file is checked to be the same one and its row inserted. */
static int ip_one(ok_job *job, app *a, const char *tier, const char *tierdir, const char *rel, im_jb *fl, int64_t *asset_id,
                  int *truncated) {
    const char *slash = strrchr(rel, '/');
    *truncated = 0;
    if (!slash) {
        ip_fail(job, fl, rel, tier, "bad_request", "top of the root: photos live in folders");
        return -1;
    }
    char *dir = strndup(rel, (size_t)(slash - rel));
    const char *name = slash + 1;
    int fd = dir ? im_open_in(G.root, tierdir, rel, 'f') : -1;
    if (fd < 0) {
        ip_fail(job, fl, rel, tier, fd == -IM_E_NOTFOUND ? "source_missing" : "read_error", "cannot be read");
        free(dir);
        return -1;
    }
    struct stat st;
    uint8_t sha[32];
    int64_t n = 0;
    if (fstat(fd, &st) != 0 || im_hash_fd(fd, sha, &n, NULL) != 0 || n != st.st_size) {
        ip_fail(job, fl, rel, tier, "read_error", "cannot be read");
        close(fd);
        free(dir);
        return -1;
    }
    if (n == 0) { close(fd); free(dir); return 2; }
    int fmt = im_format_of(name);
    im_meta m;
    uint8_t *pv = NULL, *th = NULL;
    size_t pn = 0, tn = 0;
    im_describe(fd, fmt, 1, &m, &pv, &pn, &th, &tn);
    close(fd);
    newasset na = {.sha = sha, .size = n, .fmt = fmt, .damaged = m.truncated, .source_path = "", .import_id = NULL,
                   .tier = tier, .m = &m};
    memcpy(na.rend, sha, 32);
    int out = -1;
    pthread_mutex_lock(&a->tier_mu);
    /* The file must still be the one hashed: it is catalogued as it is now. */
    int cfd = im_open_in(G.root, tierdir, rel, 'f');
    struct stat now;
    int same = cfd >= 0 && fstat(cfd, &now) == 0 && same_file(&st, &now);
    if (cfd >= 0) close(cfd);
    if (!same) {
        pthread_mutex_unlock(&a->tier_mu);
        ip_fail(job, fl, rel, tier, cfd == -IM_E_NOTFOUND ? "source_missing" : "source_changed", "the file changed while it was read");
        free(pv); free(th); free(dir);
        return -1;
    }
    pthread_mutex_lock(&a->mu);
    sqlite3 *db = a->db;
    int64_t dup = 0, known = 0, folder_id = 0, taken = 0;
    int trash_only = 0, found = 0;
    char *fpath = NULL, *wp = NULL;
    int rc = im_q_exec(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK)
        rc = im_q_int(db, &known, &found, "SELECT id FROM assets WHERE copy_of IS NULL AND tier = ?1 AND stored_path = ?2", "tt",
                   tier, rel);
    if (rc == SQLITE_OK && !found) rc = im_match_sha(db, sha, &dup, &trash_only);
    if (rc == SQLITE_OK && (found || dup)) out = 1;
    else if (rc == SQLITE_OK) {
        if (trash_only) {
            if (im_derived_sha(sha, na.rend) == 0) na.derived = 1;
            else rc = SQLITE_ERROR;
        }
        char *fold = im_fold(name);
        if (rc == SQLITE_OK && (!im_valid_name(name) || !im_valid_folder(dir, 0))) {
            ip_fail(job, fl, rel, tier, "bad_request", "not a valid library name");
        } else if (rc == SQLITE_OK && fold) {
            rc = im_ensure_folder(db, dir, &folder_id, &fpath);
            int tf = 0;
            if (rc == SQLITE_OK)
                rc = im_q_int(db, &taken, &tf, "SELECT id FROM assets WHERE folder_id = ?1 AND name_fold = ?2", "it", folder_id, fold);
            if (rc == SQLITE_OK && tf) {
                ip_fail(job, fl, rel, tier, "dest_exists", "the folder has an asset of that name");
            } else if (rc == SQLITE_OK) {
                wp = im_printf("%s/%s", fpath, name);
                rc = wp ? insert_asset(db, &na, folder_id, name, wp, rel, asset_id) : SQLITE_NOMEM;
                if (rc == SQLITE_OK) out = 0;
            }
        } else if (rc == SQLITE_OK) rc = SQLITE_NOMEM;
        free(fold);
    }
    if (rc == SQLITE_OK) rc = im_q_exec(db, "COMMIT");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_unlock(&a->tier_mu);
    if (rc != SQLITE_OK) {
        out = -1;
        ip_fail(job, fl, rel, tier, "internal_error", "the catalog refused the file");
    }
    if (out == 0 && pv && th) {
        char hex[65];
        im_hex(na.rend, 32, hex);
        if (im_put_rendition(G.root, "previews", hex, pv, pn) != 0 || im_put_rendition(G.root, "thumbs", hex, th, tn) != 0)
            im_log("renditions of %s could not be written", hex);
    }
    *truncated = m.truncated;
    free(pv); free(th); free(fpath); free(wp); free(dir);
    return out;
}

/* The job's argument text: one mask character ('1' working, '2' picked, '3' both) and the
 * library folder (relative to each tier root, "" = the whole root). */
int im_inplace_job(ok_job *job, void *arg) {
    const im_jobarg *ja = arg;
    int mask = ja->text[0] - '0';
    const char *folder = ja->text[0] ? ja->text + 1 : "";
    app *a = G.a;
    long added = 0, known = 0, n_dmg = 0, n_fail = 0;
    int cancelled = 0, failed = 0;
    unsigned seen = 0;
    im_jb dmg = {0}, fl = {0};
    static const char *const tiers[2] = {"working", "picked"};
    wire_job_unit(job, "files"); /* AddInPlace: p.SetUnit(jobs.UnitFiles) */
    for (int t = 0; t < 2 && !cancelled && !failed; t++) {
        if (!(mask & (1 << t))) continue;
        const char *tier = tiers[t];
        char tierdir[PATH_MAX];
        if (im_tier_dir(a, tier, tierdir, sizeof tierdir) != IM_TIER_ONLINE) {
            /* Checked when the job was asked for; the root went away since. Go (rootErr): the
             * job fails root_offline with the result so far. */
            wire_job_fail(job, "root_offline", "the %s root is offline", tier);
            failed = 1;
            break;
        }
        ipwalk w = {.job = job};
        ok_job_progress(job, seen, 0, "walking the folder");
        int dfd = im_open_in(G.root, tierdir, folder, 'd');
        if (dfd >= 0) {
            int rc = ip_walk(&w, dfd, folder);
            if (rc == -2) cancelled = 1;
        } else if (dfd == -IM_E_NOTFOUND && *folder) {
            wire_job_log(job, "info", "the %s root has no folder \"%s\"", tier, folder);
        } else {
            wire_job_fail(job, "io_error", "the %s root: %s cannot be read", tier, *folder ? folder : "its top level");
            failed = 1;
        }
        if (w.n) qsort(w.v, w.n, sizeof *w.v, by_iprel);
        for (size_t i = 0; i < w.n && !cancelled; i++) {
            if (ok_job_cancelled(job)) { cancelled = 1; break; }
            ok_job_progress(job, seen + (unsigned)i, seen + (unsigned)w.n, w.v[i].rel);
            int64_t id = 0;
            int trunc = 0;
            int k = ip_one(job, a, tier, tierdir, w.v[i].rel, &fl, &id, &trunc);
            if (k == 0) {
                added++;
                if (trunc) {
                    n_dmg++;
                    im_jb_raw(&dmg, dmg.n ? ",{\"rel\":" : "{\"rel\":");
                    im_jb_str(&dmg, w.v[i].rel);
                    im_jb_fmt(&dmg, ",\"root\":\"%s\",\"damaged\":\"truncated\",\"asset_id\":%lld}", tier, (long long)id);
                }
            } else if (k == 1) known++;
            else if (k < 0) n_fail++;
            else if (k == 2) {
                n_dmg++;
                im_jb_raw(&dmg, dmg.n ? ",{\"rel\":" : "{\"rel\":");
                im_jb_str(&dmg, w.v[i].rel);
                im_jb_fmt(&dmg, ",\"root\":\"%s\",\"damaged\":\"empty\",\"asset_id\":null}", tier);
            }
        }
        seen += (unsigned)w.n;
        for (size_t i = 0; i < w.n; i++) free(w.v[i].rel);
        free(w.v);
    }
    im_jb b = {0};
    im_jb_fmt(&b, "{\"added\":%ld,\"known\":%ld,\"damaged\":[", added, known);
    if (dmg.n) im_jb_rawn(&b, dmg.p, dmg.n);
    im_jb_raw(&b, "],\"failed\":[");
    if (fl.n) im_jb_rawn(&b, fl.p, fl.n);
    im_jb_raw(&b, "]}");
    const char *res = im_jb_cstr(&b);
    char counts[160];
    snprintf(counts, sizeof counts, "{\"added\":%ld,\"known\":%ld,\"damaged_count\":%ld,\"failed_count\":%ld,\"truncated\":true}",
             added, known, n_dmg, n_fail);
    if (!cancelled && !failed)
        wire_job_log(job, "info", "add in place: %ld added, %ld known, %ld damaged, %ld failed", added, known, n_dmg, n_fail);
    im_job_result(job, seen, seen, res, counts);
    im_jb_free(&b);
    im_jb_free(&dmg);
    im_jb_free(&fl);
    im_job_done_inplace(ja->gen);
    return failed ? -1 : cancelled ? 1 : 0;
}
