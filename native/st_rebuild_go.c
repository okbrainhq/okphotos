/* st_rebuild_go.c - the catalog rebuild of a Go library served in place (--state; st_rebuild.h,
 * native/RECONCILE.md "Go library"; internal/reconcile/rebuild.go, storageapi/rebuild.go).
 *
 * The job of st_rebuild.c reads the working and picked roots through the calls here: local
 * directories or okdisk:// roots of an endpoint the operator authorized, each by its marker, and
 * builds STATE/catalog/rebuild/candidate.db as okphotosd would have made it (every shipped
 * migration, WAL, rows as Tx.InsertAsset writes them), so okphotosd opens the installed catalog
 * with no conversion. Nothing on a root is written, renamed or removed.
 *
 * Install, always by the running daemon (same process, same endpoint). Without a library (the
 * catalog is lost) the checked candidate is renamed into place, never replacing anything, and
 * opened as at start: one atomic step. Over an existing catalog (only with "replace": true, a
 * complete scan and the configured roots) the job makes the library quiet (app.h "Live catalog
 * maintenance": no writer, no other job, no reader), records what the catalog holds
 * (catalog_state) in install.json, closes the catalog and runs the very install a start runs on
 * that journal (rbgo_recover: the previous catalog kept by a hard link, the candidate renamed
 * over it), then opens the new catalog and lets the modules start on it. A candidate the
 * re-check refuses leaves the catalog as it was; a new catalog that does not open is replaced by
 * the kept one again. A kill at any point leaves the journal, which the next start of THIS
 * daemon completes (storage_rebuild_go_recover) unless the catalog recorded a change since, e.g.
 * because okphotosd served the library in between (okphotosd knows nothing of the journal).
 * A candidate that is unfinished (no rebuild.json), damaged, or partial (unread != 0, or no
 * unread count at all) is never installed over a catalog, and without a catalog only when the
 * request says so ("accept_partial": true).
 *
 * Journal STATE/catalog/rebuild/install.json:
 *   {"format":"okphotos-native-rebuild-install","version":1,"layout":"go","phase":"staged"|
 *    "installing","rebuild_id","library_id","sha256","size","assets","catalog_state":"<64 hex>",
 *    "replaced":"okphotos.db.replaced-<stamp>" (installing),"staged_at"}
 * last-install.json beside it records how the last staged install ended (installed, rejected). */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_rebuild_int.h"
#include "go_config.h"
#include "go_setup.h"
#include "od_client.h"
#include "policy.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CAND "candidate.db"
#define JOURNAL "install.json"
#define LAST "last-install.json"
#define JFORMAT "okphotos-native-rebuild-install"

#ifdef APP_TEST_HOOKS
/* Tests only (the hooks build): OKPHOTOS_TEST_REBUILD_CRASH=N kills the process at point N. */
static void crash_at(int point) {
    const char *v = getenv("OKPHOTOS_TEST_REBUILD_CRASH");
    if (v && atoi(v) == point) {
        fprintf(stderr, "storage: rebuild: test crash at point %d\n", point);
        _exit(97);
    }
}
/* OKPHOTOS_TEST_REBUILD_FAIL=open: the new catalog of a live install is treated as one that
 * does not open (the kept previous catalog must come back). */
static int fail_at(const char *what) {
    const char *v = getenv("OKPHOTOS_TEST_REBUILD_FAIL");
    return v && !strcmp(v, what);
}
#else
#define crash_at(point) ((void)0)
#define fail_at(what) 0
#endif

/* ---- the rebuild directory and the roots ------------------------------------------------------ */

static int private_dir(int fd) {
    struct stat fst;
    if (fstat(fd, &fst) < 0) return -errno;
    if (!S_ISDIR(fst.st_mode) || fst.st_uid != geteuid() || (fst.st_mode & 022)) return -EACCES;
    return 0;
}

int st_rbgo_open_dir(st_state *st, int create) {
    int sfd = st_dir_fd(st, ST_DIR_STATE, 0);
    if (sfd < 0) return sfd;
    if (create) {
        if (mkdirat(sfd, "catalog", 0700) < 0 && errno != EEXIST) { int e = -errno; close(sfd); return e; }
        if (mkdirat(sfd, "catalog/rebuild", 0700) < 0 && errno != EEXIST) { int e = -errno; close(sfd); return e; }
    }
    int fd = st_open_dir(sfd, "catalog/rebuild");
    close(sfd);
    if (fd < 0) return fd;
    int e = private_dir(fd);
    if (e) { close(fd); return e; }
    return fd;
}

char *st_rbgo_config_root(st_state *st, int tier) {
    app *a = st->a;
    go_file *f = a->go ? malloc(sizeof *f) : NULL;
    if (!f) return st_dup("");
    go_store_get(a->go, f);
    char *out = st_dup(f->root_set[tier] ? f->root[tier] : "");
    free(f);
    return out;
}

static int is_okdisk(const char *p) { return !strncmp(p, "okdisk://", 9); }

static int within(const char *p, const char *base) {
    size_t n = base ? strlen(base) : 0;
    return n && !strncmp(p, base, n) && (p[n] == 0 || p[n] == '/');
}

int st_rbgo_path_ok(st_state *st, const char *role, const char *path, char *reason, size_t rcap, char *msg, size_t mcap) {
    app *a = st->a;
    if (is_okdisk(path)) {
        if (od_uri_parse(path, NULL) == 0) return 1;
    } else if (path[0] == '/' && path[1] && strlen(path) < PATH_MAX && st_rel_ok(path + 1, 1)) {
        const char *dirs[2] = {a->state_dir, a->cache_dir};
        for (int i = 0; i < 2; i++)
            if (dirs[i] && (within(path, dirs[i]) || within(dirs[i], path))) {
                snprintf(reason, rcap, "inside_state");
                snprintf(msg, mcap, "the %s path and the daemon's state or cache directory contain each other", role);
                return 0;
            }
        return 1;
    }
    snprintf(reason, rcap, "not_absolute");
    snprintf(msg, mcap, "the %s path must be a clean absolute path or an okdisk://host/Share URI", role);
    return 0;
}

