/* st_adopt.c - the cataloguer of files found on a tier root (st_adopt.h). Nothing here writes,
 * renames or removes a file on a root; the only files written are renditions in ROOT/cache. */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_adopt.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void st_found_free(st_found *f) {
    if (!f) return;
    free(f->rel);
    free(f->pv);
    free(f->th);
    memset(f, 0, sizeof *f);
}

const char *st_cat_status_name(int s) {
    static const char *const n[] = {"added", "known", "repointed", "duplicate", "empty", "conflict", "changed", "refused"};
    return s >= 0 && s < (int)(sizeof n / sizeof n[0]) ? n[s] : "?";
}

static void lk(st_cat *c) { if (c->mu) pthread_mutex_lock(c->mu); }
static void ulk(st_cat *c) { if (c->mu) pthread_mutex_unlock(c->mu); }
static void tlk(st_cat *c) { if (c->tier_mu) pthread_mutex_lock(c->tier_mu); }
static void tulk(st_cat *c) { if (c->tier_mu) pthread_mutex_unlock(c->tier_mu); }

static int cancelled(st_cat *c) { return c->job && ok_job_cancelled(c->job); }

int st_cat_fetch(st_cat *c, int rootfd, const char *role, const char *rel, int describe, st_found *f) {
    memset(f, 0, sizeof *f);
    snprintf(f->role, sizeof f->role, "%s", role);
    if (!(f->rel = st_dup(rel))) return -ENOMEM;
    int fd = st_open_file(rootfd, rel);
    if (fd < 0) return fd;
    struct stat fsb;
    if (fstat(fd, &fsb) < 0) { int e = -errno; close(fd); return e; }
    enum { BLK = 1 << 20 };
    unsigned char *buf = malloc(BLK);
    if (!buf) { close(fd); return -ENOMEM; }
    st_sha256 h;
    st_sha256_init(&h);
    int64_t total = 0;
    int err = 0;
    for (;;) {
        if (cancelled(c)) { err = ST_E_CANCEL; break; }
        ssize_t k = read(fd, buf, BLK);
        if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
        if (k == 0) break;
        st_sha256_update(&h, buf, (size_t)k);
        total += k;
    }
    free(buf);
    if (!err && total != fsb.st_size) err = -EAGAIN; /* changed while it was read */
    if (err) { close(fd); return err; }
    st_sha256_final(&h, f->sha);
    f->size = total;
    f->dev = fsb.st_dev;
    f->ino = fsb.st_ino;
    f->mtime = APP_STAT_MTIM(fsb);
    const char *slash = strrchr(rel, '/');
    f->fmt = im_format_of(slash ? slash + 1 : rel);
    if (describe && total > 0) {
        if (lseek(fd, 0, SEEK_SET) == 0) im_describe(fd, f->fmt, 1, &f->m, &f->pv, &f->pn, &f->th, &f->tn);
        else memset(&f->m, 0, sizeof f->m);
    }
    close(fd);
    return 0;
}

/* The file at rel is still the one that was read (a->tier_mu held). 1 yes, 0 no / gone, <0 error. */
static int same_file(int rootfd, const st_found *f) {
    int fd = st_open_file(rootfd, f->rel);
    if (fd == -ENOENT || fd == ST_E_TYPE) return 0;
    if (fd < 0) return fd;
    struct stat fsb;
    int r = fstat(fd, &fsb) == 0 ? (fsb.st_dev == f->dev && fsb.st_ino == f->ino && fsb.st_size == f->size &&
                                   APP_STAT_MTIM(fsb).tv_sec == f->mtime.tv_sec && APP_STAT_MTIM(fsb).tv_nsec == f->mtime.tv_nsec)
                                : -errno;
    close(fd);
    return r;
}

/* ---- catalog helpers (the connection's lock held) --------------------------------------------- */

static int q_id(sqlite3 *db, const char *sql, const char *t1, const char *t2, long long i1, long long *out) {
    sqlite3_stmt *s = NULL;
    *out = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    int k = 1;
    if (t1) sqlite3_bind_text(s, k++, t1, -1, SQLITE_TRANSIENT);
    if (t2) sqlite3_bind_text(s, k++, t2, -1, SQLITE_TRANSIENT);
    if (i1) sqlite3_bind_int64(s, k++, i1);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) { *out = sqlite3_column_int64(s, 0); rc = SQLITE_OK; }
    else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(s);
    return rc;
}