static int hex32(const char *s) {
    if (strlen(s) != 32) return 0;
    for (int i = 0; i < 32; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

void st_rbgo_open_root(st_state *st, const char *role, const char *path, const char *library_id, st_root *r) {
    app *a = st->a;
    memset(r, 0, sizeof *r);
    r->fd = -1;
    snprintf(r->role, sizeof r->role, "%s", role);
    if (!path || !*path) { r->state = ST_UNSET; return; }
    snprintf(r->path, sizeof r->path, "%s", path);
    r->state = ST_OFFLINE;
    if (!library_id) library_id = "";
    if (is_okdisk(path)) {
        r->okdisk = 1;
        /* an endpoint nobody authorized is never contacted */
        if (!a->go || !go_store_okdisk_allowed(a->go, path)) {
            snprintf(r->error, sizeof r->error, "the okdisk endpoint is not authorized for this daemon (--okdisk)");
            return;
        }
        od_config cfg = {.uri = path,
                         .stall_ms = 10000,
                         .connect_ms = 3000,
                         .numeric_host_only = !go_store_okdisk_allow_hostnames(a->go)};
        od_client *c = NULL;
        od_err e = od_open(&cfg, &c);
        if (e != OD_OK) { snprintf(r->error, sizeof r->error, "okdisk: %s", od_strerror(e)); return; }
        od_marker m;
        memset(&m, 0, sizeof m);
        e = od_marker_read(c, &m);
        if (e == OD_EMARKER_MISSING) snprintf(r->error, sizeof r->error, "marker missing");
        else if (e != OD_OK) {
            const char *d = od_last_detail(c);
            snprintf(r->error, sizeof r->error, "%s%s%.120s", od_strerror(e), d && d[0] ? ": " : "", d ? d : "");
        }
        od_close(c);
        if (e != OD_OK) return;
        r->has_marker = 1;
        snprintf(r->marker.library_id, sizeof r->marker.library_id, "%.32s", m.library_id);
        snprintf(r->marker.role, sizeof r->marker.role, "%.15s", m.role);
        snprintf(r->marker.created_at, sizeof r->marker.created_at, "%.31s", m.created_at);
        if (strcmp(m.format, "okphotos-root") || m.version != 1 || !hex32(m.library_id) || strcmp(m.role, role) ||
            (library_id[0] && strcmp(m.library_id, library_id))) {
            r->state = ST_FOREIGN;
            snprintf(r->error, sizeof r->error, "marker of another library or role");
            return;
        }
        /* the client the job reads with carries the marker's identity: the server checks it on
         * every call, so a share that changes hands mid-way stops the rebuild */
        cfg.library_id = r->marker.library_id;
        cfg.role = role;
        e = od_open(&cfg, &r->od);
        if (e == OD_OK) e = od_online(r->od);
        if (e != OD_OK) {
            snprintf(r->error, sizeof r->error, "okdisk: %s", od_strerror(e));
            if (r->od) od_close(r->od);
            r->od = NULL;
            return;
        }
        r->state = ST_ONLINE;
        return;
    }
    char real[PATH_MAX];
    if (!realpath(path, real)) { snprintf(r->error, sizeof r->error, "cannot open the folder: %s", strerror(errno)); return; }
    int fd = st_open_abs_dir(real);
    if (fd < 0) { snprintf(r->error, sizeof r->error, "cannot open the folder: %s", st_strerror(fd)); return; }
    int m = st_marker_check(fd, library_id, role, &r->marker);
    if (m == 0 && hex32(r->marker.library_id)) {
        r->has_marker = 1;
        r->state = ST_ONLINE;
        r->fd = fd;
        return;
    }
    if (m == 0 || m == ST_E_FOREIGN) {
        r->has_marker = 1;
        r->state = ST_FOREIGN;
        snprintf(r->error, sizeof r->error, "marker of another library or role");
    } else {
        snprintf(r->error, sizeof r->error, "marker missing");
    }
    close(fd);
}

int st_rbgo_root_lost(const st_root *r) { return !r->od || od_online(r->od) != OD_OK; }

/* ---- the candidate ---------------------------------------------------------------------------- */

static int exec1(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL); }

sqlite3 *st_rbgo_make_candidate(st_state *st, int rbfd, const char *path, const char *library_id, const char *working,
                                const char *picked, char *why, size_t cap) {
    app *a = st->a;
    sqlite3 *db = NULL;
    if (!a->go) { snprintf(why, cap, "the library's config.json is not loaded"); return NULL; }
    if (app_go_new_catalog(path, library_id, why, cap) != 0) return NULL;
    /* private before anything is in it but the empty schema */
    int fd = openat(rbfd, CAND, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || fchmod(fd, 0600) < 0) {
        if (fd >= 0) close(fd);
        snprintf(why, cap, "making the candidate private");
        return NULL;
    }
    close(fd);
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        snprintf(why, cap, "opening the candidate");
        sqlite3_close(db);
        return NULL;
    }
    APP_SQLITE_NO_PERSIST_WAL(db);
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 5000);
    /* one sync at the end (the checkpoint and st_rbgo_sync_candidate): a candidate a crash cut
     * short has no rebuild.json and is never installed */
    int rc = exec1(db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=NORMAL; PRAGMA temp_store=MEMORY;");
    /* storageapi CatalogSettings: the copies of config.json, with the tier paths given */
    if (rc == SQLITE_OK && go_store_sync_catalog_locked(a->go, db) != 0) rc = SQLITE_ERROR;
    if (rc == SQLITE_OK && (st_setting_put_locked(db, "root.working", working) || st_setting_put_locked(db, "root.picked", picked)))
        rc = SQLITE_ERROR;
    if (rc != SQLITE_OK) {
        snprintf(why, cap, "writing the candidate's settings: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

int st_rbgo_sync_candidate(int rbfd) {
    int fd = openat(rbfd, CAND, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    int e = fchmod(fd, 0600) < 0 || fsync(fd) < 0 ? -errno : 0;
    close(fd);
    if (!e && fsync(rbfd) < 0) e = -errno;
    return e;
}

/* ---- reading one original ---------------------------------------------------------------------- */

int st_rbgo_fetch(st_state *st, ok_job *job, const st_root *r, const char *rel, st_found *f) {
    app *a = st->a;
    memset(f, 0, sizeof *f);
    snprintf(f->role, sizeof f->role, "%s", r->role);
    if (!(f->rel = st_dup(rel))) return -ENOMEM;
    const char *slash = strrchr(rel, '/');
    f->fmt = im_format_of(slash ? slash + 1 : rel);
    int fd = -1, err = 0;
    struct stat before;
    memset(&before, 0, sizeof before);
    if (r->od) {
        /* fetched once into an unlinked private file of the temp directory (cataloguer.fetch):
         * the client refuses a length or SHA-256 that is not the server's */
        static unsigned seq;
        int tfd = st_dir_fd(st, ST_DIR_TEMP, 1);
        if (tfd < 0) return tfd;
        char name[96];
        snprintf(name, sizeof name, ST_STAGING_PREFIX "rb-%ld-%u", (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
        fd = openat(tfd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) err = -errno;
        else unlinkat(tfd, name, 0);
        close(tfd);
        if (err) return err;
        err = st_t_fetch_fd(r, rel, fd, f->sha, &f->size, st_cancelled_cb, job);
        if (err) { close(fd); return err; }
    } else {
        fd = st_open_file(r->fd, rel);
        if (fd < 0) return fd;
        if (fstat(fd, &before) < 0) { err = -errno; close(fd); return err; }
        enum { BLK = 1 << 20 };
        unsigned char *buf = malloc(BLK);
        if (!buf) { close(fd); return -ENOMEM; }
        st_sha256 h;
        st_sha256_init(&h);
        int64_t total = 0;
        for (;;) {
            if (job && ok_job_cancelled(job)) { err = ST_E_CANCEL; break; }
            ssize_t k = read(fd, buf, BLK);
            if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
            if (k == 0) break;
            st_sha256_update(&h, buf, (size_t)k);
            total += k;
        }
        free(buf);
        if (!err && total != before.st_size) err = -EAGAIN; /* changed while it was read */
        if (err) { close(fd); return err; }
        st_sha256_final(&h, f->sha);
        f->size = total;
        f->dev = before.st_dev;
        f->ino = before.st_ino;
        f->mtime = APP_STAT_MTIM(before);
    }
    if (f->size > 0) {
        int has_emb = 0;
        if (lseek(fd, 0, SEEK_SET) == 0) im_go_describe(a, fd, f->fmt, f->sha, &f->m, &has_emb);
        else err = -errno;
    }
    if (!err && !r->od) {
        struct stat after;
        if (fstat(fd, &after) < 0 || after.st_size != before.st_size ||
            APP_STAT_MTIM(after).tv_sec != APP_STAT_MTIM(before).tv_sec ||
            APP_STAT_MTIM(after).tv_nsec != APP_STAT_MTIM(before).tv_nsec)
            err = -EAGAIN;
    }
    close(fd);
    return err;
}

/* ---- one row -------------------------------------------------------------------------------- */

/* stackPartner (internal/reconcile, as st_adopt.c): a new RAW or JPEG and an unstacked one of the
 * other kind with the same base name in its folder become one stack, RAW on top. */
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
            char *b = n ? strndup(n, im_ext_pos(n)) : NULL, *fo = b ? im_fold(b) : NULL;
            if (fo && !strcmp(fo, bfold)) partner = sqlite3_column_int64(s, 0);
            free(b);
            free(fo);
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

int st_rbgo_insert(sqlite3 *db, const st_found *f, const char *name, const st_scread *sr, st_cat_out *out) {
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
    if (!im_valid_name(name) || !im_valid_folder(dir, 0)) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "not a valid library name or folder");
        free(dir);
        return 0;
    }
    im_meta m = f->m; /* the insert normalises make, model and lens in place */
    int container = f->fmt == IM_FMT_RAW || f->fmt == IM_FMT_TIFF;
    im_go_asset n = {.sha = f->sha, .size = f->size, .fmt = f->fmt, .damaged = m.ok && m.truncated, .has_embedded = container && m.has_preview,
                     .m = &m, .name = name, .source_path = "", .tier = f->role, .stored_path = f->rel, .local_state = "none",
                     .rating = mt.rating, .flag = mt.flag, .label = mt.label, .meta_rev = mt.meta_rev,
                     .sidecar_rev_stored = mt.sidecar_rev_stored, .edit_rev = mt.edit_rev, .edit_json = mt.edit_json,
                     .imported_at = mt.imported_at[0] ? mt.imported_at : NULL};
    memcpy(n.rend, f->sha, 32); /* a new catalog has no trash: the rendition key is the file's hash */
    if (mt.captured_at && mt.captured_at[0] && st_valid_captured_at(mt.captured_at)) {
        n.captured_at = mt.captured_at;
        n.captured_offset = mt.captured_offset;
    }
    char now[32];
    st_fmt_time(time(NULL), now);
    char *fpath = NULL, *want = NULL;
    int64_t folder = 0, id = 0;
    int rc = exec1(db, "BEGIN IMMEDIATE");
    if (rc == SQLITE_OK) rc = im_ensure_folder(db, dir, &folder, &fpath);
    if (rc == SQLITE_CONSTRAINT) {
        out->status = ST_CAT_REFUSED;
        snprintf(out->message, sizeof out->message, "the folder %.120s is not a valid library folder", dir);
        rc = SQLITE_OK;
        goto end;
    }
    if (rc == SQLITE_OK && asprintf(&want, "%s/%s", fpath, name) < 0) { want = NULL; rc = SQLITE_NOMEM; }
    if (rc == SQLITE_OK) {
        n.folder_id = folder;
        n.want_path = want;
        rc = im_go_insert_asset(db, &n, &id);
        if (rc == SQLITE_CONSTRAINT_UNIQUE) {
            out->status = ST_CAT_CONFLICT;
            snprintf(out->message, sizeof out->message, "the folder \"%.60s\" already has another photo named \"%.60s\"", dir, name);
            rc = SQLITE_OK;
            goto end;
        }
    }
    if (rc == SQLITE_OK) rc = st_set_keywords_locked(db, id, mt.keywords, mt.nkw, now);
    sqlite3_stmt *s = NULL;
    if (rc == SQLITE_OK && n.edit_json &&
        (rc = sqlite3_prepare_v2(db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)", -1, &s, NULL)) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, id);
        sqlite3_bind_int64(s, 2, n.edit_rev);
        sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 4, "From sidecar", -1, SQLITE_STATIC);
        sqlite3_bind_text(s, 5, n.edit_json, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
        sqlite3_finalize(s);
    }
    if (rc == SQLITE_OK) rc = stack_partner(db, id);
    if (rc == SQLITE_OK) {
        out->status = ST_CAT_ADDED;
        out->asset_id = id;
        out->damaged = n.damaged;
    }
end:
    if (rc == SQLITE_OK && out->status == ST_CAT_ADDED) rc = exec1(db, "COMMIT");
    else exec1(db, "ROLLBACK");
    if (rc != SQLITE_OK) fprintf(stderr, "storage: rebuild: cataloguing %s:%s: %s\n", f->role, f->rel, sqlite3_errmsg(db));
    free(dir);
    free(fpath);
    free(want);
    if (rc != SQLITE_OK) {
        memset(out, 0, sizeof *out);
        return -EIO;
    }
    return 0;
}

/* ---- what a catalog holds (catalog_state) ----------------------------------------------------- */

/* A digest of what the user's work leaves in a catalog: the rows and revisions of photos, folders,
 * collections, keywords, edits, imports, operations, backups and verify runs. It changes with any
 * mark, edit, import, move or storage operation, and not with this daemon's own bookkeeping of
 * cached copies. The caller holds the connection's lock. 0 with 64 hex digits, else -1. */
static int catalog_state(sqlite3 *db, char out[65]) {
    static const char *const q[] = {
        "SELECT count(*), ifnull(max(id), 0), ifnull(sum(meta_rev), 0), ifnull(sum(edit_rev), 0), ifnull(sum(rating), 0), "
        "count(trashed_at), ifnull(sum(length(name)), 0), ifnull(sum(folder_id), 0), ifnull(sum(length(stored_path)), 0), "
        "ifnull(sum(tier = 'picked'), 0), ifnull(sum(ifnull(stack_id, 0)), 0) FROM assets",
        "SELECT count(*), ifnull(max(rowid), 0) FROM folders",
        "SELECT count(*), ifnull(max(rowid), 0) FROM collections",
        "SELECT count(*) FROM collection_assets",
        "SELECT count(*), ifnull(max(rowid), 0) FROM keywords",
        "SELECT count(*) FROM asset_keywords",
        "SELECT count(*), ifnull(max(rowid), 0) FROM edit_history",
        "SELECT count(*), ifnull(max(rowid), 0) FROM imports",
        "SELECT count(*), ifnull(max(rowid), 0) FROM ops",
        "SELECT count(*), ifnull(max(rowid), 0) FROM backups",
        "SELECT count(*), ifnull(max(rowid), 0) FROM verify_runs",
        "SELECT count(*), ifnull(max(rowid), 0) FROM presets",
        "SELECT count(*), ifnull(max(rowid), 0) FROM saved_filters",
        "SELECT ifnull((SELECT value FROM settings WHERE key = 'library_id'), '')",
        NULL};
    st_sha256 h;
    st_sha256_init(&h);
    for (int i = 0; q[i]; i++) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, q[i], -1, &s, NULL) != SQLITE_OK || sqlite3_step(s) != SQLITE_ROW) {
            fprintf(stderr, "storage: rebuild: reading the catalog's state: %s\n", sqlite3_errmsg(db));
            sqlite3_finalize(s);
            return -1;
        }
        for (int c = 0; c < sqlite3_column_count(s); c++) {
            const unsigned char *t = sqlite3_column_text(s, c);
            if (t) st_sha256_update(&h, t, strlen((const char *)t));
            st_sha256_update(&h, ",", 1);
        }
        st_sha256_update(&h, ";", 1);
        sqlite3_finalize(s);
    }
    uint8_t sum[32];
    st_sha256_final(&h, sum);
    st_hex(sum, 32, out);
    return 0;
}

/* schema_migrations and user_version as one text ("1:<name>:<sha>;...|user_version"), malloc'd */
static char *schema_sig(sqlite3 *db) {
    sb b;
    sb_init(&b);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT version, name, sha256 FROM schema_migrations ORDER BY version", -1, &s, NULL) != SQLITE_OK) {
        sb_free(&b);
        return NULL;
    }
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        const unsigned char *nm = sqlite3_column_text(s, 1);
        const unsigned char *sh = sqlite3_column_text(s, 2);
        sb_printf(&b, "%lld:%s:%s;", (long long)sqlite3_column_int64(s, 0), nm ? (const char *)nm : "", sh ? (const char *)sh : "");
    }
    sqlite3_finalize(s);
    s = NULL;
    if (rc != SQLITE_DONE || sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &s, NULL) != SQLITE_OK || sqlite3_step(s) != SQLITE_ROW) {
        sqlite3_finalize(s);
        sb_free(&b);
        return NULL;
    }
    sb_printf(&b, "|%lld", (long long)sqlite3_column_int64(s, 0));
    sqlite3_finalize(s);
    return sb_take(&b);
}