/* knownAt (copy_of rows are never at a place of their own) */
static int known_at(sqlite3 *db, const char *role, const char *rel, long long *id) {
    return q_id(db, "SELECT id FROM assets WHERE copy_of IS NULL AND tier = ? AND stored_path = ? ORDER BY id LIMIT 1", role, rel, 0, id);
}

/* catalog.ImportMatch: the asset with these bytes; *trash_only when only a trashed one has them. */
static int match_sha(sqlite3 *db, const uint8_t sha[32], long long *id, int *trash_only) {
    sqlite3_stmt *s = NULL;
    *id = 0;
    *trash_only = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT id, trashed_at IS NOT NULL FROM assets WHERE copy_of IS NULL"
                                    " AND ((file_sha256 IS NULL AND sha256 = ?1) OR file_sha256 = ?1)"
                                    " ORDER BY trashed_at IS NOT NULL, id LIMIT 1", -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_blob(s, 1, sha, 32, SQLITE_STATIC);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_int(s, 1)) *trash_only = 1;
        else *id = sqlite3_column_int64(s, 0);
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(s);
    return rc;
}

/* copies.go newDerivedSHA("okphotos:reimport", sha) */
static int derived_sha(const uint8_t sha[32], uint8_t out[32]) {
    uint8_t nonce[16];
    if (app_random_bytes(nonce, sizeof nonce) != 0) return -1;
    st_sha256 h;
    st_sha256_init(&h);
    st_sha256_update(&h, "okphotos:reimport", 17);
    st_sha256_update(&h, "", 1);
    st_sha256_update(&h, sha, 32);
    st_sha256_update(&h, "", 1);
    st_sha256_update(&h, nonce, sizeof nonce);
    st_sha256_final(&h, out);
    return 0;
}

/* Tx.EnsureFolderPath: the folder at path (segments matched case-insensitively), created with
 * its missing parents; *real gets its catalog path. SQLITE_CONSTRAINT for an invalid name. */
static int ensure_folder(sqlite3 *db, const char *path, const char *now, long long *id, char **real) {
    char *dup = st_dup(path);
    long long cur = 0;
    int rc = dup ? SQLITE_OK : SQLITE_NOMEM;
    *real = NULL;
    for (char *seg = dup, *next; rc == SQLITE_OK && seg; seg = next) {
        next = strchr(seg, '/');
        if (next) *next++ = 0;
        if (!im_valid_name(seg)) { rc = SQLITE_CONSTRAINT; break; }
        char *fold = im_fold(seg);
        if (!fold) { rc = SQLITE_NOMEM; break; }
        long long fid = 0;
        rc = cur ? q_id(db, "SELECT id FROM folders WHERE name_fold = ? AND parent_id = ?", fold, NULL, cur, &fid)
                 : q_id(db, "SELECT id FROM folders WHERE parent_id IS NULL AND name_fold = ?", fold, NULL, 0, &fid);
        if (rc == SQLITE_OK && !fid) {
            char *ppath = NULL;
            if (cur) {
                sqlite3_stmt *s = NULL;
                if ((rc = sqlite3_prepare_v2(db, "SELECT path FROM folders WHERE id = ?", -1, &s, NULL)) == SQLITE_OK) {
                    sqlite3_bind_int64(s, 1, cur);
                    if (sqlite3_step(s) == SQLITE_ROW) ppath = st_col_dup(s, 0);
                    else rc = SQLITE_ERROR;
                }
                sqlite3_finalize(s);
            }
            char *fpath = NULL, *pfold = NULL;
            if (rc == SQLITE_OK && asprintf(&fpath, "%s%s%s", ppath ? ppath : "", ppath ? "/" : "", seg) < 0) fpath = NULL;
            if (rc == SQLITE_OK && (!fpath || !(pfold = im_fold(fpath)))) rc = SQLITE_NOMEM;
            sqlite3_stmt *s = NULL;
            if (rc == SQLITE_OK &&
                (rc = sqlite3_prepare_v2(db, "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at) "
                                             "VALUES(?,?,?,?,?,?)", -1, &s, NULL)) == SQLITE_OK) {
                if (cur) sqlite3_bind_int64(s, 1, cur);
                sqlite3_bind_text(s, 2, seg, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 3, fold, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 4, fpath, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 5, pfold, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 6, now, -1, SQLITE_TRANSIENT);
                rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
                fid = sqlite3_last_insert_rowid(db);
            }
            sqlite3_finalize(s);
            free(ppath);
            free(fpath);
            free(pfold);
        }
        free(fold);
        cur = fid;
    }
    free(dup);
    if (rc == SQLITE_OK) {
        sqlite3_stmt *s = NULL;
        if ((rc = sqlite3_prepare_v2(db, "SELECT path FROM folders WHERE id = ?", -1, &s, NULL)) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, cur);
            if (sqlite3_step(s) == SQLITE_ROW) *real = st_col_dup(s, 0);
            if (!*real) rc = SQLITE_ERROR;
        }
        sqlite3_finalize(s);
        *id = cur;
    }
    return rc;
}