static char *cand_schema_sig(const char *path) {
    char *uri = st_rebuild_immutable_uri(path), *sig = NULL;
    sqlite3 *db = NULL;
    if (uri && sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK) sig = schema_sig(db);
    sqlite3_close(db);
    free(uri);
    return sig;
}

/* the 100-byte header says SQLite 3, WAL (as okphotosd leaves every catalog) */
static int wal_header(int dirfd, const char *name) {
    unsigned char hd[100];
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ssize_t n = fd >= 0 ? pread(fd, hd, sizeof hd, 0) : -1;
    if (fd >= 0) close(fd);
    return n == (ssize_t)sizeof hd && !memcmp(hd, "SQLite format 3", 16) && hd[18] == 2 && hd[19] == 2;
}

/* ---- the journal -------------------------------------------------------------------------------- */

typedef struct gjournal {
    char phase[16], rebuild_id[64], library_id[40], sha[72], state[72], replaced[96], staged_at[40];
    long long size, assets;
} gjournal;

static int jstr(const sj *o, const char *k, char *out, size_t cap) {
    const sj *v = sj_get(o, k);
    if (!v || v->t != SJ_STR || strlen(v->s) >= cap) return -1;
    snprintf(out, cap, "%s", v->s);
    return 0;
}

/* 0 read, 1 none, -1 unreadable or not a Go-layout journal */
static int gj_read(int rbfd, gjournal *j) {
    memset(j, 0, sizeof *j);
    char buf[4096];
    size_t n = 0;
    int r = st_read_small(rbfd, JOURNAL, buf, sizeof buf, &n);
    if (r == -ENOENT) return 1;
    if (r || !n) return -1;
    sj *o = sj_parse(buf, n);
    const sj *f = o ? sj_get(o, "format") : NULL, *v = o ? sj_get(o, "version") : NULL, *l = o ? sj_get(o, "layout") : NULL,
             *sz = o ? sj_get(o, "size") : NULL, *as = o ? sj_get(o, "assets") : NULL;
    int ok = o && o->t == SJ_OBJ && f && f->t == SJ_STR && !strcmp(f->s, JFORMAT) && v && v->t == SJ_NUM && v->is_int && v->i == 1 &&
             l && l->t == SJ_STR && !strcmp(l->s, "go") && !jstr(o, "phase", j->phase, sizeof j->phase) &&
             !jstr(o, "rebuild_id", j->rebuild_id, sizeof j->rebuild_id) && !jstr(o, "library_id", j->library_id, sizeof j->library_id) &&
             hex32(j->library_id) && !jstr(o, "sha256", j->sha, sizeof j->sha) && strlen(j->sha) == 64 &&
             !jstr(o, "catalog_state", j->state, sizeof j->state) && strlen(j->state) == 64 && sz && sz->t == SJ_NUM && sz->is_int &&
             sz->i > 0 && as && as->t == SJ_NUM && as->is_int && as->i >= 0 && !jstr(o, "staged_at", j->staged_at, sizeof j->staged_at);
    if (ok) {
        j->size = sz->i;
        j->assets = as->i;
        jstr(o, "replaced", j->replaced, sizeof j->replaced);
        if (!strcmp(j->phase, "installing")) ok = !strncmp(j->replaced, "okphotos.db.replaced-", 21) && !strchr(j->replaced, '/');
        else ok = !strcmp(j->phase, "staged");
    }
    sj_free(o);
    return ok ? 0 : -1;
}