/* stackPartner: a new RAW or JPEG and an unstacked one of the other kind with the same base
 * name in its folder become one stack, RAW on top (the rule of import, STORAGE.md 13). */
static int stack_partner(sqlite3 *db, long long id) {
    sqlite3_stmt *s = NULL;
    long long folder = 0;
    char *name = NULL, kind[8] = "";
    int rc = sqlite3_prepare_v2(db, "SELECT folder_id, name, kind FROM assets WHERE id = ? AND stack_id IS NULL", -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_int64(s, 1, id);
    if (sqlite3_step(s) == SQLITE_ROW) {
        folder = sqlite3_column_int64(s, 0);
        name = st_col_dup(s, 1);
        snprintf(kind, sizeof kind, "%s", sqlite3_column_text(s, 2));
    }
    sqlite3_finalize(s);
    const char *want = !strcmp(kind, "raw") ? "jpeg" : !strcmp(kind, "jpeg") ? "raw" : NULL;
    if (!name || !want) { free(name); return SQLITE_OK; }
    char *base = strndup(name, im_ext_pos(name)), *bfold = base ? im_fold(base) : NULL;
    free(name);
    free(base);
    if (!bfold) return SQLITE_NOMEM;
    long long partner = 0;
    rc = sqlite3_prepare_v2(db, "SELECT id, name FROM assets WHERE folder_id = ? AND kind = ? AND stack_id IS NULL "
                                "AND trashed_at IS NULL AND copy_of IS NULL AND id <> ? ORDER BY id", -1, &s, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, folder);
        sqlite3_bind_text(s, 2, want, -1, SQLITE_STATIC);
        sqlite3_bind_int64(s, 3, id);
        while (!partner && sqlite3_step(s) == SQLITE_ROW) {
            const char *n = (const char *)sqlite3_column_text(s, 1);
            char *b = n ? strndup(n, im_ext_pos(n)) : NULL, *f = b ? im_fold(b) : NULL;
            if (f && !strcmp(f, bfold)) partner = sqlite3_column_int64(s, 0);
            free(b);
            free(f);
        }
        sqlite3_finalize(s);
    }
    free(bfold);
    if (rc != SQLITE_OK || !partner) return rc;
    long long top = !strcmp(kind, "raw") ? id : partner;
    rc = sqlite3_prepare_v2(db, "UPDATE assets SET stack_id = ?1, stack_top = (id = ?1) WHERE id IN (?2, ?3)", -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_int64(s, 1, top);
    sqlite3_bind_int64(s, 2, id);
    sqlite3_bind_int64(s, 3, partner);
    rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
    sqlite3_finalize(s);
    return rc;
}

static void normalise(char *s) {
    size_t n = strlen(s), a = 0;
    while (a < n && (s[a] == ' ' || s[a] == '\t')) a++;
    while (n > a && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    memmove(s, s + a, n - a);
    s[n - a] = 0;
    if (strspn(s, "-") == strlen(s)) s[0] = 0; /* Sony writes "----" for no lens */
    if (!im_valid_utf8(s, strlen(s))) s[0] = 0;
}

static const char *develop_reason(int fmt, int damaged, const im_meta *m) {
    if (fmt != IM_FMT_RAW) return im_format_develop_reason(fmt);
    if (damaged) return "damaged";
    if (!m->ok || (m->problem[0] && strcmp(m->problem, "no_preview") != 0)) return "unsupported_raw";
    if (!m->reason[0]) return NULL;
    if (!strcmp(m->reason, "truncated")) return "damaged";
    if (!strcmp(m->reason, "not_raw")) return "tiff";
    return "unsupported_raw";
}

static int run_sql(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL); }

static void put_renditions(st_cat *c, const st_found *f, const uint8_t key[32]) {
    if (!c->approot || !f->pv || !f->th) return;
    char hex[65];
    st_hex(key, 32, hex);
    if (im_put_rendition(c->approot, "previews", hex, f->pv, f->pn) || im_put_rendition(c->approot, "thumbs", hex, f->th, f->tn))
        fprintf(stderr, "storage: renditions of %s could not be written\n", hex);
}

int st_cat_insert(st_cat *c, int rootfd, const st_found *f, const char *name, const st_scread *sr, st_cat_out *out,
                  st_cat_extra extra, void *user) {
    memset(out, 0, sizeof *out);
    const char *slash = strrchr(f->rel, '/');
    if (!slash) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "at the top of the root; photos live in folders");
        return 0;
    }
    char *dir = strndup(f->rel, (size_t)(slash - f->rel));
    if (!dir) return -ENOMEM;
    st_meta mt;
    st_meta_for(f->role, sr && sr->usable ? &sr->sc : NULL, &mt);
    im_meta m = f->m;
    normalise(m.make);
    normalise(m.model);
    normalise(m.lens);
    int damaged = m.truncated != 0;
    const char *captured = m.captured_at, *offset = m.captured_at[0] && m.offset[0] ? m.offset : NULL;
    if (!captured[0] && mt.captured_at && mt.captured_at[0]) {
        captured = mt.captured_at;
        offset = mt.captured_offset && mt.captured_offset[0] ? mt.captured_offset : NULL;
    }
    char now[32];
    st_fmt_time(time(NULL), now);
    uint8_t rend[32];
    memcpy(rend, f->sha, 32);
    int derived = 0;
    if (!im_valid_name(name) || !im_valid_folder(dir, 0) || !st_valid_captured_at(captured)) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "not a valid library name or folder");
        free(dir);
        return 0;
    }
    tlk(c);
    int same = rootfd >= 0 ? same_file(rootfd, f) : 1;
    if (same <= 0) {
        tulk(c);
        free(dir);
        if (same < 0) return same;
        out->status = ST_CAT_CHANGED;
        snprintf(out->message, sizeof out->message, "the file changed or went away while it was read");
        return 0;
    }
    lk(c);
    sqlite3 *db = c->db;
    char *fpath = NULL, *fold = im_fold(name);
    long long folder = 0, id = 0;
    int trash_only = 0;
    int rc = fold ? run_sql(db, "BEGIN IMMEDIATE") : SQLITE_NOMEM;
    if (rc == SQLITE_OK) rc = known_at(db, f->role, f->rel, &id);
    if (rc == SQLITE_OK && id) {
        out->status = ST_CAT_KNOWN;
        out->asset_id = id;
        goto commit;
    }
    if (rc == SQLITE_OK) rc = match_sha(db, f->sha, &id, &trash_only);
    if (rc == SQLITE_OK && id) {
        out->status = ST_CAT_DUPLICATE;
        out->asset_id = id;
        goto commit;
    }
    if (rc == SQLITE_OK && c->no_insert) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message,
                 "%.60s:%.80s would be catalogued as a new photo; adding photos to an existing Go library is okphotosd's", f->role,
                 f->rel);
        goto commit;
    }
    if (rc == SQLITE_OK && trash_only) {
        if (derived_sha(f->sha, rend)) rc = SQLITE_ERROR;
        else derived = 1;
    }
    if (rc == SQLITE_OK) rc = ensure_folder(db, dir, now, &folder, &fpath);
    if (rc == SQLITE_CONSTRAINT) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "the folder %s is not a valid library folder", dir);
        rc = SQLITE_OK;
        goto commit;
    }
    sqlite3_stmt *s = NULL;
    char *want = NULL;
    if (rc == SQLITE_OK && asprintf(&want, "%s/%s", fpath, name) < 0) { want = NULL; rc = SQLITE_NOMEM; }
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(db,
            "INSERT INTO assets(sha256, file_sha256, size, kind, folder_id, name, name_fold, captured_at, captured_offset,"
            " imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation, embedded_width,"
            " embedded_height, develop_reason, rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json,"
            " edit_updated_at, meta_rev, tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state, want_tier,"
            " want_path) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,"
            " ?24,?25,?26,?27,'',NULL,?28,?29,?30,?31,?32,?33,?37,?34,'none',?35,?36)", -1, &s, NULL);
    if (rc == SQLITE_OK) {
        int has_emb = (f->fmt == IM_FMT_RAW || f->fmt == IM_FMT_TIFF) && m.has_preview && m.emb_width > 0 && m.emb_height > 0;
        double iso = round(m.iso > 1e9 ? 1e9 : m.iso < 0 ? 0 : m.iso);
        const char *dr = develop_reason(f->fmt, damaged, &m);
        sqlite3_bind_blob(s, 1, rend, 32, SQLITE_TRANSIENT);
        if (derived) sqlite3_bind_blob(s, 2, f->sha, 32, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 3, f->size);
        sqlite3_bind_text(s, 4, im_format_kind(f->fmt), -1, SQLITE_STATIC);
        sqlite3_bind_int64(s, 5, folder);
        sqlite3_bind_text(s, 6, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 7, fold, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 8, captured, -1, SQLITE_TRANSIENT);
        if (offset) sqlite3_bind_text(s, 9, offset, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 10, mt.imported_at[0] ? mt.imported_at : now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 11, m.make, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 12, m.model, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 13, m.lens, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 14, (int64_t)iso);
        sqlite3_bind_double(s, 15, m.shutter > 0 ? m.shutter : 0);
        sqlite3_bind_double(s, 16, m.aperture > 0 ? m.aperture : 0);
        sqlite3_bind_double(s, 17, m.focal > 0 ? m.focal : 0);
        sqlite3_bind_int(s, 18, m.width > 0 && m.height > 0 ? m.width : 0);
        sqlite3_bind_int(s, 19, m.width > 0 && m.height > 0 ? m.height : 0);
        sqlite3_bind_int(s, 20, m.orientation >= 1 && m.orientation <= 8 ? m.orientation : 1);
        if (has_emb) {
            sqlite3_bind_int(s, 21, m.emb_width);
            sqlite3_bind_int(s, 22, m.emb_height);
        }
        if (dr) sqlite3_bind_text(s, 23, dr, -1, SQLITE_STATIC);
        sqlite3_bind_int(s, 24, mt.rating);
        sqlite3_bind_text(s, 25, mt.flag, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 26, mt.label, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 27, damaged);
        sqlite3_bind_int64(s, 28, mt.edit_rev);
        if (mt.edit_json) {
            sqlite3_bind_text(s, 29, mt.edit_json, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 30, now, -1, SQLITE_TRANSIENT);
        }
        sqlite3_bind_int64(s, 31, mt.meta_rev);
        sqlite3_bind_text(s, 32, f->role, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 33, f->rel, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 34, mt.sidecar_rev_stored);
        sqlite3_bind_text(s, 35, !strcmp(mt.flag, "pick") && !damaged ? "picked" : "working", -1, SQLITE_STATIC);
        sqlite3_bind_text(s, 36, want, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 37, now, -1, SQLITE_TRANSIENT);
        int st = sqlite3_step(s);
        if (st == SQLITE_DONE) {
            id = sqlite3_last_insert_rowid(db);
            out->status = ST_CAT_ADDED;
            out->asset_id = id;
            out->damaged = damaged;
        } else if (sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE) {
            out->status = ST_CAT_CONFLICT;
            snprintf(out->message, sizeof out->message, "the folder \"%s\" already has another photo named \"%s\"", dir, name);
        } else {
            fprintf(stderr, "storage: cataloguing %s:%s: %s\n", f->role, f->rel, sqlite3_errmsg(db));
            rc = sqlite3_extended_errcode(db);
            if (rc == SQLITE_OK || rc == SQLITE_ROW) rc = SQLITE_ERROR;
        }
    }
    sqlite3_finalize(s);
    free(want);
    if (rc == SQLITE_OK && out->status == ST_CAT_ADDED) {
        rc = st_set_keywords_locked(db, id, mt.keywords, mt.nkw, now);
        if (rc == SQLITE_OK && mt.edit_json &&
            (rc = sqlite3_prepare_v2(db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)", -1, &s, NULL)) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, id);
            sqlite3_bind_int64(s, 2, mt.edit_rev);
            sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 4, "From sidecar", -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 5, mt.edit_json, -1, SQLITE_TRANSIENT);
            rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
            sqlite3_finalize(s);
        }
        if (rc == SQLITE_OK) rc = stack_partner(db, id);
    }