static int gj_write(int rbfd, const gjournal *j) {
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"format\":\"" JFORMAT "\",\"version\":1,\"layout\":\"go\",\"phase\":");
    sb_jstr(&b, j->phase);
    sb_puts(&b, ",\"rebuild_id\":");
    sb_jstr(&b, j->rebuild_id);
    sb_puts(&b, ",\"library_id\":");
    sb_jstr(&b, j->library_id);
    sb_puts(&b, ",\"sha256\":");
    sb_jstr(&b, j->sha);
    sb_printf(&b, ",\"size\":%lld,\"assets\":%lld,\"catalog_state\":", j->size, j->assets);
    sb_jstr(&b, j->state);
    sb_puts(&b, ",\"replaced\":");
    sb_jstr(&b, j->replaced);
    sb_puts(&b, ",\"staged_at\":");
    sb_jstr(&b, j->staged_at);
    sb_puts(&b, "}\n");
    char *t = sb_take(&b);
    if (!t) return -ENOMEM;
    int r = st_rebuild_write_file(rbfd, JOURNAL, t);
    free(t);
    return r;
}

/* last-install.json: how the last install ended (state installed | rejected) */
static void last_write(int rbfd, const char *rebuild_id, const char *library_id, long long assets, const char *state,
                       const char *replaced, const char *reason) {
    sb b;
    sb_init(&b);
    char at[32];
    st_fmt_time(time(NULL), at);
    sb_puts(&b, "{\"rebuild_id\":");
    sb_jstr(&b, rebuild_id);
    sb_puts(&b, ",\"library_id\":");
    sb_jstr(&b, library_id);
    sb_printf(&b, ",\"assets\":%lld,\"state\":", assets);
    sb_jstr(&b, state);
    sb_puts(&b, ",\"replaced\":");
    sb_jstr(&b, replaced && replaced[0] ? replaced : NULL);
    sb_puts(&b, ",\"reason\":");
    sb_jstr(&b, reason && reason[0] ? reason : NULL);
    sb_printf(&b, ",\"at\":\"%s\"}\n", at);
    char *t = sb_take(&b);
    if (t && st_rebuild_write_file(rbfd, LAST, t)) fprintf(stderr, "storage: rebuild install: %s could not be written\n", LAST);
    free(t);
}

/* ---- the install job ---------------------------------------------------------------------------- */

static int job_fail(ok_job *job, const char *code, const char *why) {
    char msg[400];
    snprintf(msg, sizeof msg, "%s: %s", code, why);
    wire_job_fail(job, code, "%s", why);
    ok_job_progress(job, 0, 0, msg);
    fprintf(stderr, "storage: rebuild install: %s\n", msg);
    return -1;
}

typedef struct setroots { const char *working, *picked; } setroots;
static int set_roots(go_file *f, void *arg) {
    const setroots *s = arg;
    f->root_set[GO_WORKING] = f->root_set[GO_PICKED] = 1;
    snprintf(f->root[GO_WORKING], sizeof f->root[GO_WORKING], "%s", s->working);
    snprintf(f->root[GO_PICKED], sizeof f->root[GO_PICKED], "%s", s->picked);
    return 0;
}

/* The install of a journal, at start and live (below, with the start-up hook). */
static int rbgo_recover(const struct go_layout *L, int count, const char *(*sha_of)(int version), char *replaced, char *why,
                        size_t whycap, char *err, size_t errcap);
static int rbgo_put_back(const struct go_layout *L, const char *replaced, char *err, size_t errcap);

/* The install job's argument is st_rb_arg; accept_partial rides in its `working` member (unused
 * by an install): "1" when the request said "accept_partial": true. */
static int install_fn(ok_job *job, void *arg) {
    st_rb_arg *ra = arg;
    st_state *st = ra->st;
    app *a = st->a;
    char why[400] = "", merr[300] = "";
    const char *code = NULL;
    int accept_partial = ra->working[0] == '1';
    wire_job_unit(job, "steps");
    /* Without a catalog nothing reads or replaces one: the writer gate is enough. With one, the
     * library goes quiet as for a restore (app.h "Live catalog maintenance"). */
    int nolib = app_go_no_library(), quiet = 0;
    if (nolib) {
        if (app_writes_quiesce(30000))
            return job_fail(job, "job_running", "write requests did not finish within 30 s; nothing was installed");
    } else {
        app_maint mt = {"catalog rebuild", job, 0};
        if (app_maint_begin(a, &mt, merr, sizeof merr) != 0) {
            snprintf(why, sizeof why, "%s; nothing was installed", merr);
            return job_fail(job, errno == EIO ? "io_error" : "job_running", why);
        }
        quiet = 1;
    }
    /* from here on nothing writes the catalog or config.json */
    static const char *const writers[] = {"import", "import_in_place", "storage_apply", "storage_ops", "storage_verify",
                                          "trash_empty", "backup", "restore", NULL};
    st_rb_meta m;
    st_root roots[2];
    memset(&m, 0, sizeof m);
    memset(roots, 0, sizeof roots);
    roots[0].fd = roots[1].fd = -1;
    int rbfd = -1;
    long long assets = 0;
    char cand[PATH_MAX + 64], res[400];
    st_rb_cand_path(st, cand, sizeof cand);
    if (nolib != app_go_no_library())
        code = "conflict", snprintf(why, sizeof why, "the library changed while the install was queued; nothing was installed (try again)");
    else if (nolib && app_jobs_active(a, writers) != 0)
        code = "job_running", snprintf(why, sizeof why, "another job that writes the catalog is queued or running; nothing was installed");
    else if (backup_restore_pending(a))
        code = "restore_pending", snprintf(why, sizeof why, "a restore journal is pending; nothing was installed (restart OkPhotos)");
    if (!code && ((rbfd = st_rb_open_dir(st, 0)) < 0 || st_rb_meta_read(rbfd, &m) != 0 || strcmp(m.rebuild_id, ra->rebuild_id)))
        code = "rebuild_not_found", snprintf(why, sizeof why, "no complete rebuilt catalog %s", ra->rebuild_id);
    if (!code && st_rb_staged(rbfd))
        code = "conflict", snprintf(why, sizeof why, "an install journal of a rebuilt catalog is pending; restart OkPhotos");
    /* A partial scan (files that could not be read or catalogued; a candidate that records no
     * count is one) never replaces a catalog, and becomes the catalog of a library that has none
     * only when the request said so. */
    if (!code && m.unread != 0 && !(nolib && accept_partial)) {
        code = "conflict";
        if (m.unread > 0)
            snprintf(why, sizeof why, "the candidate is partial: %lld files could not be read or catalogued; %s", m.unread,
                     nolib ? "it is installed only with \"accept_partial\": true (rebuild again first)"
                           : "a working catalog is not replaced by it (rebuild again)");
        else
            snprintf(why, sizeof why, "the candidate does not record how many files could not be read (not built by this "
                                      "program version); rebuild again");
    }
    /* the file is the one the rebuild recorded: private, same size and SHA-256, sound, of the library */
    if (!code && (!hex32(m.library_id) ||
                  st_rebuild_check_candidate(rbfd, cand, m.library_id, m.sha, m.size, NULL, NULL, &assets, why, sizeof why) ||
                  assets != m.assets || !wal_header(rbfd, CAND))) {
        code = "snapshot_invalid";
        if (!why[0]) snprintf(why, sizeof why, "the candidate is not the catalog the rebuild recorded");
    }
    /* the roots it was built from are this library's and can be read now */
    for (int i = 0; i < 2 && !code; i++) {
        st_rbgo_open_root(st, i ? "picked" : "working", i ? m.picked : m.working, m.library_id, &roots[i]);
        if (roots[i].state == ST_ONLINE) continue;
        code = roots[i].state == ST_FOREIGN ? "root_foreign" : "root_offline";
        snprintf(why, sizeof why, "the %s root %.200s is not online as this library's (%s); nothing was installed", roots[i].role,
                 roots[i].path, roots[i].error[0] ? roots[i].error : st_root_state_name(roots[i].state));
    }
    st_root_close(&roots[0]);
    st_root_close(&roots[1]);
    if (nolib) {
        if (!code) {
            /* The catalog is lost: the candidate becomes it in one step that replaces nothing, and is
             * opened exactly as at start (a candidate the open refuses is moved back). */
            crash_at(1);
            if (app_go_install_library(a, cand, why, sizeof why) != 0) {
                code = "snapshot_invalid";
            } else {
                crash_at(2);
                /* storageapi runRebuildInstall: config.json gets the two tier paths, the catalog its
                 * copies, the rebuild directory goes */
                setroots sr = {m.working, m.picked};
                char param[64], err[300];
                if (go_store_update(a->go, set_roots, &sr, a->db, &a->mu, param, sizeof param, err, sizeof err) != 0)
                    wire_job_log(job, "warn", "writing the root paths into config.json: %s", err);
                unlinkat(rbfd, "rebuild.json", 0);
                unlinkat(rbfd, "report.json", 0);
                last_write(rbfd, m.rebuild_id, m.library_id, assets, "installed", NULL, NULL);
                fsync(rbfd);
            }
        }
        if (rbfd >= 0) close(rbfd);
        app_writes_reopen(a);
        if (code) return job_fail(job, code, why);
        wire_ev_assets("restore", NULL, 0, NULL, 0);
        wire_ev_folders("restore");
        wire_ev_settings();
        st_roots_publish(st);
        if (policy_start(a) != 0) fprintf(stderr, "storage: rebuild install: the apply policy and backup scheduler could not be started\n");
        policy_poke();
        /* storageapi rebuildInstallResult */
        snprintf(res, sizeof res, "{\"rebuild_id\":\"%s\",\"library_id\":\"%s\",\"assets\":%lld,\"replaced\":null}", m.rebuild_id, m.library_id, assets);
        wire_job_result(job, res);
        if (m.unread)
            wire_job_log(job, "warn", "the installed catalog is partial (accept_partial): %lld files of the roots are not in it; "
                                      "a verify of both roots lists them", m.unread);
        wire_job_log(job, "info", "rebuilt catalog %s installed: library %s, %lld photos", m.rebuild_id, m.library_id, assets);
        fprintf(stderr, "storage: rebuild install: %s installed as the catalog of library %s (%lld photos; there was no catalog)\n",
                m.rebuild_id, m.library_id, assets);
        ok_job_progress(job, 1, 1, "installed");
        return 0;
    }
    /* A catalog exists: it is replaced only by a complete candidate of the same library and schema
     * built from the configured roots. */
    gjournal j;
    memset(&j, 0, sizeof j);
    const struct go_layout *L = a->go ? go_store_layout(a->go) : NULL;
    char replaced[NAME_MAX + 1] = "", err[1024] = "";
    int journaled = 0, how = APP_MAINT_UNCHANGED;
    if (!code) {
        char *live = NULL, *mine = cand_schema_sig(cand), *cw = st_rbgo_config_root(st, 0), *cp = st_rbgo_config_root(st, 1);
        long long have = -1;
        int ok = 0, st_ok;
        pthread_mutex_lock(&a->mu);
        live = a->db ? schema_sig(a->db) : NULL;
        st_ok = a->db && catalog_state(a->db, j.state) == 0;
        if (a->db) have = st_scalar_locked(a->db, "SELECT count(*) FROM assets WHERE trashed_at IS NULL", 0, &ok);
        pthread_mutex_unlock(&a->mu);
        if (!L) code = "internal_error", snprintf(why, sizeof why, "the library's config.json is not loaded");
        else if (strcmp(m.library_id, a->library_id)) code = "root_foreign", snprintf(why, sizeof why, "the candidate is of another library");
        else if (!cw || !cp || strcmp(cw, m.working) || strcmp(cp, m.picked))
            code = "conflict", snprintf(why, sizeof why, "the candidate was built from other folders than the configured working and picked roots");
        else if (!live || !mine || strcmp(live, mine)) code = "snapshot_invalid", snprintf(why, sizeof why, "the candidate's schema is not the catalog's");
        else if (!st_ok || !ok) code = "internal_error", snprintf(why, sizeof why, "the catalog's state cannot be read");
        else if (assets == 0 && have > 0)
            code = "conflict", snprintf(why, sizeof why, "the candidate holds no photos; a catalog of %lld is not replaced by it", have);
        free(live);
        free(mine);
        free(cw);
        free(cp);
    }
    if (!code) {
        snprintf(j.phase, sizeof j.phase, "staged");
        snprintf(j.rebuild_id, sizeof j.rebuild_id, "%s", m.rebuild_id);
        snprintf(j.library_id, sizeof j.library_id, "%s", m.library_id);
        snprintf(j.sha, sizeof j.sha, "%s", m.sha);
        j.size = m.size;
        j.assets = assets;
        st_fmt_time(time(NULL), j.staged_at);
        if (gj_write(rbfd, &j)) code = "io_error", snprintf(why, sizeof why, "writing state/catalog/rebuild/install.json failed");
        else journaled = 1;
    }
    if (code) goto unchanged;
    wire_job_log(job, "info", "%s checked (%lld photos); the library is quiet, installing it", m.rebuild_id, assets);
    crash_at(10);
    /* Detach, install as a start would, Attach. */
    if (app_maint_catalog_close(a, merr, sizeof merr) != 0) {
        code = "io_error", snprintf(why, sizeof why, "the catalog cannot be closed for the install: %.300s", merr);
        goto unchanged;
    }
    int r = rbgo_recover(L, go_catalog_migration_count(), go_catalog_migration_sha, replaced, why, sizeof why, err, sizeof err);
    if (r < 0) {
        /* not certain: the journal stays for the next start, nothing is served until then */
        code = "internal_error", snprintf(why, sizeof why, "%.300s; restart OkPhotos (its start completes or refuses the install)", err);
        goto down;
    }
    journaled = 0; /* installed, or rejected with the journal renamed */
    if (r == 0) {
        /* refused by the re-check: the catalog was not touched and is served again */
        if (app_maint_catalog_open(a, merr, sizeof merr) != 0) {
            code = "internal_error", snprintf(why, sizeof why, "the catalog does not open after a refused install: %.300s; restart OkPhotos", merr);
            goto down;
        }
        char first[300];
        snprintf(first, sizeof first, "%s", why[0] ? why : "the candidate failed its checks");
        code = "snapshot_invalid", snprintf(why, sizeof why, "%s was not installed: %s; the catalog is unchanged", m.rebuild_id, first);
        goto unchanged;
    }
    if (fail_at("open") || app_maint_catalog_open(a, merr, sizeof merr) != 0) {
        /* The new catalog does not open: the kept one comes back (never a half-installed catalog). */
        if (!merr[0]) snprintf(merr, sizeof merr, "test: the new catalog is treated as one that does not open");
        fprintf(stderr, "storage: rebuild install: the installed catalog does not open (%s); putting the previous one back\n", merr);
        if (rbgo_put_back(L, replaced, err, sizeof err) != 0 || app_maint_catalog_open(a, err, sizeof err) != 0) {
            code = "internal_error";
            snprintf(why, sizeof why, "the rebuilt catalog does not open (%.120s) and the previous one could not be put back: %.160s; "
                                      "restart OkPhotos", merr, err);
            goto down;
        }
        last_write(rbfd, m.rebuild_id, m.library_id, assets, "rejected", NULL, "the installed catalog did not open; the previous one was put back");
        fsync(rbfd);
        code = "snapshot_invalid";
        snprintf(why, sizeof why, "the rebuilt catalog %s does not open: %.200s; the previous catalog was put back and is served", m.rebuild_id, merr);
        goto unchanged;
    }
    /* config.json is the authority: its copies in the new catalog are the current ones */
    pthread_mutex_lock(&a->mu);
    if (a->db && go_store_sync_catalog_locked(a->go, a->db) != 0)
        wire_job_log(job, "warn", "copying config.json into the new catalog: %s", sqlite3_errmsg(a->db));
    pthread_mutex_unlock(&a->mu);
    how = APP_MAINT_REPLACED;
    app_maint_end(a, how);
    quiet = 0;
    close(rbfd);
    st_roots_publish(st);
    /* storageapi rebuildInstallResult */
    snprintf(res, sizeof res, "{\"rebuild_id\":\"%s\",\"library_id\":\"%s\",\"assets\":%lld,\"replaced\":\"%s\"}", m.rebuild_id, m.library_id,
             assets, replaced);
    wire_job_result(job, res);
    wire_job_log(job, "info", "rebuilt catalog %s installed: library %s, %lld photos; the previous catalog is kept as %s", m.rebuild_id,
                 m.library_id, assets, replaced);
    fprintf(stderr, "storage: rebuild install: %s installed live as the catalog of library %s (%lld photos; same process, same "
                    "endpoint)\n", m.rebuild_id, m.library_id, assets);
    ok_job_progress(job, 1, 1, "installed");
    return 0;
down:
    how = APP_MAINT_DOWN;
unchanged:
    if (journaled && how != APP_MAINT_DOWN) { /* written, nothing swapped: it goes */
        unlinkat(rbfd, JOURNAL, 0);
        fsync(rbfd);
    }
    if (rbfd >= 0) close(rbfd);
    if (quiet) app_maint_end(a, how);
    return job_fail(job, code, why);
}