commit:
    if (rc == SQLITE_OK && extra) rc = extra(db, out, user);
    if (rc == SQLITE_OK) rc = run_sql(db, "COMMIT");
    if (rc != SQLITE_OK) run_sql(db, "ROLLBACK");
    ulk(c);
    tulk(c);
    free(fold);
    free(fpath);
    free(dir);
    if (rc != SQLITE_OK) {
        memset(out, 0, sizeof *out);
        return -EIO;
    }
    if (out->status == ST_CAT_ADDED) put_renditions(c, f, rend);
    return 0;
}

/* repoint: the file found is the copy of asset id (whose recorded copy is missing) once it
 * hashes to it; the sidecar beside it decides what the root reflects (a newer one is taken). */
static int repoint(st_cat *c, int rootfd, long long id, const st_found *f, const st_scread *sr, st_cat_out *out,
                   st_cat_extra extra, void *user) {
    memset(out, 0, sizeof *out);
    char now[32];
    st_fmt_time(time(NULL), now);
    tlk(c);
    int same = rootfd >= 0 ? same_file(rootfd, f) : 1;
    if (same <= 0) {
        tulk(c);
        if (same < 0) return same;
        out->status = ST_CAT_CHANGED;
        snprintf(out->message, sizeof out->message, "the file changed or went away while it was read");
        return 0;
    }
    lk(c);
    sqlite3 *db = c->db;
    int rc = run_sql(db, "BEGIN IMMEDIATE");
    sqlite3_stmt *s = NULL;
    char tier[16] = "", *stored = NULL;
    long long meta_rev = 0, side_rev = 0;
    int meta_default = 0, found = 0, same_sha = 0;
    if (rc == SQLITE_OK &&
        (rc = sqlite3_prepare_v2(db, "SELECT tier, stored_path, meta_rev, sidecar_rev_stored, coalesce(file_sha256, sha256), "
                                     "rating = 0 AND flag = 'none' AND label = 'none' AND edit_json IS NULL "
                                     "AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = assets.id) "
                                     "FROM assets WHERE id = ?", -1, &s, NULL)) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            found = 1;
            snprintf(tier, sizeof tier, "%s", sqlite3_column_text(s, 0));
            stored = st_col_dup(s, 1);
            meta_rev = sqlite3_column_int64(s, 2);
            side_rev = sqlite3_column_int64(s, 3);
            same_sha = sqlite3_column_bytes(s, 4) == 32 && !memcmp(sqlite3_column_blob(s, 4), f->sha, 32);
            meta_default = sqlite3_column_int(s, 5);
        }
        sqlite3_finalize(s);
        if (found && !stored) rc = SQLITE_NOMEM;
    }
    out->asset_id = id;
    if (rc != SQLITE_OK) goto end;
    if (!found) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "asset %lld no longer exists", id);
        goto end;
    }
    if (!strcmp(tier, f->role) && !strcmp(stored, f->rel)) {
        out->status = ST_CAT_KNOWN;
        goto end;
    }
    if (!same_sha) { /* never re-pointed to other bytes */
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "%s:%s is not a copy of asset %lld", f->role, f->rel, id);
        goto end;
    }
    long long rev = st_stale_sidecar_rev(meta_rev, meta_default);
    if (sr && sr->usable) {
        if (sr->sc.meta_rev > meta_rev) {
            rc = st_apply_sidecar_locked(db, id, &sr->sc, now);
            rev = -1;
        } else if (sr->sc.meta_rev == meta_rev) {
            rev = meta_rev;
        }
    } else if ((!sr || !sr->present) && meta_default) {
        rev = meta_rev;
    }
    (void)side_rev;
    if (rc == SQLITE_OK &&
        (rc = sqlite3_prepare_v2(db, "UPDATE assets SET tier = ?2, stored_path = ?3, stored_verified_at = ?4, local_state = 'none' "
                                     "WHERE id = ?1", -1, &s, NULL)) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, id);
        sqlite3_bind_text(s, 2, f->role, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 3, f->rel, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 4, now, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
        sqlite3_finalize(s);
    }
    if (rc == SQLITE_OK && rev >= 0 &&
        (rc = sqlite3_prepare_v2(db, "UPDATE assets SET sidecar_rev_stored = ?2 WHERE id = ?1", -1, &s, NULL)) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, id);
        sqlite3_bind_int64(s, 2, rev);
        rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
        sqlite3_finalize(s);
    }
    if (rc == SQLITE_OK) out->status = ST_CAT_REPOINTED;