/* ---- the endpoints ------------------------------------------------------------------------------ */

int st_rbgo_h_install(st_state *st, const ok_request *req, ok_response *res) {
    app *a = st->a;
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"rebuild_id", "replace", "accept_partial", NULL};
    const char *bad = NULL;
    const sj *rid = sj_get(b, "rebuild_id"), *rep = sj_get(b, "replace"), *par = sj_get(b, "accept_partial");
    int rc = 0;
    unsigned tok = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    if (!rid || rid->t != SJ_STR || !rid->s[0] || strlen(rid->s) >= 64) { rc = st_bad(res, "rebuild_id", "rebuild_id is required"); goto out; }
    if (rep && rep->t != SJ_BOOL && rep->t != SJ_NULL) { rc = st_bad(res, "replace", "replace must be true or false"); goto out; }
    if (par && par->t != SJ_BOOL && par->t != SJ_NULL) { rc = st_bad(res, "accept_partial", "accept_partial must be true or false"); goto out; }
    int accept_partial = par && par->t == SJ_BOOL && par->b;
    if (!a->go) { rc = st_err(res, 503, "unavailable", "the library's config.json is not loaded", NULL); goto out; }
    long long busy = 0;
    if (!(tok = st_slot_take(st, 0, "catalog_rebuild", &busy))) { rc = st_rb_busy_slot(st, res, busy, "installing a rebuilt catalog"); goto out; }
    if (st_rb_other_job_running(st, res, "installing a rebuilt catalog")) goto out;
    int rbfd = st_rb_open_dir(st, 0);
    st_rb_meta m;
    memset(&m, 0, sizeof m);
    int found = rbfd >= 0 && st_rb_meta_read(rbfd, &m) == 0 && !strcmp(m.rebuild_id, rid->s);
    int is_staged = rbfd >= 0 && st_rb_staged(rbfd);
    if (rbfd >= 0) close(rbfd);
    if (!found) {
        char msg[200];
        snprintf(msg, sizeof msg, "no complete rebuilt catalog %s (a newer rebuild replaced it, it was installed, or it did not finish)", rid->s);
        rc = st_err(res, 404, "rebuild_not_found", msg, NULL);
        goto out;
    }
    if (is_staged) {
        rc = st_err(res, 409, "conflict", "an install journal of a rebuilt catalog is pending (an install was interrupted); restart "
                                          "OkPhotos, whose start completes or refuses it", NULL);
        goto out;
    }
    if (backup_restore_pending(a)) { rc = st_err(res, 409, "restore_pending", "a restore journal is pending; restart OkPhotos first", NULL); goto out; }
    int nolib = app_go_no_library();
    /* a catalog is replaced only when asked to */
    if (!nolib && (!rep || rep->t != SJ_BOOL || !rep->b)) {
        rc = st_err(res, 409, "library_exists", "a library exists; install with \"replace\": true to replace its catalog", NULL);
        goto out;
    }
    /* A partial scan never replaces a catalog, and is installed where there is none only on
     * request. A candidate without a count (unread < 0) is partial by an unknown amount. */
    if (m.unread != 0 && !(nolib && accept_partial)) {
        char msg[320], extra[80];
        if (m.unread > 0)
            snprintf(msg, sizeof msg, "the candidate is partial: %lld files could not be read or catalogued; %s", m.unread,
                     nolib ? "rebuild again, or install it as it is with \"accept_partial\": true"
                           : "a working catalog is not replaced by it (rebuild again)");
        else
            snprintf(msg, sizeof msg, "the candidate does not record how many files could not be read (not built by this program "
                                      "version); rebuild again%s", nolib ? ", or install it as it is with \"accept_partial\": true" : "");
        if (m.unread > 0) snprintf(extra, sizeof extra, "\"reason\":\"partial_scan\",\"unread\":%lld", m.unread);
        else snprintf(extra, sizeof extra, "\"reason\":\"partial_scan\",\"unread\":null");
        rc = st_err(res, 409, "conflict", msg, extra);
        goto out;
    }
    st_rb_arg *ra = calloc(1, sizeof *ra);
    long long id = 0;
    if (ra) {
        ra->st = st;
        ra->token = tok;
        snprintf(ra->rebuild_id, sizeof ra->rebuild_id, "%s", rid->s);
        snprintf(ra->working, sizeof ra->working, "%s", accept_partial ? "1" : "0"); /* install_fn */
        id = app_jobs_submit(a->jobs, "catalog_rebuild", install_fn, ra, st_rb_arg_destroy);
    }
    if (id <= 0) {
        free(ra);
        rc = st_internal(res, "rebuild install: the job could not be started");
        goto out;
    }
    tok = 0; /* the job's destroy releases the slot */
    char o[64], jid[32];
    st_job_id(id, jid);
    snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
    rc = app_json(res, 202, o) < 0 ? -1 : 0;
out:
    if (tok) st_slot_release(st, 0, tok);
    sj_free(b);
    return rc;
}

/* a small JSON object file of the rebuild directory as it is, or "null" */
static void put_file_json(sb *b, int rbfd, const char *name, size_t cap) {
    char *buf = rbfd >= 0 ? malloc(cap) : NULL;
    size_t n = 0;
    sj *v = NULL;
    if (buf && st_read_small(rbfd, name, buf, cap, &n) == 0 && (v = sj_parse(buf, n)) != NULL && v->t == SJ_OBJ) {
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) n--;
        sb_putn(b, buf, n);
    } else {
        sb_puts(b, "null");
    }
    sj_free(v);
    free(buf);
}

/* GET /api/storage/rebuild (a native addition; okphotosd answers 405): the complete candidate
 * with its whole report, a staged install, and how the last install ended. */
int st_rbgo_h_status(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    int rbfd = st_rb_open_dir(st, 0);
    st_rb_meta m;
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"candidate\":");
    struct stat fst;
    if (rbfd >= 0 && st_rb_meta_read(rbfd, &m) == 0 && fstatat(rbfd, CAND, &fst, AT_SYMLINK_NOFOLLOW) == 0) {
        sb_puts(&b, "{\"rebuild_id\":");
        sb_jstr(&b, m.rebuild_id);
        sb_puts(&b, ",\"library_id\":");
        sb_jstr(&b, m.library_id);
        sb_puts(&b, ",\"working\":");
        sb_jstr(&b, m.working);
        sb_puts(&b, ",\"picked\":");
        sb_jstr(&b, m.picked);
        sb_printf(&b, ",\"sha256\":\"%s\",\"size\":%lld,\"assets\":%lld,\"unread\":", m.sha, m.size, m.assets);
        if (m.unread >= 0) sb_printf(&b, "%lld", m.unread);
        else sb_puts(&b, "null"); /* no count recorded: never taken for a complete scan */
        sb_printf(&b, ",\"complete\":%s,\"report\":", m.unread ? "false" : "true");
        struct stat rst;
        if (fstatat(rbfd, "report.json", &rst, AT_SYMLINK_NOFOLLOW) == 0 && rst.st_size > (1 << 20))
            sb_printf(&b, "null,\"report_bytes\":%lld,\"report_file\":\"catalog/rebuild/report.json\"", (long long)rst.st_size);
        else put_file_json(&b, rbfd, "report.json", (1u << 20) + 2);
        sb_puts(&b, "}");
    } else {
        sb_puts(&b, "null");
    }
    sb_puts(&b, ",\"install_pending\":");
    gjournal j;
    int jr = rbfd >= 0 ? gj_read(rbfd, &j) : 1;
    if (jr == 0) {
        sb_puts(&b, "{\"rebuild_id\":");
        sb_jstr(&b, j.rebuild_id);
        sb_puts(&b, ",\"library_id\":");
        sb_jstr(&b, j.library_id);
        sb_printf(&b, ",\"assets\":%lld,\"phase\":\"%s\",\"staged_at\":", j.assets, j.phase);
        sb_jstr(&b, j.staged_at);
        sb_puts(&b, ",\"restart_required\":true}");
    } else {
        sb_puts(&b, jr < 0 ? "{\"unreadable\":true,\"restart_required\":true}" : "null");
    }
    sb_puts(&b, ",\"last_install\":");
    put_file_json(&b, rbfd, LAST, 4096);
    sb_printf(&b, ",\"library\":%s}", app_go_no_library() ? "false" : "true");
    if (rbfd >= 0) close(rbfd);
    return st_send(res, 200, &b);
}

/* ---- the start-up hook ---------------------------------------------------------------------- */

static int exists_at(int dirfd, const char *name, struct stat *out) {
    struct stat fst;
    if (fstatat(dirfd, name, out ? out : &fst, AT_SYMLINK_NOFOLLOW) == 0) return 1;
    return errno == ENOENT ? 0 : -errno;
}

/* The staged candidate is not installed: the journal is kept under another name, the catalog and
 * the candidate stay as they are. 0, or -1 when even that failed. */
static int reject(int rbfd, const gjournal *j, const char *why, char *err, size_t errcap) {
    char stamp[32], rej[96];
    st_fmt_stamp(time(NULL), stamp);
    snprintf(rej, sizeof rej, "install.rejected-%s.json", stamp);
    for (int k = 2; k < 100 && exists_at(rbfd, rej, NULL) != 0; k++) snprintf(rej, sizeof rej, "install.rejected-%s-%d.json", stamp, k);
    if (app_rename_noreplace(rbfd, JOURNAL, rbfd, rej) < 0 || fsync(rbfd) < 0) {
        snprintf(err, errcap, "storage: rebuild install: rejecting the staged candidate %s failed: %s; not starting (remove "
                              "state/catalog/rebuild/" JOURNAL " with the daemon stopped to start without installing it)",
                 j->rebuild_id, strerror(errno));
        return -1;
    }
    last_write(rbfd, j->rebuild_id, j->library_id, j->assets, "rejected", NULL, why);
    fprintf(stderr, "storage: rebuild install: the staged candidate %s is NOT installed (%s); the catalog stays as it is "
                    "(journal kept as state/catalog/rebuild/%s)\n", j->rebuild_id, why, rej);
    return 0;
}

/* Everything about the candidate and the catalog it would replace, read only (the catalog is
 * opened as SQLite opens any WAL database, checkpointed and closed, so that the file kept as the
 * previous catalog is whole). 0 ok, else -1 with why. */
static int precheck(const struct go_layout *L, int cfd, int rbfd, const gjournal *j, const char *cand, int count,
                    const char *(*sha_of)(int), char *why, size_t cap) {
    why[0] = 0;
    if (L->no_library) { snprintf(why, cap, "there is no catalog to replace (install the candidate again)"); return -1; }
    if (!wal_header(cfd, "okphotos.db")) { snprintf(why, cap, "the catalog is not a WAL SQLite database"); return -1; }
    long long assets = 0;
    if (st_rebuild_check_candidate(rbfd, cand, j->library_id, j->sha, j->size, NULL, NULL, &assets, why, cap)) return -1;
    if (assets != j->assets) { snprintf(why, cap, "the candidate does not hold the photos that were staged"); return -1; }
    if (!wal_header(rbfd, CAND)) { snprintf(why, cap, "the candidate is not a WAL database"); return -1; }
    /* the shipped schema, as go_catalog_open will ask of it */
    sb want;
    sb_init(&want);
    for (int v = 1; v <= count; v++) sb_printf(&want, "%d:%s:%s;", v, go_catalog_migration_name(v), sha_of(v));
    sb_printf(&want, "|%d", count);
    char *w = sb_take(&want), *have = cand_schema_sig(cand);
    int same = w && have && !strcmp(w, have);
    free(w);
    free(have);
    if (!same) { snprintf(why, cap, "the candidate's schema is not this program's"); return -1; }
    /* the catalog: this library's, and nothing recorded in it since the install was staged */
    sqlite3 *db = NULL;
    char state[65] = "", lib[40] = "";
    int ok = sqlite3_open_v2(L->catalog, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK;
    if (ok) {
        APP_SQLITE_NO_PERSIST_WAL(db);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *s = NULL;
        ok = sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = 'library_id'", -1, &s, NULL) == SQLITE_OK &&
             sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0);
        if (ok) snprintf(lib, sizeof lib, "%s", sqlite3_column_text(s, 0));
        sqlite3_finalize(s);
        ok = ok && catalog_state(db, state) == 0;
        if (ok && strcmp(lib, j->library_id) == 0 && strcmp(state, j->state) == 0)
            ok = sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL) == SQLITE_OK;
    }
    if (sqlite3_close(db) != SQLITE_OK) ok = 0;
    if (!ok) { snprintf(why, cap, "the catalog cannot be read to compare it with what was staged"); return -1; }
    if (strcmp(lib, j->library_id)) { snprintf(why, cap, "the catalog is of another library than the one staged for"); return -1; }
    if (strcmp(state, j->state)) {
        snprintf(why, cap, "the catalog changed after the install was staged (another daemon served the library): installing "
                           "would discard that work; rebuild and install again");
        return -1;
    }
    return 0;
}

/* The journal handled as st_rebuild.h says of storage_rebuild_go_recover (which is this, at
 * start); the live install calls it with the catalog closed. replaced (NAME_MAX + 1 bytes): the
 * name the previous catalog is kept under when 1 is returned; why: the reason when a staged
 * candidate was rejected (0 returned, why not empty). */