end:
    if (rc == SQLITE_OK && extra) rc = extra(db, out, user);
    if (rc == SQLITE_OK) rc = run_sql(db, "COMMIT");
    if (rc != SQLITE_OK) run_sql(db, "ROLLBACK");
    ulk(c);
    tulk(c);
    free(stored);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "storage: re-pointing asset %lld to %s:%s failed: %s\n", id, f->role, f->rel, sqlite3_errstr(rc));
        memset(out, 0, sizeof *out);
        return -EIO;
    }
    return 0;
}

int st_cat_adopt(st_cat *c, int rootfd, const char *role, const char *rel, long long asset_id, st_cat_out *out,
                 st_cat_extra extra, void *user) {
    memset(out, 0, sizeof *out);
    if (!st_rel_ok(rel, 0) || st_ignored_rel(rel) || st_is_sidecar_rel(rel)) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "%s:%s is not a photo of the library (ignored name or sidecar)", role, rel);
        return 0;
    }
    if (!strchr(rel, '/')) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "%s:%s is at the top of the root; photos live in folders", role, rel);
        return 0;
    }
    long long known = 0;
    lk(c);
    int rc = known_at(c->db, role, rel, &known);
    ulk(c);
    if (rc != SQLITE_OK) return -EIO;
    if (known) {
        out->status = ST_CAT_KNOWN;
        out->asset_id = known;
        if (extra) {
            lk(c);
            int e = run_sql(c->db, "BEGIN IMMEDIATE");
            if (e == SQLITE_OK) e = extra(c->db, out, user);
            if (e == SQLITE_OK) e = run_sql(c->db, "COMMIT");
            if (e != SQLITE_OK) run_sql(c->db, "ROLLBACK");
            ulk(c);
            if (e != SQLITE_OK) return -EIO;
        }
        return 0;
    }
    st_found f;
    int e = st_cat_fetch(c, rootfd, role, rel, 1, &f);
    if (e) { st_found_free(&f); return e; }
    if (f.size == 0) {
        st_found_free(&f);
        out->status = ST_CAT_EMPTY;
        out->damaged = 1;
        return 0;
    }
    st_scread sr;
    e = st_sc_read(rootfd, rel, f.sha, &sr);
    if (e) { st_found_free(&f); return e; }
    int done = 0;
    if (asset_id) {
        uint8_t sha[32];
        int have = 0;
        lk(c);
        sqlite3_stmt *s = NULL;
        rc = sqlite3_prepare_v2(c->db, "SELECT coalesce(file_sha256, sha256) FROM assets WHERE id = ?", -1, &s, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, asset_id);
            int st = sqlite3_step(s);
            if (st == SQLITE_ROW && sqlite3_column_bytes(s, 0) == 32) { memcpy(sha, sqlite3_column_blob(s, 0), 32); have = 1; }
            else if (st != SQLITE_ROW && st != SQLITE_DONE) rc = st;
        }
        sqlite3_finalize(s);
        ulk(c);
        if (rc != SQLITE_OK) { st_scread_free(&sr); st_found_free(&f); return -EIO; }
        if (have && !memcmp(sha, f.sha, 32)) {
            /* the check step made sure the recorded copy is still missing */
            e = repoint(c, rootfd, asset_id, &f, &sr, out, extra, user);
            done = 1;
        }
    }
    if (!done) {
        const char *slash = strrchr(rel, '/');
        e = st_cat_insert(c, rootfd, &f, slash + 1, &sr, out, extra, user);
    }
    st_scread_free(&sr);
    st_found_free(&f);
    return e;
}