static int rbgo_recover(const struct go_layout *L, int count, const char *(*sha_of)(int version), char *replaced, char *why,
                        size_t whycap, char *err, size_t errcap) {
    char dir[PATH_MAX + 16], cand[PATH_MAX + 64];
    err[0] = 0;
    why[0] = 0;
    replaced[0] = 0;
    snprintf(dir, sizeof dir, "%s/catalog", L->state);
    int cfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (cfd < 0) {
        if (errno == ENOENT) return 0;
        snprintf(err, errcap, "%s: %s", dir, strerror(errno));
        return -1;
    }
    int rbfd = openat(cfd, "rebuild", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), rc = -1;
    if (rbfd < 0) {
        int e = errno;
        close(cfd);
        if (e == ENOENT) return 0; /* nothing was ever built */
        snprintf(err, errcap, "%s/rebuild: %s", dir, strerror(e));
        return -1;
    }
    gjournal j;
    int jr = gj_read(rbfd, &j);
    if (jr == 1) { rc = 0; goto out; } /* a candidate without a journal is never installed */
    if (jr < 0 || private_dir(rbfd) != 0) {
        snprintf(err, errcap, "%s/rebuild/" JOURNAL " cannot be read as a staged install of a rebuilt catalog; not starting, nothing "
                              "changed (remove it with the daemon stopped to start without installing the rebuilt catalog)", dir);
        goto out;
    }
    snprintf(cand, sizeof cand, "%s/rebuild/" CAND, dir);
    struct stat cat_st, rep_st;
    if (!strcmp(j.phase, "staged")) {
        if (precheck(L, cfd, rbfd, &j, cand, count, sha_of, why, whycap) != 0) { rc = reject(rbfd, &j, why, err, errcap); goto out; }
        char stamp[32];
        st_fmt_stamp(time(NULL), stamp);
        snprintf(j.replaced, sizeof j.replaced, "okphotos.db.replaced-%s", stamp);
        while (exists_at(cfd, j.replaced, NULL) != 0 && strlen(j.replaced) + 8 < sizeof j.replaced) strcat(j.replaced, "x");
        if (exists_at(cfd, j.replaced, NULL) != 0) { snprintf(err, errcap, "storage: rebuild install: no free name for the previous catalog"); goto out; }
        snprintf(j.phase, sizeof j.phase, "installing");
        if (gj_write(rbfd, &j)) { snprintf(err, errcap, "storage: rebuild install: writing the journal failed; nothing changed"); goto out; }
        crash_at(11);
    }
    /* installing: forward. The previous catalog is kept by a hard link, so okphotos.db exists at
     * every instant; the candidate then takes its name in one rename. */
    int cat = exists_at(cfd, "okphotos.db", &cat_st), cnd = exists_at(rbfd, CAND, NULL), rep = exists_at(cfd, j.replaced, &rep_st);
    if (cat < 0 || cnd < 0 || rep < 0) { snprintf(err, errcap, "storage: rebuild install: the catalog files cannot be examined; not starting"); goto out; }
    if (cnd) {
        int linked = rep && cat && rep_st.st_ino == cat_st.st_ino && rep_st.st_dev == cat_st.st_dev;
        if (!cat || (rep && !linked)) {
            snprintf(err, errcap, "storage: rebuild install: uncertain state (catalog %s, %s %s and not the catalog); not starting, "
                                  "nothing changed", cat ? "present" : "missing", j.replaced, rep ? "present" : "missing");
            goto out;
        }
        /* checked again: an interrupted install may have been followed by anything */
        if (precheck(L, cfd, rbfd, &j, cand, count, sha_of, why, whycap) != 0) {
            if (linked && (unlinkat(cfd, j.replaced, 0) < 0 || fsync(cfd) < 0)) {
                snprintf(err, errcap, "storage: rebuild install: %s (a second name of the catalog) could not be removed: %s", j.replaced, strerror(errno));
                goto out;
            }
            rc = reject(rbfd, &j, why, err, errcap);
            goto out;
        }
        static const char *const side[] = {"okphotos.db-wal", "okphotos.db-shm"};
        for (int i = 0; i < 2; i++) {
            struct stat sst;
            int e = exists_at(cfd, side[i], &sst);
            if (e < 0 || (e && i == 0 && sst.st_size > 0)) {
                snprintf(err, errcap, "storage: rebuild install: %s is still beside the catalog; not starting, nothing changed", side[i]);
                goto out;
            }
            if (e && unlinkat(cfd, side[i], 0) < 0) { snprintf(err, errcap, "storage: rebuild install: removing %s: %s", side[i], strerror(errno)); goto out; }
        }
        if (!linked && linkat(cfd, "okphotos.db", cfd, j.replaced, 0) < 0) {
            /* (a filesystem without hard links: the catalog is never moved aside instead) */
            snprintf(why, whycap, "the previous catalog cannot be kept beside the new one (%s)", strerror(errno));
            rc = reject(rbfd, &j, why, err, errcap);
            goto out;
        }
        if (fsync(cfd) < 0) {
            snprintf(err, errcap, "storage: rebuild install: keeping the previous catalog failed: %s; the catalog is unchanged", strerror(errno));
            goto out;
        }
        crash_at(12);
        if (renameat(rbfd, CAND, cfd, "okphotos.db") < 0 || fsync(cfd) < 0 || fsync(rbfd) < 0) {
            snprintf(err, errcap, "storage: rebuild install: installing the candidate failed: %s; the catalog is unchanged", strerror(errno));
            goto out;
        }
        crash_at(13);
    } else if (!cat || !rep || (rep_st.st_ino == cat_st.st_ino && rep_st.st_dev == cat_st.st_dev)) {
        snprintf(err, errcap, "storage: rebuild install: uncertain state (catalog %s, no candidate, %s %s); not starting, nothing changed",
                 cat ? "present" : "missing", j.replaced, rep ? "present" : "missing");
        goto out;
    }
    unlinkat(rbfd, "rebuild.json", 0);
    unlinkat(rbfd, "report.json", 0);
    last_write(rbfd, j.rebuild_id, j.library_id, j.assets, "installed", j.replaced, NULL);
    if (unlinkat(rbfd, JOURNAL, 0) < 0 && errno != ENOENT) {
        snprintf(err, errcap, "storage: rebuild install: removing the journal failed: %s", strerror(errno));
        goto out;
    }
    fsync(rbfd);
    fprintf(stderr, "storage: rebuild install: the rebuilt catalog %s is installed (%lld photos); the previous one is kept as "
                    "state/catalog/%s\n", j.rebuild_id, j.assets, j.replaced);
    snprintf(replaced, NAME_MAX + 1, "%s", j.replaced);
    rc = 1;
out:
    close(rbfd);
    close(cfd);
    return rc;
}

int storage_rebuild_go_recover(const struct go_layout *L, int count, const char *(*sha_of)(int version), char *err, size_t errcap) {
    char replaced[NAME_MAX + 1], why[400];
    return rbgo_recover(L, count, sha_of, replaced, why, sizeof why, err, errcap);
}

/* A live install whose new catalog does not open: the previous catalog, kept as `replaced` (a
 * name in STATE/catalog), takes the catalog's name again in one rename - there is a catalog at
 * every instant - after the side files the failed open made are gone (they are the new file's,
 * never the previous one's). The new file is dropped: it was the candidate, which a rebuild makes
 * again. 0, or -1 with err (nothing certain: the caller serves nothing). */
static int rbgo_put_back(const struct go_layout *L, const char *replaced, char *err, size_t errcap) {
    char dir[PATH_MAX + 16];
    struct stat rst, cst;
    snprintf(dir, sizeof dir, "%s/catalog", L->state);
    int cfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), rc = -1;
    if (cfd < 0) { snprintf(err, errcap, "%.300s: %s", dir, strerror(errno)); return -1; }
    if (!replaced[0] || strchr(replaced, '/') || strncmp(replaced, "okphotos.db.replaced-", 21) ||
        fstatat(cfd, replaced, &rst, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(rst.st_mode) || rst.st_uid != geteuid()) {
        snprintf(err, errcap, "the previous catalog %.300s/%.100s is not there as a regular file of this user", dir, replaced);
        goto out;
    }
    if (fstatat(cfd, "okphotos.db", &cst, AT_SYMLINK_NOFOLLOW) == 0 && cst.st_dev == rst.st_dev && cst.st_ino == rst.st_ino) {
        snprintf(err, errcap, "%.300s/%.100s is the catalog itself, not a previous one", dir, replaced);
        goto out;
    }
    static const char *const side[] = {"okphotos.db-wal", "okphotos.db-shm", "okphotos.db-journal"};
    for (int i = 0; i < 3; i++)
        if (unlinkat(cfd, side[i], 0) < 0 && errno != ENOENT) { snprintf(err, errcap, "removing %.300s/%s: %s", dir, side[i], strerror(errno)); goto out; }
    if (renameat(cfd, replaced, cfd, "okphotos.db") < 0 || fsync(cfd) < 0) {
        snprintf(err, errcap, "putting %.300s/%.100s back as the catalog: %s", dir, replaced, strerror(errno));
        goto out;
    }
    rc = 0;
out:
    close(cfd);
    return rc;
}
